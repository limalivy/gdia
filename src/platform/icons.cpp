// 图标：按贴图路径去重 + 按需懒加载 + 有界 LRU GPU 纹理缓存（单一 owner）。
// - 面板同一帧最多显示 2 件装备的图标（选中件 + 固定件），启动时不做全库预加载。
// - 以规范化贴图路径为键共享 ID3D11ShaderResourceView，LRU 上限 512 张（约 4~8 MiB），
//   淘汰的旧 SRV 延迟到下一帧 pump() 释放，避免同帧 ImGui::Image 悬空引用。
// - baseRecord/materiaRecord -> 贴图路径解析结果做内存映射缓存（含空串负缓存），
//   绝不重复解压 ARZ；仅有极少数 ARC 中不存在的 Mod 贴图才在 icons\custom\ 按哈希缓存。
#include "platform/icons.h"

#include <d3d11.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <list>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "platform/arc.h"
#include "platform/arz.h"
#include "platform/store_control.h"

namespace gdia {
namespace icons {
namespace {

struct IconTex {
    ID3D11ShaderResourceView* srv = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
};

#pragma pack(push, 1)
struct IconHeader {   // 自定义兜底 .icon = 头 + 原始像素/压缩块
    char magic[4];    // "GDII"
    uint32_t version;
    uint32_t format;   // DXGI_FORMAT
    uint32_t width;
    uint32_t height;
    uint32_t rowPitch;
    uint32_t dataSize;
};
#pragma pack(pop)

struct Job {
    uint32_t id = 0;
    void* srv = nullptr;   // 游戏贴图的 SRV（持有 +1 引用，必须释放）
    char texName[256] = {};
};

constexpr size_t kMaxCachedTextures = 512;
constexpr size_t kMaxJobs = 512;

struct LruEntry {
    std::string key;
    IconTex tex;
};

// 渲染线程独占的按需缓存（prepare / pump / srvOf / srvOverlayOf 均在渲染线程调用）
std::list<LruEntry> g_lruList;
std::unordered_map<std::string, std::list<LruEntry>::iterator> g_lruMap;
std::unordered_set<std::string> g_failedTexKeys;           // ARC/自定义缓存均解码失败的贴图负缓存
std::unordered_map<std::string, std::string> g_baseKeyCache;     // baseRecord -> resolved texKey（空串=无）
std::unordered_map<std::string, std::string> g_materiaKeyCache;  // materiaRecord -> resolved texKey（空串=无）
std::unordered_map<std::string, std::string> g_rawKeyCache;      // bitmapName -> resolved texKey（空串=无）

// 跨线程共享队列（游戏线程写 onCaptured/onRemoved，渲染线程消费 pump）
std::vector<Job> g_jobs;
std::vector<ID3D11ShaderResourceView*> g_release;   // 等下一帧安全释放的 SRV
std::mutex g_mtx;

std::string g_storeDir;    // ...\GDIB\...
std::string g_customDir;   // ...\GDIB\...\icons\custom
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
bool g_selfTestDone = false;

std::string toLowerSlash(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 0x100000001B3ULL;
    }
    return h;
}

std::string customPathForKey(const std::string& key) {
    char buf[64] = {};
    snprintf(buf, sizeof(buf), "\\%016llx.icon", static_cast<unsigned long long>(fnv1a64(key)));
    return g_customDir + buf;
}

bool isBCFormat(DXGI_FORMAT f) {
    return f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB;
}

UINT blockRows(DXGI_FORMAT f, UINT height) {
    return isBCFormat(f) ? (height + 3) / 4 : height;
}

void queueReleaseSrv(ID3D11ShaderResourceView* srv) {
    if (!srv) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    g_release.push_back(srv);
}

void resetGpuCacheOnDeviceChange(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (g_dev == dev) {
        g_ctx = ctx;
        return;
    }
    if (!g_lruList.empty()) {
        std::lock_guard<std::mutex> lk(g_mtx);
        for (const auto& e : g_lruList) {
            if (e.tex.srv) g_release.push_back(e.tex.srv);
        }
    }
    g_lruList.clear();
    g_lruMap.clear();
    g_failedTexKeys.clear();
    g_dev = dev;
    g_ctx = ctx;
    g_selfTestDone = false;
}

void putLru(const std::string& key, const IconTex& tex) {
    if (key.empty() || !tex.srv) return;
    auto it = g_lruMap.find(key);
    if (it != g_lruMap.end()) {
        if (it->second->tex.srv && it->second->tex.srv != tex.srv)
            queueReleaseSrv(it->second->tex.srv);
        it->second->tex = tex;
        g_lruList.splice(g_lruList.begin(), g_lruList, it->second);
        return;
    }
    g_lruList.push_front(LruEntry{key, tex});
    g_lruMap[key] = g_lruList.begin();
    while (g_lruList.size() > kMaxCachedTextures) {
        auto last = std::prev(g_lruList.end());
        if (last->tex.srv) queueReleaseSrv(last->tex.srv);
        g_lruMap.erase(last->key);
        g_lruList.erase(last);
    }
}

ID3D11ShaderResourceView* textureFromImage(const arc::TexImage& img) {
    if (!g_dev || !img.dxgiFormat || img.pixels.empty()) return nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = img.width;
    d.Height = img.height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = (DXGI_FORMAT)img.dxgiFormat;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = img.pixels.data();
    sd.SysMemPitch = img.rowPitch;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, &sd, &tex)) || !tex) return nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    g_dev->CreateShaderResourceView(tex, nullptr, &srv);
    tex->Release();
    return srv;
}

