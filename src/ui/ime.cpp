#include "ui/ime.h"

#include <imm.h>

#include <algorithm>
#include <cstddef>
#include <cwchar>
#include <string>
#include <vector>

#include "gdia.h"
#include "platform/user_prefs.h"
#include "platform/win_utf8.h"
#include "ui/input.h"
#include "ui/input_gate.h"
#include "ui/internal.h"
#include "ui/panel_widgets.h"

namespace gdia {
namespace overlay {
namespace ime {
namespace {

// 全部 IMM32 状态收拢为单结构体（仅在窗口/渲染线程读写）
struct ImeState {
    std::wstring comp;
    std::vector<std::wstring> cands;
    int candSel = 0;

    bool fsSuppressed = false;
    HWND fsSuppressedHwnd = nullptr;
    HIMC savedImc = nullptr;

    void clearComposition() {
        comp.clear();
        cands.clear();
        candSel = -1;
    }

    void reset() {
        comp.clear();
        cands.clear();
        candSel = 0;
        fsSuppressed = false;
        fsSuppressedHwnd = nullptr;
        savedImc = nullptr;
    }
};

ImeState g_ime;

std::string w2u(const std::wstring& w) {
    return platform::win_utf8::toUtf8(w);
}

std::wstring imeStr(HIMC ctx, DWORD what) {
    const LONG n = ::ImmGetCompositionStringW(ctx, what, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring s(static_cast<size_t>(n) / sizeof(wchar_t), L'\0');
    ::ImmGetCompositionStringW(ctx, what, &s[0], n);
    return s;
}

// 输入法状态：0=未知 1=关闭 2=英文 3=中文（纯 IMM32 查询）
int imeStateLocal() {
    HWND hw = boundHwnd();
    if (!hw) return 0;
    HIMC ctx = ::ImmGetContext(hw);
    if (!ctx) return 0;
    const BOOL open = ::ImmGetOpenStatus(ctx);
    DWORD conv = 0, sent = 0;
    ::ImmGetConversionStatus(ctx, &conv, &sent);
    ::ImmReleaseContext(hw, ctx);
    if (!open) return 1;
    if (conv & IME_CMODE_NATIVE) return 3;
    return 2;
}

void imeReadCandidates(HWND hwnd) {
    g_ime.cands.clear();
    g_ime.candSel = -1;
    HIMC ctx = ::ImmGetContext(hwnd);
    if (!ctx) return;
    const DWORD bytes = ::ImmGetCandidateListW(ctx, 0, nullptr, 0);
    if (bytes >= sizeof(CANDIDATELIST)) {
        std::vector<char> buf(bytes, 0);
        LPCANDIDATELIST list = reinterpret_cast<LPCANDIDATELIST>(buf.data());
        if (::ImmGetCandidateListW(ctx, 0, list, bytes) > 0 && list->dwCount > 0) {
            const DWORD pageStart = (list->dwPageStart < list->dwCount) ? list->dwPageStart : 0;
            const DWORD pageSize = (list->dwPageSize > 0 && list->dwPageSize <= 9) ? list->dwPageSize : 9;
            const DWORD pageEnd = std::min(list->dwCount, pageStart + pageSize);
            if (list->dwSelection >= pageStart && list->dwSelection < pageEnd)
                g_ime.candSel = static_cast<int>(list->dwSelection - pageStart);
            for (DWORD i = pageStart; i < pageEnd; ++i) {
                const size_t offPos = offsetof(CANDIDATELIST, dwOffset) + static_cast<size_t>(i) * sizeof(DWORD);
                if (offPos + sizeof(DWORD) > bytes) break;
                const DWORD off = list->dwOffset[i];
                if (off >= bytes) break;
                const wchar_t* s = reinterpret_cast<const wchar_t*>(buf.data() + off);
                const size_t maxChars = static_cast<size_t>(bytes - off) / sizeof(wchar_t);
                const size_t len = wcsnlen(s, maxChars);
                g_ime.cands.emplace_back(s, len);
            }
        }
    }
    ::ImmReleaseContext(hwnd, ctx);
}

}  // namespace

void reset(HWND hwnd) {
    const bool wasComposing = active() || inputGate().imeComposing();
    input::resetText();
    g_ime.clearComposition();
    if (wasComposing && hwnd) {
        HIMC ctx = ::ImmGetContext(hwnd);
        if (ctx) {
            ::ImmNotifyIME(ctx, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ::ImmReleaseContext(hwnd, ctx);
        }
    }
}

bool active() {
    return !g_ime.comp.empty() || !g_ime.cands.empty();
}

ImeBarView currentBarView() {
    ImeBarView view;
    view.inputMode = imeStateLocal();
    if (!g_ime.comp.empty()) view.composition = w2u(g_ime.comp);
    view.candidates.reserve(g_ime.cands.size());
    for (const auto& cand : g_ime.cands) view.candidates.push_back(w2u(cand));
    view.selectedCandidate = g_ime.candSel;
    return view;
}

bool exclusiveFsSuppressEnabled() {
    return platform::user_prefs::exclusiveFsImeSuppress();
}

bool setExclusiveFsSuppressEnabled(bool enabled) {
    logf("IME 独占全屏防切出设置已切换：%s", enabled ? "开" : "关");
    return platform::user_prefs::setExclusiveFsImeSuppress(enabled);
}

bool isFullscreenSuppressed() {
    return g_ime.fsSuppressed;
}

void syncFullscreenSuppression(HWND hwnd, bool shouldSuppress) {
    if (shouldSuppress) {
        if (!hwnd) return;
        if (g_ime.fsSuppressed && g_ime.fsSuppressedHwnd == hwnd) return;
        if (g_ime.fsSuppressed && g_ime.fsSuppressedHwnd && g_ime.fsSuppressedHwnd != hwnd) {
            if (::IsWindow(g_ime.fsSuppressedHwnd)) ::ImmAssociateContext(g_ime.fsSuppressedHwnd, g_ime.savedImc);
            g_ime.fsSuppressed = false;
            g_ime.fsSuppressedHwnd = nullptr;
            g_ime.savedImc = nullptr;
        }
        reset(hwnd);
        g_ime.savedImc = ::ImmAssociateContext(hwnd, nullptr);
        g_ime.fsSuppressed = true;
        g_ime.fsSuppressedHwnd = hwnd;
        logf("IME 独占全屏防切出保护已生效（已暂挂窗口输入法上下文 himc=%p）", (void*)g_ime.savedImc);
        return;
    }
    if (!g_ime.fsSuppressed) return;
    HWND target = g_ime.fsSuppressedHwnd ? g_ime.fsSuppressedHwnd : hwnd;
    if (target && ::IsWindow(target)) ::ImmAssociateContext(target, g_ime.savedImc);
    g_ime.fsSuppressed = false;
    g_ime.fsSuppressedHwnd = nullptr;
    g_ime.savedImc = nullptr;
    logf("IME 独占全屏防切出保护已解除（已恢复窗口输入法上下文）");
}

bool handleSuppressedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, WNDPROC orig, LRESULT& out) {
    if (msg == WM_IME_SETCONTEXT) {
        const LPARAM masked = lp & ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW | ISC_SHOWUIALLCANDIDATEWINDOW);
        out = CallWindowProcW(orig, hwnd, msg, wp, masked);
        return true;
    }
    if (msg == WM_IME_STARTCOMPOSITION || msg == WM_IME_COMPOSITION || msg == WM_IME_ENDCOMPOSITION ||
        msg == WM_IME_NOTIFY) {
        out = 1;
        return true;
    }
    return false;
}

bool handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, WNDPROC orig, LRESULT& out) {
    // 自绘输入法 UI：告诉系统不要弹出组合/候选窗口（SDL3 同款做法）
    if (msg == WM_IME_SETCONTEXT) {
        const LPARAM masked = lp & ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW | ISC_SHOWUIALLCANDIDATEWINDOW);
        out = CallWindowProcW(orig, hwnd, msg, wp, masked);
        return true;
    }
    if (msg == WM_IME_STARTCOMPOSITION) {
        input::resetText();
        inputGate().markImeStart();
        g_ime.clearComposition();
        out = 1;  // 拦住：Windows 清标志后仍可能弹组合对话框
        return true;
    }
    if (msg == WM_IME_COMPOSITION) {
        HIMC ctx = ::ImmGetContext(hwnd);
        if (ctx) {
            if (lp & GCS_RESULTSTR) {
                const std::wstring done = imeStr(ctx, GCS_RESULTSTR);
                input::commitImeResult(done);
                g_ime.clearComposition();
            }
            if (lp & GCS_COMPSTR) {
                g_ime.comp = imeStr(ctx, GCS_COMPSTR);
                if (!g_ime.comp.empty()) inputGate().markImeStart();
                if (g_ime.comp.empty()) {
                    g_ime.cands.clear();
                    g_ime.candSel = -1;
                }
            }
            ::ImmReleaseContext(hwnd, ctx);
        }
        if ((lp & GCS_COMPSTR) && !g_ime.comp.empty()) imeReadCandidates(hwnd);
        out = 1;
        return true;
    }
    if (msg == WM_IME_ENDCOMPOSITION) {
        inputGate().markImeEnd();
        g_ime.clearComposition();
        out = 1;
        return true;
    }
    if (msg == WM_IME_NOTIFY) {
        if (wp == IMN_CLOSECANDIDATE) {
            g_ime.cands.clear();
            g_ime.candSel = -1;
        } else {
            imeReadCandidates(hwnd);
        }
        out = 1;
        return true;
    }
    return false;
}

float barHeight() {
    return imeBarHeight();
}

void drawBar(float height) {
    drawImeBar(height, currentBarView(), gdia::kBuildGitCommit);
}

void resetForTest() {
    g_ime.reset();
}

}  // namespace ime
}  // namespace overlay
}  // namespace gdia
