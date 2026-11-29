#include <algorithm>
#include "native_streaming.hpp"
#include "nv12_convert.hpp"
#include "steamlink/audio_fifo.hpp"
#include "steamlink/crypto.hpp"
#include "steamlink/discovery.hpp"
#include "steamlink/stream_session.hpp"
#include <cstring>
#include <cmath>
#include <tuple>
#include <netinet/in.h>
#include <sys/socket.h>
#include <orbis/AudioOut.h>
#include <orbis/Net.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#ifndef STEAMLINK_BUILD_VERSION
#define STEAMLINK_BUILD_VERSION "dev"
#endif

namespace {
constexpr std::uint64_t resend_interval_us = 3000000ull;
#if defined(__x86_64__) || defined(_M_X64)
// The decoder writes the NV12 framebuffer through the GPU. Before the CPU
// reads a cacheable (ONION) mapping, stale lines must be discarded; the
// Moonlight PS4 client does exactly this on its cacheable framebuffer alias.
void invalidate_cpu_range(const void* address, std::size_t bytes) {
    if (!address || !bytes) return;
    auto start = reinterpret_cast<std::uintptr_t>(address) & ~std::uintptr_t(63);
    const auto end = reinterpret_cast<std::uintptr_t>(address) + bytes;
    for (; start < end; start += 64) _mm_clflush(reinterpret_cast<const void*>(start));
    _mm_mfence();
}
#else
void invalidate_cpu_range(const void*, std::size_t) {}
#endif
}

// ---- H.264 hardware decoder (sceVideodec2) ---------------------------------
// Structures mirror the public decoder library used by games; the ABI sizes
// were cross-checked against the emulator HLE header (static asserts there).
// One decoder serves the whole session, so its state is file-static.
namespace {
struct Vdec2DecoderConfig {
    std::uint64_t thisSize;
    std::uint32_t resourceType;
    std::uint32_t codecType; // 1 = AVC
    std::uint32_t profile;
    std::uint32_t maxLevel;
    std::int32_t maxFrameWidth;
    std::int32_t maxFrameHeight;
    std::int32_t maxDpbFrameCount;
    std::uint32_t decodePipelineDepth;
    void* computeQueue;
    std::uint64_t cpuAffinityMask;
    std::int32_t cpuThreadPriority;
    bool optimizeProgressiveVideo;
    bool checkMemoryType;
    std::uint8_t reserved0;
    std::uint8_t reserved1;
    void* extraConfigInfo;
};
struct Vdec2DecoderMemory {
    std::uint64_t thisSize;
    std::uint64_t cpuMemorySize;
    void* cpuMemory;
    std::uint64_t gpuMemorySize;
    void* gpuMemory;
    std::uint64_t cpuGpuMemorySize;
    void* cpuGpuMemory;
    std::uint64_t maxFrameBufferSize;
    std::uint32_t frameBufferAlignment;
    std::uint32_t reserved0;
};
struct Vdec2InputData {
    std::uint64_t thisSize;
    void* auData;
    std::uint64_t auSize;
    std::uint64_t ptsData;
    std::uint64_t dtsData;
    std::uint64_t attachedData;
};
struct Vdec2FrameBuffer {
    std::uint64_t thisSize;
    void* frameBuffer;
    std::uint64_t frameBufferSize;
    bool isAccepted;
};
struct Vdec2OutputInfo {
    std::uint64_t thisSize;
    bool isValid;
    bool isErrorFrame;
    std::uint8_t pictureCount;
    std::uint32_t codecType;
    std::uint32_t frameWidth;
    std::uint32_t framePitch;
    std::uint32_t frameHeight;
    void* frameBuffer;
    std::uint64_t frameBufferSize;
    std::uint32_t frameFormat;
    std::uint32_t framePitchInBytes;
};
// The console validates decoderCfg->computeQueue and rejects a null queue with
// 0x811D0110, so resource type 1 needs a queue created by
// sceVideodec2AllocateComputeQueue over memory the caller maps itself.
struct Vdec2ComputeMemory {
    std::uint64_t thisSize;
    std::uint64_t cpuGpuMemorySize;
    void* cpuGpuMemory;
};
struct Vdec2ComputeConfig {
    std::uint64_t thisSize;
    std::uint16_t computePipeId;
    std::uint16_t computeQueueId;
    bool checkMemoryType;
    std::uint8_t reserved0;
    std::uint16_t reserved1;
};
static_assert(sizeof(Vdec2DecoderConfig) == 0x48, "videodec2 config ABI");
static_assert(sizeof(Vdec2DecoderMemory) == 0x48, "videodec2 memory ABI");
static_assert(sizeof(Vdec2InputData) == 0x30, "videodec2 input ABI");
static_assert(sizeof(Vdec2FrameBuffer) == 0x20, "videodec2 frame buffer ABI");
static_assert(sizeof(Vdec2OutputInfo) == 0x38, "videodec2 output ABI");
static_assert(sizeof(Vdec2ComputeMemory) == 0x18, "videodec2 compute memory ABI");
static_assert(sizeof(Vdec2ComputeConfig) == 0x10, "videodec2 compute config ABI");
// Statically allocated, oversized control blocks: the console library may
// expect larger structures than the documented fields, and zero padding keeps
// any extra write harmless. The log records every call so a fault points to
// the exact step.
struct VdecBlocks {
    alignas(64) std::uint8_t config[512];
    alignas(64) std::uint8_t memory[512];
    alignas(64) std::uint8_t input[512];
    alignas(64) std::uint8_t buffer[512];
    alignas(64) std::uint8_t output[512];
};
VdecBlocks g_video_blocks{};
void* g_video_decoder2 = nullptr;
// Documented decoder rejections used for automatic retries. Thread priority
// below 256 is rejected with 0x811D0208 and affinity masks outside the usable
// cores with 0x811D0207; a missing compute queue reports 0x811D0110 and a
// rejected pipeline depth 0x811D0206.
constexpr int vdec2_error_pipeline_depth = -2128805370;
constexpr int vdec2_error_compute_pipe = -2128805375;
constexpr int vdec2_error_compute_queue_id = -2128805374;
Vdec2DecoderConfig& block_config() { return *reinterpret_cast<Vdec2DecoderConfig*>(g_video_blocks.config); }
Vdec2DecoderMemory& block_memory() { return *reinterpret_cast<Vdec2DecoderMemory*>(g_video_blocks.memory); }
Vdec2InputData& block_input() { return *reinterpret_cast<Vdec2InputData*>(g_video_blocks.input); }
Vdec2FrameBuffer& block_buffer() { return *reinterpret_cast<Vdec2FrameBuffer*>(g_video_blocks.buffer); }
Vdec2OutputInfo& block_output() { return *reinterpret_cast<Vdec2OutputInfo*>(g_video_blocks.output); }
std::uint64_t g_video_decoder_serial = 0;
}
extern "C" {
int sceVideodec2QueryComputeMemoryInfo(Vdec2ComputeMemory*);
int sceVideodec2AllocateComputeQueue(const Vdec2ComputeConfig*, const Vdec2ComputeMemory*, void**);
int sceVideodec2ReleaseComputeQueue(void*);
int sceVideodec2QueryDecoderMemoryInfo(const Vdec2DecoderConfig*, Vdec2DecoderMemory*);
int sceVideodec2CreateDecoder(const Vdec2DecoderConfig*, const Vdec2DecoderMemory*, void**);
int sceVideodec2Decode(void*, const Vdec2InputData*, Vdec2FrameBuffer*, Vdec2OutputInfo*);
int sceVideodec2DeleteDecoder(void*);
}

bool NativeStreaming::start(FILE* log, steamlink::UiState& state, const std::string& host,
                            std::uint16_t port, const steamlink::Bytes& persistent_key,
                            std::uint64_t device_id, std::uint64_t host_client_id,
                            std::uint32_t request_id, std::uint64_t seed, int reuse_socket) {
    log_ = log;
    stop();
    if (persistent_key.size() != 32) {
        if (reuse_socket >= 0) sceNetSocketClose(reuse_socket);
        finish(state, "PC is not paired");
        return false;
    }
    persistent_key_ = persistent_key;
    small_cursor_ = state.small_cursor;
    const auto profile = steamlink::video_profile(state.video_preset);
    requested_video_width_ = profile.width;
    requested_video_height_ = profile.height;
    requested_video_bitrate_ = profile.bitrate_kbps;
    host_ = host;
    port_ = port ? port : steamlink::discovery_port;
    rng_ = steamlink::Rng(seed);
    instance_ = seed;
    host_client_id_ = host_client_id;
    // Official clients broadcast/identify with their device id.
    client_id_ = device_id;
    request_id_ = request_id ? request_id : rng_.next();
    device_token_ = steamlink::build_device_token(device_id, persistent_key_);
    if (device_token_.size() != 32) {
        finish(state, "Invalid device token");
        return false;
    }
    // Reuse the pairing socket so the host sees the same source address it
    // paired with (the official client keeps one socket for the whole flow).
    socket_ = reuse_socket;
    if (socket_ < 0)
        socket_ = sceNetSocket("steamlink-streaming", ORBIS_NET_AF_INET, ORBIS_NET_SOCK_DGRAM, 0);
    if (socket_ < 0) {
        if (log) std::fprintf(log, "streaming socket failed=%d\n", socket_);
        finish(state, "Could not open streaming socket");
        return false;
    }
    if (reuse_socket < 0) {
        int enabled = 1;
        if (sceNetSetsockopt(socket_, SOL_SOCKET, 0x1200, &enabled, sizeof(enabled)) < 0) {
            if (log) std::fprintf(log, "streaming nonblocking setup failed\n");
            finish(state, "Socket setup failed");
            return false;
        }
    }
    const auto now = sceKernelGetProcessTime();
    last_send_ = 0;
    connect_deadline_.reset(now);
    sends_ = 0;
    ready_ = false;
    unauthorized_ = false;
    media_connected_ = false;
    media_server_connection_id_ = 0;
    media_handshake_sent_ = false;
    media_server_handshake_ = false;
    media_auth_sent_ = false;
    media_auth_response_ = false;
    media_negotiation_seen_ = false;
    media_config_sent_ = false;
    media_negotiation_complete_ = false;
    media_send_counter_ = 0;
    media_recv_counter_ = 0;
    control_window_.reset(0);
    control_retransmit_last_us_ = 0;
    remote_hid_last_report_.clear();
    remote_hid_last_report_us_ = 0;
    video_channel_ = video_codec_ = video_width_ = video_height_ = 0;
    raw_video_.clear(); raw_video_message_.clear(); video_pending_fragments_.clear();
    raw_video_offset_ = 0; raw_video_synced_ = true;
    video_message_active_ = false;
    video_frame_pending_ = false; video_frames_received_ = 0;
    video_packet_gaps_ = 0;
    // Audio starts from a clean FIFO; the host assigns the channel when the
    // session negotiates (StartAudioData).
    stop_audio_output();
    audio_channel_ = audio_codec_ = 0;
    audio_sample_rate_ = 0;
    audio_channels_ = 0;
    audio_output_started_ = false;
    raw_audio_message_.clear();
    audio_pending_fragments_.clear();
    audio_message_active_ = false;
    audio_packets_ = audio_bytes_ = audio_blocks_ = 0;
    audio_gaps_ = 0;
    audio_last_log_us_ = 0;
    audio_open_attempts_ = 0;
    audio_last_open_attempt_us_ = 0;
    audio_user_used_ = -1;
    audio_fifo_.reset();
    remote_ended_ = remote_disconnected_ = false;
    remote_end_detail_.clear();
    video_stop_us_ = 0;
    media_last_rx_us_ = 0;
    media_first_rx_us_ = 0;
    stop_video_decoder();
    for (unsigned i = 0; i < display_slot_max_; ++i) {
        display_slot_state_[i] = i < display_slot_count_ ? slot_free : slot_count_invalid;
    }
    display_ready_slot_ = slot_count_invalid;
    display_shown_slot_ = slot_count_invalid;
    video_present_skipped_ = 0;
    picture_recoveries_ = decoder_restarts_ = 0;
    __atomic_store_n(&video_frame_serial_, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&last_picture_us_, 0, __ATOMIC_RELAXED);
    video_started_us_ = recovery_requested_us_ = decoder_stop_requested_us_ = 0;
    picture_recovery_requested_ = decoder_restarted_for_freeze_ = false;
    video_au_submitted_ = video_au_decoded_ = video_au_dropped_ = 0;
    video_decode_errors_ = video_decode_ready_ = 0;
    video_au_write_ = video_au_read_ = 0;
    video_au_skipped_ = 0;
    video_resync_request_ = false;
    video_host_notify_ = false;
    video_resyncs_ = video_keyframes_ = video_overflow_events_ = 0;
    video_last_notify_us_ = 0;
    video_queue_high_ = 0;
    remote_hid_negotiated_ = false;
    remote_hid_list_sent_ = false;
    remote_hid_started_ = false;
    remote_hid_list_us_ = 0;
    remote_hid_report_timestamp_ = 0;
    remote_hid_reports_sent_ = 0;
    remote_hid_reports_failed_ = 0;
    remote_hid_reports_active_ = false;
    remote_hid_device_index_ = 0;
    remote_hid_report_length_ = 0;
    media_negotiation_complete_us_ = 0;
    // Diagnostic switch: the pad is announced through Remote HID (106), the
    // path the real host demonstrably accepts (d-pad moved Big Picture in
    // probes). The legacy XInput-style path (60/61) stays implemented for
    // diagnostics but the current host rejects it in the Streaming state;
    // /data/steamlink-pad-legacy.txt selects it. The two never run together.
    pad_transport_ = PadTransport::remote_hid;
    if (FILE* marker = std::fopen("/data/steamlink-pad-legacy.txt", "r")) {
        std::fclose(marker);
        pad_transport_ = PadTransport::legacy_gamepad;
    }
    gamepad_attached_ = false;
    gamepad_attached_us_ = 0;
    gamepad_last_sync_us_ = 0;
    gamepad_events_sent_ = 0;
    gamepad_events_failed_ = 0;
    gamepad_last_ = {};
    gamepad_last_valid_ = false;
    pad_revision_ = 0;
    pad_revision_sent_ = 0;
    pad_repeat_remaining_ = 0;
    pad_last_report_us_ = 0;
    pad_change_us_ = 0;
    pad_raw_ps_ = false;
    pad_guide_pulse_ = 0;
    remote_hid_last_sent_ = {};
    remote_hid_last_sent_valid_ = false;
    remote_hid_changes_ = 0;
    remote_hid_interval_total_ = 0;
    remote_hid_interval_count_ = 0;
    remote_hid_last_us_ = 0;
    hid_input_latency_total_ = 0;
    hid_input_latency_max_ = 0;
    hid_input_latency_samples_ = 0;
    video_present_age_total_ = 0;
    video_present_age_max_ = 0;
    video_present_age_count_ = 0;
    remote_hid_response_head_ = remote_hid_response_tail_ = 0;
    session_key_.clear();
    stream_port_ = 0;
    state.stream_pending = true;
    state.session_ready = false;
    state.stream_detail = "Request sent to the PC";
    if (log) std::fprintf(log, "streaming started host=%s port=%u request_id=%u interface=%s host_id=%llu\n",
        host_.c_str(), unsigned(port_), request_id_, state.start_in_big_picture ? "Big Picture" : "Desktop",
        static_cast<unsigned long long>(host_client_id_));
    if (!send_request(log, state)) return false;
    ++sends_;
    last_send_ = now;
    return true;
}
bool NativeStreaming::send_request(FILE* log, steamlink::UiState& state) {
    steamlink::StreamingRequest request;
    request.request_id = request_id_;
    request.host_client_id = host_client_id_;
    request.device_version.clear(); // official request carries an empty string
    request.device_token = device_token_;
    request.stream_desktop = !state.start_in_big_picture;
    // Only the diagnostic legacy path needs its controller slot reserved.
    request.gamepad_count = pad_transport_ == PadTransport::legacy_gamepad ? 1 : 0;
    const auto body = steamlink::encode_streaming_request(request);
    if (body.empty()) {
        finish(state, "Invalid streaming request");
        return false;
    }
    const auto packet = steamlink::encode_packet(client_id_, 5, instance_, body);
    sockaddr_in target{};
    target.sin_len = sizeof(target);
    target.sin_family = ORBIS_NET_AF_INET;
    target.sin_port = sceNetHtons(port_);
    if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &target.sin_addr.s_addr) != 1) {
        finish(state, "Invalid PC address");
        return false;
    }
    const auto sent = sceNetSendto(socket_, packet.data(), packet.size(), 0,
        reinterpret_cast<OrbisNetSockaddr*>(&target), sizeof(target));
    if (sent != static_cast<int>(packet.size())) {
        if (log) std::fprintf(log, "streaming send failed=%d\n", sent);
        finish(state, "Could not send the request");
        return false;
    }
    if (log) std::fprintf(log, "streaming request sent bytes=%zu token=%zuB\n", packet.size(), device_token_.size());
    return true;
}
void NativeStreaming::tick(FILE* log, steamlink::UiState& state) {
    if (socket_ < 0) return;
    const auto now = sceKernelGetProcessTime();
    sockaddr_in expected{};
    if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &expected.sin_addr.s_addr) != 1) {
        finish(state, "Invalid PC address");
        return;
    }
    static unsigned char buffer[65536];
    for (unsigned i = 0; i < 16; ++i) {
        sockaddr_in source{};
        OrbisNetSocklen_t length = sizeof(source);
        const auto count = sceNetRecvfrom(socket_, buffer, sizeof(buffer), 0,
            reinterpret_cast<OrbisNetSockaddr*>(&source), &length);
        if (count < 0) break;
        if (source.sin_addr.s_addr != expected.sin_addr.s_addr) continue;
        steamlink::Packet packet;
        std::string error;
        const steamlink::Bytes bytes(buffer, buffer + count);
        if (!steamlink::decode_packet(bytes, packet, error)) continue;
        if (log) std::fprintf(log, "streaming reply type=%u bytes=%d\n", packet.header.message_type, count);
        if (packet.header.message_type == 6) {
            if (ready_) continue;
            steamlink::StreamingResponse response;
            if (!steamlink::decode_streaming_response(packet.body, response, error)) {
                if (log) std::fprintf(log, "streaming response decode failed: %s\n", error.c_str());
                continue;
            }
            if (log) std::fprintf(log, "streaming result=%u (%s) port=%u session_key=%zuB transport=%u\n",
                response.result, steamlink::streaming_result_name(response.result).c_str(),
                response.port, response.encrypted_session_key.size(), response.transport);
            if (response.result == 0) {
                if (!steamlink::steam_symmetric_decrypt(response.encrypted_session_key, persistent_key_,
                        session_key_)) {
                    if (log) std::fprintf(log, "streaming session key decrypt failed (%zuB)\n",
                        response.encrypted_session_key.size());
                    finish(state, "Could not decrypt session key");
                    return;
                }
                stream_port_ = response.port;
                stream_transport_ = response.transport;
                ready_ = true;
                connect_deadline_.advance(steamlink::ConnectStage::media, now);
                state.session_ready = true;
                state.stream_detail = "Port " + std::to_string(stream_port_) + " transport " +
                    (stream_transport_ == 4 ? std::string("SDR") : std::string("UDP"));
                if (log) std::fprintf(log, "streaming session key ready (%zuB) port=%u transport=%u\n",
                    session_key_.size(), stream_port_, stream_transport_);
                continue;
            }
            if (response.result == 5) {
                state.stream_detail = "The PC is preparing the stream";
                continue;
            }
            if (response.result == 1) unauthorized_ = true;
            finish(state, steamlink::streaming_result_name(response.result));
            return;
        }
        if (packet.header.message_type == 13) {
            steamlink::StreamingProgress progress;
            if (steamlink::decode_streaming_progress(packet.body, progress, error)) {
                const int percent = static_cast<int>(progress.progress * 100.0f + 0.5f);
                state.stream_detail = "The PC is preparing the stream (" + std::to_string(percent) + "%)";
            }
            continue;
        }
        if (packet.header.message_type == 7) {
            steamlink::ProofRequest proof;
            if (!steamlink::decode_proof_request(packet.body, proof, error)) continue;
            const auto reply = steamlink::proof_response(proof.challenge, persistent_key_);
            if (reply.empty()) continue;
            bool rotated = false;
            if (proof.update_secret) {
                rotated_key_ = steamlink::sha256(reply);
                rotated_ = rotated_key_.size() == 32;
                rotated = rotated_;
            }
            const auto body = steamlink::encode_proof_response(proof.request_id, reply, rotated);
            const auto packet_out = steamlink::encode_packet(client_id_, 8, instance_, body);
            sockaddr_in target{};
            target.sin_len = sizeof(target);
            target.sin_family = ORBIS_NET_AF_INET;
            target.sin_port = sceNetHtons(port_);
            if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &target.sin_addr.s_addr) == 1)
                sceNetSendto(socket_, packet_out.data(), packet_out.size(), 0,
                    reinterpret_cast<OrbisNetSockaddr*>(&target), sizeof(target));
            if (log) std::fprintf(log, "streaming proof answered request_id=%u update_secret=%d rotated=%d\n",
                proof.request_id, proof.update_secret ? 1 : 0, rotated ? 1 : 0);
            continue;
        }
    }
    if (ready_) {
        media_tick(log, state);
        if (!running()) return;
        const auto progress_time = sceKernelGetProcessTime();
        if (media_negotiation_complete_)
            connect_deadline_.advance(steamlink::ConnectStage::picture, progress_time);
        if (frames_published())
            connect_deadline_.advance(steamlink::ConnectStage::playing, progress_time);
    }
    if (const auto* failure = connect_deadline_.failure(sceKernelGetProcessTime())) {
        finish(state, failure);
        return;
    }
    if (!ready_ && now - last_send_ >= resend_interval_us) {
        if (!send_request(log, state)) return;
        ++sends_;
        last_send_ = now;
        if (log) std::fprintf(log, "streaming auto resend count=%u\n", sends_);
    }
}