bool loadCustomDiskIcon(const std::string& key, IconTex& out) {
    if (!g_dev || g_customDir.empty()) return false;
    FILE* f = fopen(customPathForKey(key).c_str(), "rb");
    if (!f) return false;
    IconHeader hdr = {};
    std::vector<uint8_t> data;
    bool readOk = fread(&hdr, sizeof(hdr), 1, f) == 1 && memcmp(hdr.magic, "GDII", 4) == 0 &&
                  hdr.width && hdr.height && hdr.dataSize <= 64u * 1024u * 1024u;
    if (readOk) {
        data.resize(hdr.dataSize);
        readOk = fread(data.data(), 1, hdr.dataSize, f) == hdr.dataSize;
    }
    fclose(f);
    if (!readOk) return false;

    D3D11_TEXTURE2D_DESC d = {};
    d.Width = hdr.width;
    d.Height = hdr.height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = (DXGI_FORMAT)hdr.format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = data.data();
    sd.SysMemPitch = hdr.rowPitch;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, &sd, &tex)) || !tex) return false;
    ID3D11ShaderResourceView* view = nullptr;
    const bool ok = SUCCEEDED(g_dev->CreateShaderResourceView(tex, nullptr, &view)) && view;
    tex->Release();
    if (!ok) return false;
    out = IconTex{view, hdr.width, hdr.height};
    return true;
}

void saveCustomTextureFile(const std::string& key, ID3D11Texture2D* tex) {
    if (!iconCacheWritable() || g_customDir.empty() || !g_dev || !g_ctx || !tex) return;
    CreateDirectoryA(g_customDir.c_str(), nullptr);
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING;
    s.BindFlags = 0;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    s.MiscFlags = 0;
    ID3D11Texture2D* stage = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&s, nullptr, &stage))) return;
    g_ctx->CopyResource(stage, tex);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (SUCCEEDED(g_ctx->Map(stage, 0, D3D11_MAP_READ, 0, &m))) {
        IconHeader hdr = {};
        memcpy(hdr.magic, "GDII", 4);
        hdr.version = 1;
        hdr.format = (uint32_t)d.Format;
        hdr.width = d.Width;
        hdr.height = d.Height;
        hdr.rowPitch = m.RowPitch;
        hdr.dataSize = m.RowPitch * blockRows(d.Format, d.Height);
        FILE* f = fopen(customPathForKey(key).c_str(), "wb");
        if (f) {
            fwrite(&hdr, sizeof(hdr), 1, f);
            fwrite(m.pData, 1, hdr.dataSize, f);
            fclose(f);
        }
        g_ctx->Unmap(stage, 0);
    }
    stage->Release();
}

