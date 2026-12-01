// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: user settings changed at run time from the in-game menu (tlg_overlay.h) and kept
// in tlg.ini (TLG_CONFIG overrides the path). Environment variables override the file at
// start. Readers load the atomics every frame; writers are the menu and Load().

#pragma once
#include "tlg_perf_stats.h"

#include <atomic>
#include <cstdint>
#include <string>

namespace TlgSettings {

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr411 = 3,
                      UpscalerTaa = 4, UpscalerDlss = 5, UpscalerCount };
/// FSR 4 v07 or FSR 4.1.1: the same inputs, settings and placement in the frame.
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr411;
}
enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, PresetCount };
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugViewCount };

/// Live output resolutions: the upscaler's output and the UI host targets.
inline constexpr int OutputWidths[] = {1280, 1920, 2560, 3840};
inline constexpr int OutputHeights[] = {720, 1080, 1440, 2160};
inline constexpr int OutputCount = 4;
inline constexpr int OutputDefault = 1; ///< 1920x1080, the game's own size

struct Values {
    std::atomic<int> upscaler{UpscalerFsr3};
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{0.3f};
    std::atomic<bool> jitter{true};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{true};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    /// FSR 3 fVelocityFactor 0..1: how much motion cuts the history (1 = AMD's default, the
    /// history drops to 15% from half a 4K pixel per frame; 0 keeps it while moving).
    std::atomic<float> fsr_velocity{1.0f};
    /// NVSDK_NGX_DLSS_Hint_Render_Preset for every DLSS mode (0 = the driver's default,
    /// 1..15 = presets A..O, e.g. 11 = K).
    std::atomic<int> dlss_preset{0};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<bool> show_fps{false};
    /// DLAA (NVIDIA DLSS at native size on the game's motion vectors, vk_temporal_upscaler);
    /// off: the game's own SMAA only. F8 switches it (a label shows which one for a moment).
    std::atomic<bool> dlaa{true};
    /// Debug (launcher, at start; tlg_lua.cpp): the game's level select and QA menu, and the
    /// collapsing bridge fix (skips the slow motion that can freeze the game in the pit).
    std::atomic<bool> level_select{false}, bridge_fix{false};
    /// Hide the game's button hints (launcher, at start; tlg_lua.cpp): the Guide system draws
    /// the box with the button to press (jump, grab, call Trico). With it on, the game never
    /// creates those hints. Subtitles and the aim reticle are not touched.
    std::atomic<bool> hide_button_hints{false};
    /// Enhancements (menu, live): shadow map resolution as a multiple of the game's 2048
    /// (1, 2 or 4; vk_scene_resolution SetShadowScale). 8192 looked barely different, ~8 FPS.
    std::atomic<int> shadow_scale{1};
    /// Game effects (menu, live): percent of the game's own value, written into its
    /// post-process and camera objects through Lua (tlg_lua.cpp). 100 = as shipped.
    std::atomic<int> bloom{100}, dof{100}, motion_blur{100}, chromatic{0}, vignette{0},
        ssao{100}, ssr{100}, game_sharpen{100}, shadow_distance{100}, lod{100};
    /// Performance overlay (tlg_perf_stats.h): items shown, font size and background opacity
    /// in percent, corner (0 top left, 1 top right, 2 bottom left, 3 bottom right), layout
    /// (0 one line, 1 one item per line). menu_tab: the menu's last tab.
    std::atomic<unsigned> overlay_items{TlgPerfStats::DefaultItems};
    std::atomic<int> overlay_scale{100}, overlay_corner{1}, overlay_opacity{50}, overlay_layout{0};
    std::atomic<int> menu_tab{0};
    // Graphics (tlg_graphics.h). Live: applied on the next frame.
    std::atomic<int> display_mode{0};
    std::atomic<bool> vsync{true};
    std::atomic<int> fps_limit{0};
    /// The end credits' frame rate above 30 FPS (tlg.ini credits_fps, TLG_CREDITS_FPS): 30 as on
    /// PS4 (default), 60, or 0 for no limit of their own.
    std::atomic<int> credits_fps{30};
    /// Not a setting: the temporary frame limit the scripts ask for (tlg_frame_cap.h), 0 = none.
    std::atomic<std::uint32_t> script_fps_cap{0};
    std::atomic<bool> async_shaders{false};
    std::atomic<bool> fsr1{false};
    std::atomic<bool> rcas{true};
    std::atomic<int> rcas_strength{75};
    /// Filters on the final image (postfx_pass.h, post_process.frag), all off by default:
    /// SMAA 1x, AMD CAS (replaces RCAS while on) and the color adjustments.
    std::atomic<bool> smaa{false};
    std::atomic<bool> cas{true};
    std::atomic<int> cas_strength{100};
    std::atomic<bool> color_adjust{false};
    std::atomic<float> brightness{0.0f}, contrast{1.0f}, saturation{1.0f}, color_gamma{1.0f};
    /// Set by the presenter: sharpening ran on the last frame (it needs FSR 1 when the game's
    /// image is smaller than the window).
    std::atomic<bool> rcas_applied{false};
    /// Set by the presenter: the game's image and the window it is shown in, in pixels.
    std::atomic<int> image_width{0}, image_height{0}, window_width{0}, window_height{0};
    std::atomic<int> frames_queued{1};
    // Startup: run.py turns them into patches and environment variables; "Apply and restart".
    std::atomic<int> render_resolution{0};
    std::atomic<int> engine_fps{120};
    std::atomic<bool> deferred_readback{true};
    std::atomic<bool> stale_readback{true};
    /// The game's own HDR10 output (BT.2020 PQ) when Windows HDR is on (TLG_HDR overrides).
    std::atomic<bool> hdr{true};
    /// Set before an "Apply and restart"; cleared once the new launch shows the game. run.py
    /// restores the previous startup options when a launch never cleared it.
    std::atomic<bool> restart_unconfirmed{false};
    int startup_render_resolution = 0, startup_engine_fps = 120;
    /// The engine rate this launch really runs at (run.py's TLG_ENGINE_FPS): 60 when the frame
    /// rate patch does not apply to this game build.
    std::atomic<int> applied_engine_fps{120};
    bool startup_deferred_readback = true, startup_stale_readback = true, startup_hdr = true;
    // FSR 4 checks (menu): the provider's auto exposure, the jitter sign it is given.
    std::atomic<bool> fsr4_auto_exposure{true};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    std::atomic<int> output_res{OutputDefault}; ///< index into OutputWidths
    /// Live resolution and preset changes (run.sh): 0 off by default (startup patch, fastest
    /// on the Steam Deck and older GPUs), -1 auto (strong discrete GPUs), 1 on. On restart.
    std::atomic<int> live_resolution{0};
    /// Why FSR 4 cannot run (assets, device features), or null. Set by the renderer.
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr411_supported{false};
    /// DLSS (tlg_dlss.dll, NVIDIA RTX) is ready, or why not (null before the device exists).
    std::atomic<bool> dlss_supported{false};
    std::atomic<const char*> dlss_problem{nullptr};

