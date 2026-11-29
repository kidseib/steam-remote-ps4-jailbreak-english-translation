#pragma once
#include "steamlink/crypto.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace steamlink {
// Valve stream-network media layer, recovered from the official client
// (see docs/media-research.md). Channel 1=control, 2=stats.

// EStreamControlMessage values used during session setup.
enum class StreamControl : std::uint32_t {
    authentication_request = 1,
    authentication_response = 2,
    negotiation_init = 3,
    negotiation_set_config = 4,
    negotiation_complete = 5,
    client_handshake = 6,
    server_handshake = 7,
    keep_alive = 9,
    start_audio_data = 50,
    stop_audio_data = 51,
    start_video_data = 52,
    stop_video_data = 53,
    mouse_motion = 54,
    mouse_wheel = 55,
    mouse_down = 56,
    mouse_up = 57,
    show_cursor = 63,
    hide_cursor = 64,
    set_activity = 98,
    set_target_framerate = 69,
    video_decoder_info = 80,
    set_target_bitrate = 94,
    remote_hid = 106,
    video_overflow = 148,
    // Legacy XInput-style gamepad (Xbox 360 semantics). The official client
    // reserved the slots in the streaming request and then drove them with
    // attach(60) + one event(61) per change + detach(62).
    gamepad_attached = 60,
    gamepad_event = 61,
    gamepad_detached = 62,
};

// CStreamFrame::BEncrypt/BDecrypt wire format:
//   plaintext = [peer id u64 LE][payload]
//   mac       = HMAC-MD5(key, plaintext)
//   cipher    = AES-CBC(plaintext, key, iv = mac), AES-128 for 16-byte keys
//   frame     = [mac 16B][cipher]
// The receiver verifies the HMAC and the decrypted peer id.
Bytes stream_frame_encrypt(const Bytes& key32, std::uint64_t peer_id, const Bytes& payload);
bool stream_frame_decrypt(const Bytes& key32, std::uint64_t peer_id, const Bytes& frame,
                          Bytes& payload);
// Variant used by the reliable control receiver: authenticates/decrypts the
// frame and returns its embedded counter. This permits recovery after a lost
// encrypted control datagram instead of desynchronizing every later message.
bool stream_frame_decrypt_counter(const Bytes& key32, const Bytes& frame,
                                  std::uint64_t& peer_id, Bytes& payload);

// CStreamConnection::SendConnectPacket: 17-byte packet with the message byte
// 0x01, the connection id and CRC32C("Connect") at offset 13. The u32 at
// offset 9 is the send timestamp, filled by the socket layer.
Bytes stream_connect_packet(std::uint8_t connection_id);

// Verified ConnectOK: 21 bytes, 0x82, matching connection id in byte 3,
// CRC32C over the first 17 bytes in the final four bytes.
bool stream_connect_ok(const Bytes& packet, std::uint8_t connection_id,
                       std::uint8_t* server_connection_id = nullptr);

// Initial unencrypted control frame: channel 1 at byte 4, control message id
// at byte 13, protobuf at byte 14. After checksum negotiation, byte 0 is
// 0x85 and the last four bytes are CRC32C of the preceding bytes. Only ids
// known to be sent without encryption by CNetworkTest are accepted here.
Bytes stream_plain_control_packet(std::uint8_t connection_id, std::uint8_t server_connection_id,
                                  StreamControl id,
                                  const Bytes& protobuf, std::uint32_t timestamp,
                                  std::uint16_t sequence = 0);

// Parse a checksum-protected control message on the same connection; returns
// its protobuf bytes without the transport header or CRC trailer.
bool stream_plain_control_payload(const Bytes& packet, std::uint8_t connection_id,
                                  std::uint8_t server_connection_id, StreamControl id,
                                  Bytes& protobuf);

// DiscoveryPingRequest on the unconnected channel (0x80, message 1) must be
// answered with a size-matched DiscoveryPingResponse (message 2).
Bytes stream_ping_response(const Bytes& request, std::uint32_t timestamp);

// Reliable channel 1 ACK (type 7 with negotiated CRC32C). This acknowledges
// one received control sequence; source_timestamp is the host's header time.
Bytes stream_control_ack_packet(std::uint8_t connection_id, std::uint8_t server_connection_id,
                                std::uint16_t sequence, std::uint32_t timestamp,
                                std::uint32_t source_timestamp);

