// 图标：单一 owner（线程分工见 icons.h）。
// 从 overlay.cpp 搬过来，并补上原来缺的两件事：
//   1) 取回时释放 GPU 纹理（以前只删文件，SRV 留到进程退出）
//   2) 待处理队列有上限，设备丢失/overlay 没跑时不会无限增长
#include "platform/icons.h"

#include <d3d11.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "core/library.h"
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
struct IconHeader {   // .icon = 头 + 原始像素/压缩块（不解码，读回来直接上传）
    char magic[4];    // "GDII"
    uint32_t version;
    uint32_t format;   // DXGI_FORMAT
    uint32_t width;
    uint32_t height;
    uint32_t rowPitch;
    uint32_t dataSize;
};
#pragma pack(pop)

// 游戏线程登记、渲染线程消费的一件事
struct Job {
    uint32_t id = 0;
    void* srv = nullptr;   // 游戏贴图的 SRV（我们持有 +1 引用，由 adopt 释放）
    char texName[256] = {};
    char materiaRecord[256] = {};   // 镶嵌物 dbr（空 = 没有镶嵌物）
};

std::map<uint32_t, IconTex> g_icons;
std::map<uint32_t, IconTex> g_overlays;   // 镶嵌物小图，按物品 id 索引
std::vector<Job> g_jobs;
std::vector<ID3D11ShaderResourceView*> g_release;   // 等渲染线程释放
std::mutex g_mtx;
std::string g_dir;        // ...\GDIA\icons
std::string g_storeDir;   // ...\GDIA
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
bool g_selfTestDone = false;

const size_t kMaxJobs = 512;

std::string pathOfExt(uint32_t id, const char* ext) {
    char buf[64];
    snprintf(buf, sizeof(buf), "\\%05u%s", id, ext);
    return g_dir + buf;
}

std::string pathOf(uint32_t id) { return pathOfExt(id, ".icon"); }
std::string overlayPathOf(uint32_t id) { return pathOfExt(id, ".ovl"); }

bool isBCFormat(DXGI_FORMAT f) {
    return f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB;
}

UINT blockRows(DXGI_FORMAT f, UINT height) {
    return isBCFormat(f) ? (height + 3) / 4 : height;
}

// 把一张纹理读回内存并存成 .icon
void saveTextureFile(uint32_t id, ID3D11Texture2D* tex) {
    if (!iconCacheWritable()) return;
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
        FILE* f = fopen(pathOf(id).c_str(), "wb");
        if (f) {
            fwrite(&hdr, sizeof(hdr), 1, f);
            fwrite(m.pData, 1, hdr.dataSize, f);
            fclose(f);
            logf("ICON 存盘 id=%u %ux%u fmt=%u pitch=%u", id, d.Width, d.Height, (unsigned)d.Format,
                 m.RowPitch);
        }
        g_ctx->Unmap(stage, 0);
    }
    stage->Release();
}

void saveImageFile(const std::string& path, const arc::TexImage& img) {
    if (!iconCacheWritable()) return;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    IconHeader hdr = {};
    memcpy(hdr.magic, "GDII", 4);
    hdr.version = 1;
    hdr.format = img.dxgiFormat;
    hdr.width = img.width;
    hdr.height = img.height;
    hdr.rowPitch = img.rowPitch;
    hdr.dataSize = (uint32_t)img.pixels.size();
    fwrite(&hdr, sizeof(hdr), 1, f);
    fwrite(img.pixels.data(), 1, img.pixels.size(), f);
    fclose(f);
}

// 把 .icon 头 + 像素上传成纹理（启动读缓存走这里）
void upload(std::map<uint32_t, IconTex>& table, uint32_t id, const IconHeader& hdr,
            const std::vector<uint8_t>& data) {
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
    if (FAILED(g_dev->CreateTexture2D(&d, &sd, &tex)) || !tex) return;
    ID3D11ShaderResourceView* view = nullptr;
    if (SUCCEEDED(g_dev->CreateShaderResourceView(tex, nullptr, &view))) {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = table.find(id);
        if (it != table.end() && it->second.srv) g_release.push_back(it->second.srv);
        table[id] = IconTex{view, hdr.width, hdr.height};
    }
    tex->Release();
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

// 物品不在游戏里时，按贴图名从游戏资源包取图（图标和镶嵌物小图共用）。
bool loadArcImage(uint32_t id, const std::string& texName, std::map<uint32_t, IconTex>& table,
                  const std::string& path, const char* tag) {
    const std::string real = arc::resolve(texName);
    if (real.empty()) {
        logf("ARC 找不到%s: \"%s\"", tag, texName.c_str());
        return false;
    }
    if (real != texName) logf("ARC 名字解析: \"%s\" -> \"%s\"", texName.c_str(), real.c_str());
    arc::TexImage img;
    if (!arc::loadTex(real, img)) {
        logf("ARC 解包失败(%s): %s", tag, real.c_str());
        return false;
    }
    ID3D11ShaderResourceView* srv = textureFromImage(img);
    logf("ARC 取%s %s -> %ux%u fmt=%u srv=%p", tag, real.c_str(), img.width, img.height,
         img.dxgiFormat, (void*)srv);
    if (!srv) return false;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = table.find(id);
        if (it != table.end() && it->second.srv) g_release.push_back(it->second.srv);
        table[id] = IconTex{srv, img.width, img.height};
    }
    saveImageFile(path, img);   // 下次启动直接读文件
    return true;
}