void NativeStreaming::media_tick(FILE* log, steamlink::UiState& state) {
    if (stream_transport_ == 4) {
        // CStreamClient::BConnect(4) constructs CStreamTransportSDR rather
        // than CStreamTransportUDP. An IP/port datagram cannot initiate SDR.
        finish(state, "Steam requested Internet relay streaming. This app requires a local network connection.");
        return;
    }
    if (stream_transport_ != 1) {
        finish(state, "Steam requested an unsupported media transport.");
        return;
    }
    if (media_reconnect_requested_) {
        state.picture_recovery = steamlink::PictureRecovery::restarting;
        if (connect_deadline_.stage() == steamlink::ConnectStage::playing)
            connect_deadline_.reset(sceKernelGetProcessTime(), steamlink::ConnectStage::media);
        media_first_rx_us_ = media_last_rx_us_ = 0;
        // Rebuild the media connection from scratch (new connection id,
        // handshake, encryption counters and control window). This is the
        // recovery that used to require closing and reopening the application.
        media_reconnect_requested_ = false;
        cursor_ = {};
        mouse_dx_ = mouse_dy_ = 0;
        host_activity_ = 0;
        stop_media_receiver();
        if (media_socket_ >= 0) sceNetSocketClose(media_socket_);
        media_socket_ = -1;
        if (log) std::fprintf(log, "media reconnect: connection dropped, rebuilding\n");
    }
    if (media_socket_ < 0) {
        media_socket_ = sceNetSocket("steamlink-media", ORBIS_NET_AF_INET, ORBIS_NET_SOCK_DGRAM, 0);
        if (media_socket_ < 0) {
            if (log) std::fprintf(log, "media socket failed=%d\n", media_socket_);
            return;
        }
        int enabled = 1;
        const auto nonblocking = sceNetSetsockopt(media_socket_, SOL_SOCKET, 0x1200, &enabled, sizeof(enabled));
        if (nonblocking < 0) {
            if (log) std::fprintf(log, "media socket nonblocking setup failed=%d\n", nonblocking);
            finish(state, "Could not configure the media socket");
            return;
        }
        // The PS4 rejects an oversized request instead of clamping it. Try
        // progressively smaller buffers and retain the largest accepted one.
        int requested_receive_buffer = 0;
        int buffer_result = -1;
        constexpr int receive_buffer_candidates[] = {
            2 * 1024 * 1024, 1024 * 1024, 512 * 1024, 256 * 1024,
            128 * 1024, 64 * 1024
        };
        for (const auto candidate : receive_buffer_candidates) {
            const auto result = sceNetSetsockopt(media_socket_, SOL_SOCKET, SO_RCVBUF,
                &candidate, sizeof(candidate));
            if (result == 0) {
                requested_receive_buffer = candidate;
                buffer_result = result;
                break;
            }
            buffer_result = result;
        }
        int actual_receive_buffer = 0;
        OrbisNetSocklen_t actual_receive_buffer_size = sizeof(actual_receive_buffer);
        const auto buffer_query = sceNetGetsockopt(media_socket_, SOL_SOCKET, SO_RCVBUF,
            &actual_receive_buffer, &actual_receive_buffer_size);
        if (log) std::fprintf(log, "media receive buffer set=%d requested=%d query=%d actual=%d\n",
            buffer_result, requested_receive_buffer, buffer_query, actual_receive_buffer);
        start_media_receiver(log);
        media_connection_id_ = static_cast<std::uint8_t>(1 + (rng_.next() % 254));
        media_server_connection_id_ = 0;
        media_sends_ = 0;
        media_replies_ = 0;
        media_ping_replies_ = 0;
        media_acks_ = 0;
        for (auto& value : control_reply_logged_) value = false;
        media_connected_ = false;
        media_handshake_sent_ = false;
        media_server_handshake_ = false;
        media_auth_sent_ = false;
        media_auth_response_ = false;
        media_negotiation_seen_ = false;
        media_config_sent_ = false;
        media_negotiation_complete_ = false;
        media_negotiation_complete_us_ = 0;
        media_send_counter_ = media_recv_counter_ = 0;
        control_window_.reset(0);
        control_retransmit_last_us_ = 0;
        remote_hid_last_report_.clear();
        remote_hid_last_report_us_ = 0;
        last_keep_alive_ = 0;
        remote_hid_negotiated_ = false;
        remote_hid_list_sent_ = false;
        remote_hid_started_ = false;
        remote_hid_list_us_ = 0;
        remote_hid_report_timestamp_ = 0;
        remote_hid_reports_sent_ = 0;
        remote_hid_reports_failed_ = 0;
        remote_hid_reports_active_ = false;
        remote_hid_device_index_ = 0;
    remote_hid_report_length_ = 0;
        gamepad_attached_ = false;
        gamepad_attached_us_ = 0;
        gamepad_last_sync_us_ = 0;
        gamepad_events_sent_ = 0;
        gamepad_events_failed_ = 0;
        gamepad_last_ = {};
        gamepad_last_valid_ = false;
        pad_revision_ = 0;
        pad_revision_sent_ = 0;
        pad_repeat_remaining_ = 0;
        pad_last_report_us_ = 0;
        stop_video_decoder();
        video_channel_ = video_codec_ = video_width_ = video_height_ = 0;
        raw_video_.clear(); raw_video_message_.clear(); video_pending_fragments_.clear();
        raw_video_offset_ = 0; raw_video_synced_ = true;
        video_message_active_ = false;
        video_frame_pending_ = false; video_frames_received_ = 0;
        video_packet_gaps_ = 0;
    for (unsigned i = 0; i < display_slot_max_; ++i)
        display_slot_state_[i] = i < display_slot_count_ ? slot_free : slot_count_invalid;
    display_ready_slot_ = slot_count_invalid;
    display_shown_slot_ = slot_count_invalid;
    video_present_skipped_ = 0;
    __atomic_store_n(&video_frame_serial_, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&last_picture_us_, 0, __ATOMIC_RELAXED);
    video_started_us_ = recovery_requested_us_ = decoder_stop_requested_us_ = 0;
    picture_recovery_requested_ = decoder_restarted_for_freeze_ = false;
    video_au_submitted_ = video_au_decoded_ = video_au_dropped_ = 0;
    video_decode_errors_ = video_decode_ready_ = 0;
    video_au_write_ = video_au_read_ = 0;
    video_au_skipped_ = 0;
    video_resync_request_ = false;
    video_host_notify_ = false;
    video_resyncs_ = video_keyframes_ = video_overflow_events_ = 0;
    video_last_notify_us_ = 0;
    video_queue_high_ = 0;
        last_media_send_ = 0;
        if (log) std::fprintf(log, "media connect started port=%u connection=%u\n",
            stream_port_, unsigned(media_connection_id_));
    }
    const auto now = sceKernelGetProcessTime();
    if (!media_connected_ && media_sends_ < 60 && now - last_media_send_ >= 500000ull) {
        auto packet = steamlink::stream_connect_packet(media_connection_id_);
        const auto timestamp = static_cast<std::uint32_t>(now / 1000);
        for (unsigned i = 0; i < 4; ++i)
            packet[9 + i] = static_cast<std::uint8_t>(timestamp >> (8 * i));
        sockaddr_in target{};
        target.sin_len = sizeof(target);
        target.sin_family = ORBIS_NET_AF_INET;
        target.sin_port = sceNetHtons(static_cast<std::uint16_t>(stream_port_));
        if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &target.sin_addr.s_addr) == 1) {
            sceNetSendto(media_socket_, packet.data(), packet.size(), 0,
                reinterpret_cast<OrbisNetSockaddr*>(&target), sizeof(target));
            ++media_sends_;
        }
        last_media_send_ = now;
    }
    static unsigned char media_buffer[4096];
    // Drain complete video bursts. The display path waits for vsync, so a
    // small fixed receive limit inevitably falls behind the producer.
    for (unsigned i = 0; i < 8192; ++i) {
        const auto count = receive_media_packet(media_buffer, sizeof(media_buffer));
        if (count <= 0) break;
        // Any received datagram (video, audio, control or ping) proves the
        // media connection is alive; silence for several seconds ends it.
        media_last_rx_us_ = now;
        if (!media_first_rx_us_) media_first_rx_us_ = now;
        // Media data has a 13-byte transport header (byte 13 is payload); the
        // 14-byte form is specific to control packets with a message id.
        const auto media_wire_type = media_buffer[0] & 0x7f;
        if (video_channel_ >= 3 && count >= 17 && media_wire_type >= 3 && media_wire_type <= 6 &&
            media_buffer[2] == media_server_connection_id_ &&
            media_buffer[3] == media_connection_id_ && media_buffer[4] == video_channel_) {
            const auto covered = std::size_t(count) - 4;
            std::uint32_t wire_crc = 0;
            for (unsigned j = 0; j < 4; ++j)
                wire_crc |= std::uint32_t(media_buffer[covered + j]) << (8 * j);
            if (steamlink::crc32c(media_buffer, covered) == wire_crc) {
                const auto sequence = std::uint16_t(media_buffer[7]) |
                    (std::uint16_t(media_buffer[8]) << 8);
                const auto fragment = std::uint16_t(media_buffer[5]) |
                    (std::uint16_t(media_buffer[6]) << 8);
                queue_raw_video_fragment(static_cast<std::uint8_t>(media_wire_type), fragment,
                    sequence, media_buffer + 13, covered - 13, log, now);
                media_data_sequence_ = sequence;
            }
            ++media_replies_;
            continue;
        }
        // Audio channel: same transport framing, independent reassembly. The
        // channel number comes from StartAudioData (3 when video uses 4).
        if (audio_channel_ >= 3 && count >= 17 && media_wire_type >= 3 && media_wire_type <= 6 &&
            media_buffer[2] == media_server_connection_id_ &&
            media_buffer[3] == media_connection_id_ && media_buffer[4] == audio_channel_) {
            const auto covered = std::size_t(count) - 4;
            std::uint32_t wire_crc = 0;
            for (unsigned j = 0; j < 4; ++j)
                wire_crc |= std::uint32_t(media_buffer[covered + j]) << (8 * j);
            if (steamlink::crc32c(media_buffer, covered) == wire_crc) {
                const auto sequence = std::uint16_t(media_buffer[7]) |
                    (std::uint16_t(media_buffer[8]) << 8);
                const auto fragment = std::uint16_t(media_buffer[5]) |
                    (std::uint16_t(media_buffer[6]) << 8);
                queue_audio_fragment(static_cast<std::uint8_t>(media_wire_type), fragment,
                    sequence, media_buffer + 13, covered - 13, log);
            }
            ++media_replies_;
            continue;
        }
        const steamlink::Bytes reply(media_buffer, media_buffer + count);
        if (media_connected_ && reply[0] == 0x80) {
            const auto pong = steamlink::stream_ping_response(reply,
                static_cast<std::uint32_t>(now / 1000));
            if (!pong.empty() && send_media_packet(pong)) {
                ++media_ping_replies_;
                if (log && media_ping_replies_ <= 2)
                    std::fprintf(log, "media discovery ping answered bytes=%zu\n", pong.size());
            }
        }
        std::uint8_t server_connection_id = 0;
        if (steamlink::stream_connect_ok(reply, media_connection_id_, &server_connection_id)) {
            media_server_connection_id_ = server_connection_id;
            if (!media_connected_ && log)
                std::fprintf(log, "media ConnectOK CRC valid client=%u server=%u after %u sends\n",
                    unsigned(media_connection_id_), unsigned(media_server_connection_id_), media_sends_);
            media_connected_ = true;
        }
        steamlink::Bytes payload;
        if (media_connected_ && count >= 18 && reply[0] == 0x85 && reply[4] == 1 &&
            reply[2] == media_server_connection_id_ && reply[3] == media_connection_id_) {
            if (steamlink::stream_plain_control_payload(reply, media_connection_id_,
                    media_server_connection_id_, static_cast<steamlink::StreamControl>(reply[13]), payload)) {
                const auto sequence = std::uint16_t(reply[7]) | (std::uint16_t(reply[8]) << 8);
                std::uint32_t host_timestamp = 0;
                for (unsigned j = 0; j < 4; ++j) host_timestamp |= std::uint32_t(reply[9 + j]) << (8 * j);
                const auto ack = steamlink::stream_control_ack_packet(media_connection_id_,
                    media_server_connection_id_, sequence, static_cast<std::uint32_t>(now / 1000), host_timestamp);
                if (send_media_packet(ack)) ++media_acks_;
            }
        }
        // Reliable-channel feedback from the host. The cumulative ACK (wire
        // type 7) releases every control packet up to its sequence; the NACK
        // (wire type 8) carries a bitmask of the missing ids, one per bit
        // starting at its sequence, so they can be resent immediately.
        const bool feedback = media_connected_ && count >= 21 &&
            reply[4] == 1 && reply[2] == media_server_connection_id_ &&
            reply[3] == media_connection_id_;
        if (feedback && (reply[0] & 0x7f) == 7) {
            std::uint32_t wire_crc = 0;
            for (unsigned j = 0; j < 4; ++j)
                wire_crc |= std::uint32_t(reply[count - 4 + j]) << (8 * j);
            if (steamlink::crc32c(reply.data(), count - 4) == wire_crc) {
                const auto sequence = std::uint16_t(reply[7]) | (std::uint16_t(reply[8]) << 8);
                const auto released = control_window_.acknowledge(sequence);
                ++control_acks_received_;
                if (log && (control_acks_received_ <= 5 || control_acks_received_ % 500 == 0))
                    std::fprintf(log, "media control ack sequence=%u released=%u inflight=%u\n",
                        unsigned(sequence), released, control_window_.in_flight());
            }
        }
        if (feedback && (reply[0] & 0x7f) == 8) {
            std::uint32_t wire_crc = 0;
            for (unsigned j = 0; j < 4; ++j)
                wire_crc |= std::uint32_t(reply[count - 4 + j]) << (8 * j);
            if (steamlink::crc32c(reply.data(), count - 4) == wire_crc) {
                const auto sequence = std::uint16_t(reply[7]) | (std::uint16_t(reply[8]) << 8);
                std::size_t mask_bytes = std::size_t(count) - 4 - 19;
                if (mask_bytes > 16) mask_bytes = 16;
                const auto marked = control_window_.mark_missing(sequence,
                    reply.data() + 19, mask_bytes);
                ++control_nacks_received_;
                if (log) std::fprintf(log,
                    "media control nack sequence=%u bytes=%zu missing=%u inflight=%u\n",
                    unsigned(sequence), mask_bytes, marked, control_window_.in_flight());
            }
        }
        if (media_handshake_sent_ && !media_server_handshake_ &&
            steamlink::stream_plain_control_payload(reply, media_connection_id_,
                media_server_connection_id_,
                steamlink::StreamControl::server_handshake, payload)) {
            media_server_handshake_ = true;
            if (log) std::fprintf(log, "media ServerHandshake received protobuf=%zuB\n", payload.size());
        }
        if (media_auth_sent_ && steamlink::stream_plain_control_payload(reply,
            media_connection_id_, media_server_connection_id_,
            steamlink::StreamControl::authentication_response, payload)) {
            if (!media_auth_response_ && log)
                std::fprintf(log, "media AuthenticationResponse received protobuf=%zuB\n", payload.size());
            media_auth_response_ = true;
        }
        if (media_auth_response_ && count >= 18 && reply[0] == 0x85 && reply[4] == 1 &&
            reply[2] == media_server_connection_id_ && reply[3] == media_connection_id_ &&
            reply[13] != static_cast<std::uint8_t>(steamlink::StreamControl::authentication_response) &&
            reply[13] != static_cast<std::uint8_t>(steamlink::StreamControl::server_handshake) &&
            steamlink::stream_plain_control_payload(reply, media_connection_id_,
                media_server_connection_id_, static_cast<steamlink::StreamControl>(reply[13]), payload)) {
            steamlink::Bytes decrypted;
            std::uint64_t received_counter = 0;
            if (steamlink::stream_frame_decrypt_counter(session_key_, payload,
                    received_counter, decrypted) && received_counter >= media_recv_counter_) {
                if (log && received_counter != media_recv_counter_)
                    std::fprintf(log, "media encrypted counter gap expected=%llu got=%llu\n",
                        static_cast<unsigned long long>(media_recv_counter_),
                        static_cast<unsigned long long>(received_counter));
                media_recv_counter_ = received_counter + 1;
                const auto id = static_cast<steamlink::StreamControl>(reply[13]);
                if (id == steamlink::StreamControl::negotiation_init && !media_config_sent_) {
                    steamlink::StreamNegotiationInit init;
                    if (steamlink::stream_parse_negotiation_init(decrypted, init)) {
                        media_negotiation_seen_ = true;
                        remote_hid_negotiated_ = init.supports_remote_hid;
                        const auto body = steamlink::stream_media_set_config(init,
                            requested_video_width_, requested_video_height_, requested_video_bitrate_,
                            "Steam Link PS4", requested_video_fps_, requested_video_codec_,
                            audio_requested_codec_, 2, !small_cursor_);
                        media_config_sent_ = send_control_packet(
                            steamlink::StreamControl::negotiation_set_config, body, log);
                        if (log) std::fprintf(log,
                            "media NegotiationInit=%zuB SetConfig sent=%d video=codec%u %ux%u@%u %ukbps audio=codec%u\n",
                            decrypted.size(), media_config_sent_ ? 1 : 0,
                            requested_video_codec_, requested_video_width_, requested_video_height_,
                            requested_video_fps_, requested_video_bitrate_, audio_requested_codec_);
                    }
                } else if (id == steamlink::StreamControl::negotiation_set_config &&
                           media_config_sent_ && !media_negotiation_complete_) {
                    media_negotiation_complete_ = send_control_packet(
                        steamlink::StreamControl::negotiation_complete, {}, log);
                    if (media_negotiation_complete_) media_negotiation_complete_us_ = now;
                    if (log) std::fprintf(log, "media NegotiationComplete sent=%d\n",
                        media_negotiation_complete_ ? 1 : 0);
                } else if (id == steamlink::StreamControl::start_video_data) {
                    steamlink::StreamVideoStart video;
                    if (steamlink::stream_parse_video_start(decrypted, video) &&
                        video.width <= unsigned(steamlink::ui_width) &&
                        video.height <= unsigned(steamlink::ui_height) &&
                        !(video.width % 2) && !(video.height % 2)) {
                        // The host can restart video, including at a different resolution.
                        stop_video_decoder();
                        __atomic_store_n(&last_picture_us_, 0, __ATOMIC_RELAXED);
                        video_started_us_ = now;
                        recovery_requested_us_ = decoder_stop_requested_us_ = 0;
                        state.picture_recovery = steamlink::PictureRecovery::idle;
                        decoder_restarted_for_freeze_ = false;
                        video_channel_ = video.channel;
                        video_codec_ = video.codec;
                        video_width_ = video.width;
                        video_height_ = video.height;
                        video_stop_us_ = 0;
                        media_data_sequence_ = 0;
                        media_video_sequence_ = 0;
                        raw_video_offset_ = 0;
                        raw_video_synced_ = true;
                        video_packet_gaps_ = 0;
                        video_message_active_ = false;
                        video_frame_pending_ = false;
                        video_frames_received_ = 0;
                        raw_video_message_.clear();
                        video_pending_fragments_.clear();
                        video_scale_x_.resize(steamlink::ui_width);
                        video_scale_y_.resize(steamlink::ui_height);
                        for (unsigned x = 0; x < unsigned(steamlink::ui_width); ++x)
                            video_scale_x_[x] = static_cast<std::uint16_t>(
                                (std::uint64_t(x) * video_width_) / steamlink::ui_width);
                        for (unsigned y = 0; y < unsigned(steamlink::ui_height); ++y)
                            video_scale_y_[y] = static_cast<std::uint16_t>(
                                (std::uint64_t(y) * video_height_) / steamlink::ui_height);
                        if (video_codec_ == 1)
                            raw_video_.assign(std::size_t(video_width_) * video_height_ * 3 / 2, 0);
                        if (log) std::fprintf(log,
                            "media StartVideoData channel=%u codec=%u size=%ux%u colorspace=%u codec_data=%zuB\n",
                            video_channel_, video_codec_, video_width_, video_height_,
                            video.colorspace, video.codec_data.size());
                        if (video_codec_ == 4 && !start_video_decoder(log))
                            state.stream_detail = "Video decoder unavailable";
                    }
                } else if (id == steamlink::StreamControl::stop_video_data) {
                    // The host stops and restarts video when the user changes
                    // games; give it a grace period before treating the session
                    // as over (the UI returns to the menu when it expires).
                    video_stop_us_ = now;
                    if (log) std::fprintf(log, "media StopVideoData received; waiting for a restart\n");
                } else if (id == steamlink::StreamControl::start_audio_data) {
                    steamlink::StreamAudioStart audio;
                    if (steamlink::stream_parse_audio_start(decrypted, audio)) {
                        audio_channel_ = audio.channel;
                        audio_codec_ = audio.codec;
                        audio_sample_rate_ = audio.sample_rate ? audio.sample_rate : 48000;
                        audio_channels_ = audio.channels ? audio.channels : 2;
                        audio_pending_fragments_.clear();
                        raw_audio_message_.clear();
                        audio_message_active_ = false;
                        // A new audio channel gets a fresh open budget: the
                        // user-id fallback may succeed now even if it failed
                        // for the previous session.
                        audio_open_attempts_ = 0;
                        audio_last_open_attempt_us_ = 0;
                        reset_audio_fifo();
                        if (log) std::fprintf(log,
                            "media StartAudioData channel=%u codec=%u rate=%u channels=%u codec_data=%zuB\n",
                            audio_channel_, audio_codec_, audio_sample_rate_, audio_channels_,
                            audio.codec_data.size());
                        if (audio_codec_ != 1 && log)
                            std::fprintf(log, "media audio codec %u unsupported (Raw PCM only)\n",
                                audio_codec_);
                    }
                } else if (id == steamlink::StreamControl::stop_audio_data) {
                    if (log) std::fprintf(log, "media StopAudioData received\n");
                    stop_audio_output();
                    audio_channel_ = 0;
                    raw_audio_message_.clear();
                    audio_pending_fragments_.clear();
                    audio_message_active_ = false;
                } else if (id == steamlink::StreamControl::show_cursor && small_cursor_) {
                    steamlink::stream_parse_cursor(decrypted, cursor_);
                } else if (id == steamlink::StreamControl::hide_cursor) {
                    cursor_.visible = false;
                } else if (id == steamlink::StreamControl::set_activity) {
                    std::uint32_t activity = 0;
                    if (steamlink::stream_parse_activity(decrypted, activity) && activity != host_activity_) {
                        host_activity_ = activity;
                        if (log) std::fprintf(log, "media Steam activity=%u desktop_requested=%d\n",
                            activity, state.start_in_big_picture ? 0 : 1);
                    }
                } else if (id == steamlink::StreamControl::remote_hid) {
                    // Host HID requests for the announced generic gamepad.
                    // Answer every one (a non-zero result is what makes the
                    // host accept the device) and start streaming DS4 reports
                    // as soon as the host asks for them.
                    steamlink::RemoteHidMessage request;
                    if (steamlink::stream_parse_remote_hid_request(decrypted, request)) {
                        if (log) std::fprintf(log,
                            "media remote hid request id=%u kind=%u bytes=%zu\n",
                            request.request_id, unsigned(request.kind), request.data.size());
                        steamlink::Bytes data;
                        std::uint32_t value = 0;
                        switch (request.kind) {
                        case steamlink::RemoteHidRequest::get_feature_report:
                        case steamlink::RemoteHidRequest::send_feature_report:
                        case steamlink::RemoteHidRequest::device_read: {
                            std::uint32_t length = 0;
                            if (!steamlink::stream_protobuf_u32(request.data, 3, length))
                                steamlink::stream_protobuf_u32(request.data, 2, length);
                            if (length > 256) length = 256;
                            data.assign(length, 0);
                            break;
                        }
                        case steamlink::RemoteHidRequest::serial_string:
                            for (const char* text = "STLQ00001"; *text; ++text) {
                                data.push_back(static_cast<std::uint8_t>(*text));
                                data.push_back(0);
                            }
                            break;
                        case steamlink::RemoteHidRequest::vendor_string:
                            for (const char* text = "Sony Interactive Entertainment"; *text; ++text) {
                                data.push_back(static_cast<std::uint8_t>(*text));
                                data.push_back(0);
                            }
                            break;
                        case steamlink::RemoteHidRequest::product_string:
                            for (const char* text = "Wireless Controller"; *text; ++text) {
                                data.push_back(static_cast<std::uint8_t>(*text));
                                data.push_back(0);
                            }
                            break;
                        case steamlink::RemoteHidRequest::start_input_reports:
                            if (steamlink::stream_protobuf_u32(request.data, 1, value))
                                remote_hid_device_index_ = value;
                            if (steamlink::stream_protobuf_u32(request.data, 2, value))
                                remote_hid_report_length_ = value;
                            remote_hid_reports_active_ = true;
                            if (log) std::fprintf(log,
                                "media remote hid reports active device=%u length=%zu\n",
                                remote_hid_device_index_, remote_hid_report_length_);
                            break;
                        case steamlink::RemoteHidRequest::device_close:
                        case steamlink::RemoteHidRequest::disconnect:
                            remote_hid_reports_active_ = false;
                            remote_hid_report_length_ = 0;
                            break;
                        default:
                            break;
                        }
                        const auto head = __atomic_load_n(&remote_hid_response_head_, __ATOMIC_RELAXED);
                        const auto next = (head + 1) % remote_hid_response_slots_;
                        if (next != __atomic_load_n(&remote_hid_response_tail_, __ATOMIC_ACQUIRE)) {
                            remote_hid_responses_[head].request_id = request.request_id;
                            remote_hid_responses_[head].result = 1;
                            remote_hid_responses_[head].data = data;
                            __atomic_store_n(&remote_hid_response_head_, next, __ATOMIC_RELEASE);
                        }
                    }
                }
            }
        }
        if (media_connected_ && log && count >= 14 &&
            (media_buffer[0] & 0x7f) == 5 && media_buffer[4] == 1) {
            // The host sends cursor updates (ShowCursor/SetCursor) twice per
            // second; log each control id once and then only new ones.
            const auto id = unsigned(media_buffer[13]);
            if (id < 160 && !control_reply_logged_[id]) {
                control_reply_logged_[id] = true;
                std::fprintf(log, "media control reply id=%u bytes=%d header=", id, count);
                for (int b = 0; b < count && b < 24; ++b)
                    std::fprintf(log, "%02x", media_buffer[b]);
                std::fprintf(log, "\n");
            }
        }
        ++media_replies_;
        if (log && media_replies_ <= 4) {
            std::fprintf(log, "media reply %d bytes:", count);
            for (int b = 0; b < count && b < 32; ++b)
                std::fprintf(log, "%02x", media_buffer[b]);
            std::fprintf(log, "\n");
        }
    }
    // A lost video fragment can block reassembly even while audio, input and
    // keepalives prove that the session is still alive.
    constexpr std::uint64_t video_fragment_timeout_us = 150000;
    if (video_message_active_ && !video_stop_us_ &&
        now - video_fragment_progress_us_ >= video_fragment_timeout_us) {
        recover_video_fragments(log, "fragment timeout");
        drain_raw_video_fragments(log, now);
    }
    const auto queue_drops = __atomic_load_n(&media_queue_drops_, __ATOMIC_RELAXED);
    if (log && queue_drops != media_queue_drops_reported_) {
        media_queue_drops_reported_ = queue_drops;
        std::fprintf(log, "media userspace queue drops=%llu\n",
            static_cast<unsigned long long>(queue_drops));
    }
    // Session end detection. StopVideoData starts an 8 s grace period because
    // the host also stops and restarts video when the user changes games; a
    // media socket that goes completely silent for 10 s means the connection
    // is gone. Both end the session so the UI can return to the menu.
    if (video_stop_us_ && now - video_stop_us_ >= 8000000ull) {
        remote_ended_ = true;
        remote_end_detail_ = "The PC ended the stream";
        if (log) std::fprintf(log, "media video stopped for 8s; ending session\n");
        stop();
        return;
    }
    if (connect_deadline_.stage() == steamlink::ConnectStage::playing &&
        media_first_rx_us_ && now - media_last_rx_us_ >= 10000000ull) {
        remote_ended_ = true;
        remote_disconnected_ = true;
        remote_end_detail_ = "Connection to the PC lost. Check your network and try again.";
        if (log) std::fprintf(log, "media silent for 10s; ending session\n");
        stop();
        return;
    }
    if (log && audio_output_started_ && now - audio_last_log_us_ >= 5000000ull) {
        audio_last_log_us_ = now;
        std::fprintf(log,
            "audio stats user=%d packets=%llu bytes=%llu fifo=%ums underflows=%llu overruns=%llu gaps=%llu blocks=%llu trims=%llu trimmed_frames=%llu\n",
            audio_user_used_, static_cast<unsigned long long>(audio_packets_),
            static_cast<unsigned long long>(audio_bytes_), audio_fifo_ms(),
            static_cast<unsigned long long>(audio_fifo_.underflows()),
            static_cast<unsigned long long>(audio_fifo_.overruns()),
            static_cast<unsigned long long>(audio_gaps_),
            static_cast<unsigned long long>(audio_blocks_),
            static_cast<unsigned long long>(audio_latency_trims_),
            static_cast<unsigned long long>(audio_trimmed_frames_));
    }
    if (media_connected_ && !media_handshake_sent_) {
        // CStreamClient::OnStreamConnected: ClientHandshake(info={}) is the
        // FIRST control frame. Authentication is not sent until the server's
        // ServerHandshake reply has arrived on this same reliable channel.
        // Both go through the outgoing window: a lost handshake used to stall
        // the whole session until the attempt timed out.
        const steamlink::Bytes info{0x0a, 0x00};
        media_handshake_sent_ = send_control_packet(
            steamlink::StreamControl::client_handshake, info, log);
        if (log) std::fprintf(log, "media ClientHandshake sent=%d\n",
            media_handshake_sent_ ? 1 : 0);
    }
    if (media_server_handshake_ && !media_auth_sent_) {
        media_auth_sent_ = send_control_packet(
            steamlink::StreamControl::authentication_request, {}, log);
        if (log) std::fprintf(log, "media auth sent=%d\n", media_auth_sent_ ? 1 : 0);
    }
    if (media_negotiation_complete_ && now - last_keep_alive_ >= 2000000ull) {
        if (send_control_packet(steamlink::StreamControl::keep_alive, {}, log))
            last_keep_alive_ = now;
    }
    update_picture_recovery(log, state, now);
    if (media_negotiation_complete_ && video_codec_ == 4 &&
        __atomic_exchange_n(&video_host_notify_, false, __ATOMIC_ACQ_REL)) {
        // The decoder lost frames (overflow, fragment gap or failed decode).
        // Two official loss reports ask the host for a fresh keyframe: the
        // k_EStreamControlVideoOverflow control message and the
        // k_EStreamDataLost data message on the video channel. Rate limited:
        // one report per second is enough for the host to react.
        if (now - video_last_notify_us_ >= 1000000ull) {
            video_last_notify_us_ = now;
            const auto first = video_last_decoded_frame_id_valid_ ?
                video_last_decoded_frame_id_ + 1u : unsigned(video_last_au_frame_id_);
            const auto body = steamlink::stream_video_overflow_protobuf(
                first, unsigned(video_last_au_frame_id_));
            if (send_control_packet(steamlink::StreamControl::video_overflow, body, log))
                ++video_data_lost_sent_;
            const std::vector<std::uint16_t> lost{media_data_sequence_};
            const auto data_lost = steamlink::stream_video_data_lost_packet(
                media_connection_id_, media_server_connection_id_,
                static_cast<std::uint8_t>(video_channel_), media_video_sequence_++, lost);
            if (send_media_packet(data_lost)) ++video_data_lost_packets_sent_;
            if (log) std::fprintf(log,
                "media video loss report sent control=%llu data=%llu frames=%u..%u\n",
                static_cast<unsigned long long>(video_data_lost_sent_),
                static_cast<unsigned long long>(video_data_lost_packets_sent_), first,
                unsigned(video_last_au_frame_id_));
        } else {
            __atomic_store_n(&video_host_notify_, true, __ATOMIC_RELEASE);
        }
    }
    // Low-latency presentation: the video thread decodes and converts the
    // newest complete frame; here only the on-screen detail text is updated.
    if (frames_published())
        state.stream_detail = (video_codec_ == 4 ? "H.264 video " : "Raw NV12 video ") +
            std::to_string(video_width_) + "x" + std::to_string(video_height_) +
            " - frame " + std::to_string(frames_published());
    else if (video_channel_)
        state.stream_detail = "Video started: codec " + std::to_string(video_codec_) + " - waiting for a frame";
    else if (media_negotiation_complete_)
        state.stream_detail = "Negotiation complete - waiting for video";
    else if (media_negotiation_seen_)
        state.stream_detail = "Port " + std::to_string(stream_port_) + " - media negotiation received";
    else if (media_auth_response_)
        state.stream_detail = "Port " + std::to_string(stream_port_) + " - authentication response received";
    else if (media_server_handshake_)
        state.stream_detail = "Port " + std::to_string(stream_port_) + " - handshake confirmed";
    else if (media_connected_)
        state.stream_detail = "Port " + std::to_string(stream_port_) + " - media connection confirmed";
    else if (media_replies_ > 0)
        state.stream_detail = "Port " + std::to_string(stream_port_) + " - media: " +
            std::to_string(media_replies_) + " replies from the PC";
    if (media_negotiation_complete_) {
        if (pad_transport_ == PadTransport::legacy_gamepad) send_gamepad_messages(log, now);
        else if (remote_hid_negotiated_) send_remote_hid_messages(log, now);
    }
    // Keep the reliable channel alive: resend unconfirmed control packets and
    // rebuild the connection when the host stops confirming anything.
    control_retransmit_tick(log, state, now);
}

