// 屏幕悬浮提示：直接画在游戏自己的 swapchain 上，不创建窗口 →
// 不会切出全屏、不抢焦点、不吃鼠标键盘；面板打开时让位。
#include "ui/toast.h"

#include <windows.h>

#include <mutex>
#include <string>

#include "imgui.h"

#include "gdia.h"
#include "platform/log.h"

namespace gdia {
namespace overlay {
namespace toast {
namespace {

enum class Kind { None, InjectOk, Info, Warn, Error };

struct ToastState {
    Kind kind = Kind::None;
    unsigned long long startMs = 0;
    unsigned long long durationMs = 0;
    std::string title;
    std::string detail;
};

std::mutex g_mutex;
ToastState g_state;
bool g_injectLogged = false;

void setToast(Kind kind, const char* title, const char* detail, unsigned long long ms) {
    if (!ms || !title || !title[0]) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.kind = kind;
    g_state.startMs = GetTickCount64();
    g_state.durationMs = ms;
    g_state.title = title;
    g_state.detail = detail ? detail : "";
}

}  // namespace

void showFor(unsigned long long ms) {
    if (!ms) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.kind = Kind::InjectOk;
    g_state.startMs = GetTickCount64();
    g_state.durationMs = ms;
    g_state.title = "恐怖黎明装备盒子已就绪";
    g_state.detail = "进游戏后按 F8 打开（需先关闭共享仓库）";
}

void cancel() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.kind = Kind::None;
    g_state.durationMs = 0;
}

void drawIfDue(long exclusiveFs) {
    ToastState snap;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        snap = g_state;
    }
    const unsigned long long now = GetTickCount64();
    if (snap.kind == Kind::None || !snap.durationMs || now < snap.startMs ||
        now - snap.startMs >= snap.durationMs)
        return;

    const double elapsed = (double)(now - snap.startMs) / 1000.0;
    const double total = (double)snap.durationMs / 1000.0;
    const double fadeIn = elapsed < 0.25 ? elapsed / 0.25 : 1.0;
    const double remain = total - elapsed;
    const double fadeOut = remain < 0.8 ? remain / 0.8 : 1.0;
    double a = fadeIn * fadeOut;
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    const float alpha = (float)a;

    ImGuiIO& io = ImGui::GetIO();
    if (snap.kind == Kind::InjectOk && !g_injectLogged) {
        g_injectLogged = true;
        logf("TOAST 注入成功提示（exclusive=%ld 尺寸 %.0fx%.0f）", exclusiveFs, io.DisplaySize.x,
             io.DisplaySize.y);
    }

    const bool hasBorder = (snap.kind != Kind::InjectOk);
    const float bgAlpha = (snap.kind == Kind::Error) ? 0.88f : (snap.kind == Kind::Warn ? 0.86f : 0.82f);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.06f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(bgAlpha * alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, hasBorder ? 1.5f : 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 10.0f));
    if (snap.kind == Kind::Error) {
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.28f, 0.28f, 0.90f * alpha));
    } else if (snap.kind == Kind::Warn) {
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.95f, 0.72f, 0.25f, 0.90f * alpha));
    } else if (snap.kind == Kind::Info) {
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.42f, 0.82f, 0.56f, 0.85f * alpha));
    }
    ImGui::Begin("##gdib_toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing);
    if (snap.kind == Kind::Error) {
        ImGui::TextColored(ImVec4(1.0f, 0.30f, 0.30f, 1.0f), "%s", snap.title.c_str());
        if (!snap.detail.empty())
            ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.82f, 1.0f), "%s", snap.detail.c_str());
    } else if (snap.kind == Kind::Warn) {
        ImGui::TextColored(ImVec4(1.0f, 0.80f, 0.35f, 1.0f), "%s", snap.title.c_str());
        if (!snap.detail.empty())
            ImGui::TextColored(ImVec4(0.96f, 0.90f, 0.76f, 1.0f), "%s", snap.detail.c_str());
    } else if (snap.kind == Kind::Info) {
        ImGui::TextColored(ImVec4(0.48f, 0.90f, 0.62f, 1.0f), "%s", snap.title.c_str());
        if (!snap.detail.empty()) ImGui::TextUnformatted(snap.detail.c_str());
    } else {
        ImGui::TextUnformatted(snap.title.c_str());
        if (!snap.detail.empty()) ImGui::TextDisabled("%s", snap.detail.c_str());
    }
    ImGui::End();
    if (hasBorder) ImGui::PopStyleColor();
    ImGui::PopStyleVar(4);
}

}  // namespace toast

void showInfoToast(const char* title, const char* detail, unsigned long long ms) {
    toast::setToast(toast::Kind::Info, title, detail, ms);
}

void showWarnToast(const char* title, const char* detail, unsigned long long ms) {
    toast::setToast(toast::Kind::Warn, title, detail, ms);
}

void showAlertToast(const char* title, const char* detail, unsigned long long ms) {
    toast::setToast(toast::Kind::Error, title, detail, ms);
}

}  // namespace overlay
}  // namespace gdia
