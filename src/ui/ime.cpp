#include "ui/ime.h"
#include "ui/panel_style.h"
#include "ui/input.h"
#include "ui/input_gate.h"

#include <imm.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include "imgui.h"

#include "gdia.h"
#include "platform/panel_prefs.h"
#include "platform/win_utf8.h"
#include "ui/internal.h"

namespace gdia {
namespace overlay {
namespace ime {
namespace {

// 组合串（拼音）与候选词。只在渲染线程/窗口线程使用。
std::wstring g_comp;
std::vector<std::wstring> g_cands;
int g_candSel = 0;

// 独占全屏防输入法切出保护状态（只在窗口/渲染线程读写）
std::string g_prefsDir;
bool g_prefsLoaded = false;
bool g_exclusiveFsSuppress = true;  // 默认开启（仅控制全屏独占模式）
bool g_fsSuppressed = false;
HWND g_fsSuppressedHwnd = nullptr;
HIMC g_savedImc = nullptr;

std::string w2u(const std::wstring& w) {
    return platform::win_utf8::toUtf8(w);
}

std::wstring imeStr(HIMC ctx, DWORD what) {
    const LONG n = ::ImmGetCompositionStringW(ctx, what, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring s((size_t)n / sizeof(wchar_t), L'\0');
    ::ImmGetCompositionStringW(ctx, what, &s[0], n);
    return s;
}

// 输入法状态：0=未知 1=关闭 2=英文 3=中文（纯 IMM32 查询）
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
    g_candSel = -1;
    HIMC ctx = ::ImmGetContext(hwnd);
    if (!ctx) return;
    const DWORD bytes = ::ImmGetCandidateListW(ctx, 0, nullptr, 0);
    if (bytes >= sizeof(CANDIDATELIST)) {
        std::vector<char> buf(bytes, 0);
        LPCANDIDATELIST list = (LPCANDIDATELIST)buf.data();
        if (::ImmGetCandidateListW(ctx, 0, list, bytes) > 0 && list->dwCount > 0) {
            const DWORD pageStart = (list->dwPageStart < list->dwCount) ? list->dwPageStart : 0;
            const DWORD pageSize = (list->dwPageSize > 0 && list->dwPageSize <= 9) ? list->dwPageSize : 9;
            const DWORD pageEnd = std::min(list->dwCount, pageStart + pageSize);
            if (list->dwSelection >= pageStart && list->dwSelection < pageEnd)
                g_candSel = (int)(list->dwSelection - pageStart);
            for (DWORD i = pageStart; i < pageEnd; ++i) {
                const size_t offPos = offsetof(CANDIDATELIST, dwOffset) + (size_t)i * sizeof(DWORD);
                if (offPos + sizeof(DWORD) > bytes) break;
                const DWORD off = list->dwOffset[i];
                if (off >= bytes) break;
                const wchar_t* s = (const wchar_t*)(buf.data() + off);
                const size_t maxChars = (size_t)(bytes - off) / sizeof(wchar_t);
                const size_t len = wcsnlen(s, maxChars);
                g_cands.emplace_back(s, len);
            }
        }
    }
    ::ImmReleaseContext(hwnd, ctx);
}

}  // namespace

void reset(HWND hwnd) {
    const bool wasComposing = active() || inputGate().imeComposing();
    input::resetText();
    g_comp.clear();
    g_cands.clear();
    g_candSel = -1;
    if (wasComposing && hwnd) {
        HIMC ctx = ::ImmGetContext(hwnd);
        if (ctx) {
            ::ImmNotifyIME(ctx, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ::ImmReleaseContext(hwnd, ctx);
        }
    }
}

bool active() {
    return !g_comp.empty() || !g_cands.empty();
}

void initExclusiveFsSuppressPref(const std::string& dir) {
    if (g_prefsLoaded || dir.empty()) return;
    g_prefsDir = dir;
    g_exclusiveFsSuppress = platform::loadExclusiveFsImeSuppressPref(dir);
    g_prefsLoaded = true;
    logf("IME 独占全屏防切出设置：%s", g_exclusiveFsSuppress ? "开" : "关");
}

bool exclusiveFsSuppressEnabled() {
    return g_exclusiveFsSuppress;
}

bool setExclusiveFsSuppressEnabled(bool enabled) {
    g_exclusiveFsSuppress = enabled;
    logf("IME 独占全屏防切出设置已切换：%s", enabled ? "开" : "关");
    if (g_prefsDir.empty()) return false;
    return platform::saveExclusiveFsImeSuppressPref(g_prefsDir, enabled);
}

bool isFullscreenSuppressed() {
    return g_fsSuppressed;
}

void syncFullscreenSuppression(HWND hwnd, bool shouldSuppress) {
    if (shouldSuppress) {
        if (!hwnd) return;
        if (g_fsSuppressed && g_fsSuppressedHwnd == hwnd) return;
        if (g_fsSuppressed && g_fsSuppressedHwnd && g_fsSuppressedHwnd != hwnd) {
            if (::IsWindow(g_fsSuppressedHwnd)) ::ImmAssociateContext(g_fsSuppressedHwnd, g_savedImc);
            g_fsSuppressed = false;
            g_fsSuppressedHwnd = nullptr;
            g_savedImc = nullptr;
        }
        reset(hwnd);
        g_savedImc = ::ImmAssociateContext(hwnd, nullptr);
        g_fsSuppressed = true;
        g_fsSuppressedHwnd = hwnd;
        logf("IME 独占全屏防切出保护已生效（已暂挂窗口输入法上下文 himc=%p）", (void*)g_savedImc);
        return;
    }
    if (!g_fsSuppressed) return;
    HWND target = g_fsSuppressedHwnd ? g_fsSuppressedHwnd : hwnd;
    if (target && ::IsWindow(target)) ::ImmAssociateContext(target, g_savedImc);
    g_fsSuppressed = false;
    g_fsSuppressedHwnd = nullptr;
    g_savedImc = nullptr;
    logf("IME 独占全屏防切出保护已解除（已恢复窗口输入法上下文）");
}

bool handleSuppressedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, WNDPROC orig, LRESULT& out) {
    if (msg == WM_IME_SETCONTEXT) {
        const LPARAM masked = lp & ~(LPARAM)(ISC_SHOWUICOMPOSITIONWINDOW | ISC_SHOWUIALLCANDIDATEWINDOW);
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
        const LPARAM masked = lp & ~(LPARAM)(ISC_SHOWUICOMPOSITIONWINDOW | ISC_SHOWUIALLCANDIDATEWINDOW);
        out = CallWindowProcW(orig, hwnd, msg, wp, masked);
        return true;
    }
    if (msg == WM_IME_STARTCOMPOSITION) {
        input::resetText();
        inputGate().markImeStart();
        g_comp.clear();
        g_cands.clear();
        g_candSel = -1;
        out = 1;   // 拦住：Windows 清标志后仍可能弹组合对话框
        return true;
    }
    if (msg == WM_IME_COMPOSITION) {
        HIMC ctx = ::ImmGetContext(hwnd);
        if (ctx) {
            if (lp & GCS_RESULTSTR) {
                const std::wstring done = imeStr(ctx, GCS_RESULTSTR);
                input::commitImeResult(done);
                g_comp.clear();
                g_cands.clear();
                g_candSel = -1;
            }
            if (lp & GCS_COMPSTR) {
                g_comp = imeStr(ctx, GCS_COMPSTR);
                if (!g_comp.empty()) inputGate().markImeStart();
                if (g_comp.empty()) {
                    g_cands.clear();
                    g_candSel = -1;
                }
            }
            ::ImmReleaseContext(hwnd, ctx);
        }
        if ((lp & GCS_COMPSTR) && !g_comp.empty()) imeReadCandidates(hwnd);
        out = 1;
        return true;
    }
    if (msg == WM_IME_ENDCOMPOSITION) {
        inputGate().markImeEnd();
        g_comp.clear();
        g_cands.clear();
        g_candSel = -1;
        out = 1;
        return true;
    }
    if (msg == WM_IME_NOTIFY) {
        if (wp == IMN_CLOSECANDIDATE) {
            g_cands.clear();
            g_candSel = -1;
        } else {
            imeReadCandidates(hwnd);
        }
        out = 1;
        return true;
    }
    return false;
}

float barHeight() {
    const ImGuiStyle& style = ImGui::GetStyle();
    return ImGui::GetTextLineHeight() + style.WindowPadding.y * 2.0f + 4.0f;
}

void drawBar(float height) {
    char commitBuf[48] = {};
    std::snprintf(commitBuf, sizeof(commitBuf), "版本 %s", gdia::kBuildGitCommit);
    const float commitW = ImGui::CalcTextSize(commitBuf).x;

    // 组合串/候选词自绘条：在独占全屏和窗口化下都由面板统一绘制（文案中性，适配拼音/五笔/仓颉等）
    if (!g_comp.empty() || !g_cands.empty()) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, panelStyle::color(panelStyle::card));
        ImGui::BeginChild("ime", ImVec2(0.0f, height), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        const ImVec2 winPos = ImGui::GetWindowPos();
        const float leftStartX = ImGui::GetCursorPosX();
        const float contentRightX = leftStartX + ImGui::GetContentRegionAvail().x;
        const float commitX = std::max(leftStartX, contentRightX - commitW);
        const float textY = ImGui::GetCursorPosY();
        const float clipRight = winPos.x + std::max(leftStartX, commitX - 12.0f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(ImVec2(winPos.x, winPos.y), ImVec2(clipRight, winPos.y + height), true);
        if (!g_comp.empty()) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "输入中：%s", w2u(g_comp).c_str());
            if (!g_cands.empty()) ImGui::SameLine(0.0f, 16.0f);
        }
        for (size_t i = 0; i < g_cands.size(); ++i) {
            if (i) ImGui::SameLine(0.0f, 16.0f);
            if (static_cast<int>(i) == g_candSel) {
                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.5f, 1.0f), "%d.%s", static_cast<int>(i) + 1,
                                   w2u(g_cands[i]).c_str());
            } else {
                ImGui::Text("%d.%s", static_cast<int>(i) + 1, w2u(g_cands[i]).c_str());
            }
        }
        dl->PopClipRect();
        if (contentRightX - leftStartX >= commitW) {
            ImGui::SetCursorPos(ImVec2(commitX, textY));
            ImGui::TextDisabled("%s", commitBuf);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("当前编译版本（Git Commit）：%s", gdia::kBuildGitCommit);
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    ImGui::BeginChild("ime_idle", ImVec2(0.0f, height), false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const float padY = std::max(0.0f, (height - ImGui::GetTextLineHeight()) * 0.5f);
    const ImVec2 winPos = ImGui::GetWindowPos();
    const float leftStartX = ImGui::GetCursorPosX();
    const float contentRightX = leftStartX + ImGui::GetContentRegionAvail().x;
    const float commitX = std::max(leftStartX, contentRightX - commitW);
    const float clipRight = winPos.x + std::max(leftStartX, commitX - 12.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(winPos.x, winPos.y), ImVec2(clipRight, winPos.y + height), true);
    ImGui::SetCursorPosY(padY);
    const int st = imeStateLocal();
    if (st > 0) {
        ImGui::TextColored(st == 3 ? ImVec4(0.4f, 1.0f, 0.5f, 1.0f) : ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                           "输入法：%s", st == 3 ? "中文" : st == 2 ? "英文（按 Shift 切中文）" : "关闭");
        ImGui::SameLine(0.0f, 24.0f);
    }
    ImGui::TextDisabled("点列表选择 · 搜索支持名称/拼音(仅名称)/词缀/属性/路径 · F8 / ESC 关闭");
    dl->PopClipRect();
    if (contentRightX - leftStartX >= commitW) {
        ImGui::SetCursorPos(ImVec2(commitX, padY));
        ImGui::TextDisabled("%s", commitBuf);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("当前编译版本（Git Commit）：%s", gdia::kBuildGitCommit);
        }
    }
    ImGui::EndChild();
}

}  // namespace ime
}  // namespace overlay
}  // namespace gdia