// Remote HID (control 106): announce the DualShock 4, answer every host
// request, and stream the pad state as raw DS4 reports. Runs on the main
// thread so all sends share the same encryption counters.
//
// Timing matters: a device list sent right after NegotiationComplete is
// silently dropped by the Steam host. Measured against the real host with
// tools/input-probe.mjs: the exact same bytes produced a visible reaction
// (8.69% of the screen changed against 0.16% idle noise) when the list went
// out ~2.5 s into the session, and no reaction at all when it was sent
// immediately after NegotiationComplete. The announcement therefore waits
// until the host really started streaming.
void NativeStreaming::send_remote_hid_messages(FILE* log, std::uint64_t now) {
    // Answers first: the host may block on them while it opens the device.
    unsigned head = __atomic_load_n(&remote_hid_response_head_, __ATOMIC_ACQUIRE);
    unsigned tail = __atomic_load_n(&remote_hid_response_tail_, __ATOMIC_RELAXED);
    while (tail != head) {
        const auto& response = remote_hid_responses_[tail];
        const auto body = steamlink::stream_remote_hid_response(response.request_id,
            response.result, response.data);
        // A full window means the host is behind: keep the answer queued for the
        // next tick instead of dropping it (the host blocks while it opens the
        // device).
        if (!send_control_packet(steamlink::StreamControl::remote_hid, body, log)) break;
        if (log)
            std::fprintf(log, "media remote hid response id=%u result=%d data=%zu sent\n",
                response.request_id, response.result, response.data.size());
        tail = (tail + 1) % remote_hid_response_slots_;
        __atomic_store_n(&remote_hid_response_tail_, tail, __ATOMIC_RELEASE);
    }
    if (!remote_hid_list_sent_) {
        if (!media_negotiation_complete_us_ || !video_channel_) return;
        if (now - media_negotiation_complete_us_ < 2500000ull) return;
        const auto body = steamlink::stream_remote_hid_device_list("sdl://0", 0x054c, 0x09cc);
        remote_hid_list_sent_ = send_control_packet(steamlink::StreamControl::remote_hid, body, log);
        remote_hid_list_us_ = now;
        if (log) std::fprintf(log,
            "media remote hid device list sent=%d bytes=%zu after=%llums\n",
            remote_hid_list_sent_ ? 1 : 0, body.size(),
            static_cast<unsigned long long>((now - media_negotiation_complete_us_) / 1000));
        return;
    }
    // Reports flow only after the host asks (DeviceStartInputReports), carry
    // the host-assigned device index and are padded to the length the host
    // requested. Like a real HID device the stream is change-driven, with a
    // periodic refresh: blasting identical reports at 250 Hz only filled the
    // reliable window with duplicates.
    if (!remote_hid_reports_active_) return;
    if (now - pad_last_report_us_ < 4000ull) return;
    const std::size_t report_length = remote_hid_report_length_ ? remote_hid_report_length_ : 73u;
    // The PS edge became a short Guide pulse in set_pad_state(): assert it for
    // a few reports, then release, so the latched console bit cannot stick.
    steamlink::StreamPadState report_state = pad_state_;
    if (pad_guide_pulse_) {
        report_state.buttons |= 0x10000u;
        --pad_guide_pulse_;
    }
    const bool changed = !remote_hid_last_sent_valid_ ||
        report_state.buttons != remote_hid_last_sent_.buttons ||
        report_state.lx != remote_hid_last_sent_.lx || report_state.ly != remote_hid_last_sent_.ly ||
        report_state.rx != remote_hid_last_sent_.rx || report_state.ry != remote_hid_last_sent_.ry ||
        report_state.l2 != remote_hid_last_sent_.l2 || report_state.r2 != remote_hid_last_sent_.r2;
    const auto report = steamlink::stream_sdl_gamepad_report(report_state, report_length);
    const bool refresh = remote_hid_last_report_us_ == 0 ||
        now - remote_hid_last_report_us_ >= remote_hid_refresh_us;
    if (!changed && !refresh) return;
    if (report == remote_hid_last_report_ && !refresh) return;
    const auto body = steamlink::stream_remote_hid_reports(remote_hid_device_index_, report);
    if (send_control_packet(steamlink::StreamControl::remote_hid, body, log)) {
        remote_hid_last_report_ = report;
        remote_hid_last_report_us_ = now;
        ++remote_hid_reports_sent_;
        pad_last_report_us_ = now;
        if (changed) {
            ++remote_hid_changes_;
            // Pad change -> report leaving the console. This is the input
            // latency the 1080p physical test exposed as noticeable: the main
            // loop spent ~14 ms in the vsync wait per frame and reports only
            // left at ~83 Hz.
            const auto age = now >= pad_change_us_ ? now - pad_change_us_ : 0;
            if (pad_change_us_ && age <= 250000ull) {
                hid_input_latency_total_ += age;
                if (age > hid_input_latency_max_) hid_input_latency_max_ = age;
                ++hid_input_latency_samples_;
            }
            remote_hid_last_sent_ = report_state;
            remote_hid_last_sent_valid_ = true;
        }
        if (remote_hid_last_us_) {
            remote_hid_interval_total_ += now - remote_hid_last_us_;
            ++remote_hid_interval_count_;
        }
        remote_hid_last_us_ = now;
        if (log && (remote_hid_reports_sent_ <= 8 || remote_hid_reports_sent_ % 3000 == 0)) {
            const auto axis = [&](unsigned index) {
                return static_cast<int>(static_cast<std::int16_t>(
                    static_cast<std::uint16_t>(report[index * 2]) |
                    (static_cast<std::uint16_t>(report[index * 2 + 1]) << 8)));
            };
            std::fprintf(log,
                "media remote hid report sent=%llu device=%u buttons=0x%x bytes=%zu "
                "axes=%d,%d,%d,%d,%d,%d state=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                static_cast<unsigned long long>(remote_hid_reports_sent_),
                remote_hid_device_index_, unsigned(report_state.buttons), report.size(),
                axis(0), axis(1), axis(2), axis(3), axis(4), axis(5),
                report.size() > 0 ? report[0] : 0, report.size() > 1 ? report[1] : 0,
                report.size() > 2 ? report[2] : 0, report.size() > 3 ? report[3] : 0,
                report.size() > 4 ? report[4] : 0, report.size() > 5 ? report[5] : 0,
                report.size() > 6 ? report[6] : 0, report.size() > 7 ? report[7] : 0);
        }
        if (log && remote_hid_reports_sent_ % 1500 == 0) {
            const auto queued = video_au_write_ - video_au_read_;
            std::fprintf(log,
                "media remote hid stats sent=%llu changes=%llu interval_avg=%lluus "
                "input_avg=%lluus input_max=%lluus present_avg=%lluus present_max=%lluus queue=%llu\n",
                static_cast<unsigned long long>(remote_hid_reports_sent_),
                static_cast<unsigned long long>(remote_hid_changes_),
                static_cast<unsigned long long>(remote_hid_interval_count_ ?
                    remote_hid_interval_total_ / remote_hid_interval_count_ : 0),
                static_cast<unsigned long long>(hid_input_latency_samples_ ?
                    hid_input_latency_total_ / hid_input_latency_samples_ : 0),
                static_cast<unsigned long long>(hid_input_latency_max_),
                static_cast<unsigned long long>(video_present_age_average()),
                static_cast<unsigned long long>(video_present_age_maximum()),
                static_cast<unsigned long long>(queued));
        }
    } else {
        ++remote_hid_reports_failed_;
        if (log && remote_hid_reports_failed_ <= 5)
            std::fprintf(log, "media remote hid report send failed=%llu\n",
                static_cast<unsigned long long>(remote_hid_reports_failed_));
    }
}

