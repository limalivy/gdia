#include "platform/paths.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#include "platform/log.h"

namespace gdia {
namespace platform {
namespace {

struct StampFile {
    std::string rel;
    unsigned long long size;
    unsigned long long ftime;
};

void addStampFile(std::vector<StampFile>& out, const std::string& rel) {
    StampFile f;
    f.rel = rel;
    f.size = 0;
    f.ftime = 0;
    WIN32_FILE_ATTRIBUTE_DATA ad = {};
    if (GetFileAttributesExA((gameRoot() + "\\" + rel).c_str(), GetFileExInfoStandard, &ad)) {
        f.size = ((unsigned long long)ad.nFileSizeHigh << 32) | ad.nFileSizeLow;
        f.ftime = ((unsigned long long)ad.ftLastWriteTime.dwHighDateTime << 32) |
                  ad.ftLastWriteTime.dwLowDateTime;
    }
    out.push_back(f);
}

// 通配一批文件：Text_*.arc 这样不写死语言，语言包增减也能覆盖到
void addStampGlob(std::vector<StampFile>& out, const std::string& dirRel, const char* pattern) {
    const std::string dir = gameRoot() + "\\" + dirRel;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir + "\\" + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        addStampFile(out, dirRel + "\\" + fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

// mods\<名字>\database\*.arz + resources\Text_*.arc（玩 mod 时属性来自这里）
void addStampMods(std::vector<StampFile>& out) {
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((gameRoot() + "\\mods\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == '.') continue;
        const std::string sub = std::string("mods\\") + fd.cFileName;
        addStampGlob(out, sub + "\\database", "*.arz");
        addStampGlob(out, sub + "\\resources", "Text_*.arc");
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

}  // namespace

const std::string& gameRoot() {
    static const std::string root = [] {
        char buf[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
        if (!n) return std::string();
        std::string exe(buf, n);
        size_t p = exe.find_last_of("\\/");
        if (p == std::string::npos) return std::string();
        exe.resize(p);   // ...\Grim Dawn\x64
        p = exe.find_last_of("\\/");
        if (p == std::string::npos) return std::string();
        exe.resize(p);   // ...\Grim Dawn
        return exe;
    }();
    return root;
}

std::string buildDataStamp() {
    std::vector<StampFile> v;
    // 本体 + 资料片 + 试炼场：物品 dbr、词缀 dbr、掉落表都在这些 ARZ 里
    static const char* kArz[] = {
        "database\\database.arz",           "gdx1\\database\\GDX1.arz",
        "gdx2\\database\\GDX2.arz",         "gdx3\\database\\GDX3.arz",
        "survivalmode1\\database\\SurvivalMode1.arz",
        "survivalmode2\\database\\SurvivalMode2.arz",
        "survivalmode3\\database\\SurvivalMode3.arz",
    };
    for (const char* rel : kArz) addStampFile(v, rel);
    addStampGlob(v, "resources", "Text_*.arc");
    addStampMods(v);
    // 版本也纳进来：Game.dll 一变就是整个游戏换版，文本同样要重建
    addStampFile(v, "x64\\Game.dll");
    addStampFile(v, "x64\\Engine.dll");

    std::sort(v.begin(), v.end(),
              [](const StampFile& a, const StampFile& b) { return a.rel < b.rel; });
    std::string s;
    char line[600];
    for (const auto& f : v) {
        snprintf(line, sizeof(line), "%s|%llu|%llu\n", f.rel.c_str(), f.size, f.ftime);
        s += line;
    }
    return s;
}

void logStampDiff(const std::string& a, const std::string& b) {
    auto next = [](const std::string& s, size_t& p) {
        if (p >= s.size()) return std::string();
        size_t e = s.find('\n', p);
        if (e == std::string::npos) e = s.size();
        std::string r = s.substr(p, e - p);
        p = e + 1;
        return r;
    };
    size_t pa = 0, pb = 0;
    for (int shown = 0; shown < 6; ++shown) {
        const std::string x = next(a, pa);
        const std::string y = next(b, pb);
        if (x.empty() && y.empty()) return;
        if (x != y) logf("  数据变化：%s → %s", x.c_str(), y.c_str());
    }
}

}  // namespace platform
}  // namespace gdia
