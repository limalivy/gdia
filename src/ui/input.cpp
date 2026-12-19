// 窗口过程与队列层输入：面板可见时把鼠标/键盘/ESC 从游戏手里截下来喂给 ImGui。
#include "ui/input.h"

#include <windows.h>

#include <cstdint>
#include <string>

#include "imgui.h"

#include "gdia.h"
#include "ui/ime.h"
#include "ui/input_gate.h"
#include "ui/internal.h"

// imgui 的头文件里刻意把这条声明放进了 #if 0（避免拖入 <windows.h>），
// 官方注释要求使用方自己复制一份声明：
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam,
                                                             LPARAM lParam);

namespace gdia {
namespace overlay {

namespace {
void feedInputChar(HWND hwnd, unsigned int wp);   // 实现在文件末尾
}

bool pointInPanel(int x, int y) {
    return x >= g_panelRect.left && x < g_panelRect.right && y >= g_panelRect.top &&
           y < g_panelRect.bottom;
}

void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_ready) return;

    // WM_CHAR 不交给后端：它会按 ANSI 窗口把 wParam 截成单字节（ASCII 正常、中文变 ?）
    if (msg == WM_CHAR || msg == WM_IME_CHAR) {
        // 刚由组合串提交过 → 这批字节是同一批文本，跳过以免重复
        feedInputChar(hwnd, (unsigned int)wp);
        return;
    }
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
}

namespace input {
namespace {

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_ready && g_visible) {
        // 输入法消息先交给 ime（它自己决定是否消费）
        LRESULT imeOut = 0;
        if (ime::handleMessage(hwnd, msg, wp, lp, g_origWndProc, imeOut)) return imeOut;

        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
        ImGuiIO& io = ImGui::GetIO();

        if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
            // 滚轮用屏幕坐标，其它用客户区坐标
            int x = (int)(short)LOWORD(lp);
            int y = (int)(short)HIWORD(lp);
            if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
                POINT pt = {x, y};
                ScreenToClient(hwnd, &pt);
                x = pt.x;
                y = pt.y;
            }
            // 只要指针在面板上，一律不往游戏那边传（避免拖动角色/触发技能）
            if (io.WantCaptureMouse || pointInPanel(x, y)) return 1;
        }
        // 面板开着时 ESC 不传给游戏；交给渲染帧按「IME组合 → 弹窗 → 主面板」逐层消费
        if (g_visible && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP) &&
            wp == VK_ESCAPE) {
            const bool isDown = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            const bool isRepeat = (lp & 0x40000000) != 0;
            if (isDown && !isRepeat) inputGate().requestEscape();
            return 1;
        }
        if (io.WantCaptureKeyboard &&
            (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR || msg == WM_SYSKEYDOWN ||
             msg == WM_SYSKEYUP))
            return 1;
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wp, lp);
}

}  // namespace

WNDPROC install(HWND hwnd) {
    return (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)wndProc);
}

}  // namespace input

namespace {

std::string g_pendingBytes;
uint64_t g_pendingAt = 0;

bool acpIsDbcs() {
    static int cached = -1;
    if (cached < 0) {
        CPINFO info = {};
        cached = (GetCPInfo(GetACP(), &info) && info.MaxCharSize > 1) ? 1 : 0;
    }
    return cached != 0;
}

// 输入法按当前代码页**逐字节**投递（GBK 一个字拆成两条消息），所以要攒够再解码。
// 注意顺序：先看是否在等尾字节，再判断是不是新的前导字节 —— GBK 尾字节范围是 0x40–0xFE，
// IsDBCSLeadByteEx 对尾字节也返回真，顺序反了会把每对字节当成两个前导字节。
void feedInputChar(HWND hwnd, unsigned int wp) {
    ImGuiIO& io = ImGui::GetIO();
    if (wp > 0xFF) {   // 已经是完整码位
        io.AddInputCharacterUTF16((ImWchar16)(wp & 0xFFFF));
        return;
    }
    // 组合（拼音）阶段的 ASCII 是按键回显，不是提交的文本
    if ((imeComposing() || ime::active()) && wp >= 0x20 && wp < 0x7F) return;

    const char b = (char)wp;
    const uint64_t now = GetTickCount64();
    if (!g_pendingBytes.empty() && now - g_pendingAt > 300) g_pendingBytes.clear();

    std::string bytes;
    if (!g_pendingBytes.empty()) {
        bytes = g_pendingBytes;
        bytes.push_back(b);
        g_pendingBytes.clear();
    } else if (acpIsDbcs() && IsDBCSLeadByteEx(GetACP(), (BYTE)b)) {
        g_pendingBytes.assign(1, b);
        g_pendingAt = now;
        return;
    } else {
        bytes.assign(1, b);
    }

    wchar_t wbuf[8] = {};
    int n = MultiByteToWideChar(GetACP(), 0, bytes.data(), (int)bytes.size(), wbuf, 8);
    if (n == 0 && bytes.size() > 1) n = MultiByteToWideChar(GetACP(), 0, &b, 1, wbuf, 8);
    for (int i = 0; i < n; ++i) io.AddInputCharacterUTF16((ImWchar16)wbuf[i]);
}

}  // namespace

}  // namespace overlay
}  // namespace gdia