void NativeStreaming::finish_raw_video_message(FILE* log) {
    video_message_active_ = false;
    const auto message_size = raw_video_message_.size();
    if (video_codec_ == 4) {
        // H.264: [type byte][frame header][Annex-B access unit].
        if (message_size > 24) submit_video_message(raw_video_message_.data(), message_size, log);
        raw_video_message_.clear();
        return;
    }
    if (video_codec_ != 1 || raw_video_.empty()) {
        raw_video_message_.clear();
        return;
    }
    if (message_size < raw_video_.size()) {
        ++video_packet_gaps_;
        if (log && video_packet_gaps_ <= 5)
            std::fprintf(log, "video message short=%zu expected=%zu fragments=%u\n",
                message_size, raw_video_.size(), unsigned(video_message_fragments_ + 1));
        raw_video_message_.clear();
        return;
    }
    // Raw frames carry a short per-frame prefix; the NV12 planes occupy the
    // exact negotiated frame size at the end of the message.
    const auto prefix_size = message_size - raw_video_.size();
    ++video_frames_received_;
    const unsigned slot = acquire_display_slot();
    if (slot != slot_count_invalid) {
        convert_video_frame(raw_video_message_.data() + prefix_size, video_width_,
            std::size_t(video_width_) * video_height_, display_slots_[slot]);
        video_slot_publish_us_[slot] = sceKernelGetProcessTime();
        publish_display_slot(slot);
    } else {
        ++video_present_skipped_;
    }
    if (log && (frames_published() <= 3 || frames_published() % 30 == 0))
        std::fprintf(log,
            "video frame ready=%llu raw=%zuB message=%zuB prefix=%zuB fragments=%u\n",
            static_cast<unsigned long long>(frames_published()), raw_video_.size(),
            message_size, prefix_size, unsigned(video_message_fragments_ + 1));
    raw_video_message_.clear();
}

// ---- Audio: reassembly, FIFO and sceAudioOut output ------------------------
// Raw PCM (codec 1) arrives as S16 LE frames inside the same data-message
// envelope as video: [13B transport][1B EStreamDataPacket][12B frame header]
// [PCM]. The reassembler mirrors the video one (fragment 0 / last-fragment
// wire types) but keeps its own sequence space, and a gap resets the FIFO so
// stale audio is never played after a loss.
void NativeStreaming::reset_audio_fifo() {
    audio_fifo_.reset();
    audio_primed_ = false;
}

void NativeStreaming::queue_audio_fragment(std::uint8_t type, std::uint16_t fragment,
    std::uint16_t sequence, const std::uint8_t* data, std::size_t size, FILE* log) {
    for (const auto& queued : audio_pending_fragments_)
        if (queued.sequence == sequence) return;
    if (audio_pending_fragments_.size() > 256) {
        ++audio_gaps_;
        if (log && audio_gaps_ <= 5)
            std::fprintf(log, "audio reorder window exhausted gaps=%llu\n",
                static_cast<unsigned long long>(audio_gaps_));
        audio_pending_fragments_.clear();
        audio_message_active_ = false;
        raw_audio_message_.clear();
        reset_audio_fifo();
    }
    AudioFragment packet;
    packet.type = type;
    packet.fragment = fragment;
    packet.sequence = sequence;
    packet.payload.assign(data, data + size);
    audio_pending_fragments_.push_back(std::move(packet));
    drain_audio_fragments(log);
}

void NativeStreaming::drain_audio_fragments(FILE* log) {
    for (;;) {
        std::size_t selected = audio_pending_fragments_.size();
        if (audio_message_active_) {
            for (std::size_t i = 0; i < audio_pending_fragments_.size(); ++i)
                if (audio_pending_fragments_[i].sequence == audio_message_next_sequence_ &&
                    (audio_pending_fragments_[i].type == 4 || audio_pending_fragments_[i].type == 6)) {
                    selected = i;
                    break;
                }
        } else {
            for (std::size_t i = 0; i < audio_pending_fragments_.size(); ++i)
                if (audio_pending_fragments_[i].type == 3 || audio_pending_fragments_[i].type == 5) {
                    selected = i;
                    break;
                }
        }
        if (selected == audio_pending_fragments_.size()) return;

        AudioFragment packet = std::move(audio_pending_fragments_[selected]);
        audio_pending_fragments_.erase(audio_pending_fragments_.begin() + selected);
        if (!audio_message_active_) {
            audio_message_active_ = true;
            audio_message_fragments_ = packet.fragment;
            audio_message_next_sequence_ = std::uint16_t(packet.sequence + 1);
            audio_message_last_sequence_ = std::uint16_t(packet.sequence + packet.fragment);
            raw_audio_message_.clear();
            raw_audio_message_.reserve(packet.payload.size() + 8192);
            if (!packet.payload.empty())
                raw_audio_message_.insert(raw_audio_message_.end(),
                    packet.payload.begin(), packet.payload.end());
            if (packet.fragment == 0) finish_audio_message(log);
        } else {
            raw_audio_message_.insert(raw_audio_message_.end(),
                packet.payload.begin(), packet.payload.end());
            audio_message_next_sequence_ = std::uint16_t(packet.sequence + 1);
            if (packet.sequence == audio_message_last_sequence_)
                finish_audio_message(log);
        }
    }
}

void NativeStreaming::finish_audio_message(FILE* log) {
    audio_message_active_ = false;
    const auto size = raw_audio_message_.size();
    if (size < 14 || raw_audio_message_[0] != 1) {
        raw_audio_message_.clear();
        return;
    }
    // Only Raw PCM is decoded; an Opus stream (codec 3) would be negotiated
    // only if the client advertised it, which it does not.
    if (audio_codec_ != 1) {
        raw_audio_message_.clear();
        return;
    }
    steamlink::StreamAudioFrameHeader header;
    if (!steamlink::stream_parse_audio_frame_header(raw_audio_message_.data(), size, header)) {
        ++audio_gaps_;
        raw_audio_message_.clear();
        return;
    }
    const std::size_t bytes_per_frame = std::size_t(audio_channels_ ? audio_channels_ : 2) * 2;
    const auto offset = steamlink::stream_audio_payload_offset(raw_audio_message_.data(), size,
        bytes_per_frame);
    if (offset >= size) {
        ++audio_gaps_;
        raw_audio_message_.clear();
        return;
    }
    if (!audio_output_started_) {
        audio_output_started_ = start_audio_output(log);
        if (!audio_output_started_ && log)
            std::fprintf(log, "audio output unavailable; audio will not play\n");
    }
    ++audio_packets_;
    audio_bytes_ += size - offset;
    if (audio_output_started_)
        push_audio_pcm(raw_audio_message_.data() + offset, size - offset, log);
    if (log && audio_packets_ <= 5)
        std::fprintf(log, "audio packet=%llu bytes=%zu offset=%zu ts=%u rate=%u channels=%u\n",
            static_cast<unsigned long long>(audio_packets_), size - offset, offset,
            header.timestamp, audio_sample_rate_, audio_channels_);
    raw_audio_message_.clear();
}

// Producer side: the FIFO converts the host's PCM to 48 kHz stereo and drops
// the oldest frames on overrun (live audio wins). The resampling and overrun
// policy are unit-tested on the host (tests/audio_fifo_tests.cpp).
void NativeStreaming::push_audio_pcm(const std::uint8_t* data, std::size_t bytes, FILE* log) {
    if (!data || !bytes || !audio_channels_) return;
    const auto appended = audio_fifo_.push(data, bytes, audio_channels_, audio_sample_rate_);
    if (!appended) return;
    if (log && audio_fifo_.overruns() && audio_last_log_us_ == 0)
        std::fprintf(log, "audio overrun: dropping the oldest frames (fifo=%ums)\n",
            audio_fifo_.milliseconds());
}

