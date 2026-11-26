#include "ui/ime.h"

#include <imm.h>

#include <string>
#include <vector>

#include "imgui.h"

#include "ui/internal.h"

namespace gdia {
namespace overlay {
namespace ime {
namespace {

// 组合串（拼音）与候选词。只在渲染线程/窗口线程使用。
std::wstring g_comp;
std::vector<std::wstring> g_cands;
int g_candSel = 0;

std::wstring imeStr(HIMC ctx, DWORD what) {
    const LONG n = ::ImmGetCompositionStringW(ctx, what, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring s((size_t)n / sizeof(wchar_t), L'\0');
    ::ImmGetCompositionStringW(ctx, what, &s[0], n);
    return s;
}

// 输入法状态：0=未知 1=关闭 2=英文 3=中文（纯 IMM32 查询；暂未在面板里显示）
int imeStateLocal() {
    if (!g_hwnd) return 0;
    HIMC ctx = ::ImmGetContext(g_hwnd);
    if (!ctx) return 0;
    const BOOL open = ::ImmGetOpenStatus(ctx);
    DWORD conv = 0, sent = 0;
    ::ImmGetConversionStatus(ctx, &conv, &sent);
    ::ImmReleaseContext(g_hwnd, ctx);
    if (!open) return 1;
    if (conv & IME_CMODE_NATIVE) return 3;
    return 2;
}

void imeReadCandidates(HWND hwnd) {
    g_cands.clear();
    HIMC ctx = ::ImmGetContext(hwnd);
    if (!ctx) return;
    const DWORD bytes = ::ImmGetCandidateListW(ctx, 0, nullptr, 0);
    if (bytes > 0) {
        std::vector<char> buf(bytes, 0);
        LPCANDIDATELIST list = (LPCANDIDATELIST)buf.data();
        if (::ImmGetCandidateListW(ctx, 0, list, bytes) > 0) {
            g_candSel = (int)list->dwSelection;
            for (DWORD i = 0; i < list->dwCount && i < 9; ++i) {
                if (list->dwOffset[i] >= bytes) break;
                g_cands.push_back(std::wstring((const wchar_t*)(buf.data() + list->dwOffset[i])));
            }
        }
    }
    ::ImmReleaseContext(hwnd, ctx);
}

}  // namespace

void reset(HWND hwnd) {
    const bool wasComposing = !g_comp.empty() || !g_cands.empty();
    g_comp.clear();
    g_cands.clear();
    g_candSel = 0;
    if (wasComposing && hwnd) {
        HIMC ctx = ::ImmGetContext(hwnd);
        if (ctx) {
            ::ImmNotifyIME(ctx, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ::ImmReleaseContext(hwnd, ctx);
        }
    }
}

bool handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, WNDPROC orig, LRESULT& out) {
    // 自绘输入法 UI：告诉系统不要弹出组合/候选窗口（SDL3 同款做法）
    if (msg == WM_IME_SETCONTEXT) {
        const LPARAM masked = lp & ~(LPARAM)(ISC_SHOWUICOMPOSITIONWINDOW | ISC_SHOWUIALLCANDIDATEWINDOW);
        out = CallWindowProcW(orig, hwnd, msg, wp, masked);
        return true;
    }
    if (msg == WM_IME_STARTCOMPOSITION) {
        g_comp.clear();
        g_cands.clear();
        out = 1;   // 拦住：Windows 清标志后仍可能弹组合对话框
        return true;
    }
    if (msg == WM_IME_COMPOSITION) {
        HIMC ctx = ::ImmGetContext(hwnd);
        if (ctx) {
            if (lp & GCS_RESULTSTR) {
                const std::wstring done = imeStr(ctx, GCS_RESULTSTR);
                if (!done.empty()) {
                    ImGuiIO& ioo = ImGui::GetIO();
                    for (wchar_t c : done) ioo.AddInputCharacterUTF16((ImWchar16)c);
                }
                g_comp.clear();
                g_cands.clear();
            }
            if (lp & GCS_COMPSTR) g_comp = imeStr(ctx, GCS_COMPSTR);
            ::ImmReleaseContext(hwnd, ctx);
        }
        out = 1;
        return true;
    }
    if (msg == WM_IME_ENDCOMPOSITION) {
        g_comp.clear();
        g_cands.clear();
        out = 1;
        return true;
    }
    if (msg == WM_IME_NOTIFY) {
        imeReadCandidates(hwnd);
        out = 1;
        return true;
    }
    return false;
}

}  // namespace ime
}  // namespace overlay
}  // namespace gdia