// 仅当 ARC 中找不到该贴图（例如第三方 Mod 自定义贴图）时，才从游戏现抓 SRV 复制并按 key 哈希存盘。
void adoptCustomSrv(const Job& j) {
    ID3D11ShaderResourceView* srv = static_cast<ID3D11ShaderResourceView*>(j.srv);
    if (!srv) return;
    const std::string rawKey = j.texName[0] ? toLowerSlash(j.texName) : std::string();
    if (!rawKey.empty() && arc::isOpen() && !arc::resolve(rawKey).empty()) {
        // 原版 ARC 已有高清资源，按需懒加载即可，直接释放游戏 SRV 引用
        srv->Release();
        return;
    }
    if (rawKey.empty() || !g_dev || !g_ctx) {
        srv->Release();
        return;
    }
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (!res) {
        srv->Release();
        return;
    }
    ID3D11Texture2D* src = nullptr;
    if (FAILED(res->QueryInterface(IID_ID3D11Texture2D, (void**)&src)) || !src) {
        res->Release();
        srv->Release();
        return;
    }
    D3D11_TEXTURE2D_DESC d = {};
    src->GetDesc(&d);
    D3D11_TEXTURE2D_DESC dstDesc = d;
    dstDesc.Usage = D3D11_USAGE_DEFAULT;
    dstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    dstDesc.CPUAccessFlags = 0;
    dstDesc.MiscFlags = 0;
    dstDesc.ArraySize = 1;
    dstDesc.MipLevels = 1;
    dstDesc.SampleDesc.Count = 1;
    dstDesc.SampleDesc.Quality = 0;
    ID3D11Texture2D* dst = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&dstDesc, nullptr, &dst))) {
        g_ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, nullptr);
        ID3D11ShaderResourceView* view = nullptr;
        if (SUCCEEDED(g_dev->CreateShaderResourceView(dst, nullptr, &view)) && view) {
            g_failedTexKeys.erase(rawKey);
            putLru(rawKey, IconTex{view, d.Width, d.Height});
            saveCustomTextureFile(rawKey, dst);
        }
        dst->Release();
    }
    src->Release();
    res->Release();
    srv->Release();
}

std::string resolveRawTexKey(const std::string& raw) {
    if (raw.empty()) return {};
    const auto it = g_rawKeyCache.find(raw);
    if (it != g_rawKeyCache.end()) return it->second;
    std::string resolved;
    if (arc::isOpen()) resolved = arc::resolve(raw);
    if (resolved.empty()) resolved = toLowerSlash(raw);  // 保留规范化键以支持 custom 兜底缓存
    g_rawKeyCache.emplace(raw, resolved);
    return resolved;
}

std::string resolvePrimaryKey(const ItemRecord& item) {
    if (!item.bitmapName.empty()) return resolveRawTexKey(item.bitmapName);
    if (item.baseRecord.empty()) return {};
    const auto it = g_baseKeyCache.find(item.baseRecord);
    if (it != g_baseKeyCache.end()) return it->second;
    std::string resolved;
    if (arz::isOpen()) {
        const std::string bmp = arz::bitmapOf(item.baseRecord);
        if (!bmp.empty()) resolved = resolveRawTexKey(bmp);
    }
    g_baseKeyCache.emplace(item.baseRecord, resolved);
    return resolved;
}

std::string resolveOverlayKey(const ItemRecord& item) {
    if (item.materiaRecord.empty()) return {};
    const auto it = g_materiaKeyCache.find(item.materiaRecord);
    if (it != g_materiaKeyCache.end()) return it->second;
    std::string resolved;
    if (arz::isOpen()) {
        const std::string bmp = arz::relicBitmapOf(item.materiaRecord);
        if (!bmp.empty()) resolved = resolveRawTexKey(bmp);
    }
    g_materiaKeyCache.emplace(item.materiaRecord, resolved);
    return resolved;
}

ID3D11ShaderResourceView* getOrLoadTex(const std::string& key, uint32_t* w, uint32_t* h) {
    if (key.empty() || !g_dev) return nullptr;

    auto it = g_lruMap.find(key);
    if (it != g_lruMap.end()) {
        g_lruList.splice(g_lruList.begin(), g_lruList, it->second);
        if (w) *w = it->second->tex.w;
        if (h) *h = it->second->tex.h;
        return it->second->tex.srv;
    }
    if (g_failedTexKeys.count(key)) return nullptr;

    IconTex loaded{};
    bool ok = false;
    if (arc::isOpen()) {
        arc::TexImage img;
        if (arc::loadTex(key, img)) {
            ID3D11ShaderResourceView* srv = textureFromImage(img);
            if (srv) {
                loaded = IconTex{srv, img.width, img.height};
                ok = true;
            }
        }
    }
    if (!ok) ok = loadCustomDiskIcon(key, loaded);

    if (!ok) {
        g_failedTexKeys.insert(key);
        return nullptr;
    }
    putLru(key, loaded);
    if (w) *w = loaded.w;
    if (h) *h = loaded.h;
    return loaded.srv;
}