bool NativeStreaming::start_audio_output(FILE* log) {
    if (audio_handle_ >= 0) return true;
    // AudioOut validates the user against the device service. The initial user
    // of a homebrew-launched app can be rejected with 0x809B0001
    // (SCE_DEVICE_SERVICE_ERROR_INVALID_USER) even though the pad opens with it
    // -- measured on the physical console. The OpenOrbis audio sample uses
    // ORBIS_USER_SERVICE_USER_ID_SYSTEM, so every candidate is tried in order
    // and the winning user id is recorded in the log.
    const auto now = sceKernelGetProcessTime();
    if (audio_last_open_attempt_us_ && now - audio_last_open_attempt_us_ < 2000000ull) return false;
    audio_last_open_attempt_us_ = now;
    ++audio_open_attempts_;
    int candidates[8]{};
    int candidate_count = 0;
    const auto add_candidate = [&](int id) {
        if (id < 0 || id == ORBIS_USER_SERVICE_USER_ID_INVALID) return;
        for (int i = 0; i < candidate_count; ++i)
            if (candidates[i] == id) return;
        if (candidate_count < 8) candidates[candidate_count++] = id;
    };
    add_candidate(audio_user_);
    add_candidate(ORBIS_USER_SERVICE_USER_ID_SYSTEM);
    {
        int foreground = ORBIS_USER_SERVICE_USER_ID_INVALID;
        if (sceUserServiceGetForegroundUser(&foreground) == 0) add_candidate(foreground);
        OrbisUserServiceLoginUserIdList users{};
        if (sceUserServiceGetLoginUserIdList(&users) == 0)
            for (const auto id : users.userId) add_candidate(id);
    }
    const auto init = sceAudioOutInit();
    if (init != 0 && init != int(ORBIS_AUDIO_OUT_ERROR_ALREADY_INIT) && log)
        std::fprintf(log, "audio output init=0x%08x\n", unsigned(init));
    int chosen = ORBIS_USER_SERVICE_USER_ID_INVALID;
    int handle = 0;
    for (int i = 0; i < candidate_count && handle <= 0; ++i) {
        const auto candidate = candidates[i];
        handle = sceAudioOutOpen(OrbisUserServiceUserId(candidate),
            ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, audio_block_frames_, 48000,
            ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
        if (handle > 0) { chosen = candidate; break; }
        if (log && audio_open_attempts_ <= 3)
            std::fprintf(log, "audio open user=%d failed=0x%08x\n", candidate, unsigned(handle));
    }
    if (log) std::fprintf(log,
        "audio output attempt=%u user=%d block=%u rate=48000 format=S16_STEREO handle=%d\n",
        audio_open_attempts_, chosen, audio_block_frames_, handle);
    if (handle <= 0) {
        if (log && (audio_open_attempts_ <= 3 || audio_open_attempts_ % 10 == 0))
            std::fprintf(log, "audio output unavailable (attempt %u); audio will not play\n",
                audio_open_attempts_);
        return false;
    }
    audio_handle_ = handle;
    audio_user_used_ = chosen;
    reset_audio_fifo();
    __atomic_store_n(&audio_thread_stop_, false, __ATOMIC_RELEASE);
    // The physical 0.39 run pinned this thread to core 6 and the kernel refused
    // with EPERM (0x80020001): that core is outside the CPU mask the system
    // grants to an app (cores 4 and 5 already host the video workers). Try an
    // app core first, then the default mask without an explicit affinity.
    int result = -1, affinity = -1, stack = -1;
    for (int attempt = 0; attempt < 2 && result != 0; ++attempt) {
        OrbisPthreadAttr attributes{};
        const auto attr_init = scePthreadAttrInit(&attributes);
        int attempt_affinity = -1, attempt_stack = -1;
        if (attr_init == 0 && attempt == 0) {
            attempt_affinity = scePthreadAttrSetaffinity(&attributes, 1ull << 3);
            attempt_stack = scePthreadAttrSetstacksize(&attributes, 128 * 1024);
        }
        result = scePthreadCreate(&audio_thread_,
            attr_init == 0 ? &attributes : nullptr, &NativeStreaming::audio_thread_entry,
            this, "steamlink-audio");
        if (attr_init == 0) scePthreadAttrDestroy(&attributes);
        if (result == 0) { affinity = attempt_affinity; stack = attempt_stack; }
    }
    audio_thread_running_ = result == 0;
    int priority = -1;
    if (audio_thread_running_) priority = scePthreadSetprio(audio_thread_, 700);
    if (log && (audio_thread_running_ || audio_open_attempts_ <= 3 || audio_open_attempts_ % 10 == 0))
        std::fprintf(log, "audio thread create=%d affinity=%d stack=%d priority=%d\n",
            result, affinity, stack, priority);
    if (!audio_thread_running_) {
        // No consumer for the FIFO: close the device again so packets are not
        // queued into a buffer nobody drains. The previous build kept the
        // handle open, filled the FIFO and reported audio active while the
        // sound was silent. The next packet retries after the 2 s backoff.
        sceAudioOutClose(audio_handle_);
        audio_handle_ = -1;
        audio_user_used_ = -1;
        reset_audio_fifo();
        return false;
    }
    return true;
}

void NativeStreaming::stop_audio_output(bool drain) {
    __atomic_store_n(&audio_thread_stop_, true, __ATOMIC_RELEASE);
    if (audio_thread_running_) {
        if (log_) std::fprintf(log_, "audio shutdown: waiting for output thread\n");
        scePthreadJoin(audio_thread_, nullptr);
        audio_thread_running_ = false;
    }
    if (audio_handle_ >= 0) {
        // A console close does not need to play the remaining queued audio.
        if (log_) std::fprintf(log_, "audio shutdown: closing output port drain=%d\n", drain ? 1 : 0);
        if (drain) sceAudioOutOutput(audio_handle_, nullptr);
        const auto closed = sceAudioOutClose(audio_handle_);
        if (log_) std::fprintf(log_,
            "audio output closed=%d user=%d packets=%llu underflows=%llu overruns=%llu gaps=%llu\n",
            closed, audio_user_used_, static_cast<unsigned long long>(audio_packets_),
            static_cast<unsigned long long>(audio_fifo_.underflows()),
            static_cast<unsigned long long>(audio_fifo_.overruns()),
            static_cast<unsigned long long>(audio_gaps_));
        audio_handle_ = -1;
        audio_user_used_ = -1;
    }
    audio_primed_ = false;
    reset_audio_fifo();
}

void* NativeStreaming::audio_thread_entry(void* context) {
    static_cast<NativeStreaming*>(context)->audio_thread_loop();
    return nullptr;
}

// Consumer side: block on the device one 256-frame block at a time. A short
// pre-buffer (~20 ms) is required before the first output; underflow emits
// silence so the device clock keeps running instead of stalling the pipeline.
void NativeStreaming::audio_thread_loop() {
    std::vector<std::int16_t> block(std::size_t(audio_block_frames_) * 2, 0);
    bool muted = false;
    while (!__atomic_load_n(&audio_thread_stop_, __ATOMIC_ACQUIRE)) {
        // Latency guard, before priming: a large burst (the first PCM packet of
        // the session) must not become permanent delay. Trimming here is safe
        // because this thread owns the read cursor.
        if (audio_fifo_.available() > audio_latency_ceiling_frames_) {
            const auto dropped = audio_fifo_.trim(audio_latency_target_frames_);
            audio_trimmed_frames_ += dropped;
            ++audio_latency_trims_;
            if (log_ && audio_latency_trims_ <= 3)
                std::fprintf(log_, "audio latency trim: dropped=%u frames fifo=%ums target~%ums\n",
                    dropped, audio_fifo_.milliseconds(),
                    unsigned(std::uint64_t(audio_latency_target_frames_) * 1000ull / 48000ull));
        }
        const auto available = audio_fifo_.available();
        if (!audio_primed_) {
            if (available < audio_prebuffer_frames_) {
                sceKernelUsleep(2000);
                continue;
            }
            audio_primed_ = true;
            if (log_) std::fprintf(log_, "audio primed frames=%u (~%ums)\n",
                available, unsigned(std::uint64_t(available) * 1000ull / 48000ull));
        }
        if (!audio_fifo_.pop(block.data(), audio_block_frames_)) {
            std::fill(block.begin(), block.end(), 0);
            audio_fifo_.count_underflow();
        }
        const bool mute = __atomic_load_n(&audio_muted_, __ATOMIC_ACQUIRE);
        // Consume incoming PCM and keep the port clock running while muted.
        // Fade across one block at the transition to avoid a click.
        if (mute != muted) {
            for (unsigned frame = 0; frame < audio_block_frames_; ++frame) {
                const int gain = mute ? audio_block_frames_ - 1 - frame : frame;
                const int divisor = audio_block_frames_ - 1;
                block[frame * 2] = std::int16_t(block[frame * 2] * gain / divisor);
                block[frame * 2 + 1] = std::int16_t(block[frame * 2 + 1] * gain / divisor);
            }
        } else if (mute) {
            std::fill(block.begin(), block.end(), 0);
        }
        muted = mute;
        const auto output = sceAudioOutOutput(audio_handle_, block.data());
        if (output < 0) {
            if (log_ && audio_blocks_ < 4)
                std::fprintf(log_, "audio output failed=%d\n", output);
            sceKernelUsleep(1000);
        }
        ++audio_blocks_;
    }
    audio_primed_ = false;
}

// Legacy XInput-style gamepad path. The host created the controller slots when
// it accepted the streaming request (gamepad_count + ReservedGamepad), so the
// session only has to announce the attached controller and then push one event
// per input change:
//   60 CInputGamepadAttachedMsg, 61 CInputGamepadEventMsg, 62 DetachedMsg.
// Digital inputs are edge-triggered; analog axes are sent when they move. A
// full state refresh every 500 ms makes a lost "release" self-heal instead of
// leaving a stuck button on the host.
void NativeStreaming::send_gamepad_messages(FILE* log, std::uint64_t now) {
    if (!gamepad_attached_) {
        // Same guard as the Remote HID announcement: the host only wires its
        // input session a moment after the stream starts.
        if (!media_negotiation_complete_us_ || !video_channel_) return;
        if (now - media_negotiation_complete_us_ < 2500000ull) return;
        const auto body = steamlink::stream_gamepad_attached(0, 2, 0); // Xbox 360 style
        gamepad_attached_ = send_control_packet(
            steamlink::StreamControl::gamepad_attached, body, log);
        gamepad_attached_us_ = now;
        if (log) std::fprintf(log, "media gamepad attach sent=%d after=%llums\n",
            gamepad_attached_ ? 1 : 0,
            static_cast<unsigned long long>((now - media_negotiation_complete_us_) / 1000));
        return;
    }
    const auto current = steamlink::stream_pad_to_gamepad(pad_state_);
    const bool full_sync = !gamepad_last_valid_ || now - gamepad_last_sync_us_ >= 500000ull;
    unsigned sent = 0;
    const auto emit = [&](steamlink::GamepadInput input, float value) {
        const auto body = steamlink::stream_gamepad_event(0, input, value);
        if (send_control_packet(steamlink::StreamControl::gamepad_event, body, log)) {
            ++gamepad_events_sent_;
            ++sent;
        } else {
            ++gamepad_events_failed_;
        }
    };
    const auto digital = [&](steamlink::GamepadInput input, bool before, bool after) {
        if (full_sync ? after : before != after) emit(input, after ? 1.0f : 0.0f);
    };
    const auto analog = [&](steamlink::GamepadInput input, float before, float after, float step) {
        if (full_sync || std::fabs(after - before) >= step) emit(input, after);
    };
    digital(steamlink::GamepadInput::dpad_up, gamepad_last_.dpad_up, current.dpad_up);
    digital(steamlink::GamepadInput::dpad_down, gamepad_last_.dpad_down, current.dpad_down);
    digital(steamlink::GamepadInput::dpad_left, gamepad_last_.dpad_left, current.dpad_left);
    digital(steamlink::GamepadInput::dpad_right, gamepad_last_.dpad_right, current.dpad_right);
    digital(steamlink::GamepadInput::start, gamepad_last_.start, current.start);
    digital(steamlink::GamepadInput::back, gamepad_last_.back, current.back);
    digital(steamlink::GamepadInput::guide, gamepad_last_.guide, current.guide);
    digital(steamlink::GamepadInput::a, gamepad_last_.a, current.a);
    digital(steamlink::GamepadInput::b, gamepad_last_.b, current.b);
    digital(steamlink::GamepadInput::x, gamepad_last_.x, current.x);
    digital(steamlink::GamepadInput::y, gamepad_last_.y, current.y);
    digital(steamlink::GamepadInput::l1, gamepad_last_.l1, current.l1);
    digital(steamlink::GamepadInput::r1, gamepad_last_.r1, current.r1);
    digital(steamlink::GamepadInput::l3, gamepad_last_.l3, current.l3);
    digital(steamlink::GamepadInput::r3, gamepad_last_.r3, current.r3);
    analog(steamlink::GamepadInput::lx, gamepad_last_.lx, current.lx, 0.04f);
    analog(steamlink::GamepadInput::ly, gamepad_last_.ly, current.ly, 0.04f);
    analog(steamlink::GamepadInput::rx, gamepad_last_.rx, current.rx, 0.04f);
    analog(steamlink::GamepadInput::ry, gamepad_last_.ry, current.ry, 0.04f);
    analog(steamlink::GamepadInput::lt, gamepad_last_.lt, current.lt, 0.02f);
    analog(steamlink::GamepadInput::rt, gamepad_last_.rt, current.rt, 0.02f);
    gamepad_last_ = current;
    gamepad_last_valid_ = true;
    if (full_sync) gamepad_last_sync_us_ = now;
    if (log && sent && (gamepad_events_sent_ <= 32 || gamepad_events_sent_ % 900 < sent))
        std::fprintf(log,
            "media gamepad events sent=%llu sync=%d buttons=0x%x lx=%u ly=%u rx=%u ry=%u "
            "l2=%u r2=%u\n",
            static_cast<unsigned long long>(gamepad_events_sent_), full_sync ? 1 : 0,
            unsigned(pad_state_.buttons), unsigned(pad_state_.lx), unsigned(pad_state_.ly),
            unsigned(pad_state_.rx), unsigned(pad_state_.ry),
            unsigned(pad_state_.l2), unsigned(pad_state_.r2));
    if (log && gamepad_events_failed_ && gamepad_events_failed_ <= 5)
        std::fprintf(log, "media gamepad event failed=%llu\n",
            static_cast<unsigned long long>(gamepad_events_failed_));
}

// NV12 planes -> BGRA into a display buffer. luma/chroma share the source
// stride; chroma starts at chroma_offset. The 1:1 case uses the SSE2 kernel;
// a size mismatch falls back to the scalar scale-mapped path.
void NativeStreaming::convert_video_frame(const std::uint8_t* luma, std::size_t stride,
    std::size_t chroma_offset, std::uint32_t* destination) {
    if (video_width_ < 2 || video_height_ < 2 || !luma || !destination) return;
    if (video_scale_x_.size() != std::size_t(steamlink::ui_width) ||
        video_scale_y_.size() != std::size_t(steamlink::ui_height)) return;
#if defined(__x86_64__) || defined(_M_X64)
    const auto ui_width = unsigned(steamlink::ui_width);
    const auto ui_height = unsigned(steamlink::ui_height);
    if (video_width_ == ui_width && video_height_ == ui_height) {
        const auto* uv_plane = luma + chroma_offset;
        for (unsigned y = 0; y < ui_height; ++y)
            steamlink_convert::nv12_row_to_bgra_sse2(luma + std::size_t(y) * stride,
                uv_plane + std::size_t(y / 2) * stride, ui_width,
                destination + std::size_t(y) * ui_width);
        return;
    }
#endif
    steamlink_convert::nv12_scaled_to_bgra(luma, stride, chroma_offset,
        video_scale_x_.data(), video_scale_y_.data(), unsigned(steamlink::ui_width),
        unsigned(steamlink::ui_height), destination);
}

void NativeStreaming::attach_display_slots(std::uint32_t* const* slots, unsigned count) {
    if (count > display_slot_max_) count = display_slot_max_;
    display_slot_count_ = count;
    for (unsigned i = 0; i < display_slot_max_; ++i) {
        display_slots_[i] = i < count ? slots[i] : nullptr;
        display_slot_state_[i] = i < count ? slot_free : slot_count_invalid;
    }
    display_ready_slot_ = slot_count_invalid;
    display_shown_slot_ = slot_count_invalid;
}

// Video-thread side: claim a free display buffer. Returns slot_count_invalid
// when every buffer is busy (the frame is decoded but not presented, which
// keeps the H.264 reference chain intact).
unsigned NativeStreaming::acquire_display_slot() {
    for (unsigned i = 0; i < display_slot_count_; ++i) {
        unsigned expected = slot_free;
        if (__atomic_compare_exchange_n(&display_slot_state_[i], &expected, slot_converting,
                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return i;
    }
    return slot_count_invalid;
}

void NativeStreaming::publish_display_slot(unsigned slot) {
    __atomic_store_n(&last_picture_us_, sceKernelGetProcessTime(), __ATOMIC_RELAXED);
    __atomic_add_fetch(&video_frame_serial_, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&display_slot_state_[slot], slot_ready, __ATOMIC_RELEASE);
    // The newest frame always wins: a previously ready buffer that main has
    // not picked up yet is released back to the video thread.
    const unsigned previous = __atomic_exchange_n(&display_ready_slot_, slot, __ATOMIC_ACQ_REL);
    if (previous != slot_count_invalid && previous != slot)
        __atomic_store_n(&display_slot_state_[previous], slot_free, __ATOMIC_RELEASE);
}

bool NativeStreaming::take_video_slot(unsigned& slot) {
    const unsigned ready = __atomic_exchange_n(&display_ready_slot_, slot_count_invalid,
        __ATOMIC_ACQ_REL);
    if (ready == slot_count_invalid || ready >= display_slot_count_) return false;
    unsigned expected = slot_ready;
    if (!__atomic_compare_exchange_n(&display_slot_state_[ready], &expected, slot_flipping,
            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        // The video thread reclaimed the buffer between both atomics: the
        // frame is gone, nothing to present.
        return false;
    }
    slot = ready;
    // Publish -> flip-submit age: the video latency this client adds on top of
    // the network, logged every few seconds.
    if (ready < display_slot_max_ && video_slot_publish_us_[ready]) {
        const auto now = sceKernelGetProcessTime();
        const auto age = now >= video_slot_publish_us_[ready] ? now - video_slot_publish_us_[ready] : 0;
        if (age <= 1000000ull) {
            video_present_age_total_ += age;
            if (age > video_present_age_max_) video_present_age_max_ = age;
            ++video_present_age_count_;
        }
    }
    return true;
}

// Main-thread side, after the flip of `slot` completed: the buffer is now on
// screen and the previously displayed buffer becomes free again.
void NativeStreaming::release_video_slot(unsigned slot) {
    if (slot >= display_slot_count_) return;
    const unsigned previous = display_shown_slot_;
    display_shown_slot_ = slot;
    if (previous != slot_count_invalid && previous != slot)
        __atomic_store_n(&display_slot_state_[previous], slot_free, __ATOMIC_RELEASE);
    __atomic_store_n(&display_slot_state_[slot], slot_displayed, __ATOMIC_RELEASE);
}

// A submit was rejected (VideoOut queue full): the buffer goes straight back
// to the converter; the previous picture stays on screen.
void NativeStreaming::drop_video_slot(unsigned slot) {
    if (slot >= display_slot_count_) return;
    __atomic_store_n(&display_slot_state_[slot], slot_free, __ATOMIC_RELEASE);
}

void NativeStreaming::update_mouse(FILE* log, const steamlink::TouchpadMotion& motion, bool enabled,
                                  std::uint64_t now) {
    if (!enabled || !media_negotiation_complete_ || !video_channel_ || video_stop_us_ || host_activity_ == 4) {
        mouse_dx_ = mouse_dy_ = mouse_wheel_ = 0;
        pending_mouse_button_ = 0;
        return;
    }
    mouse_dx_ = std::clamp(mouse_dx_ + motion.dx, -256, 256);
    mouse_dy_ = std::clamp(mouse_dy_ + motion.dy, -256, 256);
    mouse_wheel_ = std::clamp(mouse_wheel_ + motion.wheel, -12, 12);
    if (motion.tap || motion.right_click) pending_mouse_button_ = motion.right_click ? 2 : 1;
    // Leave room for gamepad reports and control traffic.
    if (control_window_.capacity() - control_window_.in_flight() < 4) return;
    if ((mouse_dx_ || mouse_dy_) && now - mouse_last_send_us_ >= 16000) {
        auto next = cursor_;
        if (small_cursor_ && next.visible) {
            next.x = std::clamp(next.x + float(mouse_dx_) / steamlink::ui_width, 0.f, 1.f);
            next.y = std::clamp(next.y + float(mouse_dy_) / steamlink::ui_height, 0.f, 1.f);
        }
        const auto sequence = control_window_.next_sequence();
        send_control_packet(steamlink::StreamControl::mouse_motion,
            steamlink::stream_mouse_motion(mouse_dx_, mouse_dy_, next.visible ? &next : nullptr), log);
        // The reliability window owns a packet once its sequence is assigned,
        // even if the first UDP send needs a retry.
        if (control_window_.next_sequence() != sequence) {
            mouse_dx_ = mouse_dy_ = 0;
            mouse_last_send_us_ = now;
            cursor_ = next;
        }
    }
    if (pending_mouse_button_) {
        const auto click = steamlink::stream_mouse_button(pending_mouse_button_ == 2);
        send_control_packet(steamlink::StreamControl::mouse_down, click, log);
        send_control_packet(steamlink::StreamControl::mouse_up, click, log);
        pending_mouse_button_ = 0;
    } else if (mouse_wheel_ && now - mouse_last_send_us_ >= 16000) {
        const auto sequence = control_window_.next_sequence();
        send_control_packet(steamlink::StreamControl::mouse_wheel, steamlink::stream_mouse_wheel(mouse_wheel_), log);
        if (control_window_.next_sequence() != sequence) {
            mouse_wheel_ = 0;
            mouse_last_send_us_ = now;
        }
    }
}

void NativeStreaming::set_pad_state(const PadState& pad) {
    // The console latches its system PS bit (0x80000000) while the system
    // overlay is used: the physical 1080p log shows it set once and never
    // released. Strip it and turn the rising edge into a short Guide pulse so
    // the host sees a clean press/release instead of a stuck button.
    const bool ps = (pad.buttons & 0x80000000u) != 0;
    if (ps && !pad_raw_ps_) pad_guide_pulse_ = 3;
    pad_raw_ps_ = ps;
    PadState normalized = pad;
    normalized.buttons &= ~0x80000000u;
    if (normalized.buttons == pad_state_.buttons && normalized.lx == pad_state_.lx &&
        normalized.ly == pad_state_.ly && normalized.rx == pad_state_.rx &&
        normalized.ry == pad_state_.ry && normalized.l2 == pad_state_.l2 &&
        normalized.r2 == pad_state_.r2)
        return;
    pad_state_ = normalized;
    pad_change_us_ = sceKernelGetProcessTime();
    __atomic_add_fetch(&pad_revision_, 1, __ATOMIC_RELEASE);
}

void NativeStreaming::submit_video_message(const std::uint8_t* data, std::size_t size, FILE* log) {
    steamlink::StreamVideoFrameHeader header;
    if (!steamlink::stream_parse_video_frame_header(data, size, header)) {
        ++video_packet_gaps_;
        __atomic_store_n(&video_resync_request_, true, __ATOMIC_RELEASE);
        __atomic_store_n(&video_host_notify_, true, __ATOMIC_RELEASE);
        if (log && video_packet_gaps_ <= 5)
            std::fprintf(log, "video access unit header rejected bytes=%zu\n", size);
        return;
    }
    const auto* au = data + header.payload_offset;
    const auto au_size = size - header.payload_offset;
    if (log && video_au_submitted_ < 5)
        std::fprintf(log,
            "video access unit=%zuB frame=%u ts=%u counter=%u flags=0x%x nal=0x%02x\n",
            au_size, unsigned(header.frame_number), header.timestamp, unsigned(header.counter),
            unsigned(header.flags), au_size > 4 ? au[4] : 0);
    const auto nal_type = au_size > 4 ? unsigned(au[4] & 0x1f) : 0u;
    const bool keyframe = (header.flags & 0x1c) == 0x1c || nal_type == 5 || nal_type == 7;
    video_last_au_frame_id_ = header.frame_number;
    if (keyframe) {
        ++video_keyframes_;
        if (log && video_keyframes_ <= 8)
            std::fprintf(log, "video keyframe=%llu au=%zuB frame=%u\n",
                static_cast<unsigned long long>(video_keyframes_), au_size,
                unsigned(header.frame_number));
    }
    const auto queued = video_au_write_ - video_au_read_;
    if (queued > video_queue_high_) video_queue_high_ = queued;
    if (queued >= video_au_slots_) {
        ++video_au_dropped_;
        ++video_overflow_events_;
        // Losing an access unit breaks the H.264 reference chain: the decoder
        // thread jumps to the newest keyframe and the host is asked for one.
        __atomic_store_n(&video_resync_request_, true, __ATOMIC_RELEASE);
        __atomic_store_n(&video_host_notify_, true, __ATOMIC_RELEASE);
        if (log && video_au_dropped_ <= 5)
            std::fprintf(log, "video access unit queue full; dropped=%llu\n",
                static_cast<unsigned long long>(video_au_dropped_));
        return;
    }
    const unsigned slot = video_au_write_ % video_au_slots_;
    auto& target = video_au_[slot];
    if (target.size() < au_size) target.resize(au_size + 65536);
    std::memcpy(target.data(), au, au_size);
    video_au_size_[slot] = au_size;
    video_au_keyframe_[slot] = keyframe;
    video_au_frame_id_[slot] = header.frame_number;
    video_au_timestamp_[slot] = header.timestamp;
    ++video_au_submitted_;
    __atomic_store_n(&video_au_write_, video_au_write_ + 1, __ATOMIC_RELEASE);
}

void* NativeStreaming::video_thread_entry(void* context) {
    auto* client = static_cast<NativeStreaming*>(context);
    client->video_thread_loop();
    __atomic_store_n(&client->video_thread_exited_, true, __ATOMIC_RELEASE);
    return nullptr;
}

void NativeStreaming::video_thread_loop() {
    bool resyncing = false;
    for (;;) {
        if (__atomic_load_n(&video_thread_stop_, __ATOMIC_ACQUIRE)) break;
        const auto write = __atomic_load_n(&video_au_write_, __ATOMIC_ACQUIRE);
        if (__atomic_exchange_n(&video_resync_request_, false, __ATOMIC_ACQ_REL)) {
            if (!resyncing && log_)
                std::fprintf(log_, "video resync: discarding to newest keyframe\n");
            resyncing = true;
        }
        if (resyncing) {
            // Jump to the newest queued keyframe; an IDR resets the H.264
            // references, so decoding resumes cleanly without a decoder reset.
            unsigned newest = write;
            for (unsigned index = video_au_read_; index != write; ++index)
                if (video_au_keyframe_[index % video_au_slots_]) newest = index;
            if (newest == write) {
                // Nothing decodable queued: drop everything and keep waiting.
                video_au_skipped_ += write - video_au_read_;
                video_au_read_ = write;
                // Keep asking the host for a keyframe while the picture waits.
                const auto resync_now = sceKernelGetProcessTime();
                if (resync_now - video_resync_notify_us_ >= 500000ull) {
                    video_resync_notify_us_ = resync_now;
                    __atomic_store_n(&video_host_notify_, true, __ATOMIC_RELEASE);
                }
                sceKernelUsleep(250);
                continue;
            }
            video_au_skipped_ += newest - video_au_read_;
            video_au_read_ = newest;
            resyncing = false;
            ++video_resyncs_;
            if (log_)
                std::fprintf(log_, "video resync %llu at keyframe (skipped total=%llu)\n",
                    static_cast<unsigned long long>(video_resyncs_),
                    static_cast<unsigned long long>(video_au_skipped_));
        }
        if (video_au_read_ == write) {
            sceKernelUsleep(250);
            continue;
        }
        const unsigned slot = video_au_read_ % video_au_slots_;
        const bool keyframe = video_au_keyframe_[slot];
        const auto* au = video_au_[slot].data();
        const auto au_size = video_au_size_[slot];
        const auto au_frame_id = video_au_frame_id_[slot];
        const auto au_timestamp = video_au_timestamp_[slot];
        if (video_decoder_ready_ && au_size) {
            // The decoder consumes the access unit from direct memory. Two
            // staging buffers rotate so a pipelined worker never reads an AU
            // that the next iteration is overwriting.
            video_au_staging_index_ = (video_au_staging_index_ + 1) % video_au_staging_count_;
            void* au_input = video_au_staging_[video_au_staging_index_];
            if (!au_input || au_size > video_au_staging_bytes_) {
                au_input = const_cast<std::uint8_t*>(au);
            } else {
                std::memcpy(au_input, au, au_size);
            }
            // Framebuffers rotate as well: never hand the decoder a buffer the
            // conversion worker may still be reading (two buffers: one is
            // decoded while the other is being converted).
            const unsigned next_buffer = (video_frame_buffer_index_ + 1) % video_frame_buffer_count_;
            bool buffer_free = true;
            while (__atomic_load_n(&frame_buffer_busy_[next_buffer], __ATOMIC_ACQUIRE)) {
                if (__atomic_load_n(&video_thread_stop_, __ATOMIC_ACQUIRE)) { buffer_free = false; break; }
                sceKernelUsleep(100);
            }
            if (!buffer_free) break;
            video_frame_buffer_index_ = next_buffer;
            auto& input = block_input();
            auto& buffer = block_buffer();
            auto& output = block_output();
            input = Vdec2InputData{};
            input.thisSize = sizeof(Vdec2InputData);
            input.auData = au_input;
            input.auSize = au_size;
            input.ptsData = static_cast<std::uint64_t>(au_timestamp) * 1000ull;
            input.dtsData = input.ptsData;
            buffer = Vdec2FrameBuffer{};
            buffer.thisSize = sizeof(Vdec2FrameBuffer);
            buffer.frameBuffer = video_frame_buffers_[video_frame_buffer_index_];
            buffer.frameBufferSize = video_frame_buffer_stride_;
            output = Vdec2OutputInfo{};
            output.thisSize = sizeof(Vdec2OutputInfo);
            if (video_stall_remaining_) {
                // Artificial warm-up stall used to exercise loss recovery.
                --video_stall_remaining_;
                sceKernelUsleep(static_cast<unsigned>(video_stall_us_));
            }
            const bool trace = log_ && video_au_decoded_ < 4 && video_decode_errors_ < 2;
            if (trace) std::fprintf(log_, "video decode enter au=%zu\n", au_size);
            const auto decode_start = sceKernelGetProcessTime();
            const auto result = sceVideodec2Decode(g_video_decoder2, &input, &buffer, &output);
            const auto decode_us = sceKernelGetProcessTime() - decode_start;
            ++g_video_decoder_serial;
            if (trace) std::fprintf(log_,
                "video decode leave result=0x%08x valid=%u accepted=%u fb=%p format=%u\n",
                unsigned(result), unsigned(output.isValid), unsigned(buffer.isAccepted),
                output.frameBuffer, unsigned(output.frameFormat));
            if (result != 0 || (output.isValid && output.isErrorFrame)) {
                ++video_decode_errors_;
                // References are unreliable after a failed decode: wait for
                // the next keyframe and ask the host for one.
                resyncing = true;
                __atomic_store_n(&video_host_notify_, true, __ATOMIC_RELEASE);
                if (log_ && video_decode_errors_ <= 8)
                    std::fprintf(log_, "video decode error=0x%08x error_frame=%u au=%zu key=%u\n",
                        unsigned(result), unsigned(output.isErrorFrame), au_size, keyframe ? 1 : 0);
            } else if (output.isValid && !output.isErrorFrame) {
                ++video_au_decoded_;
                ++video_decode_ready_;
                ++video_decode_frames_;
                video_decode_time_total_ += decode_us;
                if (decode_us > video_decode_time_max_) video_decode_time_max_ = decode_us;
                video_last_decoded_frame_id_ = au_frame_id;
                video_last_decoded_frame_id_valid_ = 1;
                const auto pitch = output.framePitchInBytes ? output.framePitchInBytes :
                    (output.framePitch ? output.framePitch : video_width_);
                const auto aligned_height = output.frameHeight ? output.frameHeight : video_height_;
                const auto* decoded = output.frameBuffer ?
                    static_cast<const std::uint8_t*>(output.frameBuffer) :
                    static_cast<const std::uint8_t*>(video_frame_buffers_[video_frame_buffer_index_]);
                if (video_dump_enabled_ && video_dump_count_ < 3 &&
                    frames_published() % 150 == 0) {
                    const unsigned index = video_dump_count_;
                    ++video_dump_count_;
                    char path[128];
                    std::snprintf(path, sizeof(path), "/data/steamlink-video%u.au", index);
                    if (FILE* file = std::fopen(path, "wb")) {
                        std::fwrite(au, 1, au_size, file);
                        std::fclose(file);
                    }
                    const auto dump_size = std::size_t(pitch) * aligned_height * 3 / 2;
                    std::size_t copy_size = dump_size;
                    if (output.frameBuffer && output.frameBufferSize &&
                        std::size_t(output.frameBufferSize) < copy_size)
                        copy_size = std::size_t(output.frameBufferSize);
                    std::snprintf(path, sizeof(path), "/data/steamlink-video%u.nv12", index);
                    if (FILE* file = std::fopen(path, "wb")) {
                        // The GPU wrote this buffer: drop stale CPU lines before
                        // the diagnostic read (cacheable ONION framebuffer).
                        invalidate_cpu_range(decoded, copy_size);
                        std::fwrite(decoded, 1, copy_size, file);
                        std::fclose(file);
                        if (log_) std::fprintf(log_,
                            "video dump %u serial=%llu au=%zuB pitch=%u height=%u format=%u fb=%p fbSize=%llu bytes=%zu\n",
                            index, static_cast<unsigned long long>(frames_published()), au_size,
                            pitch, aligned_height, unsigned(output.frameFormat), decoded,
                            static_cast<unsigned long long>(output.frameBufferSize), copy_size);
                    }
                }
                if (video_convert_thread_running_) {
                    // Hand the decoded frame to the conversion worker and go
                    // straight to the next access unit: the ~10 ms hardware
                    // decode and the ~6.7 ms CPU conversion overlap, which is
                    // what keeps 1080p60 inside the 16.7 ms frame budget.
                    // The worker clears the state as soon as it copied the job
                    // into locals, so this wait is empty in steady state and
                    // the hand-off fields can never be overwritten mid-job.
                    bool worker_ready = true;
                    while (__atomic_load_n(&convert_job_state_, __ATOMIC_ACQUIRE) == 1) {
                        if (__atomic_load_n(&video_thread_stop_, __ATOMIC_ACQUIRE)) {
                            worker_ready = false;
                            break;
                        }
                        sceKernelUsleep(50);
                    }
                    if (!worker_ready) break;
                    convert_job_frame_buffer_ = video_frame_buffer_index_;
                    convert_job_luma_ = decoded;
                    convert_job_stride_ = pitch;
                    convert_job_chroma_offset_ = std::size_t(pitch) * aligned_height;
                    __atomic_store_n(&frame_buffer_busy_[video_frame_buffer_index_], 1,
                        __ATOMIC_RELEASE);
                    __atomic_store_n(&convert_job_state_, 1, __ATOMIC_RELEASE);
                } else {
                    // Fallback (the worker thread could not be created):
                    // convert inline like the single-threaded pipeline did.
                    const unsigned out = acquire_display_slot();
                    const auto convert_start = sceKernelGetProcessTime();
                    if (out != slot_count_invalid) {
                        invalidate_cpu_range(decoded, std::size_t(pitch) * aligned_height * 3 / 2);
                        convert_video_frame(decoded, pitch, std::size_t(pitch) * aligned_height,
                            display_slots_[out]);
                        video_slot_publish_us_[out] = sceKernelGetProcessTime();
                        publish_display_slot(out);
                    } else {
                        // Every display buffer is busy (the flip is slower than
                        // the decoder). Decoding continues so the reference
                        // chain stays intact; only this presentation is skipped.
                        ++video_present_skipped_;
                    }
                    const auto convert_us = sceKernelGetProcessTime() - convert_start;
                    video_convert_time_total_ += convert_us;
                    if (convert_us > video_convert_time_max_) video_convert_time_max_ = convert_us;
                }
                if (log_ && video_decode_frames_ % 120 == 0)
                    std::fprintf(log_,
                        "video stats frames=%llu decode_avg=%lluus decode_max=%lluus convert_avg=%lluus convert_max=%lluus q=%llu qmax=%u overflow=%llu drops=%llu skipped=%llu peskip=%llu resyncs=%llu errors=%llu keyframes=%llu\n",
                        static_cast<unsigned long long>(video_decode_frames_),
                        static_cast<unsigned long long>(video_decode_time_total_ / video_decode_frames_),
                        static_cast<unsigned long long>(video_decode_time_max_),
                        static_cast<unsigned long long>(video_decode_frames_ ?
                            video_convert_time_total_ / video_decode_frames_ : 0),
                        static_cast<unsigned long long>(video_convert_time_max_),
                        static_cast<unsigned long long>(video_au_write_ - video_au_read_),
                        video_queue_high_,
                        static_cast<unsigned long long>(video_overflow_events_),
                        static_cast<unsigned long long>(video_au_dropped_),
                        static_cast<unsigned long long>(video_au_skipped_),
                        static_cast<unsigned long long>(video_present_skipped_),
                        static_cast<unsigned long long>(video_resyncs_),
                        static_cast<unsigned long long>(video_decode_errors_),
                        static_cast<unsigned long long>(video_keyframes_));
                if (log_ && (frames_published() <= 3 || frames_published() % 120 == 0))
                    std::fprintf(log_,
                        "video frame ready=%llu decoded=%llu au=%zu size=%ux%u pitch=%u format=%u key=%u\n",
                        static_cast<unsigned long long>(frames_published()),
                        static_cast<unsigned long long>(video_au_decoded_), au_size,
                        unsigned(output.frameWidth), unsigned(output.frameHeight), pitch,
                        unsigned(output.frameFormat), keyframe ? 1 : 0);
            } else {
                ++video_decode_ready_;
            }
        }
        ++video_au_read_;
    }
}

// ---- conversion worker -------------------------------------------------------
// The decode thread hands each decoded frame over and immediately starts the
// next access unit; this thread converts into a display buffer meanwhile. At
// 1080p the serialized pipeline measured decode ~9.9 ms + convert ~6.7 ms on
// the console: over the 16.7 ms frame budget, which built a 24-frame backlog
// (qmax=24, ~400 ms of video delay, the input delay reported in the physical
// test).
void* NativeStreaming::video_convert_thread_entry(void* context) {
    auto* client = static_cast<NativeStreaming*>(context);
    client->video_convert_thread_loop();
    __atomic_store_n(&client->video_convert_thread_exited_, true, __ATOMIC_RELEASE);
    return nullptr;
}

void NativeStreaming::video_convert_thread_loop() {
    for (;;) {
        if (__atomic_load_n(&video_thread_stop_, __ATOMIC_ACQUIRE)) break;
        if (__atomic_load_n(&convert_job_state_, __ATOMIC_ACQUIRE) != 1) {
            sceKernelUsleep(200);
            continue;
        }
        const auto frame_buffer = convert_job_frame_buffer_;
        const auto* luma = convert_job_luma_;
        const auto stride = convert_job_stride_;
        const auto chroma_offset = convert_job_chroma_offset_;
        // The job fields are in locals: clear the state so the decode thread
        // may hand over the next frame while this conversion runs.
        __atomic_store_n(&convert_job_state_, 0, __ATOMIC_RELEASE);
        const auto convert_start = sceKernelGetProcessTime();
        if (luma && stride) {
            // The GPU wrote this buffer: drop stale lines on the thread that
            // reads it (cacheable ONION framebuffer).
            invalidate_cpu_range(luma, chroma_offset + chroma_offset / 2);
            const unsigned out = acquire_display_slot();
            if (out != slot_count_invalid) {
                convert_video_frame(luma, stride, chroma_offset, display_slots_[out]);
                video_slot_publish_us_[out] = sceKernelGetProcessTime();
                publish_display_slot(out);
            } else {
                // Every display buffer is in flight; decoding continues so the
                // reference chain stays intact, only this picture is skipped.
                ++video_present_skipped_;
            }
        }
        const auto convert_us = sceKernelGetProcessTime() - convert_start;
        video_convert_time_total_ += convert_us;
        if (convert_us > video_convert_time_max_) video_convert_time_max_ = convert_us;
        __atomic_store_n(&frame_buffer_busy_[frame_buffer], 0, __ATOMIC_RELEASE);
    }
}

bool NativeStreaming::start_video_decoder(FILE* log) {
    if (video_decoder_ready_) return true;
    if (log) std::fprintf(log, "video decoder: start size=%ux%u\n",
        unsigned(video_width_), unsigned(video_height_));
    video_dump_enabled_ = false;
    video_dump_count_ = 0;
    video_stall_remaining_ = 0;
    video_stall_us_ = 0;
    if (FILE* marker = std::fopen("/data/steamlink-video-dump.txt", "r")) {
        video_dump_enabled_ = true;
        std::fclose(marker);
        if (log) std::fprintf(log, "video decoder: extended frame dump enabled\n");
    }
    if (FILE* marker = std::fopen("/data/steamlink-video-stall.txt", "r")) {
        unsigned count = 40;
        unsigned long delay = 170000;
        if (std::fscanf(marker, "%u %lu", &count, &delay) != 2) { count = 40; delay = 170000; }
        std::fclose(marker);
        video_stall_remaining_ = count;
        video_stall_us_ = delay;
        if (log) std::fprintf(log, "video decoder: artificial stall=%u frames of %luus\n",
            count, delay);
    }
    // The decoder library lives in a system module; other apps may have loaded
    // it already, so both calls are best-effort and only logged.
    const auto module_decoder = sceSysmoduleLoadModule(ORBIS_SYSMODULE_VIDEODEC2);
    const auto module_arbitration = sceSysmoduleLoadModule(ORBIS_SYSMODULE_VIDEO_DECODER_ARBITRATION);
    if (log) std::fprintf(log, "video decoder modules videodec2=%d arbitration=%d\n",
        module_decoder, module_arbitration);
    const auto round_up = [](std::size_t value, std::size_t to) {
        return (value + to - 1) / to * to;
    };
    const auto release_memory = [&]() {
        if (video_compute_queue_) {
            const auto released = sceVideodec2ReleaseComputeQueue(video_compute_queue_);
            if (log) std::fprintf(log, "video decoder compute queue release=%d\n", released);
            video_compute_queue_ = nullptr;
        }
        if (video_decoder_memory_) {
            sceKernelMunmap(video_decoder_memory_, video_decoder_memory_size_);
            sceKernelReleaseDirectMemory(static_cast<off_t>(video_decoder_memory_offset_),
                video_decoder_memory_size_);
            video_decoder_memory_ = nullptr;
        }
        if (video_cpu_memory_) {
            sceKernelMunmap(video_cpu_memory_, video_cpu_memory_size_);
            sceKernelReleaseDirectMemory(static_cast<off_t>(video_cpu_memory_offset_),
                video_cpu_memory_size_);
            video_cpu_memory_ = nullptr;
        }
        if (video_frame_buffer_memory_) {
            sceKernelMunmap(video_frame_buffer_memory_, video_frame_buffer_memory_size_);
            sceKernelReleaseDirectMemory(static_cast<off_t>(video_frame_buffer_memory_offset_),
                video_frame_buffer_memory_size_);
            video_frame_buffer_memory_ = nullptr;
            for (auto*& buffer : video_frame_buffers_) buffer = nullptr;
            video_frame_buffer_stride_ = 0;
        }
        if (video_au_staging_memory_) {
            sceKernelMunmap(video_au_staging_memory_, video_au_staging_memory_size_);
            sceKernelReleaseDirectMemory(static_cast<off_t>(video_au_staging_memory_offset_),
                video_au_staging_memory_size_);
            video_au_staging_memory_ = nullptr;
            for (auto*& staging : video_au_staging_) staging = nullptr;
        }
        if (video_compute_memory_) {
            sceKernelMunmap(video_compute_memory_, video_compute_memory_size_);
            sceKernelReleaseDirectMemory(static_cast<off_t>(video_compute_memory_offset_),
                video_compute_memory_size_);
            video_compute_memory_ = nullptr;
        }
    };
    // Resource type 1 needs a compute queue: the console rejects a null
    // decoderCfg->computeQueue with 0x811D0110 before validating anything else,
    // so the queue is created and assigned before probing decoder configs.
    {
        Vdec2ComputeMemory compute_memory{};
        compute_memory.thisSize = sizeof(Vdec2ComputeMemory);
        const auto compute_query = sceVideodec2QueryComputeMemoryInfo(&compute_memory);
        std::size_t compute_size = std::size_t(compute_memory.cpuGpuMemorySize);
        if (compute_query != 0 || !compute_size) compute_size = 16u * 1024 * 1024;
        constexpr std::size_t limit_compute = 64u * 1024 * 1024;
        if (compute_size > limit_compute) {
            if (log) std::fprintf(log, "video decoder compute clamped from %zu\n", compute_size);
            compute_size = limit_compute;
        }
        if (log) std::fprintf(log, "video decoder compute: query=%d bytes=%zu\n",
            compute_query, compute_size);
        constexpr std::size_t compute_alignment = 0x200000;
        const auto compute_slice = round_up(compute_size, compute_alignment);
        off_t compute_offset = 0;
        // ONION: the compute queue lives in CPU/GPU shared cacheable memory
        // (the library rejects non-ONION cpuGpu memory with 0x811D0109).
        const auto compute_allocate = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(),
            compute_slice, compute_alignment, 0, &compute_offset);
        if (compute_allocate < 0) {
            if (log) std::fprintf(log, "video decoder compute allocate=%d bytes=%zu\n",
                compute_allocate, compute_slice);
            return false;
        }
        void* compute_mapped = nullptr;
        const auto compute_map = sceKernelMapDirectMemory(&compute_mapped, compute_slice, 0x33, 0,
            compute_offset, compute_alignment);
        if (compute_map < 0) {
            if (log) std::fprintf(log, "video decoder compute map=%d\n", compute_map);
            sceKernelReleaseDirectMemory(compute_offset, compute_slice);
            return false;
        }
        video_compute_memory_ = compute_mapped;
        video_compute_memory_size_ = compute_slice;
        video_compute_memory_offset_ = static_cast<std::size_t>(compute_offset);
        compute_memory.cpuGpuMemory = compute_mapped;
        compute_memory.cpuGpuMemorySize = compute_slice;
        Vdec2ComputeConfig compute_config{};
        compute_config.thisSize = sizeof(Vdec2ComputeConfig);
        compute_config.checkMemoryType = false;
        for (std::uint16_t pipe = 0; pipe <= 1 && !video_compute_queue_; ++pipe) {
            for (std::uint16_t queue = 0; queue <= 2 && !video_compute_queue_; ++queue) {
                compute_config.computePipeId = pipe;
                compute_config.computeQueueId = queue;
                void* compute_queue = nullptr;
                const auto queue_result = sceVideodec2AllocateComputeQueue(&compute_config,
                    &compute_memory, &compute_queue);
                if (log) std::fprintf(log,
                    "video decoder compute: allocate queue pipe=%u queue=%u result=%d handle=%p\n",
                    unsigned(pipe), unsigned(queue), queue_result, compute_queue);
                if (queue_result == 0 && compute_queue) {
                    video_compute_queue_ = compute_queue;
                } else if (queue_result != vdec2_error_compute_pipe &&
                           queue_result != vdec2_error_compute_queue_id) {
                    break;
                }
            }
        }
        if (!video_compute_queue_) {
            if (log) std::fprintf(log, "video decoder compute queue unavailable\n");
            release_memory();
            return false;
        }
    }
    auto& config = block_config();
    auto& memory = block_memory();
    config = Vdec2DecoderConfig{};
    config.thisSize = sizeof(Vdec2DecoderConfig);
    config.resourceType = 0;
    config.codecType = 1; // AVC
    config.maxFrameWidth = static_cast<std::int32_t>(video_width_ ? video_width_ : 1920);
    config.maxFrameHeight = static_cast<std::int32_t>(video_height_ ? video_height_ : 1080);
    config.maxDpbFrameCount = 4;
    config.decodePipelineDepth = 1;
    config.optimizeProgressiveVideo = true;
    config.checkMemoryType = false;
    config.computeQueue = video_compute_queue_;
    // The console library validates resource_type, then profile/level, then
    // cpu_thread_priority and the affinity mask (each produced its own error
    // code), so probe the documented combinations and keep the first accepted.
    struct VdecProbeInfo {
        std::uint32_t resource;
        std::uint32_t profile;
        std::uint32_t level;
        std::int32_t priority;
        std::uint64_t affinity;
    };
    const VdecProbeInfo probes[] = {
        {1, 100, 42, 700, 0},        // PS4 default pthread priority
        {1, 100, 42, 400, 0},
        {1, 100, 42, 500, 0},
        {1, 100, 42, 600, 0},
        {1, 100, 42, 300, 0},
        {1, 100, 42, 256, 0},
        {1, 100, 42, 255, 0},
        {1, 100, 42, 200, 0},
        {1, 100, 42, 128, 0},
        {1, 100, 42, 100, 0},
        {1, 100, 42, 64, 0},
        {1, 100, 42, 16, 0},
        {1, 100, 42, 2, 0},
        {1, 100, 42, 1, 0},
        {1, 100, 42, 700, 0x1},
        {1, 100, 42, 700, 0xFF},
        {1, 100, 42, 700, 0x3F},
        {1, 77, 42, 700, 0},
        {1, 66, 31, 700, 0},
        {1, 100, 51, 700, 0},
    };
    constexpr std::size_t probe_count = sizeof(probes) / sizeof(probes[0]);
    std::size_t accepted = probe_count;
    for (std::size_t index = 0; index < probe_count; ++index) {
        config.resourceType = probes[index].resource;
        config.profile = probes[index].profile;
        config.maxLevel = probes[index].level;
        config.cpuThreadPriority = probes[index].priority;
        config.cpuAffinityMask = probes[index].affinity;
        memory = Vdec2DecoderMemory{};
        memory.thisSize = sizeof(Vdec2DecoderMemory);
        if (log) std::fprintf(log,
            "video decoder: query enter resource=%u profile=%u level=%u priority=%d affinity=0x%llx\n",
            probes[index].resource, probes[index].profile, probes[index].level,
            probes[index].priority,
            static_cast<unsigned long long>(probes[index].affinity));
        const auto query = sceVideodec2QueryDecoderMemoryInfo(&config, &memory);
        if (log) std::fprintf(log,
            "video decoder query=%d cpuGpu=%llu cpu=%llu gpu=%llu frameBuffer=%llu align=%u\n",
            query, static_cast<unsigned long long>(query == 0 ? memory.cpuGpuMemorySize : 0),
            static_cast<unsigned long long>(query == 0 ? memory.cpuMemorySize : 0),
            static_cast<unsigned long long>(query == 0 ? memory.gpuMemorySize : 0),
            static_cast<unsigned long long>(query == 0 ? memory.maxFrameBufferSize : 0),
            query == 0 ? memory.frameBufferAlignment : 0);
        if (query == 0) {
            accepted = index;
            break;
        }
    }
    if (accepted == probe_count) {
        if (log) std::fprintf(log, "video decoder: no accepted configuration\n");
        release_memory();
        return false;
    }
    const auto pitch = (std::size_t(config.maxFrameWidth) + 63) / 64 * 64;
    const auto aligned_height = (std::size_t(config.maxFrameHeight) + 15) / 16 * 16;
    std::size_t cpu_gpu_size = std::size_t(memory.cpuGpuMemorySize ? memory.cpuGpuMemorySize :
        48u * 1024 * 1024);
    std::size_t cpu_size = std::size_t(memory.cpuMemorySize ? memory.cpuMemorySize :
        16u * 1024 * 1024);
    std::size_t gpu_size = std::size_t(memory.gpuMemorySize ? memory.gpuMemorySize :
        16u * 1024 * 1024);
    std::size_t frame_size = std::size_t(memory.maxFrameBufferSize);
    // The picture info is stored past the NV12 image and the decoder may write
    // with 64-pixel-aligned rows and 16-line-aligned height.
    const auto worst_case = pitch * aligned_height * 3 / 2 + 0x4000 + 0x78;
    if (frame_size < worst_case) frame_size = worst_case;
    // The queried sizes come from the system library; clamp absurd values so a
    // malformed answer cannot overflow the allocation arithmetic.
    constexpr std::size_t limit_cpu_gpu = 160u * 1024 * 1024;
    constexpr std::size_t limit_cpu = 64u * 1024 * 1024;
    constexpr std::size_t limit_gpu = 64u * 1024 * 1024;
    constexpr std::size_t limit_frame = 16u * 1024 * 1024;
    if (cpu_gpu_size > limit_cpu_gpu) {
        if (log) std::fprintf(log, "video decoder cpuGpu clamped from %zu\n", cpu_gpu_size);
        cpu_gpu_size = limit_cpu_gpu;
    }
    if (cpu_size > limit_cpu) {
        if (log) std::fprintf(log, "video decoder cpu clamped from %zu\n", cpu_size);
        cpu_size = limit_cpu;
    }
    if (gpu_size > limit_gpu) {
        if (log) std::fprintf(log, "video decoder gpu clamped from %zu\n", gpu_size);
        gpu_size = limit_gpu;
    }
    if (frame_size > limit_frame) {
        if (log) std::fprintf(log, "video decoder frame clamped from %zu\n", frame_size);
        frame_size = limit_frame;
    }
    constexpr std::size_t alignment = 0x200000;
    // PS4 direct-memory types: 0 = ONION (cacheable, CPU+GPU), 3 = WC_GARLIC
    // (write-combining). The console measured ~150 ms per Decode when the
    // decoder's CPU working areas lived in WC_GARLIC (entropy parsing over
    // uncached memory); the Moonlight PS4 client fixes the same failure by
    // allocating cpu/cpuGpu/AU in ONION and only gpuMemory in GARLIC.
    constexpr std::int32_t dmem_onion = 0;
    constexpr std::int32_t dmem_garlic = 3;
    constexpr std::int32_t dmem_prot_rw = 0x33;
    const auto allocate_mapped = [&](std::size_t bytes, std::int32_t type, void** mapped_out,
                                     off_t* offset_out, std::size_t* size_out) {
        const auto slice = round_up(bytes, alignment);
        off_t offset = 0;
        const auto allocate = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(),
            slice, alignment, type, &offset);
        if (allocate < 0) {
            if (log) std::fprintf(log, "video decoder allocate type=%d bytes=%zu result=%d\n",
                type, slice, allocate);
            return false;
        }
        void* mapped = nullptr;
        const auto map = sceKernelMapDirectMemory(&mapped, slice, dmem_prot_rw, 0, offset,
            alignment);
        if (map < 0) {
            if (log) std::fprintf(log, "video decoder map type=%d bytes=%zu result=%d\n",
                type, slice, map);
            sceKernelReleaseDirectMemory(offset, slice);
            return false;
        }
        *mapped_out = mapped;
        *offset_out = offset;
        *size_out = slice;
        return true;
    };
    void* cpu_gpu_mapped = nullptr;
    void* cpu_mapped = nullptr;
    void* gpu_mapped = nullptr;
    off_t cpu_gpu_offset = 0;
    off_t cpu_offset = 0;
    off_t gpu_offset = 0;
    std::size_t cpu_gpu_slice = 0;
    std::size_t cpu_slice = 0;
    std::size_t gpu_slice = 0;
    if (!allocate_mapped(cpu_gpu_size, dmem_onion, &cpu_gpu_mapped, &cpu_gpu_offset, &cpu_gpu_slice) ||
        !allocate_mapped(cpu_size, dmem_onion, &cpu_mapped, &cpu_offset, &cpu_slice) ||
        !allocate_mapped(gpu_size, dmem_garlic, &gpu_mapped, &gpu_offset, &gpu_slice)) {
        if (cpu_gpu_mapped)
            sceKernelReleaseDirectMemory(cpu_gpu_offset, cpu_gpu_slice);
        if (cpu_mapped)
            sceKernelReleaseDirectMemory(cpu_offset, cpu_slice);
        if (gpu_mapped)
            sceKernelReleaseDirectMemory(gpu_offset, gpu_slice);
        return false;
    }
    video_decoder_memory_ = cpu_gpu_mapped;
    video_decoder_memory_size_ = cpu_gpu_slice;
    video_decoder_memory_offset_ = static_cast<std::size_t>(cpu_gpu_offset);
    video_cpu_memory_ = cpu_mapped;
    video_cpu_memory_size_ = cpu_slice;
    video_cpu_memory_offset_ = static_cast<std::size_t>(cpu_offset);
    memory.cpuGpuMemory = cpu_gpu_mapped;
    memory.cpuGpuMemorySize = cpu_gpu_slice;
    memory.cpuMemory = cpu_mapped;
    memory.cpuMemorySize = cpu_slice;
    memory.gpuMemory = gpu_mapped;
    memory.gpuMemorySize = gpu_slice;
    if (log) std::fprintf(log,
        "video decoder memory: queue=%p cpuGpu=%p/%zu(ONION) cpu=%p/%zu(ONION) gpu=%p/%zu(GARLIC)\n",
        video_compute_queue_, memory.cpuGpuMemory, cpu_gpu_slice, memory.cpuMemory, cpu_slice,
        memory.gpuMemory, gpu_slice);
    // Decoder framebuffers: one per pipeline slot plus a spare, ONION so the
    // CPU reads them without the WC penalty (Moonlight measured 50-70 ms per
    // 1080p frame bouncing out of WC_GARLIC).
    {
        std::size_t fb_alignment = std::size_t(memory.frameBufferAlignment);
        if (fb_alignment < 0x1000) fb_alignment = 0x1000;
        const auto stride = round_up(frame_size + 0x1000, fb_alignment);
        const auto total = stride * video_frame_buffer_count_;
        void* mapped = nullptr;
        off_t offset = 0;
        std::size_t size = 0;
        if (!allocate_mapped(total, dmem_onion, &mapped, &offset, &size)) {
            release_memory();
            return false;
        }
        video_frame_buffer_memory_ = mapped;
        video_frame_buffer_memory_size_ = size;
        video_frame_buffer_memory_offset_ = static_cast<std::size_t>(offset);
        video_frame_buffer_stride_ = stride;
        video_frame_buffer_index_ = 0;
        for (unsigned i = 0; i < video_frame_buffer_count_; ++i)
            video_frame_buffers_[i] = static_cast<std::uint8_t*>(mapped) + stride * i;
        if (log) std::fprintf(log,
            "video decoder framebuffers=%u stride=%zu frame=%zu total=%zu(ONION)\n",
            video_frame_buffer_count_, stride, frame_size, size);
    }
    // Access-unit staging: the decoder parses the bitstream from direct
    // memory, so it must be cacheable too (ONION), with two rotating buffers.
    {
        const auto total = video_au_staging_bytes_ * video_au_staging_count_;
        void* mapped = nullptr;
        off_t offset = 0;
        std::size_t size = 0;
        if (!allocate_mapped(total, dmem_onion, &mapped, &offset, &size)) {
            release_memory();
            return false;
        }
        video_au_staging_memory_ = mapped;
        video_au_staging_memory_size_ = size;
        video_au_staging_memory_offset_ = static_cast<std::size_t>(offset);
        video_au_staging_index_ = 0;
        for (unsigned i = 0; i < video_au_staging_count_; ++i)
            video_au_staging_[i] = static_cast<std::uint8_t*>(mapped) + video_au_staging_bytes_ * i;
        if (log) std::fprintf(log, "video decoder AU staging=%zu x%u (ONION)\n",
            video_au_staging_bytes_, video_au_staging_count_);
    }
    bool created = false;
    for (std::size_t step = 0; step < probe_count && !created; ++step) {
        const auto& probe = probes[(accepted + step) % probe_count];
        config.resourceType = probe.resource;
        config.profile = probe.profile;
        config.maxLevel = probe.level;
        config.cpuThreadPriority = probe.priority;
        config.cpuAffinityMask = probe.affinity;
        // decode_pipeline_depth is validated too; retry it only when the
        // library reports that specific error.
        const std::uint32_t depths[] = {1u, 0u, 2u, 4u};
        for (const auto depth : depths) {
            config.decodePipelineDepth = depth;
            void* decoder = nullptr;
            if (log) std::fprintf(log,
                "video decoder: create enter resource=%u profile=%u level=%u priority=%d affinity=0x%llx depth=%u codec=%u\n",
                probe.resource, probe.profile, probe.level, probe.priority,
                static_cast<unsigned long long>(probe.affinity), depth, config.codecType);
            const auto create = sceVideodec2CreateDecoder(&config, &memory, &decoder);
            if (log) std::fprintf(log, "video decoder create result=%d handle=%p\n",
                create, decoder);
            if (create == 0 && decoder) {
                g_video_decoder2 = decoder;
                created = true;
                break;
            }
            if (create != vdec2_error_pipeline_depth) break;
        }
    }
    if (!created) {
        if (log) std::fprintf(log, "video decoder unavailable; hardware decode disabled\n");
        release_memory();
        return false;
    }
    video_decoder_ready_ = true;
    __atomic_store_n(&video_thread_exited_, false, __ATOMIC_RELEASE);
    __atomic_store_n(&video_convert_thread_exited_, false, __ATOMIC_RELEASE);
    video_au_write_ = 0;
    video_au_read_ = 0;
    video_decode_time_total_ = video_decode_time_max_ = video_decode_frames_ = 0;
    __atomic_store_n(&video_thread_stop_, false, __ATOMIC_RELEASE);
    // Conversion worker first: it consumes the frames the decoder publishes.
    convert_job_state_ = 0;
    convert_job_luma_ = nullptr;
    for (auto& busy : frame_buffer_busy_) busy = 0;
    {
        if (log) std::fprintf(log, "video decoder: convert thread create enter\n");
        OrbisPthreadAttr convert_attributes{};
        const auto convert_attr_init = scePthreadAttrInit(&convert_attributes);
        int convert_affinity = -1;
        if (convert_attr_init == 0)
            convert_affinity = scePthreadAttrSetaffinity(&convert_attributes, 1ull << 5);
        const auto convert_thread = scePthreadCreate(&video_convert_thread_,
            convert_attr_init == 0 ? &convert_attributes : nullptr,
            &NativeStreaming::video_convert_thread_entry, this, "steamlink-video-conv");
        if (convert_attr_init == 0) scePthreadAttrDestroy(&convert_attributes);
        video_convert_thread_running_ = convert_thread == 0;
        const auto convert_priority = video_convert_thread_running_ ?
            scePthreadSetprio(video_convert_thread_, 700) : -1;
        if (log) std::fprintf(log, "video decoder convert thread create=%d affinity=%d priority=%d\n",
            convert_thread, convert_affinity, convert_priority);
    }
    if (log) std::fprintf(log, "video decoder: thread create enter\n");
    OrbisPthreadAttr attributes{};
    const auto attr_init = scePthreadAttrInit(&attributes);
    int attr_affinity = -1;
    if (attr_init == 0) attr_affinity = scePthreadAttrSetaffinity(&attributes, 1ull << 4);
    const auto thread = scePthreadCreate(&video_thread_, attr_init == 0 ? &attributes : nullptr,
        &NativeStreaming::video_thread_entry, this, "steamlink-video-dec");
    if (attr_init == 0) scePthreadAttrDestroy(&attributes);
    video_thread_running_ = thread == 0;
    const auto priority_result = video_thread_running_ ? scePthreadSetprio(video_thread_, 700) : -1;
    if (log) std::fprintf(log, "video decoder thread create=%d affinity=%d priority=%d\n",
        thread, attr_affinity, priority_result);
    if (!video_thread_running_) {
        stop_video_decoder();
        return false;
    }
    return true;
}

void NativeStreaming::update_picture_recovery(FILE* log, steamlink::UiState& state, std::uint64_t now) {
    const auto picture = __atomic_load_n(&last_picture_us_, __ATOMIC_RELAXED);
    const auto last_progress = picture ? picture : video_started_us_;
    const auto age = last_progress && now >= last_progress ? now - last_progress : 0;
    state.picture_age_ms = age / 1000;
    state.video_gaps = video_packet_gaps_;
    state.media_queue_drops = __atomic_load_n(&media_queue_drops_, __ATOMIC_RELAXED);
    state.video_width = video_width_;
    state.video_height = video_height_;
    state.picture_recoveries = picture_recoveries_;
    state.decoder_restarts = decoder_restarts_;

    using Recovery = steamlink::PictureRecovery;
    const bool manual = picture_recovery_requested_;
    picture_recovery_requested_ = false;
    if (state.page != steamlink::UiPage::streaming) return;

    if (decoder_stop_requested_us_) {
        if ((!video_thread_running_ || __atomic_load_n(&video_thread_exited_, __ATOMIC_ACQUIRE)) &&
            (!video_convert_thread_running_ || __atomic_load_n(&video_convert_thread_exited_, __ATOMIC_ACQUIRE))) {
            stop_video_decoder();
            decoder_stop_requested_us_ = 0;
            recovery_requested_us_ = sceKernelGetProcessTime();
            if (start_video_decoder(log)) {
                state.picture_recovery = Recovery::restarting;
                __atomic_store_n(&video_resync_request_, true, __ATOMIC_RELEASE);
                __atomic_store_n(&video_host_notify_, true, __ATOMIC_RELEASE);
            } else {
                state.picture_recovery = Recovery::reconnect;
            }
        } else if (now - decoder_stop_requested_us_ >= 2000000 &&
                   state.picture_recovery != Recovery::reconnect) {
            state.picture_recovery = Recovery::reconnect;
            if (log) std::fprintf(log, "picture recovery: decoder worker is still busy\n");
        }
        return;
    }
    if (!media_negotiation_complete_ || video_codec_ != 4 || video_stop_us_ || !last_progress) {
        if (manual) state.picture_recovery = Recovery::reconnect;
        return;
    }
    if (recovery_requested_us_ && picture > recovery_requested_us_) {
        recovery_requested_us_ = 0;
        decoder_restarted_for_freeze_ = false;
        state.picture_recovery = Recovery::recovered;
        if (log) std::fprintf(log, "picture recovery: video frames resumed\n");
    }
    // A silent media socket has its own timeout. Avoid resetting the decoder
    // when the stream has stopped arriving altogether.
    const bool receiving = media_last_rx_us_ && now - media_last_rx_us_ <= 1000000;
    if (!receiving) {
        if (manual || recovery_requested_us_) state.picture_recovery = Recovery::reconnect;
        return;
    }
    if (!recovery_requested_us_ && (manual || age >= 2000000)) {
        recovery_requested_us_ = now;
        state.picture_recovery = Recovery::requesting;
        ++picture_recoveries_;
        __atomic_store_n(&video_resync_request_, true, __ATOMIC_RELEASE);
        __atomic_store_n(&video_host_notify_, true, __ATOMIC_RELEASE);
        if (log) std::fprintf(log, "picture recovery: requesting a fresh frame (manual=%d)\n", manual);
    } else if (recovery_requested_us_ && now >= recovery_requested_us_ &&
               now - recovery_requested_us_ >= 2000000) {
        if (decoder_restarted_for_freeze_) {
            state.picture_recovery = Recovery::reconnect;
            return;
        }
        decoder_restarted_for_freeze_ = true;
        decoder_stop_requested_us_ = now;
        state.picture_recovery = Recovery::restarting;
        ++decoder_restarts_;
        if (log) std::fprintf(log, "picture recovery: requesting video worker stop\n");
        // Keep polling input and media until both workers return. A worker
        // inside the decoder API must finish before we release its buffers.
        __atomic_store_n(&video_thread_stop_, true, __ATOMIC_RELEASE);
    }
}

void NativeStreaming::stop_video_decoder() {
    __atomic_store_n(&video_thread_stop_, true, __ATOMIC_RELEASE);
    if (video_thread_running_) {
        if (log_) std::fprintf(log_, "video shutdown: waiting for decoder thread\n");
        scePthreadJoin(video_thread_, nullptr);
        video_thread_running_ = false;
    }
    if (video_convert_thread_running_) {
        // The worker exits on its own after finishing the frame in flight.
        if (log_) std::fprintf(log_, "video shutdown: waiting for conversion thread\n");
        scePthreadJoin(video_convert_thread_, nullptr);
        video_convert_thread_running_ = false;
    }
    if (video_decoder_ready_) {
        if (log_) std::fprintf(log_, "video shutdown: deleting hardware decoder\n");
        const auto deleted = sceVideodec2DeleteDecoder(g_video_decoder2);
        if (log_) std::fprintf(log_, "video decoder delete=%d\n", deleted);
        g_video_decoder2 = nullptr;
        video_decoder_ready_ = false;
    }
    if (video_compute_queue_) {
        const auto released = sceVideodec2ReleaseComputeQueue(video_compute_queue_);
        if (log_) std::fprintf(log_, "video decoder compute queue release=%d\n", released);
        video_compute_queue_ = nullptr;
    }
    if (video_decoder_memory_) {
        sceKernelMunmap(video_decoder_memory_, video_decoder_memory_size_);
        sceKernelReleaseDirectMemory(static_cast<off_t>(video_decoder_memory_offset_),
            video_decoder_memory_size_);
        video_decoder_memory_ = nullptr;
    }
    if (video_cpu_memory_) {
        sceKernelMunmap(video_cpu_memory_, video_cpu_memory_size_);
        sceKernelReleaseDirectMemory(static_cast<off_t>(video_cpu_memory_offset_),
            video_cpu_memory_size_);
        video_cpu_memory_ = nullptr;
    }
    if (video_frame_buffer_memory_) {
        sceKernelMunmap(video_frame_buffer_memory_, video_frame_buffer_memory_size_);
        sceKernelReleaseDirectMemory(static_cast<off_t>(video_frame_buffer_memory_offset_),
            video_frame_buffer_memory_size_);
        video_frame_buffer_memory_ = nullptr;
        for (auto*& buffer : video_frame_buffers_) buffer = nullptr;
        video_frame_buffer_stride_ = 0;
    }
    if (video_au_staging_memory_) {
        sceKernelMunmap(video_au_staging_memory_, video_au_staging_memory_size_);
        sceKernelReleaseDirectMemory(static_cast<off_t>(video_au_staging_memory_offset_),
            video_au_staging_memory_size_);
        video_au_staging_memory_ = nullptr;
        for (auto*& staging : video_au_staging_) staging = nullptr;
    }
    if (video_compute_memory_) {
        sceKernelMunmap(video_compute_memory_, video_compute_memory_size_);
        sceKernelReleaseDirectMemory(static_cast<off_t>(video_compute_memory_offset_),
            video_compute_memory_size_);
        video_compute_memory_ = nullptr;
    }
    display_ready_slot_ = slot_count_invalid;
    display_shown_slot_ = slot_count_invalid;
}

void NativeStreaming::queue_raw_video_fragment(std::uint8_t type, std::uint16_t fragment,
    std::uint16_t sequence, const std::uint8_t* data, std::size_t size, FILE* log, std::uint64_t now) {
    for (const auto& queued : video_pending_fragments_)
        if (queued.sequence == sequence) return;
    VideoFragment packet;
    packet.type = type;
    packet.fragment = fragment;
    packet.sequence = sequence;
    packet.payload.assign(data, data + size);
    video_pending_fragments_.push_back(std::move(packet));

    if (video_pending_fragments_.size() > 2048)
        recover_video_fragments(log, "reorder window exhausted");
    drain_raw_video_fragments(log, now);
}

void NativeStreaming::recover_video_fragments(FILE* log, const char* reason) {
    ++video_packet_gaps_;
    if (log && (video_packet_gaps_ <= 5 || video_packet_gaps_ % 100 == 0))
        std::fprintf(log,
            "video reassembly recovery (%s) count=%llu pending=%zu expected=%u\n",
            reason,
            static_cast<unsigned long long>(video_packet_gaps_),
            video_pending_fragments_.size(), unsigned(video_message_next_sequence_));
    video_message_active_ = false;
    raw_video_message_.clear();
    // Fragment loss breaks the reference chain exactly like a dropped
    // access unit: the decoder thread will jump to the next keyframe and
    // the host is asked for one.
    __atomic_store_n(&video_resync_request_, true, __ATOMIC_RELEASE);
    __atomic_store_n(&video_host_notify_, true, __ATOMIC_RELEASE);
    // Recover at the newest queued message boundary. Retaining the oldest
    // boundary makes catch-up quadratic and leaves live video seconds behind.
    std::size_t boundary = video_pending_fragments_.size();
    for (std::size_t i = video_pending_fragments_.size(); i > 0; --i)
        if (video_pending_fragments_[i - 1].type == 3 ||
            video_pending_fragments_[i - 1].type == 5) {
            boundary = i - 1;
            break;
        }
    if (boundary)
        video_pending_fragments_.erase(video_pending_fragments_.begin(),
            video_pending_fragments_.begin() + boundary);
}

void NativeStreaming::drain_raw_video_fragments(FILE* log, std::uint64_t now) {
    for (;;) {
        std::size_t selected = video_pending_fragments_.size();
        if (video_message_active_) {
            for (std::size_t i = 0; i < video_pending_fragments_.size(); ++i)
                if (video_pending_fragments_[i].sequence == video_message_next_sequence_ &&
                    (video_pending_fragments_[i].type == 4 || video_pending_fragments_[i].type == 6)) {
                    selected = i;
                    break;
                }
        } else {
            for (std::size_t i = 0; i < video_pending_fragments_.size(); ++i)
                if (video_pending_fragments_[i].type == 3 || video_pending_fragments_[i].type == 5) {
                    selected = i;
                    break;
                }
        }
        if (selected == video_pending_fragments_.size()) return;

        video_fragment_progress_us_ = now;
        VideoFragment packet = std::move(video_pending_fragments_[selected]);
        video_pending_fragments_.erase(video_pending_fragments_.begin() + selected);
        if (!video_message_active_) {
            video_message_active_ = true;
            video_message_fragments_ = packet.fragment;
            video_message_next_sequence_ = std::uint16_t(packet.sequence + 1);
            video_message_last_sequence_ = std::uint16_t(packet.sequence + packet.fragment);
            raw_video_message_.clear();
            raw_video_message_.reserve(raw_video_.size() + 16384);
            // Keep the EStreamDataPacket byte: the frame-header parser needs
            // message[0] == 1 and the codec payload offset counts from there.
            if (!packet.payload.empty())
                raw_video_message_.insert(raw_video_message_.end(),
                    packet.payload.begin(), packet.payload.end());
            if (packet.fragment == 0) finish_raw_video_message(log);
        } else {
            raw_video_message_.insert(raw_video_message_.end(),
                packet.payload.begin(), packet.payload.end());
            video_message_next_sequence_ = std::uint16_t(packet.sequence + 1);
            if (packet.sequence == video_message_last_sequence_)
                finish_raw_video_message(log);
        }
    }
}

bool NativeStreaming::send_media_packet(const steamlink::Bytes& packet) {
    if (packet.empty() || media_socket_ < 0) return false;
    sockaddr_in target{};
    target.sin_len = sizeof(target);
    target.sin_family = ORBIS_NET_AF_INET;
    target.sin_port = sceNetHtons(static_cast<std::uint16_t>(stream_port_));
    if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &target.sin_addr.s_addr) != 1) return false;
    return sceNetSendto(media_socket_, packet.data(), packet.size(), 0,
        reinterpret_cast<OrbisNetSockaddr*>(&target), sizeof(target)) == static_cast<int>(packet.size());
}

