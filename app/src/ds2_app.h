// Dark Souls II: the ReXGlue application object (paths, GPU plugin choice, analysis aids).

#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <system_error>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/rex_app.h>
#include <rex/system/flags.h>  // user_language

#if defined(__SWITCH__)
#include "ds2_game_files.h"
#include "ds2_builtin_config.h"  // made by cmake/ds2_builtin_config.cmake
#endif
#include <rex/runtime.h>
#include <rex/system/gpu_plugin.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/overlay/achievement_notification.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/virtual_key.h>

#include "cpu/ds2_enhancements.h"
#include "ds2_button_icons.h"
#include "ds2_capture.h"
#include "ds2_input_script.h"
#include "ds2_pgo.h"
#include "ds2_profiler.h"
#include "ds2_compile_notice.h"
#include "ds2_trophies.h"
#include "me/ds2_render_mode.h"
#include "me/me_native_system.h"
#if defined(__SWITCH__)
#include <switch.h>
#endif
// sa2-nx 1.0.3 (2026-10-20): Renut's Direct3D-level renderer (src/renut_engine/gpu, from reNut by masterspike52 through
// banjo-nx), chosen at boot with ds2_renderer = "renut" (docs/deko3d.md).
#if DS2_RENUT_RENDERER
#include "renut_engine/gpu/banjo_renut_select.h"
#include "renut_engine/gpu/overlay/app_integration.h"
#include "renut_engine/gpu/banjo_renut_capture.h"
#include "shader_install/ds2_shader_chain.h"  // ds2-nx (2026-11-18): the console's own shader translation
#include "shader_install/ds2_install.h"  // ds2-nx (2026-11-18): the console's own shader install
#endif

// Which host API the emulated Xenos GPU draws with. The SDK takes Direct3D 12 on Windows when both are built in; the
// Switch build has Vulkan only, so "vulkan" on the PC is the same code path the console's first frames use.
REXCVAR_DEFINE_STRING(ds2_gpu_backend, "", "DS2",
                      "Host API of the emulated GPU (gpu_plugin = xenos): empty = the SDK's choice, d3d12 or vulkan");

// The SDK shows an unlocked achievement as an ImGui dialog. A dialog registers a UI drawer for the rest of its life,
// and with one drawer registered the presenter stops presenting from the game thread: frames are painted by the UI
// thread on request (the SDK already creates the dialog only at the first achievement for this reason). On the console
// (2026-10-12, a 46-minute session): from the first achievement on, 8 to 14 GPU submissions a frame instead of 2, the
// presenter waiting 6-8 ms a frame for its send, the ring thread at 90-145 us a draw instead of 45-50, and 12 frames a
// second where there had been 20, until the game was closed. The achievement is recorded either way.
REXCVAR_DEFINE_BOOL(ds2_achievement_toast, false, "DS2",
                    "Show the on-screen notification when an achievement unlocks. false = none: the notification "
                    "dialog, once created, keeps the presenter on its slow path for the rest of the session");

// ds2-nx (2026-11-20): the game's language from the console's (ApplyConsoleLanguage below).
REXCVAR_DEFINE_BOOL(ds2_console_language, true, "DS2",
                    "Switch: the game's language follows the console's system language. false = user_language "
                    "decides (1 English, 2 Japanese, 3 German, 4 French, 5 Spanish, 6 Italian, 7 Korean, 9 Portuguese, "
                    "12 Russian)");

REXCVAR_DEFINE_BOOL(ds2_verify_files, true, "DS2",
                    "Switch: the first start compares the game files with the discs' (size and SHA-256), once; the files found wrong "
                    "are read again at each start. false = never");

class Ds2App : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<Ds2App>(new Ds2App(ctx, "ds2", PPCImageConfig));
  }

#if defined(__SWITCH__)
  // ds2-nx (2026-12-04): the settings of app/ds2_switch.toml are in the NRO, a ds2.toml next to it is optional and overrides them;
  // without one, a file with the player's few settings, all commented out, is written.
  std::string_view BuiltInConfig() const override { return ds2::config::kBuiltIn; }
  std::string_view DefaultConfigFile() const override { return ds2::config::kPlayerFile; }
