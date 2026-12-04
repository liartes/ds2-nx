// ds2-nx (2026-11-21, the user's request): "Compiling shaders (N)" at the bottom left of the screen while shader
// variants are queued or compiling on the uam thread (plume::g_deko3dCompilesWaiting), so a slowdown can be told apart
// from the game's own. Checked every 10 presented frames from the Swap (OnFrame); the window (an SDK ImGuiDialog, as
// the profiler's) exists only while there is something to compile and one second after: with no dialog the presenter
// keeps its usual path.
#include "ds2_compile_notice.h"
#include <rex/latched_switch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>

#include <imgui.h>
#include <rex/cvar.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>

#if defined(__SWITCH__)
namespace plume {
extern std::atomic<int> g_deko3dCompilesWaiting;  // plume_deko3d.cpp (the renderer's library)
}
#endif

REXCVAR_DEFINE_BOOL(ds2_compile_notice, true, "DS2",
                    "Show \"Compiling shaders (N)\" at the bottom left while shader variants compile in the background");
REXCVAR_DEFINE_BOOL(ds2_compile_notice_test, false, "DS2",
                    "Test: the notice shown all the time (to measure what it costs)");

namespace {

rex::ui::ImGuiDrawer* g_imgui = nullptr;
std::function<void(std::function<void()>)> g_on_ui_thread;
std::atomic<int> g_waiting{0};

int CompilesWaiting() {
#if defined(__SWITCH__)
  return plume::g_deko3dCompilesWaiting.load(std::memory_order_relaxed);
#else
  return 0;
#endif
}

class Notice final : public rex::ui::ImGuiDialog {
 public:
  explicit Notice(rex::ui::ImGuiDrawer* imgui) : ImGuiDialog(imgui) {}
  void RequestClose() { Close(); }

 protected:
  void OnClose() override;
  void OnDraw(ImGuiIO& io) override {
    const float scale = std::max(1.0f, io.DisplaySize.y / 720.0f);
    ImGui::SetNextWindowPos(ImVec2(12.0f * scale, io.DisplaySize.y - 12.0f * scale), ImGuiCond_Always,
                            ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.45f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize;
    // 2026-11-25 (the user): no border (the SDK's theme draws the windows' border in green).
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    if (ImGui::Begin("##ds2_compile_notice", nullptr, flags)) {
      ImGui::SetWindowFontScale(scale * 1.1f);
      const int n = g_waiting.load(std::memory_order_relaxed);
      if (n > 0)
        ImGui::Text("Compiling shaders (%d)", n);
      else
        ImGui::TextUnformatted("Compiling shaders");
    }
    ImGui::End();
    ImGui::PopStyleVar();
  }
};

Notice* g_notice = nullptr;  // UI thread
std::atomic<bool> g_shown{false};
std::atomic<bool> g_change_pending{false};

void Notice::OnClose() {
  if (g_notice == this) g_notice = nullptr;
}

void Apply(bool show) {  // UI thread
  g_change_pending = false;
  if (!g_imgui) return;
  if (show && !g_notice) {
    g_notice = new Notice(g_imgui);
  } else if (!show && g_notice) {
    g_notice->RequestClose();  // deleted after its next Draw (OnClose clears g_notice)
  }
}

}  // namespace

namespace ds2::compile_notice {

void Install(rex::ui::ImGuiDrawer* imgui, std::function<void(std::function<void()>)> on_ui_thread) {
  g_imgui = imgui;
  g_on_ui_thread = std::move(on_ui_thread);
}

void OnFrame(uint64_t presented) {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_compile_notice)); });
  static std::atomic<int8_t> test_latch_{0};
  const bool test = rex::LatchedFlag(test_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_compile_notice_test)); });
  if ((!on && !test) || !g_on_ui_thread || presented % 10 != 0) return;
  const int n = CompilesWaiting();
  g_waiting.store(n, std::memory_order_relaxed);
  using Clock = std::chrono::steady_clock;
  static Clock::time_point last_busy{};
  const Clock::time_point now = Clock::now();
  if (n > 0) last_busy = now;
  const bool want = test || n > 0 || (g_shown && now - last_busy < std::chrono::seconds(1));
  if (want != g_shown.load() && !g_change_pending.exchange(true)) {
    g_shown = want;
    g_on_ui_thread([want] { Apply(want); });
  }
}

}  // namespace ds2::compile_notice