    // Mouse and keyboard (src/runtime_pad.c through tlggpu_input_settings, src/mouse_stick.h):
    // the mouse turns the camera (right stick). Live from the menu.
    std::atomic<bool> mouse_enabled{true}, mouse_invert_y{false};
    std::atomic<float> mouse_sensitivity{1.0f}, mouse_smoothing{0.5f}, mouse_accel{0.0f}, mouse_deadzone{0.1f};
    /// Keyboard and mouse button remap (TLG_KEY_MAP syntax); written by Load only, read once.
    std::string key_map;

    /// Startup settings for the explicit TLG_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
    int startup_upscaler = UpscalerFsr3;
    bool startup_object_motion = true;
    int startup_output_res = OutputDefault;
    int startup_live_resolution = 0;
};

Values& Get();

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// Checks the loaded choice before the first frame; unsupported FSR 4 uses FSR 3.1.
void ConfigureUpscalerSupport(bool fsr4, bool fsr411);
/// After device creation: DLSS availability; a DLSS setting falls back to FSR 3.1 without it.
void ConfigureDlssSupport(bool available, const char* problem);
/// The selected upscaler does not work here: runs FSR 3.1, while Save keeps the selection.
void FallBackToFsr3();
/// Startup-patched scene dimensions cannot change until run.sh prepares a new image.
bool FixedRenderSession();
int RenderPreset();
bool ResolutionNeedsRestart();
/// A startup graphics option differs from the one this launch started with.
bool GraphicsNeedRestart();
/// TLG_SETTINGS_RELOAD=<file> (tests): when the file appears it is removed and tlg.ini is read
/// again, so a script can switch live options without the menu. Called once per frame.
void ReloadIfRequested();
/// Writes the file (menu changes).
void Save();

/// Render resolution divisor of a preset (1.0 native, 1.5 quality, ...).
float PresetScale(int preset);
const char* PresetName(int preset);
const char* UpscalerName(int upscaler);

/// tlg: the anti-aliasing row (menu, launcher): one choice over dlaa + upscaler (native size).
enum AaMode : int { AaOff = 0, AaDlaa, AaFsr3Native, AaModeCount };
int AaModeOf();
/// Sets dlaa and the upscaler for a mode.
void SetAaMode(int mode);
bool AaModeSupported(int mode);
const char* AaModeName(int mode);

} // namespace TlgSettings