// Builds a reliable control message (wire type 5), keeps a copy in the
// outgoing window and sends it. The host consumes control messages strictly in
// sequence order and only confirms them with cumulative ACKs (wire type 7), so
// a message that is lost must be resent from this window until the ACK covers
// it. Sending without the window stalled the channel on the first lost
// datagram and killed the virtual controller for the rest of the session.
bool NativeStreaming::send_control_packet(steamlink::StreamControl id,
                                          const steamlink::Bytes& body, FILE* log) {
    if (control_window_.full()) return false;
    const auto now = sceKernelGetProcessTime();
    const auto sequence = control_window_.next_sequence();
    const auto timestamp = static_cast<std::uint32_t>(now / 1000);
    const auto message = static_cast<std::uint32_t>(id);
    steamlink::Bytes packet;
    if (message == static_cast<std::uint32_t>(steamlink::StreamControl::authentication_request)) {
        // Special layout: version plus the HMAC-SHA256 token of the session key.
        packet = steamlink::stream_authentication_request(media_connection_id_,
            media_server_connection_id_, session_key_, timestamp, sequence);
    } else if (message == 1 || message == 2 || message == 6 || message == 7) {
        // IDs 1, 2, 6 and 7 stay unencrypted (SendControlMessage bitmask 0xc6).
        packet = steamlink::stream_plain_control_packet(media_connection_id_,
            media_server_connection_id_, id, body, timestamp, sequence);
    } else {
        packet = steamlink::stream_encrypted_control_packet(media_connection_id_,
            media_server_connection_id_, id, body, timestamp, sequence,
            session_key_, media_send_counter_++);
    }
    if (packet.empty()) return false;
    control_window_.store(packet, now);
    if (!send_media_packet(packet)) {
        if (log) std::fprintf(log, "media control send failed sequence=%u id=%u\n",
            unsigned(sequence), message);
        return false;
    }
    return true;
}