// CNetworkTest::StartAuthentication: version=1 and a 32-byte HMAC-SHA256
// of the literal "Steam In-Home Streaming", keyed by the session key.
Bytes stream_authentication_request(std::uint8_t connection_id, std::uint8_t server_connection_id,
                                    const Bytes& session_key,
                                    std::uint32_t timestamp, std::uint16_t sequence = 0,
                                    std::uint64_t steam_id = 0);

struct StreamNegotiationInit {
    bool reliable_data = false;
    bool supports_remote_hid = false;
    bool supports_touch_input = false;
    std::vector<std::uint32_t> audio_codecs;
    std::vector<std::uint32_t> video_codecs;
};

struct StreamVideoStart {
    std::uint32_t channel = 0;
    std::uint32_t codec = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t colorspace = 0;
    Bytes codec_data;
};

// CStartAudioDataMsg (control 50). Field numbers recovered from the shipped
// client (libmain.so): 2 = channel, 3 = codec, 4 = codec data, 5 = sample
// rate, 6 = channels. The host assigns the audio channel next to the video
// channel (video 4 / audio 3 with both enabled; video 3 when audio is off).
struct StreamAudioStart {
    std::uint32_t channel = 0;
    std::uint32_t codec = 0;
    std::uint32_t sample_rate = 0;
    std::uint32_t channels = 0;
    Bytes codec_data;
};

bool stream_parse_negotiation_init(const Bytes& protobuf, StreamNegotiationInit& value);
bool stream_parse_video_start(const Bytes& protobuf, StreamVideoStart& value);
bool stream_parse_audio_start(const Bytes& protobuf, StreamAudioStart& value);

// Stream-data message on the negotiated video channel. The 13-byte transport
// header is followed by one EStreamDataPacket byte (1) and an 18-byte frame
// header; the codec payload (Annex-B H.264 access unit) starts at the first
// valid start code, observed at offset 20 for every host frame.
struct StreamVideoFrameHeader {
    std::uint8_t frame_number = 0;
    std::uint32_t timestamp = 0;
    std::uint8_t counter = 0;
    std::uint8_t flags = 0;
    std::size_t payload_offset = 0;
};
bool stream_parse_video_frame_header(const std::uint8_t* data, std::size_t size,
                                     StreamVideoFrameHeader& value);
inline bool stream_parse_video_frame_header(const Bytes& message, StreamVideoFrameHeader& value) {
    return stream_parse_video_frame_header(message.data(), message.size(), value);
}

// Audio stream-data message on the negotiated audio channel. Same 13-byte
// transport header as video, followed by one EStreamDataPacket byte and a
// 12-byte frame header; the codec payload (Raw S16 LE PCM or Opus) starts at
// offset 13. Captured from the real host with audio enabled
// (tools/probe-h264.json, channel 3):
//   01 <counter> 00 <timestamp u32 LE> 00 00 00 00 00 00 <codec payload>
struct StreamAudioFrameHeader {
    std::uint8_t counter = 0;
    std::uint32_t timestamp = 0;
    std::size_t payload_offset = 0;
};
bool stream_parse_audio_frame_header(const std::uint8_t* data, std::size_t size,
                                     StreamAudioFrameHeader& value);
inline bool stream_parse_audio_frame_header(const Bytes& message, StreamAudioFrameHeader& value) {
    return stream_parse_audio_frame_header(message.data(), message.size(), value);
}

// Codec-payload offset of one Raw PCM audio message. The observed header is
// 13 bytes; a video-style 20-byte header and a bare payload (1) are accepted
// as fallbacks so a layout change degrades to silence instead of loud noise.
// `bytes_per_frame` is the PCM frame size (channels * 2 for S16).
std::size_t stream_audio_payload_offset(const std::uint8_t* data, std::size_t size,
                                        std::size_t bytes_per_frame);

// Media configuration (control 4): selects the video codec (4 = H.264,
// 1 = Raw NV12) and the audio codec (1 = Raw PCM, 3 = Opus, 0 = disabled).
// Audio is only selected when the host advertised it in NegotiationInit; the
// client enables audio (field 10), requests `audio_channels` (field 12) and
// flags uncompressed audio for the Raw codec (field 20). Defaults target the
// console's native 1080p60 mode with Raw PCM stereo audio.
Bytes stream_media_set_config(const StreamNegotiationInit& init,
                              std::uint32_t width = 1920, std::uint32_t height = 1080,
                              std::uint32_t bitrate_kbps = 30000,
                              const std::string& system_info = "Steam Link PS4",
                              std::uint32_t framerate = 60,
                              std::uint32_t video_codec = 4,
                              std::uint32_t audio_codec = 1,
                              std::uint32_t audio_channels = 2,
                              bool host_cursor = true);

