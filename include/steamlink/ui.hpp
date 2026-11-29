#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace steamlink {
// Render target: the console presents 1920x1080 BGRA buffers (the base PS4's
// native VideoOut mode; 720p was the bring-up size).
constexpr int ui_width = 1920, ui_height = 1080;
// The layout stays authored in a 1280x720 design space and every coordinate is
// scaled to the render target, so the menu scales with the buffer size instead
// of being rewritten per resolution.
constexpr int ui_design_width = 1280, ui_design_height = 720;
constexpr int ui_scale_x(int value) { return value * ui_width / ui_design_width; }
constexpr int ui_scale_y(int value) { return value * ui_height / ui_design_height; }
// ASCII alpha atlas (95 glyphs): 16x6 cells of 96x96, rendered at 1.5x like the
// background so glyph size tracks the design space. Small text and titles are
// sampled from the same atlas with a scale factor (0.5 = captions, 1.8 = the
// page title), so no second asset is needed.
constexpr int ui_font_cell = 96;
constexpr int ui_font_atlas_width = ui_font_cell * 16;
constexpr int ui_font_atlas_height = ui_font_cell * 6;

// Pages follow the Steam Link flow shown in the reference recording, adapted
// to the console's single landscape mode.
enum class UiPage {
    home,        // hero action + computer/controller/network status
    computers,   // discovery animation and the list of Steam PCs
    pairing,     // big PIN, instructions and pairing state
    settings,    // computer / streaming / audio cards + rows
    presets,     // 720p and 1080p quality profiles
    advanced,    // read-only list of the real streaming parameters
    help,        // connection and controller help
    connecting,  // "Connecting to your computer..." with real stages
    streaming,   // live video (plus the local overlay)
    message,     // friendly notice
    about,       // package build details and project credits
};
class UiNavigationRepeat {
public:
    std::uint32_t update(std::uint32_t pressed, std::uint32_t held,
                         std::uint8_t stick_x, std::uint8_t stick_y,
                         bool enabled, std::uint64_t now_us);

private:
    std::uint32_t direction_ = 0;
    std::uint64_t repeat_at_us_ = 0;
};

enum class UiAction {
    none,
    rescan,        // start discovery again
    pair,          // begin pairing with the selected host
    pair_cancel,
    pair_resend,
    play,          // start the streaming session
    play_cancel,
    play_retry,
    host_next,     // cycle the discovered host (Square)
    host_favorite,
    host_rename,
    host_select,   // pick the focused host in the computers page
    stream_end,    // overlay: leave the session locally
    recover_picture,
    stream_reconnect,
    overlay_audio_toggle,
    guide_pulse,   // overlay: open the Steam interface on the PC
    net_test,      // measure the LAN round trip to the selected host
    big_picture_toggle,
    touchpad_mouse_cycle,
    touchpad_slower,
    touchpad_faster,
    video_preset_changed,
    cursor_size_toggle,
    audio_toggle,  // enable/disable the Raw PCM audio negotiation
};
enum class PairStatus { idle, waiting, in_progress, success, failed, timeout };
enum class NetTestState { idle, running, good, limited, bad };
enum class PictureRecovery { idle, requesting, restarting, recovered, reconnect };

enum class VideoPreset : unsigned { wifi_720p, full_1080p, wifi_1080p };

struct VideoProfile {
    const char* name;
    unsigned width, height, bitrate_kbps;
};

constexpr VideoProfile video_profile(VideoPreset preset) {
    switch (preset) {
    case VideoPreset::wifi_720p: return {"720p Wi-Fi", 1280, 720, 8000};
    case VideoPreset::wifi_1080p: return {"1080p Wi-Fi", 1920, 1080, 15000};
    default: return {"1080p Full", 1920, 1080, 30000};
    }
}

struct PcPreferences {
    bool start_in_big_picture = true, small_cursor = false;
    unsigned touchpad_mouse = 45;
    VideoPreset video_preset = VideoPreset::full_1080p;
};