#endif

  void OnPostInitLogging() override {
    // The runtime defaults to no GPU plugin: select ReXGlue's Xenos implementation, keeping an explicit
    // command-line or config-file choice.
    if (!rex::cvar::HasNonDefaultValue("gpu_plugin")) {
      rex::cvar::SetFlagByName("gpu_plugin", "xenos");
    }
    // Which enhancements run (own key + group master), in one line; before any guest thread exists.
    ds2::enh::Resolve();
    ApplyConsoleLanguage();
  }

  // ds2-nx (2026-11-20): on the Switch the game's language (user_language, what XGetLanguage answers) follows the
  // console's system language, unless ds2_console_language = false or ds2.toml / the command line sets user_language
  // (2026-12-04: to English too). The default stayed English.
  static void ApplyConsoleLanguage() {
#if defined(__SWITCH__)
    if (!REXCVAR_GET(ds2_console_language) || rex::cvar::GetFlagSource("user_language") != rex::cvar::Source::kDefault) {
      REXLOG_INFO("language: user_language = {} (set by the config)", REXCVAR_GET(user_language));
      return;
    }
    u64 code = 0;
    SetLanguage language = SetLanguage_ENUS;
    if (R_FAILED(setInitialize())) {
      REXLOG_WARN("language: set service unavailable, English");
      return;
    }
    const bool ok = R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &language));
    setExit();
    if (!ok) {
      REXLOG_WARN("language: system language unreadable, English");
      return;
    }
    // XLanguage numbers (sdk xcontent.h): 1 English, 2 Japanese, 3 German, 4 French, 5 Spanish, 6 Italian, 7 Korean,
    // 8 traditional Chinese, 9 Portuguese, 10 simplified Chinese, 12 Russian. Dutch has no XLanguage: English.
    uint32_t x = 1;
    switch (language) {
      case SetLanguage_JA: x = 2; break;
      case SetLanguage_DE: x = 3; break;
      case SetLanguage_FR: case SetLanguage_FRCA: x = 4; break;
      case SetLanguage_ES: case SetLanguage_ES419: x = 5; break;
      case SetLanguage_IT: x = 6; break;
      case SetLanguage_KO: x = 7; break;
      case SetLanguage_ZHTW: case SetLanguage_ZHHANT: x = 8; break;
      case SetLanguage_PT: case SetLanguage_PTBR: x = 9; break;
      case SetLanguage_ZHCN: case SetLanguage_ZHHANS: x = 10; break;
      case SetLanguage_RU: x = 12; break;
      default: x = 1; break;
    }
    REXCVAR_SET(user_language, x);
    REXLOG_INFO("language: console language {} -> user_language = {}", int(language), x);
#endif
  }

  // Without --game_data_root, use a game_root/ folder next to the executable (on the Switch:
  // sdmc:/switch/ds2-nx/game_root), and on a PC build tree the repository's assets/game_root.
  // An explicit path always wins.
  void OnConfigurePaths(rex::PathConfig& paths) override {
    FindGameRoot(paths);
#if defined(__SWITCH__)
    // ds2-nx (2026-12-04): what is wrong with the player's files, said before the game's window is made (ds2_game_files.h).
    const auto problem = ds2::game_files::Check(
        paths.game_data_root.empty() ? rex::filesystem::GetExecutableFolder() / "game_root" : paths.game_data_root, paths.user_data_root);
    ds2::game_files::Show(problem);
    if (problem.fatal) {
      paths.game_data_root.clear();  // the SDK then leaves
    }
#endif
  }

  static void FindGameRoot(rex::PathConfig& paths) {
    if (!paths.game_data_root.empty()) {
      return;
    }
    std::error_code ec;
    const auto folder = rex::filesystem::GetExecutableFolder();
    if (folder.empty()) {
      return;
    }
    for (auto candidate = folder; !candidate.empty(); candidate = candidate.parent_path()) {
      for (const auto& sub : {std::filesystem::path("game_root"),
                              std::filesystem::path("assets") / "game_root"}) {
        // The folder itself, or only its asset cache (game_root.nxpack + .nxidx, see sdk pack_device.h).
        auto pack = candidate / sub;
        pack += ".nxpack";
        if (std::filesystem::is_regular_file(candidate / sub / "Default.xex", ec) ||
            std::filesystem::is_regular_file(pack, ec)) {
          paths.game_data_root = candidate / sub;
          return;
        }
      }
      if (candidate == candidate.parent_path()) {
        break;
      }
    }
  }

  // An explicit backend for the emulated GPU (ds2_gpu_backend); otherwise ReXApp loads the plugin with its default.
  void OnPreSetup(rex::RuntimeConfig& config) override {
#if DS2_RENUT_RENDERER
    // ds2-nx (2026-11-18): the test of the console's shader translation (ds2_test_deko3d), before the renderer, which
    // takes uam for its own thread.
    ds2::chaine_deko3d::EssaiAuDemarrage();
#endif
    ds2::enh::ApplyGpuBoost();
#if DS2_RENUT_RENDERER
    if (banjo::renut_gpu::Active()) {
      // No SDK graphics system and no GPU plugin: the renderer is the app's (its own window swapchain and thread).
      renut::gpu::ConfigureRuntime(config);
      REXLOG_INFO("graphics: Renut's Direct3D-level renderer (ds2_renderer = renut: no PM4 ring, no EDRAM)");
      return;
    }
#endif
    // Stage 2: with ds2_renderer_native = true the graphics system is the app's own native Vulkan renderer (src/me),
    // and the emulated Xenos GPU plugin is not loaded (ReXApp only loads it when config.graphics is empty).
    if (me::native::Enabled()) {
      config.graphics = me::native::CreateGraphicsSystem();
      REXLOG_INFO("graphics: native Vulkan renderer (PM4 ring)");
      return;
    }
    const std::string backend = REXCVAR_GET(ds2_gpu_backend);
    if (!backend.empty() && !config.graphics && !config.gpu_plugin.empty()) {
      config.graphics = rex::system::LoadGpuPlugin(config.gpu_plugin, backend);
      REXLOG_INFO("graphics: emulated GPU '{}' on {}{}", config.gpu_plugin, backend,
                  config.graphics ? "" : " (not available: the SDK's default is used)");
    }
  }