// Steam's pointer position is normalized against the streamed frame.
struct StreamCursor {
    float x = 0, y = 0;
    bool visible = false;
};
bool stream_parse_cursor(const Bytes& payload, StreamCursor& cursor);
bool stream_parse_activity(const Bytes& payload, std::uint32_t& activity);
Bytes stream_mouse_motion(int dx, int dy, const StreamCursor* absolute = nullptr);
Bytes stream_mouse_button(bool right = false);
Bytes stream_mouse_wheel(int notches);

// Control ids after authentication carry the encrypted stream-frame envelope.
Bytes stream_encrypted_control_packet(std::uint8_t connection_id,
                                      std::uint8_t server_connection_id,
                                      StreamControl id, const Bytes& protobuf,
                                      std::uint32_t timestamp, std::uint16_t sequence,
                                      const Bytes& session_key, std::uint64_t counter);

// CStreamVideoOverflowMsg (k_EStreamControlVideoOverflow = 148): the client's
// decoder overflowed or lost frames; the host answers with a fresh keyframe.
// Recovered from the shipped client (steammessages_stream.proto descriptors).
Bytes stream_video_overflow_protobuf(std::uint32_t first_frame_id,
                                     std::uint32_t last_frame_id);

// k_EStreamDataLost (EStreamDataMessage = 2) on the video data channel: the
// client reports lost transport packet sequences so the host can request a
// fresh keyframe from the encoder (official client: SendDataLost).
Bytes stream_video_data_lost_packet(std::uint8_t connection_id,
                                    std::uint8_t server_connection_id,
                                    std::uint8_t channel,
                                    std::uint16_t sequence,
                                    const std::vector<std::uint16_t>& packets);

// ---- Remote HID (k_EStreamControlRemoteHID = 106) --------------------------
// The client announces its local controller as a virtual HID device and then
// streams raw HID reports; the host's HID stack turns them into a real
// controller for games. Wire shapes recovered from the shipped client's
// protobuf descriptors (CRemoteHIDMsg / CHIDMessageFromRemote /
// CHIDMessageToRemote) and validated against the Steam host.
//
// Control-106 payload = CRemoteHIDMsg { data(1) = CHIDMessageFromRemote,
// active_input(2) }. Host -> client replies carry CHIDMessageToRemote inside
// the same CRemoteHIDMsg wrapper.
struct StreamPadState {
    // OrbisPadButton mask (see orbis/_types/pad.h). Bit 0x0001 is the share
    // button on console firmware even though OpenOrbis omits it.
    std::uint32_t buttons = 0;
    std::uint8_t lx = 128, ly = 128, rx = 128, ry = 128;
    std::uint8_t l2 = 0, r2 = 0;
};

// Input report payload for the announced device (is_generic_gamepad=1): the
// serialized HIDDeviceSDLGamepadStateV2_t, exactly as the shipped client packs
// it (HIDDeviceSDLGamepadStateV2_t::Pack in libmain.so, consumed by the host's
// BParseGamepadStateGenericGamepad mirror):
//   0..11   6 x int16 LE SDL axes: LX, LY, RX, RY, LT, RT
//   12..26  15 button bytes, 0 or 1, in SDL_GameControllerButton order:
//           A, B, X, Y, BACK, GUIDE, START, LEFTSTICK, RIGHTSTICK,
//           LEFTSHOULDER, RIGHTSHOULDER, DPAD_UP, DPAD_DOWN, DPAD_LEFT, DPAD_RIGHT
//           (GUIDE accepts both console PS bits: 0x80000000 and 0x10000)
//   27      raw-report flag: 0 selects the normalized layout
// The buffer is zero-padded to the length the host requested in
// DeviceStartInputReports (73 for the verified device). Sticks are centered on
// the console's 128 with a small deadzone and mapped to the SDL convention
// (left/up negative, down/right positive); triggers map 0..255 to 0..32767.
//
// The previous DualShock 4 USB layout was parsed as this structure by the
// host: the raw DS4 bytes decoded as huge axes, so the virtual stick sat
// deflected and no button ever activated.
Bytes stream_sdl_gamepad_report(const StreamPadState& pad, std::size_t length);

