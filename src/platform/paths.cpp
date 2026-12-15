#include "platform/paths.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <utility>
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

std::string wideToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, &out[0], n - 1, nullptr, nullptr);
    return out;
}

bool dirExistsW(const std::wstring& wpath) {
    if (wpath.empty()) return false;
    const DWORD attr = GetFileAttributesW(wpath.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

void addStampFile(std::vector<StampFile>& out, const std::string& rel) {
    StampFile f;
    f.rel = rel;
    f.size = 0;
    f.ftime = 0;
    WIN32_FILE_ATTRIBUTE_DATA ad = {};
    const std::wstring wfull = pathToWide(gameRoot() + "\\" + rel);
    if (!wfull.empty() && GetFileAttributesExW(wfull.c_str(), GetFileExInfoStandard, &ad)) {
        f.size = ((unsigned long long)ad.nFileSizeHigh << 32) | ad.nFileSizeLow;
        f.ftime = ((unsigned long long)ad.ftLastWriteTime.dwHighDateTime << 32) |
                  ad.ftLastWriteTime.dwLowDateTime;
    }
    out.push_back(f);
}

// 通配一批文件：Text_*.arc 这样不写死语言，语言包增减也能覆盖到
void addStampGlob(std::vector<StampFile>& out, const std::string& dirRel, const char* pattern) {
    const std::wstring wpat = pathToWide(gameRoot() + "\\" + dirRel + "\\" + pattern);
    if (wpat.empty()) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        addStampFile(out, dirRel + "\\" + wideToUtf8(fd.cFileName));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// 解压式社区汉化目录：localization\<语言目录>\*.txt + *.def
void addStampLocalizationDirs(std::vector<StampFile>& out) {
    const std::wstring wpat = pathToWide(gameRoot() + "\\localization\\*");
    if (wpat.empty()) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == L'.') continue;
        const std::string sub = "localization\\" + wideToUtf8(fd.cFileName);
        addStampGlob(out, sub, "*.def");
        addStampGlob(out, sub, "*.txt");
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// mods\<名字>\database\*.arz + resources\Text_*.arc（玩 mod 时属性来自这里）
void addStampMods(std::vector<StampFile>& out) {
    const std::wstring wpat = pathToWide(gameRoot() + "\\mods\\*");
    if (wpat.empty()) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == L'.') continue;
        const std::string sub = std::string("mods\\") + wideToUtf8(fd.cFileName);
        addStampGlob(out, sub + "\\database", "*.arz");
        addStampGlob(out, sub + "\\resources", "Text_*.arc");
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

std::vector<std::string> numberedDirs(const std::string& root, const char* prefix) {
    std::vector<std::pair<int, std::string>> found;
    const size_t pfxLen = strlen(prefix);
    const std::wstring wpat = pathToWide(root + "\\" + prefix + "*");
    if (!wpat.empty()) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                const std::string name = wideToUtf8(fd.cFileName);
                size_t i = pfxLen;
                if (i >= name.size() || name[i] < '0' || name[i] > '9') continue;
                int num = 0;
                while (i < name.size() && name[i] >= '0' && name[i] <= '9')
                    num = num * 10 + (name[i++] - '0');
                if (i != name.size()) continue;
                found.emplace_back(num, name);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first < b.first : a.second < b.second;
    });
    std::vector<std::string> out;
    for (const auto& p : found) out.push_back(p.second);
    return out;
}

}  // namespace

std::wstring pathToWide(std::string_view path) {
    if (path.empty()) return {};
    const int srcLen = static_cast<int>(path.size());
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), srcLen, nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, path.data(), srcLen, nullptr, 0);
        if (n <= 0) return {};
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(cp, flags, path.data(), srcLen, &out[0], n);
    return out;
}

std::string pathToUtf8(std::string_view path) {
    const std::wstring w = pathToWide(path);
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], n, nullptr, nullptr);
    return out;
}

const std::string& gameRoot() {
    static const std::string root = [] {
        wchar_t buf[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        if (!n) return std::string();
        std::wstring exe(buf, n);
        size_t p = exe.find_last_of(L"\\/");
        if (p == std::wstring::npos) return std::string();
        exe.resize(p);   // ...\Grim Dawn\x64
        p = exe.find_last_of(L"\\/");
        if (p == std::wstring::npos) return std::string();
        exe.resize(p);   // ...\Grim Dawn
        return wideToUtf8(exe.c_str());
    }();
    return root;
}

std::vector<std::string> expansionDirs(const std::string& root) {
    return numberedDirs(root, "gdx");
}

std::vector<std::string> expansionDirs() {
    static const auto dirs = expansionDirs(gameRoot());
    return dirs;
}

std::vector<std::string> survivalDirs(const std::string& root) {
    std::vector<std::string> out;
    if (dirExistsW(pathToWide(root + "\\mods\\survivalmode"))) {
        out.emplace_back("mods\\survivalmode");
    }
    for (auto& s : numberedDirs(root, "survivalmode")) out.push_back(std::move(s));
    return out;
}

std::vector<std::string> survivalDirs() {
    static const auto dirs = survivalDirs(gameRoot());
    return dirs;
}

std::vector<std::string> dlcDirs(const std::string& root) {
    std::vector<std::string> out = survivalDirs(root);
    for (auto& g : expansionDirs(root)) out.push_back(std::move(g));
    return out;
}

std::vector<std::string> dlcDirs() {
    static const auto dirs = dlcDirs(gameRoot());
    return dirs;
}

static std::string buildStamp(bool expansionText) {
    std::vector<StampFile> v;
    // 本体 + 资料片 + 试炼场：物品 dbr、词缀 dbr、掉落表都在这些 ARZ 里
    addStampFile(v, "database\\database.arz");
    for (const auto& dir : dlcDirs()) {
        addStampGlob(v, dir + "\\database", "*.arz");
        if (expansionText) addStampGlob(v, dir + "\\resources", "Text_*.arc");
    }
    addStampGlob(v, "resources", "Text_*.arc");
    addStampGlob(v, "localization", "*.zip");
    if (expansionText) addStampLocalizationDirs(v);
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

std::string buildDataStamp() { return buildStamp(false); }

std::string buildCodexDataStamp() { return buildStamp(true); }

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