#if DS2_RENUT_RENDERER
  // Renut's renderer draws the SDK's menus through its own plume drawer, resizes its swapchain itself, and starts once
  // the window exists (here, before the game: the paths are final).
  std::unique_ptr<rex::ui::ImmediateDrawer> OnCreateImmediateDrawer() override {
    if (banjo::renut_gpu::Active()) return renut::gpu::CreateOverlayDrawer();
    return rex::ReXApp::OnCreateImmediateDrawer();
  }
  void OnWindowPixelSizeChanged(uint32_t pixel_width, uint32_t pixel_height) override {
    rex::ReXApp::OnWindowPixelSizeChanged(pixel_width, pixel_height);
    if (banjo::renut_gpu::Active()) renut::gpu::OnWindowResized();
  }
  std::optional<rex::PathConfig> OnFinalizePaths(const rex::PathConfig& defaults,
                                                 std::function<void(rex::PathConfig)> resume) override {
    if (banjo::renut_gpu::Active()) renut::gpu::StartRenderer(app_context(), [this] { return imgui_drawer(); });
    return rex::ReXApp::OnFinalizePaths(defaults, std::move(resume));
  }
#endif

  // Recording of the game image for testing (ds2_video_s = N seconds after start; 0 = off). Taken from the
  // presenter's guest output, so it works minimized and nothing can cover it.
  void OnPostSetup() override {
    // The button pictures in the Nintendo style (Switch): the game's font page redrawn before the game opens it.
    ds2::button_icons::Install(runtime());
    // Unattended runs: a scripted pad (ds2_input_script) to get through the warnings and menus.
    ds2::input_script::Install(runtime());
    // Every 10 s: how often each active enhancement was used (a log shows they really ran).
    ds2::enh::StartReport();
    // PC: the key that simulates docking / undocking (render resolution, bind_ds2_docked = F9).
    ds2::render::RegisterKeys();
#if DS2_RENUT_RENDERER
    if (banjo::renut_gpu::Active())
      // 8 s: on the PC (lavapipe) a 3D frame takes 1.5-2.5 s, and Renut's 1-s default caught none.
      ds2::capture::StartWithSource([](rex::ui::RawImage& image) { return renut::gpu::CaptureFrame(image, 8000); });
    else
#endif
    ds2::capture::Start([this]() -> rex::ui::Presenter* {
      const auto* rt = runtime();
      const auto* graphics = rt ? rt->graphics_system() : nullptr;
      return graphics ? graphics->presenter() : nullptr;
    });
    // The PGO-instrumented build (DS2_PGO=generate) saves its counts to pgo/ every 2 minutes (nothing otherwise).
    ds2::pgo::Start();
    // Trophies (ds2_trophies.h): our notices, the platinum, and the screen's toggle (the SDK's bind_achievements).
    ds2::trophies::Hooks hooks;
    hooks.imgui = imgui_drawer();
    hooks.immediate = immediate_drawer();
    hooks.runtime = runtime();
    hooks.achievements = runtime() && runtime()->kernel_state() ? &achievements() : nullptr;
    hooks.on_ui_thread = [this](std::function<void()> f) { app_context().CallInUIThreadDeferred(std::move(f)); };
    hooks.toggle_screen = [] {
      rex::ui::KeyEvent keystroke(nullptr, rex::ui::VirtualKey::kF7, 1, false, false, false, false, false);
      rex::ui::ProcessKeyEvent(keystroke);
    };
    ds2::trophies::Install(std::move(hooks));
    // The profiler window (ds2_profiler.h, docs/profiler-overlay.md): R + Minus, or ds2_profiler = true.
    ds2::profiler::Install(imgui_drawer(),
                           [this](std::function<void()> f) { app_context().CallInUIThreadDeferred(std::move(f)); });
    // ds2-nx (2026-11-21): "Compiling shaders (N)" while variants compile (ds2_compile_notice.h).
    ds2::compile_notice::Install(imgui_drawer(),
                                 [this](std::function<void()> f) { app_context().CallInUIThreadDeferred(std::move(f)); });
  }

  // The trophy screen (ds2_trophies.cpp) in place of the SDK's achievements list: L + Minus or L + R + Left on the
  // Switch, F7 on the PC.
  std::unique_ptr<rex::ui::ImGuiDialog> CreateAchievementsOverlay() override { return ds2::trophies::CreateScreen(); }

  void OnConfigureFonts(ImFontAtlas* atlas) override { ds2::trophies::ConfigureFonts(atlas); }

  std::unique_ptr<rex::ui::AchievementNotificationDialog> CreateAchievementNotificationDialog() override {
    if (!REXCVAR_GET(ds2_achievement_toast)) {
      static bool said = false;
      if (!said) {
        said = true;
        REXLOG_INFO("[app] achievement unlocked: no on-screen notification (ds2_achievement_toast = false)");
      }
      return nullptr;
    }
    return rex::ReXApp::CreateAchievementNotificationDialog();
  }

  // The PGO-instrumented build saves its counts when the game loses focus (HOME menu): it may be closed from there.
  void OnWindowFocusChanged(bool focused) override {
    if (!focused) ds2::pgo::DumpNow();
  }

  void OnShutdown() override {
#if DS2_RENUT_RENDERER
    if (banjo::renut_gpu::Active()) renut::gpu::ShutdownRenderer();
#endif
    ds2::capture::Stop();
    ds2::pgo::Stop();
  }