// Wraps a CHIDMessageFromRemote into the CRemoteHIDMsg payload.
Bytes stream_remote_hid_wrap(const Bytes& data, bool active_input);
// CHIDMessageFromRemote.update_device_list with one generic gamepad. Layout
// verified against the real host (which opens the device and consumes the
// streamed reports): location default 0, no serial/manufacturer, release
// 0x0100, usage_page 1 / usage 5, is_generic_gamepad=1.
Bytes stream_remote_hid_device_list(const std::string& path, unsigned vendor_id,
                                    unsigned product_id);
// CHIDMessageFromRemote.reports with one full report for one device. The
// wrapper never sets CRemoteHIDMsg.active_input(2): the probe sequence the
// real host demonstrably accepted did not use it.
Bytes stream_remote_hid_reports(unsigned device, const Bytes& report);
// CHIDMessageFromRemote.response answering a host request. The host only
// proceeds when `result` is non-zero (verified: result 0 fails with "Unable to
// open remote device"); `data` carries feature report bytes or strings.
Bytes stream_remote_hid_response(std::uint32_t request_id, std::int32_t result,
                                 const Bytes& data = {});

enum class RemoteHidRequest : std::uint32_t {
    none = 0,
    device_open = 2,
    device_close = 3,
    device_write = 4,
    device_read = 5,
    send_feature_report = 6,
    get_feature_report = 7,
    vendor_string = 8,
    product_string = 9,
    serial_string = 10,
    start_input_reports = 11,
    request_full_report = 12,
    disconnect = 13,
};

struct RemoteHidMessage {
    RemoteHidRequest kind = RemoteHidRequest::none;
    std::uint32_t request_id = 0;
    Bytes data;
};

// ---- Legacy XInput-style gamepad (k_EStreamControlInputGamepad*_OBSOLETE) ---
// The official client reserved controller slots in the streaming request
// (gamepad_count + ReservedGamepad) and then drove them with one event per
// input change. Field shapes recovered from the historical official
// steammessages_remoteplay revision:
//   CInputGamepadAttachedMsg { controller_id=1(int32), controller_type=2,
//                              controller_subtype=3 }
//   CInputGamepadEventMsg    { input_mark=1, controller_id=2(int32),
//                              input=3(EStreamGamepadInputType),
//                              value=4(float, fixed32) }
//   CInputGamepadDetachedMsg { controller_id=1(int32) }
enum class GamepadInput : std::uint32_t {
    dpad_up = 1,
    dpad_down = 2,
    dpad_left = 4,
    dpad_right = 8,
    start = 16,
    back = 32,
    l3 = 64,
    r3 = 128,
    l1 = 256,
    r1 = 512,
    guide = 1024,
    a = 4096,
    b = 8192,
    x = 16384,
    y = 32768,
    lx = 65536,
    ly = 131072,
    rx = 262144,
    ry = 524288,
    lt = 1048576,
    rt = 2097152,
};

// Every input of one controller: digital levels and normalized axes.
// Sticks are -1..1 (XInput convention, Y up positive), triggers 0..1.
struct GamepadInputs {
    bool dpad_up = false, dpad_down = false, dpad_left = false, dpad_right = false;
    bool start = false, back = false, guide = false;
    bool a = false, b = false, x = false, y = false;
    bool l1 = false, r1 = false, l3 = false, r3 = false;
    float lx = 0, ly = 0, rx = 0, ry = 0;
    float lt = 0, rt = 0;
};

// Maps the console pad to the virtual Xbox 360 controller
// (cross->A, circle->B, square->X, triangle->Y, options->start, share->back).
GamepadInputs stream_pad_to_gamepad(const StreamPadState& pad);
Bytes stream_gamepad_attached(std::int32_t controller_id, unsigned controller_type,
                              unsigned controller_subtype);
Bytes stream_gamepad_event(std::int32_t controller_id, GamepadInput input, float value);
Bytes stream_gamepad_detached(std::int32_t controller_id);

// Splits a control-106 payload into CRemoteHIDMsg.data and active_input.
bool stream_parse_remote_hid_wrap(const Bytes& payload, Bytes& data, bool& active_input);
// Reads one varint field from a protobuf message (used for the Remote HID
// request parameters: device index, feature report number and length).
bool stream_protobuf_u32(const Bytes& message, unsigned number, std::uint32_t& value);
// Parses a host request: CRemoteHIDMsg{data = CHIDMessageToRemote}.
bool stream_parse_remote_hid_request(const Bytes& payload, RemoteHidMessage& value);
} // namespace steamlink
