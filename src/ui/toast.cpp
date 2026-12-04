// 注入成功提示：直接画在游戏自己的 swapchain 上，不创建窗口 →
// 不会切出全屏、不抢焦点、不吃鼠标键盘；面板打开时让位。
#include "ui/toast.h"

#include <windows.h>

#include "imgui.h"

#include "platform/log.h"

namespace gdia {
namespace overlay {
namespace toast {
namespace {

const unsigned long long kDurationMs = 6000;
unsigned long long g_until = 0;
bool g_logged = false;

}  // namespace

void showFor(unsigned long long ms) { g_until = GetTickCount64() + ms; }

void cancel() { g_until = 0; }

void drawIfDue(long exclusiveFs) {
    const unsigned long long now = GetTickCount64();
    if (!g_until || now >= g_until) return;
    const double t = (double)(now - (g_until - kDurationMs)) / 1000.0;

    ImGuiIO& io = ImGui::GetIO();
    const double fadeIn = t < 0.25 ? t / 0.25 : 1.0;
    const double fadeOut = t > 5.2 ? (6.0 - t) / 0.8 : 1.0;
    double a = fadeIn * fadeOut;
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    const float alpha = (float)a;

    if (!g_logged) {
        g_logged = true;
        logf("TOAST 注入成功提示（exclusive=%ld 尺寸 %.0fx%.0f）", exclusiveFs, io.DisplaySize.x,
             io.DisplaySize.y);
    }

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.06f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.80f * alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 10.0f));
    ImGui::Begin("##gdib_toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextUnformatted("GDIB 注入成功");
    ImGui::TextDisabled("F8 打开恐怖黎明装备盒子（游戏内、共享仓库关闭时可用）");
    ImGui::End();
    ImGui::PopStyleVar(4);
}

}  // namespace toast
}  // namespace overlay
}  // namespace gdia
