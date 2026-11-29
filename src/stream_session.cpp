#include "steamlink/stream_session.hpp"
#include <cstring>
#include <cmath>

namespace steamlink {
namespace {
void append_varint(Bytes& out, std::uint64_t value) {
    do {
        auto byte = static_cast<std::uint8_t>(value & 0x7f);
        value >>= 7;
        out.push_back(byte | (value ? 0x80 : 0));
    } while (value);
}
void append_field(Bytes& out, unsigned number, std::uint64_t value) {
    append_varint(out, std::uint64_t(number) << 3);
    append_varint(out, value);
}
void append_float(Bytes& out, unsigned number, float value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    append_varint(out, (std::uint64_t(number) << 3) | 5);
    for (unsigned i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
}
void append_bytes(Bytes& out, unsigned number, const Bytes& value) {
    append_varint(out, (std::uint64_t(number) << 3) | 2);
    append_varint(out, value.size());
    out.insert(out.end(), value.begin(), value.end());
}
bool read_varint(const Bytes& in, std::size_t& offset, std::uint64_t& value) {
    value = 0;
    for (unsigned shift = 0; shift < 64 && offset < in.size(); shift += 7) {
        const auto byte = in[offset++];
        value |= std::uint64_t(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return true;
    }
    return false;
}
bool skip_field(const Bytes& in, std::size_t& offset, unsigned wire) {
    std::uint64_t length = 0;
    if (wire == 0) return read_varint(in, offset, length);
    if (wire == 1 && offset + 8 <= in.size()) { offset += 8; return true; }
    if (wire == 5 && offset + 4 <= in.size()) { offset += 4; return true; }
    if (wire == 2 && read_varint(in, offset, length) && length <= in.size() - offset) {
        offset += static_cast<std::size_t>(length);
        return true;
    }
    return false;
}
}
Bytes stream_frame_encrypt(const Bytes& key, std::uint64_t peer_id, const Bytes& payload) {
    if (key.size() != 16 && key.size() != 32) return {};
    Bytes plain(8, 0);
    for (unsigned i = 0; i < 8; ++i)
        plain[i] = static_cast<std::uint8_t>(peer_id >> (8 * i));
    plain.insert(plain.end(), payload.begin(), payload.end());
    const Bytes mac = hmac_md5(key, plain);
    const Bytes cipher = key.size() == 16 ? aes128_cbc_encrypt(plain, key, mac)
                                          : aes256_cbc_encrypt(plain, key, mac);
    if (cipher.empty()) return {};
    Bytes frame;
    frame.reserve(mac.size() + cipher.size());
    frame.insert(frame.end(), mac.begin(), mac.end());
    frame.insert(frame.end(), cipher.begin(), cipher.end());
    return frame;
}
bool stream_frame_decrypt(const Bytes& key, std::uint64_t peer_id, const Bytes& frame,
                          Bytes& payload) {
    std::uint64_t decoded_peer = 0;
    return stream_frame_decrypt_counter(key, frame, decoded_peer, payload) && decoded_peer == peer_id;
}
bool stream_frame_decrypt_counter(const Bytes& key, const Bytes& frame,
                                  std::uint64_t& peer_id, Bytes& payload) {
    payload.clear();
    peer_id = 0;
    if ((key.size() != 16 && key.size() != 32) || frame.size() < 32 || (frame.size() % 16) != 0)
        return false;
    const Bytes mac(frame.begin(), frame.begin() + 16);
    const Bytes cipher(frame.begin() + 16, frame.end());
    Bytes plain;
    const bool decrypted = key.size() == 16 ? aes128_cbc_decrypt(cipher, key, mac, plain)
                                            : aes256_cbc_decrypt(cipher, key, mac, plain);
    if (!decrypted) return false;
    if (plain.size() < 8) return false;
    if (hmac_md5(key, plain) != mac) return false;
    for (unsigned i = 0; i < 8; ++i) peer_id |= std::uint64_t(plain[i]) << (8 * i);
    payload.assign(plain.begin() + 8, plain.end());
    return true;
}
Bytes stream_connect_packet(std::uint8_t connection_id) {
    Bytes packet(17, 0);
    packet[0] = 0x01;
    packet[2] = connection_id;
    const Bytes magic{'C', 'o', 'n', 'n', 'e', 'c', 't'};
    const auto crc = crc32c(magic);
    for (unsigned i = 0; i < 4; ++i)
        packet[13 + i] = static_cast<std::uint8_t>(crc >> (8 * i));
    return packet;
}
bool stream_connect_ok(const Bytes& packet, std::uint8_t connection_id,
                       std::uint8_t* server_connection_id) {
    if (packet.size() != 21 || packet[0] != 0x82 || packet[3] != connection_id)
        return false;
    const Bytes covered(packet.begin(), packet.begin() + 17);
    const auto checksum = crc32c(covered);
    for (unsigned i = 0; i < 4; ++i)
        if (packet[17 + i] != static_cast<std::uint8_t>(checksum >> (8 * i)))
            return false;
    if (server_connection_id) *server_connection_id = packet[2];
    return true;
}
Bytes stream_plain_control_packet(std::uint8_t connection_id, std::uint8_t server_connection_id,
                                  StreamControl id,
                                  const Bytes& protobuf, std::uint32_t timestamp,
                                  std::uint16_t sequence) {
    const auto message = static_cast<std::uint32_t>(id);
    if (message != 1 && message != 2 && message != 6 && message != 7) return {};
    Bytes packet(14, 0);
    packet[0] = 0x85; // reliable (5) plus negotiated CRC32C flag (0x80)
    packet[2] = connection_id;
    packet[3] = server_connection_id;
    packet[4] = 1; // CStreamFrame(1, id): control channel
    packet[7] = static_cast<std::uint8_t>(sequence);
    packet[8] = static_cast<std::uint8_t>(sequence >> 8);
    for (unsigned i = 0; i < 4; ++i)
        packet[9 + i] = static_cast<std::uint8_t>(timestamp >> (8 * i));
    packet[13] = static_cast<std::uint8_t>(message);
    packet.insert(packet.end(), protobuf.begin(), protobuf.end());
    const auto checksum = crc32c(packet);
    for (unsigned i = 0; i < 4; ++i)
        packet.push_back(static_cast<std::uint8_t>(checksum >> (8 * i)));
    return packet;
}
bool stream_plain_control_payload(const Bytes& packet, std::uint8_t connection_id,
                                  std::uint8_t server_connection_id, StreamControl id,
                                  Bytes& protobuf) {
    protobuf.clear();
    if (packet.size() < 18 || packet[0] != 0x85 || packet[2] != server_connection_id ||
        packet[3] != connection_id ||
        packet[4] != 1 || packet[13] != static_cast<std::uint8_t>(id)) return false;
    const auto end = packet.size() - 4;
    const auto checksum = crc32c(Bytes(packet.begin(), packet.begin() + end));
    for (unsigned i = 0; i < 4; ++i)
        if (packet[end + i] != static_cast<std::uint8_t>(checksum >> (8 * i)))
            return false;
    protobuf.assign(packet.begin() + 14, packet.begin() + end);
    return true;
}
Bytes stream_control_ack_packet(std::uint8_t connection_id, std::uint8_t server_connection_id,
                                std::uint16_t sequence, std::uint32_t timestamp,
                                std::uint32_t source_timestamp) {
    Bytes packet(17, 0);
    packet[0] = 0x87;
    packet[2] = connection_id;
    packet[3] = server_connection_id;
    packet[4] = 1;
    packet[7] = static_cast<std::uint8_t>(sequence);
    packet[8] = static_cast<std::uint8_t>(sequence >> 8);
    for (unsigned i = 0; i < 4; ++i) {
        packet[9 + i] = static_cast<std::uint8_t>(timestamp >> (8 * i));
        packet[13 + i] = static_cast<std::uint8_t>(source_timestamp >> (8 * i));
    }
    const auto checksum = crc32c(packet);
    for (unsigned i = 0; i < 4; ++i)
        packet.push_back(static_cast<std::uint8_t>(checksum >> (8 * i)));
    return packet;
}
Bytes stream_ping_response(const Bytes& request, std::uint32_t timestamp) {
    if (request.size() < 24 || request.size() > 1500 || request[0] != 0x80 ||
        request[13] != 1 || request[2] || request[3]) return {};
    const auto size = request.size() - 4;
    const auto crc = crc32c(Bytes(request.begin(), request.begin() + size));
    for (unsigned i = 0; i < 4; ++i)
        if (request[size + i] != static_cast<std::uint8_t>(crc >> (8 * i))) return {};
    std::uint32_t body_length = 0;
    for (unsigned i = 0; i < 4; ++i) body_length |= std::uint32_t(request[14 + i]) << (8 * i);
    if (body_length < 4 || body_length > 32 || body_length > size - 18) return {};
    // The observed CDiscoveryPingRequest has field 1 (sequence) and field 2
    // (requested datagram size). Decode bounded protobuf varints, not FE pad.
    std::uint32_t sequence = 0, target_size = 0;
    unsigned offset = 18;
    const unsigned end = offset + body_length;
    bool saw_sequence = false, saw_target = false;
    while (offset < end) {
        const auto tag = request[offset++];
        if (tag != 0x08 && tag != 0x10) return {};
        std::uint32_t value = 0;
        bool finished = false;
        for (unsigned i = 0; i < 5 && offset < end; ++i) {
            const auto part = request[offset++];
            if (i == 4 && (part & 0xf0)) return {};
            value |= std::uint32_t(part & 0x7f) << (7 * i);
            if (!(part & 0x80)) { finished = true; break; }
        }
        if (!finished) return {};
        if (tag == 0x08) { if (saw_sequence) return {}; sequence = value; saw_sequence = true; }
        else { if (saw_target) return {}; target_size = value; saw_target = true; }
    }
    if (!saw_sequence || !saw_target || target_size > 1472) return {};
    Bytes body;
    const auto append_varint = [&body](std::uint32_t value) {
        do {
            auto part = static_cast<std::uint8_t>(value & 0x7f);
            value >>= 7;
            body.push_back(part | (value ? 0x80 : 0));
        } while (value);
    };
    body.push_back(0x08);
    append_varint(sequence);
    body.push_back(0x10);
    append_varint(static_cast<std::uint32_t>(size));
    const auto reply_size = (target_size > 18 + body.size()) ? target_size : 18 + body.size();
    Bytes reply(reply_size, 0xfe);
    for (unsigned i = 0; i < 13; ++i) reply[i] = 0;
    reply[0] = 0x80;
    for (unsigned i = 0; i < 4; ++i) reply[9 + i] = static_cast<std::uint8_t>(timestamp >> (8 * i));
    reply[13] = 2;
    const auto length = static_cast<std::uint32_t>(body.size());
    for (unsigned i = 0; i < 4; ++i) reply[14 + i] = static_cast<std::uint8_t>(length >> (8 * i));
    for (unsigned i = 0; i < body.size(); ++i) reply[18 + i] = body[i];
    const auto reply_crc = crc32c(reply);
    for (unsigned i = 0; i < 4; ++i) reply.push_back(static_cast<std::uint8_t>(reply_crc >> (8 * i)));
    return reply;
}
Bytes stream_authentication_request(std::uint8_t connection_id, std::uint8_t server_connection_id,
                                    const Bytes& session_key,
                                    std::uint32_t timestamp, std::uint16_t sequence,
                                    std::uint64_t steam_id) {
    if (session_key.size() != 16 && session_key.size() != 32) return {};
    const Bytes label{'S','t','e','a','m',' ','I','n','-','H','o','m','e',' ',
                      'S','t','r','e','a','m','i','n','g'};
    const auto token = hmac_sha256(session_key, label);
    if (token.size() != 32) return {};
    Bytes protobuf{0x0a, 0x20}; // field 1: token (32 bytes)
    protobuf.insert(protobuf.end(), token.begin(), token.end());
    protobuf.push_back(0x10); // field 2: EStreamVersion
    protobuf.push_back(0x01);
    protobuf.push_back(0x18); // field 3: local SteamID (explicit even if zero)
    do {
        auto value = static_cast<std::uint8_t>(steam_id & 0x7f);
        steam_id >>= 7;
        protobuf.push_back(value | (steam_id ? 0x80 : 0));
    } while (steam_id);
    return stream_plain_control_packet(connection_id, server_connection_id,
                                       StreamControl::authentication_request,
                                       protobuf, timestamp, sequence);
}

bool stream_parse_negotiation_init(const Bytes& protobuf, StreamNegotiationInit& value) {
    value = {};
    std::size_t offset = 0;
    while (offset < protobuf.size()) {
        std::uint64_t tag = 0, item = 0;
        if (!read_varint(protobuf, offset, tag)) return false;
        const auto number = unsigned(tag >> 3), wire = unsigned(tag & 7);
        if (wire != 0) { if (!skip_field(protobuf, offset, wire)) return false; continue; }
        if (!read_varint(protobuf, offset, item)) return false;
        if (number == 1) value.reliable_data = item != 0;
        else if (number == 2) value.audio_codecs.push_back(static_cast<std::uint32_t>(item));
        else if (number == 3) value.video_codecs.push_back(static_cast<std::uint32_t>(item));
        else if (number == 4) value.supports_remote_hid = item != 0;
        else if (number == 5) value.supports_touch_input = item != 0;
    }
    return !value.video_codecs.empty();
}

bool stream_parse_video_start(const Bytes& protobuf, StreamVideoStart& value) {
    value = {};
    std::size_t offset = 0;
    while (offset < protobuf.size()) {
        std::uint64_t tag = 0, item = 0;
        if (!read_varint(protobuf, offset, tag)) return false;
        const auto number = unsigned(tag >> 3), wire = unsigned(tag & 7);
        if (wire == 0) {
            if (!read_varint(protobuf, offset, item)) return false;
            if (number == 1) value.channel = static_cast<std::uint32_t>(item);
            else if (number == 2) value.codec = static_cast<std::uint32_t>(item);
            else if (number == 4) value.width = static_cast<std::uint32_t>(item);
            else if (number == 5) value.height = static_cast<std::uint32_t>(item);
            else if (number == 6) value.colorspace = static_cast<std::uint32_t>(item);
        } else if (wire == 2 && number == 3) {
            std::uint64_t length = 0;
            if (!read_varint(protobuf, offset, length) || length > protobuf.size() - offset) return false;
            value.codec_data.assign(protobuf.begin() + offset, protobuf.begin() + offset + length);
            offset += static_cast<std::size_t>(length);
        } else if (!skip_field(protobuf, offset, wire)) return false;
    }
    return value.channel >= 3 && value.width && value.height;
}

bool stream_parse_video_frame_header(const std::uint8_t* message, std::size_t size,
                                     StreamVideoFrameHeader& value) {
    value = {};
    // [1B EStreamDataPacket][1B frame number][1B pad][4B timestamp LE]
    // [6B pad][1B delivered counter][1B pad][1B flags][4B pad] then the
    // Annex-B access unit.
    if (!message || size < 24 || message[0] != 1) return false;
    value.frame_number = message[1];
    value.timestamp = std::uint32_t(message[3]) | (std::uint32_t(message[4]) << 8) |
        (std::uint32_t(message[5]) << 16) | (std::uint32_t(message[6]) << 24);
    value.counter = message[13];
    value.flags = message[15];
    // The header itself can contain a false 00 00 00 01 (its counter field);
    // accept only candidates followed by a NAL unit header that can legally
    // start an access unit (1 slice, 5 IDR, 6 SEI, 7 SPS, 8 PPS, 9 AUD).
    for (std::size_t i = 13; i + 4 < size && i < 33; ++i) {
        if (message[i] != 0 || message[i + 1] != 0 || message[i + 2] != 0 ||
            message[i + 3] != 1) continue;
        const auto nal = message[i + 4];
        const auto type = nal & 0x1f;
        if ((nal & 0x80) == 0 && (type == 1 || type == 5 || type == 6 || type == 7 ||
                type == 8 || type == 9)) {
            value.payload_offset = i;
            break;
        }
    }
    return value.payload_offset != 0;
}

bool stream_parse_audio_start(const Bytes& protobuf, StreamAudioStart& value) {
    value = {};
    std::size_t offset = 0;
    while (offset < protobuf.size()) {
        std::uint64_t tag = 0, item = 0;
        if (!read_varint(protobuf, offset, tag)) return false;
        const auto number = unsigned(tag >> 3), wire = unsigned(tag & 7);
        if (wire == 0) {
            if (!read_varint(protobuf, offset, item)) return false;
            if (number == 2) value.channel = static_cast<std::uint32_t>(item);
            else if (number == 3) value.codec = static_cast<std::uint32_t>(item);
            else if (number == 5) value.sample_rate = static_cast<std::uint32_t>(item);
            else if (number == 6) value.channels = static_cast<std::uint32_t>(item);
        } else if (wire == 2 && number == 4) {
            std::uint64_t length = 0;
            if (!read_varint(protobuf, offset, length) || length > protobuf.size() - offset) return false;
            value.codec_data.assign(protobuf.begin() + offset, protobuf.begin() + offset + length);
            offset += static_cast<std::size_t>(length);
        } else if (!skip_field(protobuf, offset, wire)) {
            return false;
        }
    }
    return value.channel >= 3;
}

bool stream_parse_audio_frame_header(const std::uint8_t* message, std::size_t size,
                                     StreamAudioFrameHeader& value) {
    value = {};
    // [1B EStreamDataPacket][1B frame number][1B pad][4B timestamp LE]
    // [6B pad][codec payload]. Captured host packets carry 3-byte Opus
    // silence frames right after the 12-byte header.
    if (!message || size < 14 || message[0] != 1) return false;
    value.counter = message[1];
    value.timestamp = std::uint32_t(message[3]) | (std::uint32_t(message[4]) << 8) |
        (std::uint32_t(message[5]) << 16) | (std::uint32_t(message[6]) << 24);
    value.payload_offset = 13;
    return true;
}

std::size_t stream_audio_payload_offset(const std::uint8_t* message, std::size_t size,
                                        std::size_t bytes_per_frame) {
    if (!message || size < 2) return 0;
    if (!bytes_per_frame) bytes_per_frame = 4;
    // The observed layout wins whenever the PCM alignment holds; otherwise the
    // video-style header and the bare payload are tried so a host change never
    // feeds header bytes into the audio device as samples.
    const std::size_t candidates[] = {13, 20, 1};
    for (const auto candidate : candidates)
        if (candidate < size && (size - candidate) % bytes_per_frame == 0) return candidate;
    return size;
}

Bytes stream_media_set_config(const StreamNegotiationInit& init, std::uint32_t width,
                              std::uint32_t height, std::uint32_t bitrate_kbps,
                              const std::string& system_info, std::uint32_t framerate,
                              std::uint32_t video_codec, std::uint32_t audio_codec,
                              std::uint32_t audio_channels, bool host_cursor) {
    if (!width || !height || !bitrate_kbps || !framerate) return {};
    // The host only accepts a codec it advertised; anything else falls back to
    // audio disabled so the session still starts.
    bool audio_supported = false;
    for (const auto codec : init.audio_codecs)
        if (codec == audio_codec && audio_codec != 0) audio_supported = true;
    const std::uint32_t selected_audio = audio_supported ? audio_codec : 0;
    if (!audio_channels) audio_channels = 2;
    Bytes config;
    append_field(config, 1, init.reliable_data ? 1 : 0);
    append_field(config, 2, selected_audio); // 1 = Raw PCM, 3 = Opus, 0 = off
    append_field(config, 3, video_codec); // 4 = H.264 (NVENC), 1 = Raw NV12
    if (init.supports_remote_hid) append_field(config, 5, 1);
    if (init.supports_touch_input) append_field(config, 6, 1);
    // Request the host-rendered pointer when local cursor drawing is disabled.
    append_field(config, 7, host_cursor ? 1 : 0); // disable_client_cursor

    Bytes client;
    append_field(client, 1, 2); // balanced
    append_field(client, 2, width); append_field(client, 3, height);
    append_field(client, 4, framerate); append_field(client, 5, 1);
    append_field(client, 6, bitrate_kbps);
    append_field(client, 7, video_codec == 4 ? 1 : 0); // hardware decoding
    append_field(client, 9, 1); // video
    append_field(client, 10, selected_audio ? 1 : 0); // audio enabled
    append_field(client, 11, 1); // input
    append_field(client, 12, audio_channels);
    append_field(client, 20, selected_audio == 1 ? 1 : 0); // audio uncompressed

    Bytes caps;
    append_bytes(caps, 1, Bytes(system_info.begin(), system_info.end()));
    append_field(caps, 3, 50000); append_field(caps, 4, 50000);
    append_field(caps, 7, host_cursor ? 1 : 0); // disable_client_cursor
    append_field(caps, 13, 1); append_field(caps, 13, 3);
    // Client audio capability: only the Raw PCM decoder is implemented, so
    // advertising Opus would make the host pick a codec we cannot decode.
    if (audio_codec == 1) append_field(caps, 14, 1);
    append_field(caps, 15, video_codec);

    Bytes message;
    append_bytes(message, 1, config);
    append_bytes(message, 2, client);
    append_bytes(message, 3, caps);
    return message;
}

bool stream_parse_cursor(const Bytes& payload, StreamCursor& cursor) {
    auto next = cursor;
    bool has_x = false, has_y = false, locked = false;
    for (std::size_t offset = 0; offset < payload.size();) {
        std::uint64_t tag = 0;
        if (!read_varint(payload, offset, tag) || !tag) return false;
        if (tag == 13 || tag == 21) {
            if (payload.size() - offset < 4) return false;
            std::uint32_t bits = 0;
            for (unsigned i = 0; i < 4; ++i)
                bits |= std::uint32_t(payload[offset++]) << (8 * i);
            float coordinate;
            std::memcpy(&coordinate, &bits, sizeof(coordinate));
            if (!std::isfinite(coordinate) || coordinate < 0 || coordinate > 1) return false;
            if (tag == 13) { next.x = coordinate; has_x = true; }
            else { next.y = coordinate; has_y = true; }
        } else if (tag == 24) {
            std::uint64_t value = 0;
            if (!read_varint(payload, offset, value)) return false;
            locked = value != 0;
        } else if (!skip_field(payload, offset, unsigned(tag & 7))) return false;
    }
    next.visible = !locked && ((has_x && has_y) || cursor.visible);
    cursor = next;
    return true;
}

bool stream_parse_activity(const Bytes& payload, std::uint32_t& activity) {
    for (std::size_t offset = 0; offset < payload.size();) {
        std::uint64_t tag = 0;
        if (!read_varint(payload, offset, tag)) return false;
        if (tag == 8) {
            std::uint64_t value = 0;
            if (!read_varint(payload, offset, value) || value < 1 || value > 5) return false;
            activity = static_cast<std::uint32_t>(value);
            return true;
        }
        if (!tag || !skip_field(payload, offset, unsigned(tag & 7))) return false;
    }
    return false;
}

Bytes stream_mouse_motion(int dx, int dy, const StreamCursor* absolute) {
    Bytes payload;
    if (absolute) {
        append_float(payload, 2, absolute->x);
        append_float(payload, 3, absolute->y);
    } else {
        append_field(payload, 4, static_cast<std::uint64_t>(static_cast<std::int64_t>(dx)));
        append_field(payload, 5, static_cast<std::uint64_t>(static_cast<std::int64_t>(dy)));
    }
    return payload;
}

Bytes stream_mouse_button(bool right) {
    return {0x10, static_cast<std::uint8_t>(right ? 2 : 1)};
}

Bytes stream_mouse_wheel(int notches) {
    if (!notches) return {};
    const std::int64_t direction = notches > 0 ? -120 : 120;
    Bytes payload;
    append_field(payload, 2, static_cast<std::uint64_t>(direction));
    const auto amount = static_cast<float>(notches);
    append_float(payload, 3, amount < 0 ? -amount : amount);
    return payload;
}

Bytes stream_encrypted_control_packet(std::uint8_t connection_id,
                                      std::uint8_t server_connection_id,
                                      StreamControl id, const Bytes& protobuf,
                                      std::uint32_t timestamp, std::uint16_t sequence,
                                      const Bytes& session_key, std::uint64_t counter) {
    const auto encrypted = stream_frame_encrypt(session_key, counter, protobuf);
    if (encrypted.empty()) return {};
    Bytes packet(14, 0);
    packet[0] = 0x85;
    packet[2] = connection_id;
    packet[3] = server_connection_id;
    packet[4] = 1;
    packet[7] = static_cast<std::uint8_t>(sequence);
    packet[8] = static_cast<std::uint8_t>(sequence >> 8);
    for (unsigned i = 0; i < 4; ++i)
        packet[9 + i] = static_cast<std::uint8_t>(timestamp >> (8 * i));
    packet[13] = static_cast<std::uint8_t>(id);
    packet.insert(packet.end(), encrypted.begin(), encrypted.end());
    const auto checksum = crc32c(packet);
    for (unsigned i = 0; i < 4; ++i)
        packet.push_back(static_cast<std::uint8_t>(checksum >> (8 * i)));
    return packet;
}
Bytes stream_video_overflow_protobuf(std::uint32_t first_frame_id,
                                     std::uint32_t last_frame_id) {
    Bytes message;
    append_field(message, 1, first_frame_id);
    append_field(message, 2, last_frame_id);
    return message;
}
Bytes stream_video_data_lost_packet(std::uint8_t connection_id,
                                    std::uint8_t server_connection_id,
                                    std::uint8_t channel,
                                    std::uint16_t sequence,
                                    const std::vector<std::uint16_t>& packets) {
    Bytes body;
    for (const auto packet : packets) append_field(body, 1, packet);
    Bytes message(14, 0);
    message[0] = 0x83; // unreliable data message (fragment 0) + negotiated CRC
    message[2] = connection_id;
    message[3] = server_connection_id;
    message[4] = channel;
    message[7] = static_cast<std::uint8_t>(sequence);
    message[8] = static_cast<std::uint8_t>(sequence >> 8);
    message[13] = 2; // k_EStreamDataLost
    message.insert(message.end(), body.begin(), body.end());
    const auto checksum = crc32c(message);
    for (unsigned i = 0; i < 4; ++i)
        message.push_back(static_cast<std::uint8_t>(checksum >> (8 * i)));
    return message;
}
Bytes stream_sdl_gamepad_report(const StreamPadState& pad, std::size_t length) {
    // The announced device is a generic SDL gamepad, so the host parses the
    // input report as HIDDeviceSDLGamepadStateV2_t (libmain.so:
    // BParseGamepadStateGenericGamepad): six little-endian int16 axes followed
    // by fifteen single button bytes. Sending the DualShock 4 USB layout here
    // made the host read the raw bytes as axes -- the first USB byte 0x01 plus
    // the stick values decoded as a near-full deflection, which is the virtual
    // stick that sat pushed down; the DS4 button bytes landed past byte 26 and
    // no button ever activated.
    constexpr int center = 128;
    // The physical pad rests a few ticks off center (121..125 in the console
    // log); the deadzone recenters it to exactly 0 and the remaining travel is
    // rescaled to the full SDL range.
    constexpr int deadzone = 8;
    const auto axis = [](int raw) -> std::int16_t {
        const int delta = raw - center;
        const int magnitude = delta < 0 ? -delta : delta;
        if (magnitude <= deadzone) return 0;
        const int travel = magnitude > 127 ? 127 : magnitude;
        const int scaled = (travel - deadzone) * 32767 / (127 - deadzone);
        return static_cast<std::int16_t>(delta < 0 ? -scaled : scaled);
    };
    const auto trigger = [](std::uint8_t raw) -> std::int16_t {
        return static_cast<std::int16_t>(static_cast<int>(raw) * 32767 / 255);
    };
    // SDL_GameControllerAxis order: LEFTX, LEFTY, RIGHTX, RIGHTY, TRIGGERLEFT,
    // TRIGGERRIGHT. Left/up are negative in SDL; the console sticks grow
    // right/down like SDL, so their values pass straight through the center
    // conversion.
    const std::int16_t axes[6] = {
        axis(pad.lx), axis(pad.ly), axis(pad.rx), axis(pad.ry),
        trigger(pad.l2), trigger(pad.r2),
    };
    // SDL_GameControllerButton order, mapped from the console's Orbis mask.
    const std::uint32_t button_masks[15] = {
        0x4000u,  // 0  A = cross
        0x2000u,  // 1  B = circle
        0x8000u,  // 2  X = square
        0x1000u,  // 3  Y = triangle
        0x0001u,  // 4  BACK = share
        0x80010000u, // 5 GUIDE = PS (console bit 31; 0x10000 is the alias)
        0x0008u,  // 6  START = options
        0x0002u,  // 7  LEFTSTICK = L3
        0x0004u,  // 8  RIGHTSTICK = R3
        0x0400u,  // 9  LEFTSHOULDER = L1
        0x0800u,  // 10 RIGHTSHOULDER = R1
        0x0010u,  // 11 DPAD_UP
        0x0040u,  // 12 DPAD_DOWN
        0x0080u,  // 13 DPAD_LEFT
        0x0020u,  // 14 DPAD_RIGHT
    };
    Bytes report(length < 28 ? std::size_t(28) : length, 0);
    for (unsigned i = 0; i < 6; ++i) {
        const auto value = static_cast<std::uint16_t>(axes[i]);
        report[i * 2] = static_cast<std::uint8_t>(value & 0xffu);
        report[i * 2 + 1] = static_cast<std::uint8_t>(value >> 8);
    }
    for (unsigned i = 0; i < 15; ++i)
        report[12 + i] = (pad.buttons & button_masks[i]) ? 1 : 0;
    // report[27] stays 0: the normalized layout, not the raw pass-through.
    return report;
}
GamepadInputs stream_pad_to_gamepad(const StreamPadState& pad) {
    GamepadInputs out;
    out.dpad_up = (pad.buttons & 0x0010u) != 0;
    out.dpad_right = (pad.buttons & 0x0020u) != 0;
    out.dpad_down = (pad.buttons & 0x0040u) != 0;
    out.dpad_left = (pad.buttons & 0x0080u) != 0;
    out.start = (pad.buttons & 0x0008u) != 0; // options
    out.back = (pad.buttons & 0x0001u) != 0;  // share
    out.l3 = (pad.buttons & 0x0002u) != 0;
    out.r3 = (pad.buttons & 0x0004u) != 0;
    out.l1 = (pad.buttons & 0x0400u) != 0;
    out.r1 = (pad.buttons & 0x0800u) != 0;
    out.a = (pad.buttons & 0x4000u) != 0;      // cross
    out.b = (pad.buttons & 0x2000u) != 0;      // circle
    out.x = (pad.buttons & 0x8000u) != 0;      // square
    out.y = (pad.buttons & 0x1000u) != 0;      // triangle
    // Sticks: X right positive, Y up positive (XInput). The console and XInput
    // share the horizontal direction; vertical is inverted.
    out.lx = (static_cast<float>(pad.lx) - 128.0f) / 127.0f;
    out.ly = (128.0f - static_cast<float>(pad.ly)) / 127.0f;
    out.rx = (static_cast<float>(pad.rx) - 128.0f) / 127.0f;
    out.ry = (128.0f - static_cast<float>(pad.ry)) / 127.0f;
    for (auto* axis : {&out.lx, &out.ly, &out.rx, &out.ry})
        *axis = *axis < -1.0f ? -1.0f : (*axis > 1.0f ? 1.0f : *axis);
    out.lt = static_cast<float>(pad.l2) / 255.0f;
    out.rt = static_cast<float>(pad.r2) / 255.0f;
    return out;
}
namespace {
void attach_float_field(Bytes& message, float value) {
    message.push_back(0x25); // field 4, wire type 5 (32-bit)
    const auto bits = [](float v) {
        std::uint32_t raw = 0;
        std::memcpy(&raw, &v, sizeof(raw));
        return raw;
    }(value);
    for (unsigned i = 0; i < 4; ++i)
        message.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
}
} // namespace
Bytes stream_gamepad_attached(std::int32_t controller_id, unsigned controller_type,
                              unsigned controller_subtype) {
    Bytes message;
    append_field(message, 1, static_cast<std::uint64_t>(static_cast<std::int64_t>(controller_id)));
    append_field(message, 2, controller_type);
    append_field(message, 3, controller_subtype);
    return message;
}
Bytes stream_gamepad_event(std::int32_t controller_id, GamepadInput input, float value) {
    Bytes message;
    append_field(message, 2, static_cast<std::uint64_t>(static_cast<std::int64_t>(controller_id)));
    append_field(message, 3, static_cast<std::uint64_t>(input));
    attach_float_field(message, value);
    return message;
}
Bytes stream_gamepad_detached(std::int32_t controller_id) {
    Bytes message;
    append_field(message, 1, static_cast<std::uint64_t>(static_cast<std::int64_t>(controller_id)));
    return message;
}
Bytes stream_remote_hid_wrap(const Bytes& data, bool active_input) {
    Bytes message;
    append_bytes(message, 1, data);
    if (active_input) append_field(message, 2, 1);
    return message;
}
namespace {
} // namespace
Bytes stream_remote_hid_device_list(const std::string& path, unsigned vendor_id,
                                    unsigned product_id) {
    // CHIDDeviceInfo exactly as the official Android client builds it from SDL
    // (CHIDDeviceListSDL::EnumerateDevices) and verified against the real host:
    // location stays at the 0/local default, serial/manufacturer are omitted,
    // product string, release 0x0100, usage_page=1/usage=5 and
    // is_generic_gamepad=1. The host then opens the device and the streamed
    // reports drive Big Picture. Claiming a raw USB DualShock 4 (location 2,
    // serial, manufacturer, is_generic_gamepad=0) made the host ignore it.
    Bytes info;
    append_bytes(info, 2, Bytes(path.begin(), path.end()));
    append_field(info, 3, vendor_id);
    append_field(info, 4, product_id);
    append_field(info, 6, 0x0100); // release number
    const char product[] = "Wireless Controller";
    append_bytes(info, 8, Bytes(product, product + sizeof(product) - 1));
    append_field(info, 9, 1);  // usage_page = generic desktop
    append_field(info, 10, 5); // usage = gamepad
    append_field(info, 13, 1); // is_generic_gamepad
    Bytes update_list;
    append_bytes(update_list, 1, info); // UpdateDeviceList.devices(1)
    Bytes from_remote;
    append_bytes(from_remote, 1, update_list); // update_device_list(1)
    return stream_remote_hid_wrap(from_remote, false);
}
Bytes stream_remote_hid_reports(unsigned device, const Bytes& report) {
    Bytes record;
    append_field(record, 1, device);
    Bytes full_report;
    append_bytes(full_report, 1, report); // CHIDDeviceInputReport.full_report
    append_bytes(record, 2, full_report);
    Bytes reports;
    append_bytes(reports, 1, record); // DeviceInputReports.device_reports
    Bytes from_remote;
    append_bytes(from_remote, 3, reports); // reports
    return stream_remote_hid_wrap(from_remote, false);
}
Bytes stream_remote_hid_response(std::uint32_t request_id, std::int32_t result,
                                 const Bytes& data) {
    // The host treats a non-zero result as success for device_open (verified:
    // result 0 makes it log "Unable to open remote device" and give up).
    Bytes response;
    append_field(response, 1, request_id);
    append_field(response, 2, static_cast<std::uint64_t>(static_cast<std::int64_t>(result)));
    if (!data.empty()) append_bytes(response, 3, data);
    Bytes from_remote;
    append_bytes(from_remote, 2, response); // response
    return stream_remote_hid_wrap(from_remote, false);
}
bool stream_parse_remote_hid_wrap(const Bytes& payload, Bytes& data, bool& active_input) {
    data.clear();
    active_input = false;
    std::size_t offset = 0;
    while (offset < payload.size()) {
        std::uint64_t tag = 0;
        if (!read_varint(payload, offset, tag)) return false;
        const auto number = unsigned(tag >> 3), wire = unsigned(tag & 7);
        if (wire == 0) {
            std::uint64_t item = 0;
            if (!read_varint(payload, offset, item)) return false;
            if (number == 2) active_input = item != 0;
        } else if (wire == 2 && number == 1) {
            std::uint64_t length = 0;
            if (!read_varint(payload, offset, length) || length > payload.size() - offset)
                return false;
            data.assign(payload.begin() + offset, payload.begin() + offset + length);
            offset += static_cast<std::size_t>(length);
        } else if (!skip_field(payload, offset, wire)) {
            return false;
        }
    }
    return !data.empty();
}
bool stream_protobuf_u32(const Bytes& message, unsigned number, std::uint32_t& value) {
    std::size_t offset = 0;
    while (offset < message.size()) {
        std::uint64_t tag = 0;
        if (!read_varint(message, offset, tag)) return false;
        const auto field = unsigned(tag >> 3), wire = unsigned(tag & 7);
        if (wire == 0) {
            std::uint64_t item = 0;
            if (!read_varint(message, offset, item)) return false;
            if (field == number) {
                value = static_cast<std::uint32_t>(item);
                return true;
            }
        } else if (wire == 2) {
            std::uint64_t length = 0;
            if (!read_varint(message, offset, length) || length > message.size() - offset)
                return false;
            offset += static_cast<std::size_t>(length);
        } else if (!skip_field(message, offset, wire)) {
            return false;
        }
    }
    return false;
}
namespace {
// CHIDMessageToRemote: request_id(1) plus one request message (fields 2..13).
bool stream_parse_chid_message_to_remote(const Bytes& data, RemoteHidMessage& value) {
    std::size_t offset = 0;
    bool saw_request = false;
    while (offset < data.size()) {
        std::uint64_t tag = 0;
        if (!read_varint(data, offset, tag)) return false;
        const auto number = unsigned(tag >> 3), wire = unsigned(tag & 7);
        if (wire == 0) {
            std::uint64_t item = 0;
            if (!read_varint(data, offset, item)) return false;
            if (number == 1) {
                value.request_id = static_cast<std::uint32_t>(item);
                saw_request = true;
            }
        } else if (wire == 2) {
            std::uint64_t length = 0;
            if (!read_varint(data, offset, length) || length > data.size() - offset)
                return false;
            if (number >= 2 && number <= 13) {
                value.kind = static_cast<RemoteHidRequest>(number);
                value.data.assign(data.begin() + offset, data.begin() + offset + length);
                saw_request = true;
            }
            offset += static_cast<std::size_t>(length);
        } else if (!skip_field(data, offset, wire)) {
            return false;
        }
    }
    return saw_request;
}
} // namespace
bool stream_parse_remote_hid_request(const Bytes& payload, RemoteHidMessage& value) {
    value = {};
    // The host may send the request wrapped in CRemoteHIDMsg or as a bare
    // CHIDMessageToRemote; accept both.
    Bytes data;
    bool active_input = false;
    if (stream_parse_remote_hid_wrap(payload, data, active_input)) {
        RemoteHidMessage wrapped;
        if (stream_parse_chid_message_to_remote(data, wrapped)) {
            value = wrapped;
            return true;
        }
    }
    return stream_parse_chid_message_to_remote(payload, value);
}
} // namespace steamlink
