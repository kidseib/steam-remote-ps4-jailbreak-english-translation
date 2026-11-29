#pragma once
#include "steamlink/connection.hpp"
#include "steamlink/audio_fifo.hpp"
#include "steamlink/control_window.hpp"
#include "steamlink/pairing.hpp"
#include "steamlink/stream_session.hpp"
#include "steamlink/ui.hpp"
#include "steamlink/touchpad.hpp"
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>
#include <orbis/libkernel.h>

// Owns the streaming-session negotiation with a paired host: sends the type-5
// streaming request (device_token = SymEnc(device_id, persistent key)),
// answers proof requests with SymEnc(challenge, persistent key) and decrypts
// the session key from the type-6 response with the persistent key
// (CServerManager::BSaveEncryptedSessionKey). The request is resent every 3s
// while the host reports in-progress.
class NativeStreaming {
public:
    // Display-side controller snapshot forwarded to the host as a virtual
    // DualShock 4 over the Remote HID channel.
    using PadState = steamlink::StreamPadState;
    bool start(FILE* log, steamlink::UiState& state, const std::string& host, std::uint16_t port,
               const steamlink::Bytes& persistent_key, std::uint64_t device_id,
               std::uint64_t host_client_id, std::uint32_t request_id, std::uint64_t seed,
               int reuse_socket = -1);
    void stop(bool drain_audio = true);
    void tick(FILE* log, steamlink::UiState& state);
    bool running() const { return socket_ >= 0; }
    bool ready() const { return ready_; }
    bool media_ready() const { return media_negotiation_complete_; }
    // Host-requested key rotation (proof update_secret): the new key is
    // SHA256 of the encrypted proof response; the caller persists it.
    bool take_rotated_key(steamlink::Bytes& key);
    bool take_unauthorized() { const bool value = unauthorized_; unauthorized_ = false; return value; }
    const steamlink::Bytes& session_key() const { return session_key_; }
    std::uint32_t stream_port() const { return stream_port_; }
    // Video frames are converted straight into the display's registered
    // buffers (no per-frame copy). The display hands over its slots once.
    void attach_display_slots(std::uint32_t* const* slots, unsigned count);
    // Latest converted frame waiting to be flipped, or false when none is
    // ready. The caller submits the flip asynchronously and releases the slot
    // when the flip lands on screen.
    bool take_video_slot(unsigned& slot);
    void release_video_slot(unsigned slot);
    // A flip whose SubmitFlip was rejected: the frame is dropped and the slot
    // goes back to the converter (the previous picture stays on screen).
    void drop_video_slot(unsigned slot);
    // Number of frames published by the video pipeline (heartbeat/debug).
    std::uint64_t frames_published() const { return __atomic_load_n(&video_frame_serial_, __ATOMIC_RELAXED); }
    // Access units waiting for the decoder (overlay stats).
    unsigned video_queue_depth() const {
        return unsigned(__atomic_load_n(&video_au_write_, __ATOMIC_ACQUIRE) -
            __atomic_load_n(&video_au_read_, __ATOMIC_RELAXED));
    }
    // Publish -> flip-submit age of presented frames, in microseconds. This is
    // the video-side latency the client adds on top of the network.
    std::uint64_t video_present_age_average() const {
        return video_present_age_count_ ? video_present_age_total_ / video_present_age_count_ : 0;
    }
    std::uint64_t video_present_age_maximum() const { return video_present_age_max_; }
    // Pad change -> HID report sent latency, in microseconds (main thread).
    std::uint64_t input_latency_average() const {
        return hid_input_latency_samples_ ? hid_input_latency_total_ / hid_input_latency_samples_ : 0;
    }
    std::uint64_t input_latency_maximum() const { return hid_input_latency_max_; }
    // Reliable control channel health (heartbeat/debug): the host confirms
    // control packets with cumulative ACKs and asks for the missing ones with
    // NACKs; the client resends from the window and rebuilds the connection
    // when the host stops confirming anything.
    std::uint64_t control_acks() const { return control_acks_received_; }
    std::uint64_t control_nacks() const { return control_nacks_received_; }
    std::uint64_t control_retransmits() const { return control_retransmits_; }
    std::uint64_t control_reconnects() const { return control_reconnects_; }
    unsigned control_in_flight() const { return control_window_.in_flight(); }
    // Local pad snapshot, forwarded to the host (Remote HID). Safe to call
    // every frame; reports are only sent when the state changes.
    void set_pad_state(const PadState& pad);
    void update_mouse(FILE* log, const steamlink::TouchpadMotion& motion, bool enabled, std::uint64_t now);
    const steamlink::StreamCursor& cursor() const { return cursor_; }
    // Overlay "Back to Steam": asserts Guide on the next few reports so the
    // host opens its Steam interface without a physical PS press.
    void request_picture_recovery() { picture_recovery_requested_ = true; }
    void request_guide_pulse() { pad_guide_pulse_ = 3; }
    // Console user that owns the audio output port (sceAudioOutOpen).
    void set_audio_user(int user) { audio_user_ = user; }
    // Requested audio codec (1 = Raw PCM, 0 = disabled); only used when the
    // host advertised it during negotiation.
    void set_audio_codec(std::uint32_t codec) { audio_requested_codec_ = codec; }
    void set_audio_muted(bool muted) { __atomic_store_n(&audio_muted_, muted, __ATOMIC_RELEASE); }
    // True once the host ended the stream (StopVideoData/StopAudioData without
    // a restart, or the media connection went silent). The caller returns to
    // the menu and may keep the pairing.
    bool take_remote_ended() {
        const bool value = remote_ended_;
        remote_ended_ = false;
        return value;
    }
    bool remote_disconnected() const { return remote_disconnected_; }
    const std::string& remote_end_detail() const { return remote_end_detail_; }
    // ---- Audio (Raw PCM -> sceAudioOut) ----
    // Audio is only usable with both a device handle and the thread that
    // drains the FIFO; the physical run reported audio active with a failed
    // thread, which showed "PCM ativo" while nothing was playing.
    bool audio_active() const { return audio_handle_ >= 0 && audio_thread_running_; }
    bool audio_started() const { return audio_output_started_; }
    std::uint32_t audio_sample_rate() const { return audio_sample_rate_; }
    std::uint32_t audio_channels() const { return audio_channels_; }
    std::uint64_t audio_packets() const { return audio_packets_; }
    std::uint64_t audio_underflows() const { return audio_fifo_.underflows(); }
    std::uint64_t audio_overruns() const { return audio_fifo_.overruns(); }
    std::uint64_t audio_gaps() const { return audio_gaps_; }
    unsigned audio_fifo_ms() const { return audio_fifo_.milliseconds(); }
    bool video_started() const { return video_channel_ != 0; }

private:
    bool send_request(FILE* log, steamlink::UiState& state);
    bool send_media_packet(const steamlink::Bytes& packet);
    // Builds a reliable control message, keeps it in the outgoing window and
    // sends it. Returns false when the window is full or the send failed; the
    // caller keeps the pending work for the next tick.
    bool send_control_packet(steamlink::StreamControl id, const steamlink::Bytes& body, FILE* log);
    // Resends the oldest unacknowledged control packet after the timeout and
    // rebuilds the media connection when the host stops confirming anything.
    void control_retransmit_tick(FILE* log, steamlink::UiState& state, std::uint64_t now);
    void request_media_reconnect(FILE* log, const char* reason);
    bool start_media_receiver(FILE* log);
    void stop_media_receiver();
    int receive_media_packet(std::uint8_t* destination, std::size_t capacity);
    static void* media_receiver_entry(void* context);
    void media_receiver_loop();
    void media_tick(FILE* log, steamlink::UiState& state);
    void update_picture_recovery(FILE* log, steamlink::UiState& state, std::uint64_t now);
    void send_gamepad_messages(FILE* log, std::uint64_t now);
    void send_remote_hid_messages(FILE* log, std::uint64_t now);
    void queue_raw_video_fragment(std::uint8_t type, std::uint16_t fragment,
                                  std::uint16_t sequence, const std::uint8_t* data,
                                  std::size_t size, FILE* log, std::uint64_t now);
    void drain_raw_video_fragments(FILE* log, std::uint64_t now);
    void recover_video_fragments(FILE* log, const char* reason);
    void finish_raw_video_message(FILE* log);
    // ---- Audio reassembly and output (Raw PCM) ----
    void queue_audio_fragment(std::uint8_t type, std::uint16_t fragment,
                              std::uint16_t sequence, const std::uint8_t* data,
                              std::size_t size, FILE* log);
    void drain_audio_fragments(FILE* log);
    void finish_audio_message(FILE* log);
    bool start_audio_output(FILE* log);
    void stop_audio_output(bool drain = true);
    static void* audio_thread_entry(void* context);
    void audio_thread_loop();
    void push_audio_pcm(const std::uint8_t* data, std::size_t bytes, FILE* log);
    void reset_audio_fifo();
    // Conversion targets: the display's registered BGRA buffers. A slot
    // moves free -> converting (video thread) -> ready -> flipping (main
    // thread) -> displayed -> free. Conversion and flip only ever touch
    // slots they own, so no lock is needed around the pixel writes.
    enum DisplaySlotState : unsigned {
        slot_free = 0,
        slot_converting = 1,
        slot_ready = 2,
        slot_flipping = 3,
        slot_displayed = 4,
        slot_count_invalid = 0xFFFFFFFFu,
    };
    static constexpr unsigned display_slot_max_ = 6;
    std::uint32_t* display_slots_[display_slot_max_]{};
    unsigned display_slot_count_ = 0;
    volatile unsigned display_slot_state_[display_slot_max_]{};
    volatile unsigned display_ready_slot_ = slot_count_invalid;
    unsigned display_shown_slot_ = slot_count_invalid;
    std::uint64_t video_present_skipped_ = 0;
    unsigned acquire_display_slot();
    void publish_display_slot(unsigned slot);
    void convert_video_frame(const std::uint8_t* luma, std::size_t stride,
                             std::size_t chroma_offset, std::uint32_t* destination);
    // H.264 pipeline: completed access units are handed to a dedicated thread
    // that decodes with the console hardware decoder and converts the newest
    // frame into the display's buffers.
    bool start_video_decoder(FILE* log);
    void stop_video_decoder();
    static void* video_thread_entry(void* context);
    void video_thread_loop();
    // Second video worker: converts the previous decoded frame while the
    // hardware decoder already works on the next access unit.
    static void* video_convert_thread_entry(void* context);
    void video_convert_thread_loop();
    void submit_video_message(const std::uint8_t* data, std::size_t size, FILE* log);
    void finish(steamlink::UiState& state, const std::string& detail);

