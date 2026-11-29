#pragma once
#include "steamlink/touchpad.hpp"
#include "steamlink/stream_session.hpp"
#include "steamlink/ui.hpp"
#include <cstdio>
#include <orbis/VideoOut.h>
#include <orbis/Pad.h>

// VideoOut presentation. Four extra BGRA buffers (video_buffer_count) are
// registered right after the two UI buffers so the streaming pipeline can
// convert straight into a display buffer and flip it without an intermediate
// copy (the old double-buffer path copied 3.7 MB per frame through the main
// thread and added a full frame of latency).
class Ps4Display {
public:
    static constexpr unsigned video_buffer_count = 4;
    bool initialize(FILE* log);
    bool present(const steamlink::UiState& state);
    std::uint32_t* video_buffer(unsigned index) const;
    // Draws the local streaming overlay on top of a converted video frame
    // (device space, after the NV12 conversion and before the flip).
    bool render_overlay(unsigned index, const steamlink::UiState& state);
    // Submits a flip for one of the video buffers and returns immediately: the
    // main loop must not block on vsync (that was ~14 ms per frame and it also
    // starved the controller polling). The buffer stays in flight until
    // take_completed_video_flip() reports it on screen.
    bool present_video_buffer(unsigned index);
    void render_cursor(unsigned index, int x, int y);
    // One video buffer whose flip completed, or -1 when none. Flips complete
    // in submission order, so the values come back in the order presented.
    int take_completed_video_flip();
    // Duration of the last completed blocking flip wait (UI path), in
    // microseconds.
    std::uint64_t last_flip_wait_us() const { return last_flip_wait_us_; }
    // UI frame timing (render, cache writeback, flip wait), microseconds. The
    // heartbeat prints them so a physical log shows where a redraw spends time.
    std::uint64_t last_render_us() const { return last_render_us_; }
    std::uint64_t last_writeback_us() const { return last_writeback_us_; }
    std::uint64_t last_flip_us() const { return last_flip_us_; }
    // Releases the VideoOut port and every direct-memory pool registered with
    // it. Called once from the ordered shutdown path in main().
    void shutdown();
    bool dump_frame(const char* path) const;
private:
    bool flip();
    bool flip_to(unsigned buffer_index);
    bool wait_flip(std::int64_t arg);
    // Ring of submitted video flips awaiting their flip status.
    static constexpr unsigned pending_flip_max_ = 8;
    unsigned pending_flip_slot_[pending_flip_max_]{};
    std::int64_t pending_flip_arg_[pending_flip_max_]{};
    unsigned pending_flip_head_ = 0;
    unsigned pending_flips_ = 0;
    int video_ = -1;
    FILE* log_ = nullptr;
    void* memory_ = nullptr;
    off_t offset_ = 0;
    std::size_t memory_size_ = 0;
    // UI scanout buffers. When wc_scanout_ is true they live in an uncached
    // (WC_GARLIC) allocation and the frame is rendered into staging_ first, so
    // the display always reads exactly what the CPU wrote; otherwise they are
    // slots of the cacheable pool and every flip is preceded by a writeback.
    bool wc_scanout_ = false;
    void* ui_memory_ = nullptr;
    off_t ui_memory_offset_ = 0;
    std::size_t ui_memory_size_ = 0;
    std::vector<std::uint32_t> staging_;
    bool overlay_cached_ = false;
    bool cached_overlay_muted_ = true;
    unsigned cached_overlay_focus_ = 0;
    steamlink::PictureRecovery cached_picture_recovery_ = steamlink::PictureRecovery::idle;
    std::uint64_t overlay_refresh_us_ = 0;
    std::uint32_t* buffers_[2]{};
    std::uint32_t* video_buffers_[video_buffer_count]{};
    unsigned index_ = 0;
    std::int64_t frame_ = 1;
    std::uint64_t last_flip_wait_us_ = 0;
    std::uint64_t last_render_us_ = 0;
    std::uint64_t last_writeback_us_ = 0;
    std::uint64_t last_flip_us_ = 0;
    steamlink::UiAssets assets_;
};

class Ps4Controller {
public:
    bool initialize(FILE* log);
    // Returns newly pressed UI edges; when `snapshot` is provided it also
    // receives the full state of the first connected pad (buttons, sticks and
    // analog triggers) for the Remote HID path.
    std::uint32_t poll(bool& connected, steamlink::StreamPadState* snapshot = nullptr,
                       steamlink::TouchContact* touch = nullptr);
    // Console user that owns the pad handles; sceAudioOutOpen needs the same
    // user id so the streamed audio plays on the signed-in account's port.
    int user_id() const { return user_; }
    int foreground_user_id() const { return foreground_; }
    // Closes every pad handle; called once from the ordered shutdown path.
    void shutdown();
private:
    static constexpr unsigned max_pads_ = 4;
    void open_for_user(int user, FILE* log);
    int handles_[max_pads_] = {-1, -1, -1, -1};
    std::uint32_t previous_[max_pads_]{};
    std::uint32_t reported_[max_pads_]{};
    unsigned read_failures_ = 0;
    std::uint64_t last_connected_ = 0;
    bool logged_first_input_ = false;
    int user_ = -1;
    int foreground_ = -1;
    FILE* log_ = nullptr;
};