#if DS2_RENUT_RENDERER
  // ds2-nx (2026-12-04): the first start compares the player's game files with the discs' (ds2_game_files.h).
  void VerifyGameFiles() {
#if defined(__SWITCH__)
    if (!REXCVAR_GET(ds2_verify_files)) return;
    ds2::game_files::Verification verification(runtime()->game_data_root(), runtime()->user_data_root(),
                                               rex::filesystem::GetExecutableFolder() / "files_checked.txt");
    if (!verification.Needed()) return;
    ds2::game_files::Problem problem;
    ds2::installation::BehindTheScreen(
        "Checking the game files (first launch only)", "This can take a few minutes. Please do not turn the console off.",
        [&](const std::function<void(int, const char*)>& show) {
          problem = verification.Run([&](uint64_t done, uint64_t total, const char* name) {
            show(int(1000 * done / std::max<uint64_t>(total, 1)), name);
          });
        },
        banjo::renut_gpu::Active() ? imgui_drawer() : nullptr, [this] { renut::gpu::PresentOverlayNow(imgui_drawer()); });
    rex::FlushLogging();  // the log has the whole list even if the player leaves at the window
    ds2::game_files::Show(problem);
#endif
  }
#endif

  // Analysis aid: with DS2_DUMP_IMAGE=<file>, write the loaded guest image (image_base..image_base+image_size) so
  // code pointers stored in data can be scanned for (tools/pointer_scan.py). Does nothing unless the variable is set.
  void OnPostLoadXexImage() override {
    if (!runtime() || !runtime()->memory()) {
      return;
    }
#if DS2_RENUT_RENDERER
    VerifyGameFiles();  // before the shaders are made from them
    // ds2-nx (2026-11-18, from operation-darkness-nx): the console's own shader install (ds2_install), before the game
    // starts, with its screen when Renut draws.
    ds2::installation::AuChargement(
        runtime()->memory()->TranslateVirtual<const uint8_t*>(PPCImageConfig.image_base), PPCImageConfig.image_size,
        runtime()->game_data_root(), banjo::renut_gpu::Active() ? imgui_drawer() : nullptr,
        [this] { renut::gpu::PresentOverlayNow(imgui_drawer()); });
    // ds2-nx (2026-11-20): the variants of the pipelines met in earlier sessions, compiled before the game starts.
    ds2::installation::PrecompilerVariantes(banjo::renut_gpu::Active() ? imgui_drawer() : nullptr,
                                            [this] { renut::gpu::PresentOverlayNow(imgui_drawer()); });
#endif
    const char* path = std::getenv("DS2_DUMP_IMAGE");
    if (!path) {
      return;
    }
    const uint8_t* image =
        runtime()->memory()->TranslateVirtual<const uint8_t*>(PPCImageConfig.image_base);
    if (std::FILE* f = std::fopen(path, "wb")) {
      std::fwrite(image, 1, PPCImageConfig.image_size, f);
      std::fclose(f);
      REXLOG_INFO("guest image written to {}", path);
    }
  }
};