    FILE* log_ = nullptr;
    int socket_ = -1;
    int media_socket_ = -1;
    struct MediaDatagram {
        std::uint16_t size = 0;
        std::uint8_t data[1536]{};
    };
    static constexpr std::uint32_t media_queue_capacity_ = 4096;
    std::vector<MediaDatagram> media_queue_;
    volatile std::uint32_t media_queue_read_ = 0;
    volatile std::uint32_t media_queue_write_ = 0;
    volatile std::uint64_t media_queue_drops_ = 0;
    std::uint64_t media_queue_drops_reported_ = 0;
    volatile bool media_receiver_stop_ = false;
    bool media_receiver_running_ = false;
    OrbisPthread media_receiver_thread_{};
    std::string host_;
    std::uint16_t port_ = 0;
    std::uint64_t client_id_ = 0x505300010000ull;
    std::uint64_t host_client_id_ = 0;
    std::uint64_t instance_ = 0;
    std::uint32_t request_id_ = 0;
    std::uint8_t media_connection_id_ = 0;
    std::uint8_t media_server_connection_id_ = 0;
    steamlink::Bytes persistent_key_;
    steamlink::Bytes device_token_;
    steamlink::Bytes session_key_;
    std::uint32_t stream_port_ = 0;
    std::uint32_t stream_transport_ = 0;
    std::uint64_t last_send_ = 0;
    steamlink::ConnectDeadline connect_deadline_;
    std::uint64_t last_media_send_ = 0;
    std::uint64_t last_keep_alive_ = 0;
    std::uint64_t media_send_counter_ = 0;
    std::uint64_t media_recv_counter_ = 0;
    // Outgoing reliable-control window: the host consumes control messages in
    // strict sequence order and answers with cumulative ACKs (type 7) and
    // NACKs (type 8). Without the window a single lost datagram stalled the
    // channel forever and the virtual controller died mid-session.
    steamlink::ControlWindow control_window_;
    std::uint64_t control_retransmit_last_us_ = 0;
    std::uint64_t control_acks_received_ = 0;
    std::uint64_t control_nacks_received_ = 0;
    std::uint64_t control_retransmits_ = 0;
    std::uint64_t control_reconnects_ = 0;
    std::uint64_t control_last_reconnect_us_ = 0;
    bool media_reconnect_requested_ = false;
    std::uint16_t media_data_sequence_ = 0;
    // Client -> host sequence for loss reports on the video data channel.
    std::uint16_t media_video_sequence_ = 0;
    std::uint32_t video_channel_ = 0;
    std::uint32_t video_codec_ = 0;
    std::uint32_t video_width_ = 0;
    std::uint32_t video_height_ = 0;
    // ---- Audio state (Raw PCM 48 kHz stereo -> sceAudioOut) ----
    int audio_user_ = -1;
    int audio_user_used_ = -1;
    int audio_handle_ = -1;
    unsigned audio_open_attempts_ = 0;
    std::uint64_t audio_last_open_attempt_us_ = 0;
    std::uint32_t audio_requested_codec_ = 1;
    std::uint32_t audio_channel_ = 0;
    std::uint32_t audio_codec_ = 0;
    std::uint32_t audio_sample_rate_ = 0;
    std::uint32_t audio_channels_ = 0;
    bool audio_output_started_ = false;
    bool audio_primed_ = false;
    std::vector<std::uint8_t> raw_audio_message_;
    struct AudioFragment {
        std::uint8_t type = 0;
        std::uint16_t fragment = 0;
        std::uint16_t sequence = 0;
        std::vector<std::uint8_t> payload;
    };
    std::vector<AudioFragment> audio_pending_fragments_;
    bool audio_message_active_ = false;
    std::uint16_t audio_message_fragments_ = 0;
    std::uint16_t audio_message_next_sequence_ = 0;
    std::uint16_t audio_message_last_sequence_ = 0;
    // Bounded S16 stereo FIFO. The producer (media thread) drops the oldest
    // frames on overrun so audio stays live; the consumer (audio thread) emits
    // silence on underflow so the output device clock never stalls. The FIFO
    // itself lives in steamlink/audio_fifo.hpp and is unit-tested on the host.
    static constexpr unsigned audio_fifo_frames_ = 4096;   // ~85 ms, power of two
    static constexpr unsigned audio_block_frames_ = 256;   // 5.3 ms per block
    static constexpr unsigned audio_prebuffer_frames_ = 960; // ~20 ms startup
    // Latency policy: the FIFO is a shock absorber, not a jukebox. When the host
    // bursts (its first PCM packet carried ~98 ms of audio at once) the consumer
    // trims back to the target, so the sound stays in sync with the picture
    // instead of sitting ~60 ms behind it for the whole session.
    static constexpr unsigned audio_latency_target_frames_ = 1024;  // ~21 ms
    static constexpr unsigned audio_latency_ceiling_frames_ = 1536; // ~32 ms
    steamlink::AudioFifo audio_fifo_{audio_fifo_frames_};
    volatile bool audio_thread_stop_ = false;
    bool audio_muted_ = false;
    bool audio_thread_running_ = false;
    OrbisPthread audio_thread_{};
    std::uint64_t audio_packets_ = 0;
    std::uint64_t audio_bytes_ = 0;
    std::uint64_t audio_blocks_ = 0;
    std::uint64_t audio_gaps_ = 0;
    std::uint64_t audio_latency_trims_ = 0;
    std::uint64_t audio_trimmed_frames_ = 0;
    std::uint64_t audio_last_log_us_ = 0;
    // Remote-end detection: StopVideoData starts a grace period because the
    // host also stops/starts video when the user changes games.
    bool remote_ended_ = false, remote_disconnected_ = false;
    std::string remote_end_detail_;
    std::uint64_t video_stop_us_ = 0;
    std::uint64_t media_last_rx_us_ = 0;
    std::uint64_t media_first_rx_us_ = 0;
    std::size_t raw_video_offset_ = 0;
    bool raw_video_synced_ = true;
    std::uint64_t video_packet_gaps_ = 0;
    std::vector<std::uint8_t> raw_video_;
    std::vector<std::uint8_t> raw_video_message_;
    struct VideoFragment {
        std::uint8_t type = 0;
        std::uint16_t fragment = 0;
        std::uint16_t sequence = 0;
        std::vector<std::uint8_t> payload;
    };
    std::vector<VideoFragment> video_pending_fragments_;
    // Destination scale maps used only when the streamed size differs from the
    // display size (a 1080p stream into the 1080p buffer needs none).
    std::vector<std::uint16_t> video_scale_x_;
    std::vector<std::uint16_t> video_scale_y_;
    // Access-unit queue between the main thread (fragment reassembly) and the
    // decoder thread. A lost access unit breaks the H.264 reference chain, so
    // the consumer discards queued units up to the newest keyframe whenever
    // the chain breaks; the producer never rewrites the ring. Backlog alone is
    // NOT a chain break: the decoder keeps decoding sequentially and only
    // skips presentation while it catches up (the Moonlight PS4 client proved
    // that policy sustains 1080p60 on this hardware).
    static constexpr unsigned video_au_slots_ = 8;
    std::vector<std::uint8_t> video_au_[video_au_slots_];
    bool video_au_keyframe_[video_au_slots_]{};
    std::size_t video_au_size_[video_au_slots_]{};
    unsigned video_au_frame_id_[video_au_slots_]{};
    unsigned video_au_timestamp_[video_au_slots_]{};
    volatile unsigned video_au_write_ = 0;
    volatile unsigned video_au_read_ = 0;
    volatile bool video_thread_stop_ = false;
    bool video_thread_running_ = false;
    bool video_thread_exited_ = true;
    OrbisPthread video_thread_{};
    std::uint64_t video_au_submitted_ = 0;
    std::uint64_t video_au_decoded_ = 0;
    std::uint64_t video_au_dropped_ = 0;
    std::uint64_t video_au_skipped_ = 0;
    // Producer -> consumer loss notice (lost fragment, overflow or failed
    // decode). The video thread then discards queued units up to the newest
    // keyframe; video_host_notify asks the media thread to tell the host so it
    // emits a fresh keyframe (k_EStreamControlVideoOverflow).
    volatile bool video_resync_request_ = false;
    volatile bool video_host_notify_ = false;
    std::uint64_t video_resync_notify_us_ = 0;
    std::uint64_t video_resyncs_ = 0;
    std::uint64_t video_keyframes_ = 0;
    std::uint64_t video_overflow_events_ = 0;
    std::uint64_t video_data_lost_sent_ = 0;
    std::uint64_t video_data_lost_packets_sent_ = 0;
    std::uint64_t video_last_notify_us_ = 0;
    unsigned video_last_au_frame_id_ = 0;
    unsigned video_last_decoded_frame_id_ = 0;
    int video_last_decoded_frame_id_valid_ = 0;
    std::uint64_t video_decode_errors_ = 0;
    std::uint64_t video_decode_ready_ = 0;
    std::uint64_t video_decode_time_total_ = 0;
    std::uint64_t video_decode_time_max_ = 0;
    std::uint64_t video_decode_frames_ = 0;
    std::uint64_t video_convert_time_total_ = 0;
    std::uint64_t video_convert_time_max_ = 0;
    unsigned video_queue_high_ = 0;
    // Debug capture: extra frames are written to /data/steamlink-videoN.nv12
    // (+ .au) only when the /data/steamlink-video-dump.txt flag exists. The
    // automatic first-frame dump is gone: a ~1.4 MB synchronous write inside
    // the decode thread inflated the queue on the console.
    bool video_dump_enabled_ = false;
    unsigned video_dump_count_ = 0;
    // Artificial decode stall (flag file /data/steamlink-video-stall.txt,
    // "count delay_us"): reproduces the console's decoder warm-up on the
    // emulator to exercise the loss-recovery path.
    unsigned video_stall_remaining_ = 0;
    std::uint64_t video_stall_us_ = 0;
    bool video_decoder_ready_ = false;
    void* video_decoder_memory_ = nullptr;
    std::size_t video_decoder_memory_size_ = 0;
    std::size_t video_decoder_memory_offset_ = 0;
    // Compute queue for resource type 1; both the queue and its own direct
    // memory region live for as long as the decoder does.
    void* video_compute_queue_ = nullptr;
    void* video_compute_memory_ = nullptr;
    std::size_t video_compute_memory_size_ = 0;
    std::size_t video_compute_memory_offset_ = 0;
    void* video_cpu_memory_ = nullptr;
    std::size_t video_cpu_memory_size_ = 0;
    std::size_t video_cpu_memory_offset_ = 0;
    // Decoder framebuffers rotate like the Moonlight PS4 client
    // (depth + spare) so a framebuffer is never handed back to the decoder
    // while the CPU still reads it.
    static constexpr unsigned video_frame_buffer_count_ = 2;
    void* video_frame_buffer_memory_ = nullptr;
    std::size_t video_frame_buffer_memory_size_ = 0;
    std::size_t video_frame_buffer_memory_offset_ = 0;
    void* video_frame_buffers_[video_frame_buffer_count_]{};
    std::size_t video_frame_buffer_stride_ = 0;
    unsigned video_frame_buffer_index_ = 0;
    // Conversion worker: the decode thread hands the decoded frame over and
    // immediately starts the next access unit, so the ~10 ms hardware decode
    // and the ~6.7 ms CPU conversion overlap instead of serializing (together
    // they exceeded the 16.7 ms frame budget at 1080p60 and the backlog grew
    // to 24 frames, which is what the console tested as input delay).
    OrbisPthread video_convert_thread_{};
    bool video_convert_thread_running_ = false;
    bool video_convert_thread_exited_ = true;
    // Single-slot hand-off: 0 = idle, 1 = a decoded frame is ready to convert.
    volatile unsigned convert_job_state_ = 0;
    unsigned convert_job_frame_buffer_ = 0;
    const std::uint8_t* convert_job_luma_ = nullptr;
    std::size_t convert_job_stride_ = 0;
    std::size_t convert_job_chroma_offset_ = 0;
    // A decoder framebuffer stays busy until the worker finished reading it.
    volatile unsigned frame_buffer_busy_[video_frame_buffer_count_]{};
    // Presentation age: when the converter published each display slot.
    std::uint64_t video_slot_publish_us_[display_slot_max_]{};
    std::uint64_t video_present_age_total_ = 0;
    std::uint64_t video_present_age_max_ = 0;
    std::uint64_t video_present_age_count_ = 0;
    // The hardware decoder reads the bitstream from direct memory; with a
    // pipeline depth above 1 the worker may still parse after Decode returns,
    // so two staging buffers rotate.
    static constexpr unsigned video_au_staging_count_ = 2;
    static constexpr std::size_t video_au_staging_bytes_ = 4u * 1024 * 1024;
    void* video_au_staging_memory_ = nullptr;
    std::size_t video_au_staging_memory_size_ = 0;
    std::size_t video_au_staging_memory_offset_ = 0;
    void* video_au_staging_[video_au_staging_count_]{};
    unsigned video_au_staging_index_ = 0;
    std::uint16_t video_message_next_sequence_ = 0;    std::uint16_t video_message_last_sequence_ = 0;
    std::uint16_t video_message_fragments_ = 0;
    bool video_message_active_ = false;
    std::uint64_t video_fragment_progress_us_ = 0;
    bool video_frame_pending_ = false;
    std::uint64_t video_frames_received_ = 0;
    std::uint64_t video_frame_serial_ = 0;
    std::uint64_t last_picture_us_ = 0, video_started_us_ = 0;
    std::uint64_t recovery_requested_us_ = 0, decoder_stop_requested_us_ = 0;
    unsigned picture_recoveries_ = 0, decoder_restarts_ = 0;
    bool picture_recovery_requested_ = false, decoder_restarted_for_freeze_ = false;
    // Requested stream parameters (H.264 by default; Raw NV12 is the
    // documented fallback when the host or decoder rejects compressed video).
    // 1080p60 is the console's native mode; the decoder pool, display buffers
    // and UI all run at 1920x1080.
    std::uint32_t requested_video_width_ = 1920;
    std::uint32_t requested_video_height_ = 1080;
    std::uint32_t requested_video_bitrate_ = 30000;
    std::uint32_t requested_video_fps_ = 60;
    std::uint32_t requested_video_codec_ = 4;
    // The host only creates gamepads for slots reserved in the streaming
    // request; the client drives them with the legacy XInput-style messages
    // (60 attach, 61 events, 62 detach). Remote HID (106) stays implemented
    // and can be re-enabled with the /data/steamlink-pad-hid.txt marker.
    enum class PadTransport { legacy_gamepad, remote_hid };
    PadTransport pad_transport_ = PadTransport::legacy_gamepad;
    bool gamepad_attached_ = false;
    std::uint64_t gamepad_attached_us_ = 0;
    std::uint64_t gamepad_last_sync_us_ = 0;
    std::uint64_t gamepad_events_sent_ = 0;
    std::uint64_t gamepad_events_failed_ = 0;
    steamlink::GamepadInputs gamepad_last_{};
    bool gamepad_last_valid_ = false;
    // Remote HID (control message 106): the console's DualShock 4 is
    // announced to the host and its state streamed as raw DS4 reports.
    bool remote_hid_negotiated_ = false;
    bool remote_hid_list_sent_ = false;
    bool remote_hid_started_ = false;
    std::uint64_t remote_hid_list_us_ = 0;
    std::uint16_t remote_hid_report_timestamp_ = 0;
    PadState pad_state_{};
    steamlink::StreamCursor cursor_{};
    bool small_cursor_ = false;
    int mouse_dx_ = 0, mouse_dy_ = 0;
    int mouse_wheel_ = 0;
    unsigned pending_mouse_button_ = 0;
    std::uint64_t mouse_last_send_us_ = 0;
    std::uint32_t host_activity_ = 0;
    volatile std::uint32_t pad_revision_ = 0;
    std::uint32_t pad_revision_sent_ = 0;
    // State changes are re-sent on the next few ticks (the probe that the host
    // demonstrably accepted repeated each change several times).
    unsigned pad_repeat_remaining_ = 0;
    std::uint64_t pad_last_report_us_ = 0;
    // Input latency instrumentation: pad change -> report sent, plus the
    // report cadence (the console measured delay was caused by the main loop
    // blocking ~14 ms in the vsync wait, which capped reports at ~83 Hz).
    std::uint64_t pad_change_us_ = 0;
    bool pad_raw_ps_ = false;
    unsigned pad_guide_pulse_ = 0;
    steamlink::StreamPadState remote_hid_last_sent_{};
    bool remote_hid_last_sent_valid_ = false;
    std::uint64_t remote_hid_changes_ = 0;
    std::uint64_t remote_hid_interval_total_ = 0;
    std::uint64_t remote_hid_interval_count_ = 0;
    std::uint64_t remote_hid_last_us_ = 0;
    std::uint64_t hid_input_latency_total_ = 0;
    std::uint64_t hid_input_latency_max_ = 0;
    std::uint64_t hid_input_latency_samples_ = 0;
    std::uint64_t remote_hid_reports_sent_ = 0;
    std::uint64_t remote_hid_reports_failed_ = 0;
    // Host requests answered from the media tick (main thread) so every
    // send uses the same encryption counters.
    struct RemoteHidResponse {
        std::uint32_t request_id = 0;
        std::int32_t result = 1; // the host only proceeds on a non-zero result
        steamlink::Bytes data;   // feature report bytes / strings, may be empty
    };
    static constexpr unsigned remote_hid_response_slots_ = 16;
    RemoteHidResponse remote_hid_responses_[remote_hid_response_slots_]{};
    volatile unsigned remote_hid_response_head_ = 0;
    volatile unsigned remote_hid_response_tail_ = 0;
    // Device index the host assigned in DeviceStartInputReports (its requests
    // reference it and reports must carry it back). Reports only flow once the
    // host asked for them, and they carry the SDL generic-gamepad state padded
    // to the exact length the host requested (73 for the verified device).
    bool remote_hid_reports_active_ = false;
    unsigned remote_hid_device_index_ = 0;
    std::size_t remote_hid_report_length_ = 0;
    // Reports only leave the console when the built report changed or the
    // refresh expired: a real HID device is change-driven, and the reduced
    // traffic keeps the reliable channel far from the host's window limit.
    static constexpr std::uint64_t remote_hid_refresh_us = 100000ull; // 10 Hz
    steamlink::Bytes remote_hid_last_report_;
    std::uint64_t remote_hid_last_report_us_ = 0;
    unsigned sends_ = 0;
    unsigned media_sends_ = 0;
    unsigned media_replies_ = 0;
    unsigned media_ping_replies_ = 0;
    unsigned media_acks_ = 0;
    bool control_reply_logged_[160]{};
    bool media_connected_ = false;
    bool media_handshake_sent_ = false;
    bool media_server_handshake_ = false;
    bool media_auth_sent_ = false;
    bool media_auth_response_ = false;
    bool media_negotiation_seen_ = false;
    bool media_config_sent_ = false;
    bool media_negotiation_complete_ = false;
    // When the client sent NegotiationComplete (host clock, microseconds).
    // The Remote HID device list must not go out before the host is streaming.
    std::uint64_t media_negotiation_complete_us_ = 0;
    bool ready_ = false;
    bool rotated_ = false;
    bool unauthorized_ = false;
    steamlink::Bytes rotated_key_;
    steamlink::Rng rng_{0xA5EEDC0DEull};
};
