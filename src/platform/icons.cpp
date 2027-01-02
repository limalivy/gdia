// 图标：按贴图路径去重 + 按需懒加载 + 有界 LRU GPU 纹理缓存（单一 owner）。
// - 面板同一帧最多显示 2 件装备的图标（选中件 + 固定件），启动时不做全库预加载。
// - 全部贴图均经由 ARC（本体 + DLC + 活跃 Mod）离线解析，零 RenderTexture 内存盲扫、零 GPU 回读。
// - 淘汰的旧 SRV 延迟到下一帧 pump() 释放，避免同帧 ImGui::Image 悬空引用。
#include "platform/icons.h"

#include <d3d11.h>

#include <cctype>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/item.h"
#include "platform/arc.h"
#include "platform/arz.h"
#include "platform/log.h"
#include "platform/paths.h"

namespace gdia {
namespace icons {
namespace {

struct IconTex {
    ID3D11ShaderResourceView* srv = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
};

constexpr size_t kMaxCachedTextures = 512;

struct LruEntry {
    std::string key;
    IconTex tex;
};

// 渲染线程独占的按需缓存（prepare / pump / srvOf / srvOverlayOf 均在渲染线程调用）
std::list<LruEntry> g_lruList;
std::unordered_map<std::string, std::list<LruEntry>::iterator> g_lruMap;
std::unordered_set<std::string> g_failedTexKeys;
std::unordered_map<std::string, std::string> g_baseKeyCache;
std::unordered_map<std::string, std::string> g_materiaKeyCache;
std::unordered_map<std::string, std::string> g_rawKeyCache;

// 仅渲染线程操作，下一帧释放被淘汰的纹理。
std::vector<ID3D11ShaderResourceView*> g_release;

ID3D11Device* g_dev = nullptr;

#if GDIB_DEBUG_TRACE
struct IconPerfStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t fails = 0;
    uint64_t evictions = 0;
    double sumLoadMs = 0.0;
    double maxLoadMs = 0.0;
    uint64_t lastReportMs = 0;

