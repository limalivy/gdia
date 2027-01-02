// 窗口过程与队列层输入：面板可见时把鼠标/键盘/ESC 从游戏手里截下来喂给 ImGui。
// DirectInput 8 设备钩子已拆分至 ui/dinput_hook.cpp。
#include "ui/input.h"
#include "MinHook.h"

#include <windows.h>

#include <cstdint>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"

#include "platform/log.h"
#include "core/runtime_state.h"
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

struct WinInputState {
    std::wstring imeEcho;
    size_t echoPos[2]{};  // WM_CHAR 与 WM_IME_CHAR 可能各自回显一次
    uint64_t echoUntil = 0;
    std::string pendingBytes;
    uint64_t pendingAt = 0;
    int dbcsCached = -1;

    void resetText() {
        pendingBytes.clear();
        imeEcho.clear();
        echoPos[0] = echoPos[1] = 0;
        echoUntil = 0;
        pendingAt = 0;
    }

    void resetAll() {
        resetText();
        dbcsCached = -1;
    }
};

WinInputState g_winInput;

bool acpIsDbcs() {
    if (g_winInput.dbcsCached < 0) {
        CPINFO info = {};
        g_winInput.dbcsCached = (GetCPInfo(GetACP(), &info) && info.MaxCharSize > 1) ? 1 : 0;
    }
    return g_winInput.dbcsCached != 0;
}

void emitChar(wchar_t c, bool imeChar) {
    if (!g_winInput.imeEcho.empty()) {
        auto& pos = g_winInput.echoPos[imeChar ? 1 : 0];
        if (GetTickCount64() <= g_winInput.echoUntil && pos < g_winInput.imeEcho.size() &&
            g_winInput.imeEcho[pos] == c) {
            ++pos;
            return;
        }
        g_winInput.imeEcho.clear();
    }
    ImGui::GetIO().AddInputCharacterUTF16(static_cast<ImWchar16>(c));
}

// ANSI 队列的 WM_CHAR 可按字节投递，先匹配待处理的尾字节，再识别新前导字节。
void feedInputChar(unsigned int wp, bool imeChar) {
    if (wp > 0xFF) {  // 已经是完整码位
        g_winInput.pendingBytes.clear();
        emitChar(static_cast<wchar_t>(wp), imeChar);
        return;
    }
    // 组合（拼音）阶段的 ASCII 是按键回显，不是提交的文本
    if ((inputGate().imeComposing() || ime::active()) && wp >= 0x20 && wp < 0x7F) return;

    const char b = static_cast<char>(wp);
    const uint64_t now = GetTickCount64();
    if (!g_winInput.pendingBytes.empty() && now - g_winInput.pendingAt > 300) g_winInput.pendingBytes.clear();

    std::string bytes;
    if (!g_winInput.pendingBytes.empty()) {
        bytes = g_winInput.pendingBytes;
        bytes.push_back(b);
        g_winInput.pendingBytes.clear();
    } else if (acpIsDbcs() && IsDBCSLeadByteEx(GetACP(), static_cast<BYTE>(b))) {
        g_winInput.pendingBytes.assign(1, b);
        g_winInput.pendingAt = now;
        return;
    } else {
        bytes.assign(1, b);
    }

    wchar_t wbuf[8] = {};
    int n = MultiByteToWideChar(GetACP(), 0, bytes.data(), static_cast<int>(bytes.size()), wbuf, 8);
    if (n == 0 && bytes.size() > 1) n = MultiByteToWideChar(GetACP(), 0, &b, 1, wbuf, 8);
    for (int i = 0; i < n; ++i) emitChar(wbuf[i], imeChar);
}

}  // namespace

bool pointInPanel(int x, int y) {
    return runtime::pointInPanelRect(x, y);
}

void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!runtime::overlayReady() || !isGameMessageContext(hwnd)) return;
    if (msg == WM_KILLFOCUS) {
        if (ImGui::GetIO().WantTextInput || ime::active() || inputGate().imeComposing()) {
            GDIB_TRACE("INPUT", "WM_KILLFOCUS during text input frame=%d imeComposing=%d",
                       ImGui::GetFrameCount(), inputGate().imeComposing() ? 1 : 0);
        }
        ime::reset(hwnd);
    }
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        g_winInput.imeEcho.clear();
        if (wp == VK_ESCAPE) {
            if (lp & 0x40000000) return;
            if (ime::active() || inputGate().imeComposing()) {
                ime::reset(hwnd);
                (void)inputGate().consumeEscape();
                return;
            }
            inputGate().requestEscape();
        }
    }

    // WM_CHAR 不交给后端：它会按 ANSI 窗口把 wParam 截成单字节（ASCII 正常、中文变 ?）
    if (msg == WM_CHAR || msg == WM_IME_CHAR) {
        // 刚由组合串提交过 → 这批字节是同一批文本，跳过以免重复
        feedInputChar(static_cast<unsigned int>(wp), msg == WM_IME_CHAR);
        return;
    }
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
}