// Resends the oldest unacknowledged control packet once the timeout expires and
// rebuilds the media connection when the host stops confirming anything. A
// host whose expected sequence sits permanently behind the client's drops every
// later packet ("Received packet with expected sequence ..., dropped"), so the
// only recovery is a fresh channel: new connection id, handshake, counters and
// control window.
void NativeStreaming::control_retransmit_tick(FILE* log, steamlink::UiState& state,
                                              std::uint64_t now) {
    constexpr std::uint64_t retransmit_timeout_us = 60000ull;   // oldest packet age
    constexpr std::uint64_t retransmit_interval_us = 20000ull;  // at most one resend
    constexpr std::uint64_t stall_us = 5000000ull;              // 5 s without progress
    constexpr std::uint64_t reconnect_interval_us = 15000000ull;
    constexpr std::uint64_t reconnect_limit = 4; // per session, avoid a loop
    if (!media_connected_ || media_reconnect_requested_) return;
    std::uint16_t sequence = 0;
    std::uint64_t sent_us = 0;
    const auto* packet = control_window_.oldest_packet(&sequence, &sent_us);
    if (packet == nullptr) {
        return;
    }
    const auto age = now >= sent_us ? now - sent_us : 0;
    // The channel is dead only when the host keeps failing to confirm a full
    // window for seconds. Rebuilding the media connection then gives both sides
    // a fresh channel, which is the in-app equivalent of closing and reopening
    // the application.
    if (media_negotiation_complete_ && control_window_.full() && age >= stall_us &&
        now - control_last_reconnect_us_ >= reconnect_interval_us &&
        control_reconnects_ < reconnect_limit) {
        state.stream_detail = "Control channel unresponsive - reconnecting";
        request_media_reconnect(log, "Host is not acknowledging control messages");
        return;
    }
    if (age < retransmit_timeout_us) return;
    if (now - control_retransmit_last_us_ < retransmit_interval_us) return;
    control_retransmit_last_us_ = now;
    if (!send_media_packet(*packet)) return;
    ++control_retransmits_;
    control_window_.mark_sent(sequence, now);
    if (log && (control_retransmits_ <= 5 || control_retransmits_ % 200 == 0))
        std::fprintf(log, "media control retransmit sequence=%u age=%llums inflight=%u/%u\n",
            unsigned(sequence), static_cast<unsigned long long>(age / 1000),
            control_window_.in_flight(), control_window_.capacity());
}