bool loadFromArc(uint32_t id, const std::string& texName) {
    return loadArcImage(id, texName, g_icons, pathOf(id), "图标");
}

// materiaRecord -> ARZ 的 relicBitmap（完整）/ shardBitmap（碎片）-> 游戏资源包
void loadOverlayFromRecord(uint32_t id, const char* record) {
    if (!record || !record[0] || !arz::isOpen()) return;
    const std::string bmp = arz::relicBitmapOf(record);
    if (bmp.empty()) {
        logf("ICON 镶嵌物记录没有 relicBitmap: %s", record);
        return;
    }
    loadArcImage(id, bmp, g_overlays, overlayPathOf(id), "镶嵌物");
}

// 复制游戏贴图；失败就放弃这一张（图标仍可由 texName 走 ARC）
void adoptSrv(const Job& j) {
    ID3D11ShaderResourceView* srv = (ID3D11ShaderResourceView*)j.srv;
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);   // ID3D11View::GetResource 返回 void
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
        if (SUCCEEDED(g_dev->CreateShaderResourceView(dst, nullptr, &view))) {
            {
                std::lock_guard<std::mutex> lk(g_mtx);
                auto it = g_icons.find(j.id);
                if (it != g_icons.end() && it->second.srv) g_release.push_back(it->second.srv);
                g_icons[j.id] = IconTex{view, d.Width, d.Height};
            }
            saveTextureFile(j.id, dst);
        }
        dst->Release();
    }
    src->Release();
    res->Release();
    srv->Release();
}

// 处理一条登记：优先复制游戏贴图，没有 SRV 就走 arc；镶嵌物小图总是走 ARZ
void adopt(const Job& j) {
    if (j.srv) {
        adoptSrv(j);
    } else if (j.texName[0]) {
        loadFromArc(j.id, j.texName);
    }
    loadOverlayFromRecord(j.id, j.materiaRecord);
}

// 自检：icon_selftest.txt 存在时，用自己造的棋盘纹理走一遍"上传 + 存盘"，
// 不需要游戏里的物品，用来确认这条管线本身是通的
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
        if (SUCCEEDED(g_dev->CreateShaderResourceView(tex, nullptr, &srv))) {
            {
                std::lock_guard<std::mutex> lk(g_mtx);
                g_icons[1] = IconTex{srv, 32, 32};   // 挂第 1 件上，方便肉眼确认
            }
            saveTextureFile(1, tex);
            logf("ICON 自检：棋盘纹理已上传并存盘");
        }
        tex->Release();
    }
}

}  // namespace

void init(const std::string& storeDir) {
    g_storeDir = storeDir;
    g_dir = storeDir + "\\icons";
}

void onCaptured(uint32_t id, void* srv, const char* texName, const char* materiaRecord) {
    Job j;
    j.id = id;
    j.srv = srv;
    snprintf(j.texName, sizeof(j.texName), "%s", texName ? texName : "");
    snprintf(j.materiaRecord, sizeof(j.materiaRecord), "%s", materiaRecord ? materiaRecord : "");

    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_jobs.size() >= kMaxJobs) {   // 设备没准备好时别让它无限长
        if (g_jobs.front().srv) g_release.push_back((ID3D11ShaderResourceView*)g_jobs.front().srv);
        g_jobs.erase(g_jobs.begin());
        logf("ICON 待处理队列超过 %zu，丢弃最老的一条（overlay 没在跑？）", kMaxJobs);
    }
    g_jobs.push_back(j);
}

void onRemoved(uint32_t id) {
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = g_icons.find(id);
        if (it != g_icons.end()) {
            if (it->second.srv) g_release.push_back(it->second.srv);   // 渲染线程下一帧释放
            g_icons.erase(it);
        }
        auto oit = g_overlays.find(id);
        if (oit != g_overlays.end()) {
            if (oit->second.srv) g_release.push_back(oit->second.srv);
            g_overlays.erase(oit);
        }
        for (auto jt = g_jobs.begin(); jt != g_jobs.end();) {
            if (jt->id == id) {
                if (jt->srv) g_release.push_back((ID3D11ShaderResourceView*)jt->srv);
                jt = g_jobs.erase(jt);
            } else {
                ++jt;
            }
        }
    }
    for (const auto& path : {pathOf(id), overlayPathOf(id)}) {
        if (DeleteFileA(path.c_str())) continue;
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) requestIconCachePrune();
    }
}

