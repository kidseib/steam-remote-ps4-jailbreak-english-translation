#include "steamlink/stream_session.hpp"
#include "steamlink/control_window.hpp"
#include "steamlink/touchpad.hpp"
#include "hid_parity_fixture.inc"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>

using steamlink::Bytes;
static void check(bool condition, const char* message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; std::exit(1); }
}
static Bytes from_hex_text(const char* value) {
    Bytes out;
    check(steamlink::from_hex(value, out), "from_hex");
    return out;
}
// Reports the first differing byte position when two messages should be
// identical (wire debugging without a debugger).
static void check_hex_equal(const Bytes& ours, const Bytes& expected, const char* message) {
    if (ours == expected) return;
    std::size_t index = 0;
    while (index < ours.size() && index < expected.size() && ours[index] == expected[index])
        ++index;
    std::cerr << "FAIL: " << message << " (first difference at byte " << index
              << ", ours=" << ours.size() << "B expected=" << expected.size() << "B)\n"
              << "  ours     " << steamlink::hex(ours) << '\n'
              << "  expected " << steamlink::hex(expected) << '\n';
    std::exit(1);
}
int main() {
    // CRC-32C (Castagnoli) standard vector and the stream-network
    // "Connect" signature used by CStreamConnection::SendConnectPacket.
    check(steamlink::crc32c(Bytes{'1','2','3','4','5','6','7','8','9'}) == 0xe3069283, "crc32c model vector");
    check(steamlink::crc32c(Bytes{'C','o','n','n','e','c','t'}) == 0x3c8f3dc7, "crc32c Connect");
    // Frame crypto: node/OpenSSL generated vector (deterministic: the MAC is
    // the CBC IV, so encryption has no randomness).
    const auto key = from_hex_text("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    const std::uint64_t peer = 0x1122334455667788ull;
    const Bytes payload{'h','e','l','l','o',' ','s','t','r','e','a','m'};
    const auto expected = from_hex_text(
        "ac8469a5b9e17ef57f2f86e706ed8676"
        "ae0fe7fd8eddb6476786ca8b12945916"
        "0e759ec0115e36a16822cede9972ece1");
    const auto frame = steamlink::stream_frame_encrypt(key, peer, payload);
    check(frame.size() == expected.size(), "encrypt size");
    check(frame == expected, "encrypt matches OpenSSL reference");
    Bytes recovered;
    check(steamlink::stream_frame_decrypt(key, peer, frame, recovered), "decrypt round trip");
    check(recovered == payload, "decrypt recovers payload");
    std::uint64_t recovered_counter = 0;
    check(steamlink::stream_frame_decrypt_counter(key, frame, recovered_counter, recovered) &&
          recovered_counter == peer && recovered == payload,
          "decrypt exposes embedded counter");
    // Tampering and mismatches are rejected (HMAC comparison).
    auto tampered_mac = frame;
    tampered_mac[0] ^= 0x80;
    check(!steamlink::stream_frame_decrypt(key, peer, tampered_mac, recovered), "bad mac rejected");
    auto tampered_ct = frame;
    tampered_ct[20] ^= 0x01;
    check(!steamlink::stream_frame_decrypt(key, peer, tampered_ct, recovered), "bad ciphertext rejected");
    check(!steamlink::stream_frame_decrypt(key, peer + 1, frame, recovered), "wrong peer id rejected");
    Bytes wrong_key(32, 0xaa);
    check(!steamlink::stream_frame_decrypt(wrong_key, peer, frame, recovered), "wrong key rejected");
    check(!steamlink::stream_frame_decrypt(key, peer, Bytes(8, 0), recovered), "short frame rejected");
    check(steamlink::stream_frame_encrypt(Bytes(20, 0), peer, payload).empty(), "invalid key rejected");
    // Connect packet: message byte 0x01, connection id and the CRC32C of
    // "Connect" in the last four bytes (little-endian).
    const auto connect = steamlink::stream_connect_packet(0x5a);
    check(connect.size() == 17, "connect size");
    check(connect[0] == 0x01 && connect[2] == 0x5a, "connect header fields");
    const auto crc = steamlink::crc32c(Bytes{'C','o','n','n','e','c','t'});
    check(connect[13] == static_cast<std::uint8_t>(crc & 0xff) &&
          connect[14] == static_cast<std::uint8_t>((crc >> 8) & 0xff) &&
          connect[15] == static_cast<std::uint8_t>((crc >> 16) & 0xff) &&
          connect[16] == static_cast<std::uint8_t>((crc >> 24) & 0xff), "connect crc little-endian");
    // Control id is at offset 13; the channel is selected separately at 4.
    const auto control = steamlink::stream_plain_control_packet(0x5a, 0x62,
        steamlink::StreamControl::client_handshake, Bytes{0x0a, 0x00}, 0x12345678);
    check(control.size() == 20 && control[0] == 0x85 && control[2] == 0x5a &&
          control[3] == 0x62 &&
          control[4] == 1 && control[9] == 0x78 && control[12] == 0x12 &&
          control[13] == 6 && control[14] == 0x0a && control[15] == 0,
          "plain control wire header");
    check(steamlink::crc32c(Bytes(control.begin(), control.end() - 4)) ==
          (std::uint32_t(control[16]) | (std::uint32_t(control[17]) << 8) |
           (std::uint32_t(control[18]) << 16) | (std::uint32_t(control[19]) << 24)),
          "control packet CRC32C");
    auto server_handshake = steamlink::stream_plain_control_packet(0x5a, 0x62,
        steamlink::StreamControl::server_handshake, Bytes{0x0a, 0x02, 0x08, 0x80, 0x02}, 42);
    server_handshake[2] = 0x62;
    server_handshake[3] = 0x5a;
    const auto server_crc = steamlink::crc32c(Bytes(server_handshake.begin(), server_handshake.end() - 4));
    for (unsigned i = 0; i < 4; ++i)
        server_handshake[server_handshake.size() - 4 + i] = static_cast<std::uint8_t>(server_crc >> (8 * i));
    Bytes handshake_body;
    check(steamlink::stream_plain_control_payload(server_handshake, 0x5a, 0x62,
          steamlink::StreamControl::server_handshake, handshake_body) &&
          handshake_body == Bytes({0x0a, 0x02, 0x08, 0x80, 0x02}),
          "server handshake payload and CRC");
    server_handshake.back() ^= 1;
    check(!steamlink::stream_plain_control_payload(server_handshake, 0x5a, 0x62,
          steamlink::StreamControl::server_handshake, handshake_body),
          "server handshake rejects corrupt checksum");
    const auto host_ping = from_hex_text("8000000000000000001d13694d010400000008021000f809abbc");
    const auto pong = steamlink::stream_ping_response(host_ping, 0x12345678);
    check(pong.size() == 26 && pong[0] == 0x80 && pong[13] == 2 &&
          pong[14] == 4 && pong[18] == 0x08 && pong[19] == 2 &&
          pong[20] == 0x10 && pong[21] == 22,
          "discovery ping yields size-matched response");
    check(steamlink::crc32c(Bytes(pong.begin(), pong.end() - 4)) ==
          (std::uint32_t(pong[22]) | (std::uint32_t(pong[23]) << 8) |
           (std::uint32_t(pong[24]) << 16) | (std::uint32_t(pong[25]) << 24)),
          "discovery ping response CRC");
    auto corrupt_ping = host_ping;
    corrupt_ping.back() ^= 1;
    check(steamlink::stream_ping_response(corrupt_ping, 0).empty(),
          "malformed discovery ping rejected");
    const auto ack = steamlink::stream_control_ack_packet(0x85, 0x89, 0,
        0x12345678, 0x4d699dc1);
    check(ack.size() == 21 && ack[0] == 0x87 && ack[2] == 0x85 &&
          ack[3] == 0x89 && ack[4] == 1 && ack[7] == 0 &&
          steamlink::crc32c(Bytes(ack.begin(), ack.end() - 4)) ==
          (std::uint32_t(ack[17]) | (std::uint32_t(ack[18]) << 8) |
           (std::uint32_t(ack[19]) << 16) | (std::uint32_t(ack[20]) << 24)),
          "reliable control ACK with CRC");
    check(steamlink::stream_plain_control_packet(0x5a, 0x62,
          steamlink::StreamControl::negotiation_init, Bytes{}, 0).empty(),
          "encrypted-only messages rejected by plain builder");
    // Captured ConnectOK from the Steam host, including its CRC32C trailer.
    const auto connect_ok = from_hex_text("8200620d0000000000726f0a378cf7123997dfce93");
    check(steamlink::stream_connect_ok(connect_ok, 0x0d), "host ConnectOK accepted");
    std::uint8_t server_id = 0;
    check(steamlink::stream_connect_ok(connect_ok, 0x0d, &server_id) && server_id == 0x62,
          "ConnectOK supplies host connection id");
    auto corrupt_ok = connect_ok;
    corrupt_ok[13] ^= 1;
    check(!steamlink::stream_connect_ok(corrupt_ok, 0x0d), "ConnectOK CRC checked");
    check(!steamlink::stream_connect_ok(connect_ok, 0x0e), "ConnectOK connection checked");
    const auto auth = steamlink::stream_authentication_request(0x5a, 0x62,
        from_hex_text("000102030405060708090a0b0c0d0e0f"), 0x12345678);
    check(auth.size() == 56 && auth[0] == 0x85 && auth[4] == 1 && auth[13] == 1 &&
          auth[7] == 0 && auth[14] == 0x0a && auth[15] == 0x20 &&
          auth[48] == 0x10 && auth[49] == 1 && auth[50] == 0x18 && auth[51] == 0,
          "auth version and protobuf positions");
    const auto next_auth = steamlink::stream_authentication_request(0x5a, 0x62,
        from_hex_text("000102030405060708090a0b0c0d0e0f"), 0x12345678, 1);
    check(next_auth[7] == 1 && next_auth[8] == 0 && next_auth != auth,
          "authentication sequence follows client handshake");
    check(Bytes(auth.begin() + 16, auth.begin() + 48) == from_hex_text(
          "178f4ba61b1deb8e3a258dcce0bcfbd79f33e5c651342b84715522bdd69b8ed6"),
          "session-key auth HMAC matches Node crypto");
    check(steamlink::stream_authentication_request(0x5a, 0x62, Bytes{1,2,3}, 0).empty(),
           "auth rejects invalid session key");
    steamlink::StreamNegotiationInit negotiation;
    check(steamlink::stream_parse_negotiation_init(
          from_hex_text("08001003100118042001280130143801"), negotiation) &&
          negotiation.audio_codecs == std::vector<std::uint32_t>({3,1}) &&
          negotiation.video_codecs == std::vector<std::uint32_t>({4}) &&
          negotiation.supports_remote_hid && negotiation.supports_touch_input,
          "NegotiationInit parsed");
    {
        steamlink::TouchpadMouse pad;
        auto result = pad.update({true, 1, 900, 400}, 1000, true, false, 45);
        check(!result.dx && !result.dy && !result.tap, "touchdown anchors the pointer");
        result = pad.update({true, 1, 920, 380}, 2000, true, false, 45);
        check(result.dx == 9 && result.dy == -9, "touchpad generates scaled relative movement");
        check(!pad.update({}, 3000, true, false, 45).tap, "swipe release does not click");
        pad.update({true, 2, 900, 400}, 4000, true, false, 45);
        check(pad.update({}, 20000, true, false, 45).tap, "short touch is a mouse click");
        pad.update({true, 3, 900, 400}, 21000, true, false, 45);
        pad.update({true, 3, 900, 400}, 22000, true, true, 45);
        check(!pad.update({}, 23000, true, false, 45).tap, "overlay press suppresses mouse click");
        pad.update({true, 4, 900, 400}, 24000, true, false, 45);
        pad.update({true, 4, 900, 400, true}, 25000, true, false, 45);
        result = pad.update({}, 26000, true, false, 45);
        check(result.right_click && !result.tap, "two fingers tap for right-click");
        pad.update({true, 4, 900, 400, true}, 27000, true, false, 45);
        result = pad.update({true, 4, 900, 496, true}, 28000, true, false, 45);
        check(result.wheel == 2 && !result.dy, "two fingers scroll instead of moving the pointer");
        pad.update({true, 4, 900, 496}, 29000, true, false, 45);
        check(!pad.update({}, 30000, true, false, 45).right_click, "scrolling does not click");
        check_hex_equal(steamlink::stream_mouse_button(true), Bytes{0x10, 0x02}, "right mouse button");
        check_hex_equal(steamlink::stream_mouse_wheel(-2), from_hex_text("10781d00000040"), "wheel up");
        check_hex_equal(steamlink::stream_mouse_wheel(1),
            from_hex_text("1088ffffffffffffffff011d0000803f"), "wheel down");

        check_hex_equal(steamlink::stream_mouse_motion(9, -9),
            from_hex_text("200928f7ffffffffffffffff01"), "relative mouse motion protobuf");
        steamlink::StreamCursor cursor;
        check(steamlink::stream_parse_cursor(from_hex_text("0d0000803e150000003f"), cursor) &&
            cursor.visible && cursor.x == 0.25f && cursor.y == 0.5f,
            "host cursor position parsed at normalized coordinates");
        check_hex_equal(steamlink::stream_mouse_motion(0, 0, &cursor),
            from_hex_text("150000803e1d0000003f"), "absolute mouse motion protobuf");
        check(!steamlink::stream_parse_cursor(from_hex_text("0d0000807f"), cursor),
            "infinite cursor position rejected");
        check(steamlink::stream_parse_cursor(from_hex_text("1801"), cursor) && !cursor.visible,
            "locked cursor hidden");
        check_hex_equal(steamlink::stream_mouse_button(), Bytes{0x10, 0x01}, "left mouse button");
    }
    const auto set_config = steamlink::stream_media_set_config(negotiation);
    check(!set_config.empty() && set_config[0] == 0x0a,
          "media SetConfig built");
    const auto encrypted_control = steamlink::stream_encrypted_control_packet(
        0x5a, 0x62, steamlink::StreamControl::negotiation_set_config, set_config,
        0x12345678, 2, from_hex_text("000102030405060708090a0b0c0d0e0f"), 0);
    check(encrypted_control.size() > 50 && encrypted_control[0] == 0x85 &&
          encrypted_control[7] == 2 && encrypted_control[13] == 4 &&
          steamlink::crc32c(Bytes(encrypted_control.begin(), encrypted_control.end() - 4)) ==
          (std::uint32_t(encrypted_control[encrypted_control.size()-4]) |
           (std::uint32_t(encrypted_control[encrypted_control.size()-3]) << 8) |
           (std::uint32_t(encrypted_control[encrypted_control.size()-2]) << 16) |
           (std::uint32_t(encrypted_control[encrypted_control.size()-1]) << 24)),
          "encrypted SetConfig control packet");
    steamlink::StreamVideoStart video;
    check(steamlink::stream_parse_video_start(
          from_hex_text("0803100120800f28b8083003"), video) &&
          video.channel == 3 && video.codec == 1 && video.width == 1920 &&
          video.height == 1080 && video.colorspace == 3,
          "Raw NV12 StartVideoData parsed");
    // H.264 negotiation and the per-frame stream header, taken from captured
    // host traffic (H264 StartVideoData plus the first fragments of keyframes
    // zero and two and of an inter frame).
    check(steamlink::stream_parse_video_start(
          from_hex_text("0804100420800f28b8083003"), video) &&
          video.channel == 4 && video.codec == 4 && video.width == 1920 &&
          video.height == 1080,
          "H264 StartVideoData parsed");
    {
        const auto key0 = from_hex_text(
            "010000bd10ca7f00000000000000001c0000000000000001674d402a95a01e");
        steamlink::StreamVideoFrameHeader header;
        check(steamlink::stream_parse_video_frame_header(key0, header) &&
              header.frame_number == 0 && header.timestamp == 0x7fca10bd &&
              header.counter == 0 && header.flags == 0x1c && header.payload_offset == 20 &&
              key0[header.payload_offset + 4] == 0x67,
              "H264 keyframe header parsed");
        const auto inter1 = from_hex_text(
            "0101000015ca7f00000000000001000c000000000000000161e02221ff0000");
        check(steamlink::stream_parse_video_frame_header(inter1, header) &&
              header.frame_number == 1 && header.timestamp == 0x7fca1500 &&
              header.counter == 1 && header.flags == 0x0c && header.payload_offset == 20,
              "H264 inter frame header parsed");
        const auto key2 = from_hex_text(
            "010200c427ca7f00000000000002001c0000000000000001674d402a95a01e");
        check(steamlink::stream_parse_video_frame_header(key2, header) &&
              header.frame_number == 2 && header.counter == 2 && header.flags == 0x1c &&
              header.payload_offset == 20,
              "H264 second keyframe header parsed");
        Bytes truncated = key0;
        truncated.resize(16);
        check(!steamlink::stream_parse_video_frame_header(truncated, header),
              "truncated H264 frame header rejected");
    }
    // Audio negotiation and packet parsing. The host advertises audio codecs
    // {3,1}; the client selects Raw PCM (1), stereo and uncompressed, and the
    // start message plus data packets below come from a real host session with
    // audio enabled (tools/probe-h264.json: video moved to channel 4, audio to
    // channel 3, three-byte Opus silence frames right after the 12-byte header).
    {
        auto read_varint_at = [](const Bytes& buffer, std::size_t& offset) {
            std::uint64_t value = 0;
            for (unsigned shift = 0; shift < 64 && offset < buffer.size(); shift += 7) {
                const auto byte = buffer[offset++];
                value |= std::uint64_t(byte & 0x7f) << shift;
                if (!(byte & 0x80)) break;
            }
            return value;
        };
        auto bytes_field = [&](const Bytes& buffer, unsigned wanted) -> Bytes {
            std::size_t offset = 0;
            while (offset < buffer.size()) {
                const auto tag = read_varint_at(buffer, offset);
                const auto number = unsigned(tag >> 3), wire = unsigned(tag & 7);
                if (wire == 2) {
                    const auto length = read_varint_at(buffer, offset);
                    const Bytes value(buffer.begin() + offset, buffer.begin() + offset + length);
                    offset += length;
                    if (number == wanted) return value;
                } else if (wire == 0) {
                    read_varint_at(buffer, offset);
                } else {
                    return {};
                }
            }
            return {};
        };
        auto varint_field = [&](const Bytes& buffer, unsigned wanted, std::uint64_t& value) {
            std::size_t offset = 0;
            while (offset < buffer.size()) {
                const auto tag = read_varint_at(buffer, offset);
                const auto number = unsigned(tag >> 3), wire = unsigned(tag & 7);
                if (wire == 2) {
                    offset += read_varint_at(buffer, offset);
                } else if (wire == 0) {
                    const auto item = read_varint_at(buffer, offset);
                    if (number == wanted) { value = item; return true; }
                } else {
                    return false;
                }
            }
            return false;
        };
        const auto media_config = steamlink::stream_media_set_config(negotiation);
        const auto config = bytes_field(media_config, 1);
        const auto client = bytes_field(media_config, 2);
        const auto caps = bytes_field(media_config, 3);
        check(!config.empty() && !client.empty() && !caps.empty(), "media SetConfig sections present");
        std::uint64_t value = 0;
        check(varint_field(config, 2, value) && value == 1, "SetConfig selects Raw PCM audio");
        check(varint_field(config, 3, value) && value == 4, "SetConfig selects H264 video");
        check(varint_field(config, 7, value) && value == 1 &&
            varint_field(caps, 7, value) && value == 1,
            "negotiated config and client caps request a host-rendered cursor");
        const auto local_cursor = steamlink::stream_media_set_config(negotiation, 1920, 1080,
            30000, "Steam Link PS4", 60, 4, 1, 2, false);
        check(varint_field(bytes_field(local_cursor, 1), 7, value) && value == 0 &&
            varint_field(bytes_field(local_cursor, 3), 7, value) && value == 0,
            "Small pointer mode requests Steam's separate cursor");
        check(varint_field(client, 10, value) && value == 1, "client enables audio");
        check(varint_field(client, 12, value) && value == 2, "client requests stereo");
        check(varint_field(client, 20, value) && value == 1, "client flags uncompressed audio");
        check(varint_field(client, 9, value) && value == 1, "client keeps video enabled");
        // The settings toggle and a host that never advertised Raw must both
        // fall back to audio disabled instead of failing the session.
        const auto audio_off = steamlink::stream_media_set_config(negotiation, 1920, 1080, 30000,
            "Steam Link PS4", 60, 4, 0);
        check(varint_field(bytes_field(audio_off, 1), 2, value) && value == 0,
              "audio toggle disables the codec");
        check(varint_field(bytes_field(audio_off, 2), 10, value) && value == 0,
              "audio toggle clears the enable flag");
        steamlink::StreamNegotiationInit no_audio = negotiation;
        no_audio.audio_codecs.clear();
        check(varint_field(bytes_field(steamlink::stream_media_set_config(no_audio), 1), 2, value) &&
              value == 0, "unadvertised audio codec falls back to disabled");
        // CStartAudioDataMsg: channel(2)=5, codec(3)=1, codec_data(4), rate(5),
        // channels(6).
        steamlink::StreamAudioStart audio;
        check(steamlink::stream_parse_audio_start(from_hex_text("100518012202aabb2880f7023002"), audio) &&
              audio.channel == 5 && audio.codec == 1 && audio.sample_rate == 48000 &&
              audio.channels == 2 && audio.codec_data == Bytes({0xaa, 0xbb}),
              "Raw StartAudioData parsed");
        check(!steamlink::stream_parse_audio_start(from_hex_text("1801"), audio),
              "audio start without a channel rejected");
        // Real host packets: counter in byte 1, timestamp in bytes 3..6 and the
        // codec payload at offset 13.
        const auto audio_packet = from_hex_text("01000034fdc97f000000000000f4fffe");
        steamlink::StreamAudioFrameHeader audio_header;
        check(steamlink::stream_parse_audio_frame_header(audio_packet, audio_header) &&
              audio_header.counter == 0 && audio_header.timestamp == 0x7fc9fd34 &&
              audio_header.payload_offset == 13 && audio_packet[13] == 0xf4,
              "host audio frame header parsed");
        const auto audio_packet_12 = from_hex_text("010c00ab08ca7f000000000000f4fffe");
        check(steamlink::stream_parse_audio_frame_header(audio_packet_12, audio_header) &&
              audio_header.counter == 12 && audio_header.timestamp == 0x7fca08ab,
              "audio frame counter and timestamp advance");
        check(steamlink::stream_parse_audio_frame_header(Bytes(12, 1), audio_header) == false,
              "truncated audio frame header rejected");
        // Raw PCM: the 13-byte header leaves a whole number of stereo S16
        // frames. Opus payloads (3 bytes) must never be read as PCM, and a
        // misaligned message yields no samples instead of header noise.
        const auto raw_pcm = from_hex_text("01000034fdc97f0000000000000102030405060708");
        check(raw_pcm.size() == 21 && steamlink::stream_audio_payload_offset(raw_pcm.data(), raw_pcm.size(), 4) == 13,
              "raw PCM payload starts after the 13-byte header");
        check(steamlink::stream_audio_payload_offset(audio_packet.data(), audio_packet.size(), 3) == 13,
              "Opus-sized payload aligns at the same offset");
        check(steamlink::stream_audio_payload_offset(audio_packet.data(), audio_packet.size(), 4) ==
              audio_packet.size(), "Opus silence is never misread as PCM");
        Bytes misaligned = raw_pcm;
        misaligned.pop_back();
        check(steamlink::stream_audio_payload_offset(misaligned.data(), misaligned.size(), 4) ==
              misaligned.size(), "misaligned PCM yields no samples");
    }
    // AES-128 (the media session key is 16 bytes): FIPS-197 block vector plus
    // an OpenSSL-generated frame cross-check.
    {
        const auto key16 = from_hex_text("000102030405060708090a0b0c0d0e0f");
        const auto block = from_hex_text("00112233445566778899aabbccddeeff");
        Bytes encrypted;
        check(steamlink::aes128_block_encrypt(block, key16, encrypted) &&
              steamlink::hex(encrypted) == "69c4e0d86a7b0430d8cdb78070b4c55a",
            "aes128 FIPS-197 vector");
        Bytes decrypted;
        check(steamlink::aes128_block_decrypt(encrypted, key16, decrypted) && decrypted == block,
            "aes128 block round trip");
        const auto frame128 = steamlink::stream_frame_encrypt(key16, 0x1122334455667788ull, payload);
        check(steamlink::hex(frame128) ==
            "765ab674ed0e015e44f7ba0276a88c76"
            "f2e174a9fdf00eea104bac8c19b16912"
            "d254eaad2fd641aaad0073dde4ecefc2", "aes128 frame matches OpenSSL reference");
        Bytes recovered128;
        check(steamlink::stream_frame_decrypt(key16, 0x1122334455667788ull, frame128, recovered128) &&
              recovered128 == payload, "aes128 frame round trip");
    }
    // Remote HID: the client announces a generic gamepad exactly like the
    // official Android client and streams HIDDeviceSDLGamepadStateV2_t input
    // reports inside CRemoteHIDMsg (control 106). Verified against the real
    // Steam host: it opens the device (DeviceOpen arrives), asks for 73-byte
    // input reports and consumes them as the SDL state structure.
    {
        check(static_cast<std::uint32_t>(steamlink::StreamControl::remote_hid) == 106,
              "remote hid control id");
        const auto list = steamlink::stream_remote_hid_device_list(
            "sdl://0", 0x054c, 0x09cc);
        // Byte parity with the probe sequence the real Steam host accepted
        // (generated by tools/hid-fixture.mjs from the probe's own builders).
        // The nesting is exactly: CRemoteHIDMsg.data(1) ->
        // CHIDMessageFromRemote.update_device_list(1) ->
        // UpdateDeviceList.devices(1) -> CHIDDeviceInfo.
        check_hex_equal(list, from_hex_text(hid_parity_list),
                        "device list matches probe wire bytes");
        Bytes list_data;
        bool list_active = false;
        check(list.size() > 40 && list[0] == 0x0a &&
              steamlink::stream_parse_remote_hid_wrap(list, list_data, list_active) &&
              !list_active && !list_data.empty() && list_data[0] == 0x0a,
              "device list wrapper and update_device_list field");
        const auto contains = [](const Bytes& haystack, const char* needle) {
            const Bytes pattern(needle, needle + std::strlen(needle));
            return std::search(haystack.begin(), haystack.end(), pattern.begin(), pattern.end()) !=
                haystack.end();
        };
        check(contains(list, "sdl://0") && contains(list, "Wireless Controller"),
              "device list carries path and product name");
        // The official layout leaves location at its 0/local default, omits
        // serial and manufacturer strings and marks is_generic_gamepad:
        // claiming a raw USB DS4 with location 2 is what the host ignored.
        check(!contains(list, "STLQ00001") && !contains(list, "Sony"),
              "device list omits serial and manufacturer");
        // Field-level reading of the device entry: path(2), vendor(3),
        // product(4), release(6), product string(8), usage_page(9), usage(10)
        // and is_generic_gamepad(13)=1.
        std::uint32_t field_value = 0;
        Bytes device;
        {
            auto read_varint_at = [](const Bytes& buffer, std::size_t& offset) {
                std::uint64_t value = 0;
                for (unsigned shift = 0; shift < 64 && offset < buffer.size(); shift += 7) {
                    const auto byte = buffer[offset++];
                    value |= std::uint64_t(byte & 0x7f) << shift;
                    if (!(byte & 0x80)) break;
                }
                return value;
            };
            auto unwrap = [&](const Bytes& buffer, unsigned wanted) -> Bytes {
                std::size_t offset = 0;
                while (offset < buffer.size()) {
                    const auto tag = read_varint_at(buffer, offset);
                    const auto number = unsigned(tag >> 3), wire = unsigned(tag & 7);
                    if (wire == 2) {
                        const auto length = read_varint_at(buffer, offset);
                        const Bytes value(buffer.begin() + offset,
                                           buffer.begin() + offset + length);
                        offset += length;
                        if (number == wanted) return value;
                    } else if (wire == 0) {
                        read_varint_at(buffer, offset);
                    } else {
                        return {};
                    }
                }
                return {};
            };
            // list_data = update_device_list{1: UpdateDeviceList{1: device}}.
            device = unwrap(unwrap(list_data, 1), 1);
        }
        check(steamlink::stream_protobuf_u32(device, 3, field_value) && field_value == 0x054c,
              "device list vendor id");
        check(steamlink::stream_protobuf_u32(device, 4, field_value) && field_value == 0x09cc,
              "device list product id");
        check(steamlink::stream_protobuf_u32(device, 9, field_value) && field_value == 1,
              "device list usage_page");
        check(steamlink::stream_protobuf_u32(device, 10, field_value) && field_value == 5,
              "device list usage");
        check(steamlink::stream_protobuf_u32(device, 13, field_value) && field_value == 1,
              "device list is_generic_gamepad");
        check(!steamlink::stream_protobuf_u32(device, 1, field_value),
              "device list leaves location at the local default");
        // The streamed input report is HIDDeviceSDLGamepadStateV2_t exactly as
        // the shipped client serializes it (libmain.so:
        // HIDDeviceSDLGamepadStateV2_t::Pack at 0x786e30, consumed by the
        // host's BParseGamepadStateGenericGamepad at 0x80e480): six int16
        // little-endian SDL axes followed by fifteen button bytes. Streaming a
        // DualShock 4 USB report here is what left the virtual stick deflected
        // down with no working buttons: the host decoded the raw USB bytes as
        // axes.
        const auto axis16 = [](const Bytes& report, unsigned index) {
            return static_cast<std::int16_t>(
                static_cast<std::uint16_t>(report[index * 2]) |
                (static_cast<std::uint16_t>(report[index * 2 + 1]) << 8));
        };
        ::steamlink::StreamPadState pad;
        const auto neutral = steamlink::stream_sdl_gamepad_report(pad, 73);
        check(neutral.size() == 73, "report padded to the requested length");
        check(axis16(neutral, 0) == 0 && axis16(neutral, 1) == 0 && axis16(neutral, 2) == 0 &&
              axis16(neutral, 3) == 0 && axis16(neutral, 4) == 0 && axis16(neutral, 5) == 0,
              "centered pad reports zero axes");
        {
            bool no_buttons = true, no_padding = true;
            for (unsigned i = 12; i < 27; ++i)
                if (neutral[i] != 0) no_buttons = false;
            for (unsigned i = 27; i < 73; ++i)
                if (neutral[i] != 0) no_padding = false;
            check(no_buttons, "released pad reports no buttons");
            check(no_padding, "padding beyond the state stays zero");
        }
        // The console's physical center sits a few ticks off 128 (121..125 in
        // the field log); the deadzone recenters it to exactly zero.
        pad.lx = 123; pad.ly = 125; pad.rx = 121; pad.ry = 124;
        const auto drifty = steamlink::stream_sdl_gamepad_report(pad, 73);
        check(axis16(drifty, 0) == 0 && axis16(drifty, 1) == 0 && axis16(drifty, 2) == 0 &&
              axis16(drifty, 3) == 0, "resting stick drift recenters to zero");
        pad = {};
        pad.lx = 255; pad.ly = 255; pad.rx = 0; pad.ry = 0;
        const auto extremes = steamlink::stream_sdl_gamepad_report(pad, 73);
        check(axis16(extremes, 0) == 32767 && axis16(extremes, 1) == 32767 &&
              axis16(extremes, 2) == -32767 && axis16(extremes, 3) == -32767,
              "stick extremes map to the SDL range (down/right positive)");
        pad = {};
        pad.l2 = 255; pad.r2 = 128;
        const auto triggers = steamlink::stream_sdl_gamepad_report(pad, 73);
        check(axis16(triggers, 4) == 32767 && axis16(triggers, 5) == 16447,
              "triggers map 0..255 to 0..32767");
        // Every button lands on its own SDL byte: A, B, X, Y, BACK, GUIDE,
        // START, LEFTSTICK, RIGHTSTICK, LEFTSHOULDER, RIGHTSHOULDER and the
        // four d-pad directions.
        const std::uint32_t orbis_masks[15] = {
            0x4000u, 0x2000u, 0x8000u, 0x1000u, 0x0001u, 0x80000000u, 0x0008u,
            0x0002u, 0x0004u, 0x0400u, 0x0800u, 0x0010u, 0x0040u, 0x0080u, 0x0020u};
        {
            bool all_isolated = true;
            for (unsigned i = 0; i < 15; ++i) {
                ::steamlink::StreamPadState single;
                single.buttons = orbis_masks[i];
                const auto report = steamlink::stream_sdl_gamepad_report(single, 73);
                if (report[12 + i] != 1) all_isolated = false;
                for (unsigned j = 0; j < 15; ++j)
                    if (j != i && report[12 + j] != 0) all_isolated = false;
            }
            check(all_isolated, "each button maps to its own SDL byte");
            // The console reports PS as bit 31 (physical 1080p log); 0x10000 is
            // the documented alias the client's Guide pulse uses.
            ::steamlink::StreamPadState guide;
            guide.buttons = 0x80000000u;
            const auto guide_high = steamlink::stream_sdl_gamepad_report(guide, 73);
            guide.buttons = 0x10000u;
            const auto guide_low = steamlink::stream_sdl_gamepad_report(guide, 73);
            check(guide_high[17] == 1 && guide_high[12] == 0 && guide_low[17] == 1,
                  "both console PS bits map to the GUIDE byte");
        }
        pad = {};
        pad.buttons = 0x4000u | 0x0400u | 0x0020u; // A, L1, d-pad right
        pad.lx = 255; pad.ly = 128; pad.rx = 0; pad.ry = 128;
        pad.l2 = 255; pad.r2 = 0;
        const auto combined = steamlink::stream_sdl_gamepad_report(pad, 73);
        check(combined[12] == 1 && combined[21] == 1 && combined[26] == 1 &&
              axis16(combined, 0) == 32767 && axis16(combined, 1) == 0 &&
              axis16(combined, 2) == -32767 && axis16(combined, 4) == 32767,
              "combined stick, trigger and button state packs together");
        const auto reports = steamlink::stream_remote_hid_reports(1, combined);
        check(reports.size() > combined.size() && reports[0] == 0x0a, "reports wrapper");
        // Report wire bytes must match the probe exactly (the probe never set
        // active_input; setting it is what the client used to do).
        check_hex_equal(steamlink::stream_remote_hid_reports(0, combined),
                        from_hex_text(hid_parity_report), "report matches probe wire bytes");
        check(steamlink::hex(steamlink::stream_remote_hid_reports(0, combined)) !=
              steamlink::hex(from_hex_text(hid_parity_report_active)),
              "reports never carry active_input");
        // Answers carry a non-zero result (the host only proceeds on a
        // non-zero result) and optional data for feature/string reads.
        const auto response = steamlink::stream_remote_hid_response(7, 1);
        check(response.size() >= 6 && response[0] == 0x0a, "response wrapper");
        check(steamlink::hex(steamlink::stream_remote_hid_response(7, 1)) == "0a06120408071001" &&
              steamlink::hex(steamlink::stream_remote_hid_response(7, 1, Bytes{0xaa, 0xbb})) ==
                  "0a0a1208080710011a02aabb",
              "response carries result and data");
        // Host request parsing: CRemoteHIDMsg{1: CHIDMessageToRemote{1: id,
        // 11: DeviceStartInputReports{1: device, 2: length}}}.
        Bytes start_reports{0x0a, 0x08, 0x08, 0x2a, 0x5a, 0x04, 0x08, 0x00, 0x10, 0x40};
        steamlink::RemoteHidMessage request;
        check(steamlink::stream_parse_remote_hid_request(start_reports, request) &&
              request.request_id == 42 &&
              request.kind == steamlink::RemoteHidRequest::start_input_reports &&
              request.data == Bytes({0x08, 0x00, 0x10, 0x40}),
              "host start-input-reports parsed");
        Bytes device_open{0x0a, 0x06, 0x08, 0x01, 0x12, 0x02, 0x0a, 0x00};
        check(steamlink::stream_parse_remote_hid_request(device_open, request) &&
              request.request_id == 1 && request.kind == steamlink::RemoteHidRequest::device_open,
              "host device-open parsed");
        // Bare CHIDMessageToRemote (no CRemoteHIDMsg wrapper) is accepted too.
        Bytes bare_open{0x08, 0x01, 0x12, 0x02, 0x0a, 0x00};
        check(steamlink::stream_parse_remote_hid_request(bare_open, request) &&
              request.request_id == 1 && request.kind == steamlink::RemoteHidRequest::device_open,
              "bare device-open parsed");
        check(!steamlink::stream_parse_remote_hid_request(Bytes{0x08}, request),
              "malformed remote hid request rejected");
        Bytes data;
        bool active = false;
        check(steamlink::stream_parse_remote_hid_wrap(reports, data, active) && !active &&
              !data.empty(), "remote hid wrapper parsed");
    }
    // Legacy XInput-style gamepad (60/61/62): the host creates the device for
    // slots reserved in the streaming request, then receives one event per
    // input change. Shapes from the historical official proto revision.
    {
        check(static_cast<std::uint32_t>(steamlink::StreamControl::gamepad_attached) == 60 &&
              static_cast<std::uint32_t>(steamlink::StreamControl::gamepad_event) == 61 &&
              static_cast<std::uint32_t>(steamlink::StreamControl::gamepad_detached) == 62,
              "legacy gamepad control ids");
        // Attached: controller_id=0, type=2 (Xbox 360), subtype=0.
        check(steamlink::hex(steamlink::stream_gamepad_attached(0, 2, 0)) == "080010021800",
              "gamepad attached bytes");
        check(steamlink::hex(steamlink::stream_gamepad_detached(0)) == "0800",
              "gamepad detached bytes");
        // Event: controller 0, d-pad right (8), value 1.0 float32.
        check(steamlink::hex(steamlink::stream_gamepad_event(0, steamlink::GamepadInput::dpad_right, 1.0f)) ==
              "10001808250000803f", "gamepad press event bytes");
        check(steamlink::hex(steamlink::stream_gamepad_event(0, steamlink::GamepadInput::dpad_right, 0.0f)) ==
              "100018082500000000", "gamepad release event bytes");
        check(steamlink::hex(steamlink::stream_gamepad_event(0, steamlink::GamepadInput::lx, -1.0f)) ==
              "10001880800425000080bf", "gamepad negative axis event bytes");
        // Console pad -> virtual Xbox 360 controller mapping.
        ::steamlink::StreamPadState pad;
        pad.buttons = 0x4000u | 0x0008u | 0x0400u; // cross, options, L1
        pad.lx = 0; pad.ly = 0; pad.rx = 255; pad.ry = 255;
        pad.l2 = 128; pad.r2 = 255;
        const auto mapped = steamlink::stream_pad_to_gamepad(pad);
        check(mapped.a && !mapped.b && !mapped.x && !mapped.y && mapped.start && mapped.l1 &&
              !mapped.back && !mapped.l3 && !mapped.r3, "pad buttons map to XInput layout");
        check(mapped.lx == -1.0f && mapped.ly == 1.0f && mapped.rx == 1.0f && mapped.ry == -1.0f,
              "pad sticks map to -1..1 with Y up");
        check(mapped.lt > 0.50f && mapped.lt < 0.51f && mapped.rt == 1.0f,
              "pad triggers map to 0..1");
        ::steamlink::StreamPadState neutral;
        const auto neutral_mapped = steamlink::stream_pad_to_gamepad(neutral);
        check(!neutral_mapped.a && !neutral_mapped.dpad_up && !neutral_mapped.start &&
              neutral_mapped.lx == 0.0f && neutral_mapped.ly == 0.0f &&
              neutral_mapped.lt == 0.0f && neutral_mapped.rt == 0.0f,
              "centered pad stays neutral");
        ::steamlink::StreamPadState dpad;
        dpad.buttons = 0x0010u | 0x0040u; // up + down
        const auto dpad_mapped = steamlink::stream_pad_to_gamepad(dpad);
        check(dpad_mapped.dpad_up && dpad_mapped.dpad_down && !dpad_mapped.dpad_left &&
              !dpad_mapped.dpad_right, "pad dpad directions map 1:1");
    }
    {
        // Reliable control window: cumulative ACKs, NACK bitmasks, wrap-around
        // and the full-window guard. Without this the host stalls the channel
        // forever after one lost control datagram.
        steamlink::ControlWindow window(8);
        window.reset(2);
        const Bytes first{1, 2, 3};
        const Bytes second{4, 5, 6};
        check(window.next_sequence() == 2 && window.in_flight() == 0 && !window.full(),
              "control window starts empty at the first sequence");
        window.store(first, 1000);
        window.store(second, 2000);
        check(window.next_sequence() == 4 && window.in_flight() == 2,
              "control window assigns sequential ids");
        std::uint16_t sequence = 0;
        std::uint64_t sent = 0;
        const auto* oldest = window.oldest_packet(&sequence, &sent);
        check(oldest != nullptr && sequence == 2 && sent == 1000 && *oldest == first,
              "control window exposes the oldest unconfirmed packet");
        check(window.acknowledge(2) == 1 && window.in_flight() == 1 &&
              window.oldest_packet(&sequence) != nullptr && sequence == 3,
              "cumulative ack releases only what it covers");
        check(window.acknowledge(1) == 0, "an old ack releases nothing");
        // NACK: bit 0 of the first byte names the sequence itself, bit 1 the
        // next id, and so on; only ids still in flight are marked.
        window.store(first, 3000); // sequence 4
        const std::uint8_t mask[2] = {0x05, 0x01}; // ids 4, 6 and 12
        check(window.mark_missing(4, mask, 2) == 1,
              "nack marks the missing ids that are still in flight");
        check(window.oldest_packet(&sequence, &sent) != nullptr && sequence == 3 && sent == 2000,
              "a marked id keeps its place in the window");
        check(window.acknowledge(4) == 2 && window.in_flight() == 0,
              "acknowledging the newest id releases the whole window");
        // Wrap-around: the window must follow the 16-bit sequence space.
        window.reset(0xfffe);
        window.store(first, 4000);
        window.store(second, 5000);
        check(window.acknowledge(0xfffe) == 1 && window.in_flight() == 1,
              "cumulative ack crosses the 16-bit wrap");
        check(window.contains(0xffff) && !window.contains(0xfffe),
              "window membership follows the wrapped ids");
        window.store(first, 6000);
        check(window.next_sequence() == 1 && window.contains(0) && window.contains(0xffff),
              "the window keeps assigning ids across the wrap");
        check(window.acknowledge(0) == 2 && window.in_flight() == 0,
              "a wrapped cumulative ack releases the older ids");
        // Full window: callers must skip new messages instead of overflowing.
        window.reset(0);
        for (unsigned i = 0; i < 8; ++i) window.store(first, 6000 + i);
        check(window.full() && window.in_flight() == 8,
              "control window reports when it is full");
        check(window.acknowledge(7) == 8 && !window.full() && window.in_flight() == 0,
              "acknowledging everything frees the window");
    }
    std::cout << "PASS: CRC32C, stream frame crypto (OpenSSL cross-check), connect packet, media negotiation (H264 + Raw PCM audio), remote HID, legacy gamepad, reliable control window\n";
}