// 自检：icon_selftest.txt 存在时，用自己造的棋盘纹理走一遍上传流程确认管线通畅
void selfTest() {
    if (g_selfTestDone || !g_dev) return;
    g_selfTestDone = true;
    const std::string flag = g_storeDir + "\\icon_selftest.txt";
    if (GetFileAttributesA(flag.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    D3D11_TEXTURE2D_DESC d = {};
    d.Width = 32;
    d.Height = 32;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<uint32_t> px(32 * 32);
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x)
            px[y * 32 + x] = (((x / 4) + (y / 4)) & 1) ? 0xFF40C040u : 0xFF202020u;
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = px.data();
    sd.SysMemPitch = 32 * 4;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&d, &sd, &tex))) {
        ID3D11ShaderResourceView* srv = nullptr;
        if (SUCCEEDED(g_dev->CreateShaderResourceView(tex, nullptr, &srv)) && srv) {
            putLru("__selftest__", IconTex{srv, 32, 32});
            logf("ICON 自检：棋盘纹理已上传（LRU 缓存 %zu 张）", g_lruList.size());
        }
        tex->Release();
    }
}

}  // namespace

void init(const std::string& storeDir) {
    g_storeDir = storeDir;
    g_customDir = storeDir + "\\icons\\custom";
}

void onCaptured(uint32_t id, void* srv, const char* texName, const char* /*materiaRecord*/) {
    // 无游戏现抓 SRV 时完全走按需 ARC 懒加载，无需排队或写盘
    if (!srv) return;
    Job j;
    j.id = id;
    j.srv = srv;
    snprintf(j.texName, sizeof(j.texName), "%s", texName ? texName : "");

    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_jobs.size() >= kMaxJobs) {
        if (g_jobs.front().srv) g_release.push_back(static_cast<ID3D11ShaderResourceView*>(g_jobs.front().srv));
        g_jobs.erase(g_jobs.begin());
        logf("ICON 待处理队列超过 %zu，丢弃最老的一条（overlay 没在跑？）", kMaxJobs);
    }
    g_jobs.push_back(j);
}

void onRemoved(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_mtx);
    for (auto jt = g_jobs.begin(); jt != g_jobs.end();) {
        if (jt->id == id) {
            if (jt->srv) g_release.push_back(static_cast<ID3D11ShaderResourceView*>(jt->srv));
            jt = g_jobs.erase(jt);
        } else {
            ++jt;
        }
    }
}

void prepare(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (!dev || !ctx) return;
    resetGpuCacheOnDeviceChange(dev, ctx);
    logf("ICON 按需懒加载就绪（按贴图去重，LRU 上限 %zu 张）", kMaxCachedTextures);
}

void pump(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (!dev || !ctx) return;
    resetGpuCacheOnDeviceChange(dev, ctx);

    std::vector<ID3D11ShaderResourceView*> rel;
    std::vector<Job> jobs;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        rel.swap(g_release);
        jobs.swap(g_jobs);
    }
    for (auto* p : rel)
        if (p) p->Release();

    selfTest();
    if (!jobs.empty()) {
        const auto started = PerfClock::now();
        for (const auto& j : jobs) adoptCustomSrv(j);
        logf("PERF ICON 处理现抓任务 件数=%zu LRU=%zu 用时=%.3fms",
             jobs.size(), g_lruList.size(), perfMs(PerfClock::now() - started));
    }
}

ID3D11ShaderResourceView* srvOf(const ItemRecord& item, uint32_t* w, uint32_t* h) {
    return getOrLoadTex(resolvePrimaryKey(item), w, h);
}

ID3D11ShaderResourceView* srvOverlayOf(const ItemRecord& item, uint32_t* w, uint32_t* h) {
    return getOrLoadTex(resolveOverlayKey(item), w, h);
}

size_t count() { return g_lruList.size(); }

}  // namespace icons
}  // namespace gdia
