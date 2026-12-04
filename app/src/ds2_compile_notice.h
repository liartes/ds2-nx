// ds2-nx (2026-11-21): the "Compiling shaders (N)" notice (ds2_compile_notice.cpp).
#pragma once

#include <cstdint>
#include <functional>

namespace rex::ui {
class ImGuiDrawer;
}

namespace ds2::compile_notice {

// Once, after the runtime is set up (as ds2::profiler::Install).
void Install(rex::ui::ImGuiDrawer* imgui, std::function<void(std::function<void()>)> on_ui_thread);

// Each presented frame (the game thread, from the Swap): shows or hides the notice.
void OnFrame(uint64_t presented);

}  // namespace ds2::compile_notice
