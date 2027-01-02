// 屏幕悬浮提示：直接画在游戏自己的 swapchain 上，不创建窗口 →
// 不会切出全屏、不抢焦点、不吃鼠标键盘；面板打开时让位。
#include "ui/toast.h"

#include <windows.h>

#include <mutex>
#include <string>

#include "imgui.h"

#include "core/notify.h"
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

struct ToastRuntime {
    std::mutex mutex;
    ToastState state;
    bool injectLogged = false;

    void reset() {
        std::lock_guard<std::mutex> lock(mutex);
        state = {};
        injectLogged = false;
    }
};

ToastRuntime g_toast;

void setToastAt(Kind kind, const char* title, const char* detail, unsigned long long ms,
                unsigned long long nowMs) {
    if (!ms || !title || !title[0]) return;
    std::lock_guard<std::mutex> lock(g_toast.mutex);
    const auto& current = g_toast.state;
    if (current.kind == Kind::Error && kind != Kind::Error && nowMs >= current.startMs &&
        nowMs - current.startMs < current.durationMs) return;
    g_toast.state.kind = kind;
    g_toast.state.startMs = nowMs;
    g_toast.state.durationMs = ms;
    g_toast.state.title = title;
    g_toast.state.detail = detail ? detail : "";
}

}  // namespace

void showForAt(unsigned long long ms, unsigned long long nowMs) {
    setToastAt(Kind::InjectOk, "恐怖黎明装备盒子已就绪", "进游戏后按 F8 打开（需先关闭共享仓库）", ms, nowMs);
}

void showInfoAt(const char* title, const char* detail, unsigned long long ms, unsigned long long nowMs) {
    setToastAt(Kind::Info, title, detail, ms, nowMs);
}

void showWarnAt(const char* title, const char* detail, unsigned long long ms, unsigned long long nowMs) {
    setToastAt(Kind::Warn, title, detail, ms, nowMs);
}

void showAlertAt(const char* title, const char* detail, unsigned long long ms, unsigned long long nowMs) {
    setToastAt(Kind::Error, title, detail, ms, nowMs);
}

void showFor(unsigned long long ms) {
    showForAt(ms, GetTickCount64());
}

void cancel() {
    std::lock_guard<std::mutex> lock(g_toast.mutex);
    g_toast.state.kind = Kind::None;
    g_toast.state.durationMs = 0;
}

bool drawIfDueAt(long exclusiveFs, unsigned long long now, float* alphaOut) {
    if (alphaOut) *alphaOut = 0.0f;
    ToastState snap;
    bool shouldLogInject = false;
    {
        std::lock_guard<std::mutex> lock(g_toast.mutex);
        snap = g_toast.state;
        if (snap.kind == Kind::InjectOk && !g_toast.injectLogged && snap.durationMs &&
            now >= snap.startMs && now - snap.startMs < snap.durationMs) {
            g_toast.injectLogged = true;
            shouldLogInject = true;
        }
    }
    if (snap.kind == Kind::None || !snap.durationMs || now < snap.startMs ||
        now - snap.startMs >= snap.durationMs)
        return false;

    const double elapsed = static_cast<double>(now - snap.startMs) / 1000.0;
    const double total = static_cast<double>(snap.durationMs) / 1000.0;
    const double fadeIn = elapsed < 0.25 ? elapsed / 0.25 : 1.0;
    const double remain = total - elapsed;
    const double fadeOut = remain < 0.8 ? remain / 0.8 : 1.0;
    double a = fadeIn * fadeOut;
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    const float alpha = static_cast<float>(a);
    if (alphaOut) *alphaOut = alpha;

    ImGuiIO& io = ImGui::GetIO();
    if (shouldLogInject) {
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
    return true;
}

void drawIfDue(long exclusiveFs) {
    (void)drawIfDueAt(exclusiveFs, GetTickCount64());
}

void resetForTest() {
    g_toast.reset();
}

}  // namespace toast

void showInfoToast(const char* title, const char* detail, unsigned long long ms) {
    toast::showInfoAt(title, detail, ms, GetTickCount64());
}

void showWarnToast(const char* title, const char* detail, unsigned long long ms) {
    toast::showWarnAt(title, detail, ms, GetTickCount64());
}

void showAlertToast(const char* title, const char* detail, unsigned long long ms) {
    toast::showAlertAt(title, detail, ms, GetTickCount64());
}

}  // namespace overlay
}  // namespace gdia
