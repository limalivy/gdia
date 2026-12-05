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

enum class Kind { None, InjectOk, Alert };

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

}  // namespace

void showFor(unsigned long long ms) {
    if (!ms) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.kind = Kind::InjectOk;
    g_state.startMs = GetTickCount64();
    g_state.durationMs = ms;
    g_state.title = "GDIB 注入成功";
    g_state.detail = "F8 打开恐怖黎明装备盒子（游戏内、共享仓库关闭时可用）";
}

void showAlert(const char* title, const char* detail, unsigned long long ms) {
    if (!ms || !title || !title[0]) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.kind = Kind::Alert;
    g_state.startMs = GetTickCount64();
    g_state.durationMs = ms;
    g_state.title = title;
    g_state.detail = detail ? detail : "";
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

    const bool alert = (snap.kind == Kind::Alert);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.06f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha((alert ? 0.88f : 0.80f) * alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, alert ? 1.5f : 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 10.0f));
    if (alert) ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.28f, 0.28f, 0.90f * alpha));
    ImGui::Begin("##gdib_toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing);
    if (alert) {
        ImGui::TextColored(ImVec4(1.0f, 0.30f, 0.30f, 1.0f), "%s", snap.title.c_str());
        if (!snap.detail.empty())
            ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.82f, 1.0f), "%s", snap.detail.c_str());
    } else {
        ImGui::TextUnformatted(snap.title.c_str());
        if (!snap.detail.empty()) ImGui::TextDisabled("%s", snap.detail.c_str());
    }
    ImGui::End();
    if (alert) ImGui::PopStyleColor();
    ImGui::PopStyleVar(4);
}

}  // namespace toast

void showAlertToast(const char* title, const char* detail, unsigned long long ms) {
    toast::showAlert(title, detail, ms);
}

}  // namespace overlay
}  // namespace gdia