// Drops the media connection so the next media tick rebuilds it from scratch
// (new connection id, handshake, encryption counters and control window). This
// is the in-app equivalent of closing and reopening the application, which was
// the only thing that recovered a desynchronized control channel before.
void NativeStreaming::request_media_reconnect(FILE* log, const char* reason) {
    if (media_reconnect_requested_) return;
    media_reconnect_requested_ = true;
    control_last_reconnect_us_ = sceKernelGetProcessTime();
    ++control_reconnects_;
    if (log) std::fprintf(log, "media reconnect requested reason=%s count=%llu\n",
        reason, static_cast<unsigned long long>(control_reconnects_));
}

bool NativeStreaming::start_media_receiver(FILE* log) {
    stop_media_receiver();
    media_queue_.clear();
    media_queue_.resize(media_queue_capacity_);
    __atomic_store_n(&media_queue_read_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&media_queue_write_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&media_queue_drops_, 0ull, __ATOMIC_RELAXED);
    media_queue_drops_reported_ = 0;
    __atomic_store_n(&media_receiver_stop_, false, __ATOMIC_RELEASE);
    OrbisPthreadAttr attributes{};
    const auto attr_init = scePthreadAttrInit(&attributes);
    int affinity_result = -1;
    int stack_result = -1;
    if (attr_init == 0) {
        affinity_result = scePthreadAttrSetaffinity(&attributes, 1ull << 5);
        stack_result = scePthreadAttrSetstacksize(&attributes, 256 * 1024);
    }
    const auto result = scePthreadCreate(&media_receiver_thread_, attr_init == 0 ? &attributes : nullptr,
        &NativeStreaming::media_receiver_entry, this, "steamlink-media-rx");
    if (attr_init == 0) scePthreadAttrDestroy(&attributes);
    media_receiver_running_ = result == 0;
    const auto priority_result = media_receiver_running_ ?
        scePthreadSetprio(media_receiver_thread_, 0x200) : -1;
    if (log) std::fprintf(log,
        "media receiver thread create=%d affinity=%d stack=%d priority=%d queue=%u bytes=%zu\n",
        result, affinity_result, stack_result, priority_result,
        media_queue_capacity_, media_queue_.size() * sizeof(MediaDatagram));
    return media_receiver_running_;
}
void NativeStreaming::stop_media_receiver() {
    if (media_receiver_running_) {
        __atomic_store_n(&media_receiver_stop_, true, __ATOMIC_RELEASE);
        if (log_) std::fprintf(log_, "media shutdown: waiting for receiver thread\n");
        scePthreadJoin(media_receiver_thread_, nullptr);
    }
    media_receiver_running_ = false;
    media_queue_.clear();
    __atomic_store_n(&media_queue_read_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&media_queue_write_, 0u, __ATOMIC_RELAXED);
}
void* NativeStreaming::media_receiver_entry(void* context) {
    static_cast<NativeStreaming*>(context)->media_receiver_loop();
    return nullptr;
}
void NativeStreaming::media_receiver_loop() {
    sockaddr_in expected{};
    if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &expected.sin_addr.s_addr) != 1) return;
    const auto expected_port = sceNetHtons(static_cast<std::uint16_t>(stream_port_));
    unsigned char buffer[1536];
    while (!__atomic_load_n(&media_receiver_stop_, __ATOMIC_ACQUIRE)) {
        sockaddr_in source{};
        OrbisNetSocklen_t length = sizeof(source);
        const auto count = sceNetRecvfrom(media_socket_, buffer, sizeof(buffer), 0,
            reinterpret_cast<OrbisNetSockaddr*>(&source), &length);
        if (count <= 0) {
            sceKernelUsleep(20);
            continue;
        }
        if (source.sin_addr.s_addr != expected.sin_addr.s_addr || source.sin_port != expected_port ||
            count > static_cast<int>(sizeof(buffer)))
            continue;
        const auto write = __atomic_load_n(&media_queue_write_, __ATOMIC_RELAXED);
        const auto next = (write + 1) % media_queue_capacity_;
        if (next == __atomic_load_n(&media_queue_read_, __ATOMIC_ACQUIRE)) {
            __atomic_add_fetch(&media_queue_drops_, 1ull, __ATOMIC_RELAXED);
            continue;
        }
        auto& slot = media_queue_[write];
        slot.size = static_cast<std::uint16_t>(count);
        std::memcpy(slot.data, buffer, static_cast<std::size_t>(count));
        __atomic_store_n(&media_queue_write_, next, __ATOMIC_RELEASE);
    }
}
int NativeStreaming::receive_media_packet(std::uint8_t* destination, std::size_t capacity) {
    if (!destination || !capacity) return -1;
    if (media_receiver_running_) {
        const auto read = __atomic_load_n(&media_queue_read_, __ATOMIC_RELAXED);
        if (read == __atomic_load_n(&media_queue_write_, __ATOMIC_ACQUIRE)) return -1;
        const auto& slot = media_queue_[read];
        if (slot.size > capacity) return -1;
        std::memcpy(destination, slot.data, slot.size);
        const auto result = static_cast<int>(slot.size);
        __atomic_store_n(&media_queue_read_, (read + 1) % media_queue_capacity_, __ATOMIC_RELEASE);
        return result;
    }
    sockaddr_in source{};
    OrbisNetSocklen_t length = sizeof(source);
    const auto count = sceNetRecvfrom(media_socket_, destination, capacity, 0,
        reinterpret_cast<OrbisNetSockaddr*>(&source), &length);
    if (count <= 0) return count;
    sockaddr_in expected{};
    if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &expected.sin_addr.s_addr) != 1 ||
        source.sin_addr.s_addr != expected.sin_addr.s_addr ||
        source.sin_port != sceNetHtons(static_cast<std::uint16_t>(stream_port_)))
        return -1;
    return count;
}
void NativeStreaming::stop(bool drain_audio) {
    cursor_ = {};
    mouse_dx_ = mouse_dy_ = 0;
    mouse_last_send_us_ = 0;
    mouse_wheel_ = 0;
    pending_mouse_button_ = 0;
    host_activity_ = 0;
    // Best-effort gamepad detach while the media socket is still open so the
    // host tears the virtual controller down immediately.
    if (gamepad_attached_ && media_socket_ >= 0 && media_connected_ &&
        media_negotiation_complete_ && !session_key_.empty()) {
        const auto body = steamlink::stream_gamepad_detached(0);
        send_control_packet(steamlink::StreamControl::gamepad_detached, body, log_);
    }
    if (socket_ >= 0) sceNetSocketClose(socket_);
    socket_ = -1;
    // Signal workers before joining so their shutdown can run in parallel.
    __atomic_store_n(&audio_thread_stop_, true, __ATOMIC_RELEASE);
    __atomic_store_n(&video_thread_stop_, true, __ATOMIC_RELEASE);
    stop_media_receiver();
    stop_audio_output(drain_audio);
    stop_video_decoder();
    audio_channel_ = audio_codec_ = 0;
    audio_sample_rate_ = audio_channels_ = 0;
    audio_output_started_ = false;
    raw_audio_message_.clear();
    audio_pending_fragments_.clear();
    audio_message_active_ = false;
    video_stop_us_ = 0;
    media_last_rx_us_ = 0;
    media_first_rx_us_ = 0;
    if (media_socket_ >= 0) sceNetSocketClose(media_socket_);
    media_socket_ = -1;
    media_connected_ = false;
    media_handshake_sent_ = false;
    media_server_handshake_ = false;
    media_auth_sent_ = false;
    media_auth_response_ = false;
    media_negotiation_seen_ = false;
    media_config_sent_ = false;
    media_negotiation_complete_ = false;
    media_negotiation_complete_us_ = 0;
    remote_hid_reports_active_ = false;
    remote_hid_device_index_ = 0;
    remote_hid_report_length_ = 0;
    gamepad_attached_ = false;
    gamepad_attached_us_ = 0;
    gamepad_last_sync_us_ = 0;
    gamepad_events_sent_ = 0;
    gamepad_events_failed_ = 0;
    gamepad_last_ = {};
    gamepad_last_valid_ = false;
    video_channel_ = video_codec_ = video_width_ = video_height_ = 0;
    raw_video_.clear(); raw_video_message_.clear(); video_pending_fragments_.clear();
    video_scale_x_.clear(); video_scale_y_.clear(); raw_video_offset_ = 0;
    raw_video_synced_ = true; video_packet_gaps_ = 0;
    video_message_active_ = false; video_frame_pending_ = false; video_frames_received_ = 0;
    __atomic_store_n(&video_frame_serial_, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&last_picture_us_, 0, __ATOMIC_RELAXED);
    video_started_us_ = recovery_requested_us_ = decoder_stop_requested_us_ = 0;
    picture_recovery_requested_ = decoder_restarted_for_freeze_ = false;
    display_ready_slot_ = slot_count_invalid;
    display_shown_slot_ = slot_count_invalid;
    video_au_write_ = video_au_read_ = 0;
    video_au_skipped_ = 0;
    video_resync_request_ = false;
    video_host_notify_ = false;
}
void NativeStreaming::finish(steamlink::UiState& state, const std::string& detail) {
    const bool was_ready = ready_;
    stop();
    state.stream_pending = false;
    state.session_ready = false;
    state.stream_detail = detail;
    if (log_) std::fprintf(log_, "streaming finished ready=%d detail=%s\n", was_ready ? 1 : 0, detail.c_str());
}
bool NativeStreaming::take_rotated_key(steamlink::Bytes& key) {
    if (!rotated_) return false;
    key = rotated_key_;
    rotated_ = false;
    return true;
}