namespace input {
namespace {

PeekMessageFn originalPeek = nullptr;

bool isKeyMessage(UINT msg) {
    return msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP;
}

BOOL WINAPI hkPeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove) {
    return readMessage(originalPeek, msg, hwnd, min, max, remove);
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    const WNDPROC orig = origWndProc();
    const bool active = isPresentAliveForInput() && runtime::overlayReady() && isGameMessageContext(hwnd);
    auto policy = inputPolicy(active);
    if (active && !policy.visible && ime::isFullscreenSuppressed()) {
        LRESULT imeOut = 0;
        if (ime::handleSuppressedMessage(hwnd, msg, wp, lp, orig, imeOut)) return imeOut;
    }
    if (policy.visible) {
        // 输入法消息先交给 ime（它自己决定是否消费）
        LRESULT imeOut = 0;
        if (ime::handleMessage(hwnd, msg, wp, lp, orig, imeOut)) return imeOut;

        feedMessage(hwnd, msg, wp, lp);
        if (msg == WM_IME_CHAR || msg == WM_CHAR) return 1;
        ImGuiIO& io = ImGui::GetIO();

        if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
            // 滚轮用屏幕坐标，其它用客户区坐标
            int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
            int y = static_cast<int>(static_cast<short>(HIWORD(lp)));
            if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
                POINT pt = {x, y};
                ScreenToClient(hwnd, &pt);
                x = pt.x;
                y = pt.y;
            }
            // 只要指针在面板上，一律不往游戏那边传（避免拖动角色/触发技能）
            policy.includeMouseHit(io.WantCaptureMouse || pointInPanel(x, y));
            if (policy.mouse) return 1;
        }
        if (isKeyMessage(msg) && (wp == VK_ESCAPE || policy.keyboard || io.WantCaptureKeyboard)) return 1;
    }
    return CallWindowProcW(orig, hwnd, msg, wp, lp);
}

}  // namespace

BOOL readMessage(PeekMessageFn next, LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove) {
    for (int n = 0; n < 256; ++n) {
        const BOOL got = next(msg, hwnd, min, max, remove);
        if (!got || !msg || !(remove & PM_REMOVE) || !isGameMessageContext(msg->hwnd)) return got;
        const auto policy = inputPolicy(isPresentAliveForInput());
        if (!policy.visible) return got;
        const UINT m = msg->message;
        if (m == WM_IME_STARTCOMPOSITION) inputGate().markImeStart();
        if (m == WM_IME_ENDCOMPOSITION) inputGate().markImeEnd();
        const bool escape = isKeyMessage(m) && msg->wParam == VK_ESCAPE;
        const bool key = policy.keyboard && (isKeyMessage(m) || m == WM_CHAR || m == WM_IME_CHAR);
        const bool mouse = policy.mouse && m >= WM_MOUSEFIRST && m <= WM_MOUSELAST;
        if (!escape && !key && !mouse) return got;
        if (!escape && (m == WM_KEYDOWN || m == WM_SYSKEYDOWN)) TranslateMessage(msg);
        feedMessage(msg->hwnd, m, msg->wParam, msg->lParam);
    }
    logf("FOCUS 队列连续拦截达到 256 条，下一条直接放行");
    return next(msg, hwnd, min, max, remove);
}

void installMessageHook() {
    void* target = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "PeekMessageA"));
    const auto result = MH_CreateHook(target, reinterpret_cast<void*>(&hkPeekMessageA),
                                      reinterpret_cast<void**>(&originalPeek));
    if (result == MH_OK) {
        if (MH_EnableHook(target) == MH_OK) return;
        MH_RemoveHook(target);
    }
    logf("WARN 消息队列输入过滤未启用，保留窗口过程和 DirectInput 输入处理");
}

WNDPROC install(HWND hwnd) {
    return reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(wndProc)));
}

void resetPanel(HWND hwnd, const char* reason) {
    ime::reset(hwnd);
    auto* ctx = ImGui::GetCurrentContext();
    if (!ctx) return;

    // ESC 按下即收起面板，松开时消息可能只到游戏。不要让 ImGui 在下次打开时继续连发。
    const bool escapeDown = ImGui::GetKeyData(ImGuiKey_Escape)->Down;
    ctx->IO.ClearInputKeys();
    ctx->IO.InputQueueSurrogate = 0;

    // ClearInputKeys 不处理尚未分帧投递的事件。保留鼠标和窗口焦点事件及其原始顺序。
    auto& queue = ctx->InputEventsQueue;
    int kept = 0;
    for (const auto& event : queue) {
        if (event.Type == ImGuiInputEventType_Key || event.Type == ImGuiInputEventType_Text) continue;
        queue[kept++] = event;
    }
    const int dropped = queue.Size - kept;
    queue.resize(kept);
    if (escapeDown || dropped) {
        GDIB_TRACE("INPUT", "resetPanel frame=%d reason=%s escDown=%d dropped=%d",
                   ctx->FrameCount, reason, escapeDown ? 1 : 0, dropped);
    }
}

void resetText() {
    inputGate().markImeEnd();
    g_winInput.resetText();
}

void commitImeResult(const std::wstring& text) {
    resetText();
    for (wchar_t c : text) ImGui::GetIO().AddInputCharacterUTF16(static_cast<ImWchar16>(c));
    g_winInput.imeEcho = text;
    g_winInput.echoPos[0] = g_winInput.echoPos[1] = 0;
    g_winInput.echoUntil = GetTickCount64() + 150;
}

void resetForTest() {
    g_winInput.resetAll();
    resetDirectInputFilter();
}

}  // namespace input
}  // namespace overlay
}  // namespace gdia