void pump(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (!dev || !ctx) return;
    g_dev = dev;
    g_ctx = ctx;

    // 先做释放：上一帧已经 Present 过，这里 Release 我们自己持有的 SRV 是安全的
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
        for (const auto& j : jobs) adopt(j);
        const auto adopted = PerfClock::now();
        // 取回可能发生在渲染线程取走任务之后，补查可防旧任务把刚删掉的图标写回来。
        for (const auto& j : jobs)
            if (!lib::contains(j.id)) onRemoved(j.id);
        logf("PERF ICON 处理任务 首件id=%u 件数=%zu 贴图和磁盘缓存=%.3fms 核对库存=%.3fms",
             jobs.front().id, jobs.size(), perfMs(adopted - started), perfMs(PerfClock::now() - adopted));
    }
}

void loadAll(ID3D11Device* dev, ID3D11DeviceContext* ctx, const std::vector<ItemRecord>& items) {
    if (!dev || !ctx) return;
    g_dev = dev;
    g_ctx = ctx;

    // 1) 缺 .icon 的装备按 ARZ 里的 bitmap 字段从游戏资源包补图；
    //    有镶嵌物的再按 materiaRecord 的 relicBitmap 补一张 .ovl
    if (arc::isOpen() && arz::isOpen()) {
        int filled = 0, missing = 0, failed = 0;
        for (const auto& it : items) {
            if (GetFileAttributesA(pathOf(it.id).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
            const std::string bmp = arz::bitmapOf(it.baseRecord);
            if (bmp.empty()) {
                ++missing;
                logf("ICON 无 bitmap 字段: id=%u %s", it.id, it.baseRecord.c_str());
                continue;
            }
            if (loadFromArc(it.id, bmp))
                ++filled;
            else
                ++failed;
        }
        logf("ICON 离线补图完成：补齐 %d 件，缺名字 %d 件，加载失败 %d 件",
             filled, missing, failed);

        int ovTried = 0;
        for (const auto& it : items) {
            if (it.materiaRecord.empty()) continue;
            if (GetFileAttributesA(overlayPathOf(it.id).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
            loadOverlayFromRecord(it.id, it.materiaRecord.c_str());
            ++ovTried;
        }
        logf("ICON 离线补镶嵌物：处理 %d 件", ovTried);
    }

    // 2) 只读取当前装备对应的磁盘缓存。
    for (const auto& it : items) {
        const uint32_t id = it.id;
        for (const bool overlay : {false, true}) {
            const auto path = overlay ? overlayPathOf(id) : pathOf(id);
            FILE* f = fopen(path.c_str(), "rb");
            if (!f) continue;
            IconHeader hdr = {};
            std::vector<uint8_t> data;
            if (fread(&hdr, sizeof(hdr), 1, f) == 1 && memcmp(hdr.magic, "GDII", 4) == 0 &&
                hdr.width && hdr.height && hdr.dataSize <= 64u * 1024u * 1024u) {
                data.resize(hdr.dataSize);
                if (fread(data.data(), 1, hdr.dataSize, f) == hdr.dataSize)
                    upload(overlay ? g_overlays : g_icons, id, hdr, data);
            }
            fclose(f);
        }
    }
    const auto ids = lib::ids();
    const std::unordered_set<uint32_t> live(ids.begin(), ids.end());
    for (const auto& it : items)
        if (!live.count(it.id)) onRemoved(it.id);
    logf("ICON 已加载 %zu 个", count());
    size_t ovCount = 0;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        ovCount = g_overlays.size();
    }
    logf("ICON 镶嵌物已加载 %zu 个", ovCount);
}

ID3D11ShaderResourceView* srvOf(uint32_t id, uint32_t* w, uint32_t* h) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_icons.find(id);
    if (it == g_icons.end()) return nullptr;
    if (w) *w = it->second.w;
    if (h) *h = it->second.h;
    return it->second.srv;
}

ID3D11ShaderResourceView* srvOverlayOf(uint32_t id, uint32_t* w, uint32_t* h) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_overlays.find(id);
    if (it == g_overlays.end()) return nullptr;
    if (w) *w = it->second.w;
    if (h) *h = it->second.h;
    return it->second.srv;
}

size_t count() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_icons.size();
}

}  // namespace icons
}  // namespace gdia