    void reset(uint64_t nowMs = 0) {
        hits = 0;
        misses = 0;
        fails = 0;
        evictions = 0;
        sumLoadMs = 0.0;
        maxLoadMs = 0.0;
        lastReportMs = nowMs;
    }
};
IconPerfStats g_iconPerf;
#endif

std::string toLowerSlash(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

void queueReleaseSrv(ID3D11ShaderResourceView* srv) {
    if (!srv) return;
    g_release.push_back(srv);
}

void clearRenderCaches() {
    if (!g_lruList.empty()) {
        for (const auto& e : g_lruList) {
            if (e.tex.srv) g_release.push_back(e.tex.srv);
        }
    }
    g_lruList.clear();
    g_lruMap.clear();
    g_failedTexKeys.clear();
    g_baseKeyCache.clear();
    g_materiaKeyCache.clear();
    g_rawKeyCache.clear();
}

void resetGpuCacheOnDeviceChange(ID3D11Device* dev) {
    if (g_dev == dev) return;
    clearRenderCaches();
    g_dev = dev;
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
#if GDIB_DEBUG_TRACE
        ++g_iconPerf.evictions;
#endif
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

std::string resolveRawTexKey(const std::string& raw) {
    if (raw.empty()) return {};
    if (!arc::isOpen()) return toLowerSlash(raw);
    const auto it = g_rawKeyCache.find(raw);
    if (it != g_rawKeyCache.end()) return it->second;
    std::string resolved = arc::resolve(raw);
    if (resolved.empty()) resolved = toLowerSlash(raw);
    g_rawKeyCache.emplace(raw, resolved);
    return resolved;
}

std::string resolvePrimaryKey(const ItemRecord& item) {
    if (!item.bitmapName.empty()) return resolveRawTexKey(item.bitmapName);
    if (!arz::isOpen()) return {};
    auto lookupRecord = [](const std::string& rec) -> std::string {
        if (rec.empty()) return {};
        const auto it = g_baseKeyCache.find(rec);
        if (it != g_baseKeyCache.end()) return it->second;
        std::string resolved;
        const std::string bmp = arz::bitmapOf(rec);
        if (!bmp.empty()) resolved = resolveRawTexKey(bmp);
        if (arc::isOpen()) g_baseKeyCache.emplace(rec, resolved);
        return resolved;
    };
    if (!item.transmuteRecord.empty()) {
        std::string resolved = lookupRecord(item.transmuteRecord);
        if (!resolved.empty()) return resolved;
    }
    return lookupRecord(item.baseRecord);
}

std::string resolveOverlayKey(const ItemRecord& item) {
    if (item.materiaRecord.empty() || !arz::isOpen()) return {};
    const auto it = g_materiaKeyCache.find(item.materiaRecord);
    if (it != g_materiaKeyCache.end()) return it->second;
    std::string resolved;
    const std::string bmp = arz::relicBitmapOf(item.materiaRecord);
    if (!bmp.empty()) resolved = resolveRawTexKey(bmp);
    if (arc::isOpen()) g_materiaKeyCache.emplace(item.materiaRecord, resolved);
    return resolved;
}

ID3D11ShaderResourceView* getOrLoadTex(const std::string& key, uint32_t* w, uint32_t* h) {
    if (key.empty() || !g_dev) return nullptr;

    auto it = g_lruMap.find(key);
    if (it != g_lruMap.end()) {
#if GDIB_DEBUG_TRACE
        ++g_iconPerf.hits;
#endif
        g_lruList.splice(g_lruList.begin(), g_lruList, it->second);
        if (w) *w = it->second->tex.w;
        if (h) *h = it->second->tex.h;
        return it->second->tex.srv;
    }
    if (!arc::isOpen()) return nullptr;
    if (g_failedTexKeys.count(key)) return nullptr;

#if GDIB_DEBUG_TRACE
    ++g_iconPerf.misses;
    const auto tLoad = PerfClock::now();
#endif
    IconTex loaded{};
    bool ok = false;
    arc::TexImage img;
    if (arc::loadTex(key, img)) {
        ID3D11ShaderResourceView* srv = textureFromImage(img);
        if (srv) {
            loaded = IconTex{srv, img.width, img.height};
            ok = true;
        }
    }
#if GDIB_DEBUG_TRACE
    const double loadMs = perfMs(PerfClock::now() - tLoad);
    g_iconPerf.sumLoadMs += loadMs;
    if (loadMs > g_iconPerf.maxLoadMs) g_iconPerf.maxLoadMs = loadMs;
#endif
    if (!ok) {
#if GDIB_DEBUG_TRACE
        ++g_iconPerf.fails;
#endif
        g_failedTexKeys.insert(key);
#if GDIB_DEBUG_TRACE
        if (g_failedTexKeys.size() <= 20) {
            GDIB_DBG_LOG("ICON 加载失败（已记入负缓存）key=\"%s\" 用时=%.3fms", key.c_str(), loadMs);
        }
#endif
        return nullptr;
    }
#if GDIB_DEBUG_TRACE
    if (loadMs >= 2.0) {
        GDIB_DBG_LOG("ICON 慢加载 key=\"%s\" size=%ux%u 用时=%.3fms", key.c_str(), loaded.w, loaded.h, loadMs);
    }
#endif
    putLru(key, loaded);
    if (w) *w = loaded.w;
    if (h) *h = loaded.h;
    return loaded.srv;
}

}  // namespace

void prepare(ID3D11Device* dev) {
    resetGpuCacheOnDeviceChange(dev);
    logf("ICON 就绪：按需 ARC 懒加载 + LRU 纹理缓存（上限 %zu 张，零 RenderTexture 扫描）", kMaxCachedTextures);
}

void pump(ID3D11Device* dev) {
    resetGpuCacheOnDeviceChange(dev);
    for (auto* srv : g_release) srv->Release();
    g_release.clear();
#if GDIB_DEBUG_TRACE
    const uint64_t nowMs = GetTickCount64();
    if (g_iconPerf.lastReportMs == 0) g_iconPerf.lastReportMs = nowMs;
    if (nowMs - g_iconPerf.lastReportMs >= 30000 && (g_iconPerf.hits + g_iconPerf.misses) > 0) {
        const double avgLoad = g_iconPerf.misses ? (g_iconPerf.sumLoadMs / static_cast<double>(g_iconPerf.misses)) : 0.0;
        GDIB_DBG_LOG("ICON 30s汇总 lru=%zu/%zu failedKeys=%zu hits=%llu misses=%llu fails=%llu evict=%llu avgLoad=%.3fms maxLoad=%.3fms",
                     g_lruList.size(), kMaxCachedTextures, g_failedTexKeys.size(),
                     static_cast<unsigned long long>(g_iconPerf.hits),
                     static_cast<unsigned long long>(g_iconPerf.misses),
                     static_cast<unsigned long long>(g_iconPerf.fails),
                     static_cast<unsigned long long>(g_iconPerf.evictions),
                     avgLoad, g_iconPerf.maxLoadMs);
        g_iconPerf.reset(nowMs);
    }
#endif
}

void shutdown() {
    clearRenderCaches();
#if GDIB_DEBUG_TRACE
    g_iconPerf.reset();
#endif
    g_dev = nullptr;
    pump(nullptr);
}

ID3D11ShaderResourceView* srvOf(const ItemRecord& item, uint32_t* w, uint32_t* h) {
    if (w) *w = 0;
    if (h) *h = 0;
    const std::string key = resolvePrimaryKey(item);
    return getOrLoadTex(key, w, h);
}

ID3D11ShaderResourceView* srvOverlayOf(const ItemRecord& item, uint32_t* w, uint32_t* h) {
    if (w) *w = 0;
    if (h) *h = 0;
    const std::string key = resolveOverlayKey(item);
    return getOrLoadTex(key, w, h);
}

std::string resolvePrimaryKeyForTest(const ItemRecord& item) {
    return resolvePrimaryKey(item);
}

}  // namespace icons
}  // namespace gdia