struct UiHostEntry {
    std::string hostname;
    std::string address;
    bool streaming = false;
    bool paired = false;
    bool online = true, favorite = false;
    unsigned discovery_index = 0;
    std::string alias = {};
    std::string saved_address = {};
};
struct UiState {
    UiPage page = UiPage::home;
    unsigned focus = 0;
    // Animation phase; the main loop advances it only while the visible page
    // animates (discovery, connecting), so the menu does not redraw when idle.
    unsigned tick = 0;
    // Discovery (NativeDiscovery).
    bool searching = true;
    bool host_found = false;
    bool streaming_advertised = false;
    bool controller_connected = false;
    unsigned queries = 0;
    int diagnostic_result = -1;
    std::string hostname;
    std::string address;
    unsigned host_count = 0;
    unsigned selected_host = 0;
    std::string host_slot, host_alias, preferred_pc_name;
    std::string target = "255.255.255.255";
    std::uint16_t host_port = 0;
    // Computers page entries, including saved PCs absent from discovery.
    std::vector<UiHostEntry> hosts;
    // Pairing (NativePairing).
    std::string pin;
    PairStatus pair_status = PairStatus::idle;
    std::string pair_detail;
    bool paired = false;
    // Session (NativeStreaming).
    bool stream_pending = false;
    bool session_ready = false;
    bool media_ready = false;
    bool video_started = false;
    std::string stream_detail;
    // Live session stats (heartbeat).
    unsigned stream_fps = 0;
    unsigned input_latency_ms = 0;
    unsigned present_latency_ms = 0;
    unsigned video_queue = 0;
    unsigned video_width = 0, video_height = 0;
    std::uint64_t picture_age_ms = 0;
    std::uint64_t video_gaps = 0, media_queue_drops = 0;
    unsigned picture_recoveries = 0, decoder_restarts = 0;
    PictureRecovery picture_recovery = PictureRecovery::idle;
    // Audio status and settings.
    bool audio_enabled = true;
    VideoPreset video_preset = VideoPreset::full_1080p;
    bool start_in_big_picture = true;
    unsigned touchpad_mouse = 45; // Percent, zero disables mouse gestures
    bool small_cursor = false;
    bool audio_active = false;
    unsigned audio_fifo_ms = 0;
    unsigned audio_underflows = 0;
    std::uint64_t audio_packets = 0;
    // LAN round-trip test.
    NetTestState net_test = NetTestState::idle;
    unsigned net_test_ms = 0;
    // Local overlay over the live video.
    bool stream_overlay = false;
    bool mute_overlay_audio = true;
    unsigned overlay_focus = 0;
    // Friendly notice shown on the home screen (never a raw error).
    std::string notice;
    bool notice_bad = false;
    // Message page.
    std::string message_title;
    std::string message_body;
    bool stream_retry_available = false;
};
struct UiAssets {
    std::vector<std::uint8_t> background;
    std::vector<std::uint8_t> font;
};
// Keep the highlighted PC (or the side action) during discovery updates.
void ui_refresh_computers(UiState& state, std::vector<UiHostEntry> hosts);
// Button mask matches OrbisPadButton. Caller passes newly pressed edges only.
UiAction ui_input(UiState& state, std::uint32_t pressed);
bool ui_assets_valid(const UiAssets& assets);
// True when every field the renderer reads is unchanged. The console menu
// only re-renders and flips on a change, so the shown buffer stays stable.
bool ui_state_equal(const UiState& a, const UiState& b);
bool ui_render(std::uint32_t* pixels, std::size_t count, const UiAssets& assets, const UiState& state);
// Streaming overlay drawn on top of a converted video frame (BGRA device
// space). The picture outside the panels remains visible.
struct UiOverlayRegion { int x, y, width, height; };
inline constexpr UiOverlayRegion ui_overlay_regions[] = {
    {64, 170, 512, 370}, // stream statistics
    {608, 118, 608, 484}, // controls and button hints
};
void ui_render_overlay(std::uint32_t* pixels, std::size_t count, const UiAssets& assets, const UiState& state);
// One-line friendly description of the current session stage (connecting page
// and overlay stats), derived from the real negotiation state.
std::string ui_stage_text(const UiState& state);
} // namespace steamlink
