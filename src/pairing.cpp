#include "steamlink/pairing.hpp"
#include "steamlink/discovery.hpp"
#include "steamlink/rsa.hpp"
#include "steamlink/valve_key.hpp"
#include "steamlink/x25519.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace steamlink {
namespace {
void varint(Bytes& bytes, std::uint64_t value) {
    do {
        auto byte = static_cast<std::uint8_t>(value & 0x7f);
        value >>= 7;
        bytes.push_back(value ? byte | 0x80 : byte);
    } while (value);
}
void field(Bytes& bytes, unsigned number, std::uint64_t value) {
    varint(bytes, std::uint64_t(number) << 3);
    varint(bytes, value);
}
void bytes_field(Bytes& bytes, unsigned number, const Bytes& value) {
    varint(bytes, (std::uint64_t(number) << 3) | 2);
    varint(bytes, value.size());
    bytes.insert(bytes.end(), value.begin(), value.end());
}
void string_field(Bytes& bytes, unsigned number, const std::string& value) {
    bytes_field(bytes, number, Bytes(value.begin(), value.end()));
}
struct Reader {
    const Bytes& bytes;
    std::size_t cursor = 0;
    explicit Reader(const Bytes& input) : bytes(input) {}
    bool done() const { return cursor == bytes.size(); }
    std::uint64_t read_varint() {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 10; ++i) {
            if (done()) throw std::runtime_error("truncated varint");
            const auto byte = bytes[cursor++];
            value |= std::uint64_t(byte & 0x7f) << (7*i);
            if (!(byte & 0x80)) return value;
        }
        throw std::runtime_error("varint overflow");
    }
};
// The escrowed ticket: CKeyEscrow_Ticket protobuf.
Bytes build_ticket(const Bytes& password, const std::string& device_name,
                   const std::string& device_model, const std::string& device_serial,
                   std::uint32_t timestamp, std::uint64_t identifier) {
    Bytes ticket;
    bytes_field(ticket, 1, password);
    field(ticket, 2, identifier);
    field(ticket, 4, timestamp);
    field(ticket, 5, 0); // k_EKeyEscrowUsageStreamingDevice
    string_field(ticket, 6, device_name);
    string_field(ticket, 7, device_model);
    string_field(ticket, 8, device_serial);
    return ticket;
}
} // namespace

Rng::Rng(std::uint64_t seed) : state(seed ? seed : 0x9e3779b97f4a7c15ull) {}
std::uint32_t Rng::next() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return static_cast<std::uint32_t>(state >> 32);
}
Bytes Rng::bytes(std::size_t count) {
    Bytes out;
    out.reserve(count);
    while (out.size() < count) {
        const auto word = next();
        for (unsigned i = 0; i < 4 && out.size() < count; ++i)
            out.push_back(static_cast<std::uint8_t>(word >> (8*i)));
    }
    return out;
}
std::string make_pin(Rng& rng) {
    // GenerateAuthorizationPin: random uint32 % 10000, redrawn while 0,
    // then CUtlString::Format("%4.4u").
    std::uint32_t value = rng.next() % 10000u;
    if (value == 0) value = 1;
    std::string pin = "0000";
    unsigned cursor = 4;
    while (value != 0 && cursor != 0) {
        pin[--cursor] = static_cast<char>('0' + value % 10);
        value /= 10;
    }
    return pin;
}
PairingMaterial make_pairing_material(Rng& rng) {
    PairingMaterial material;
    material.device_token = rng.bytes(16);
    material.ticket_password = rng.bytes(32);
    material.request_id = rng.next();
    return material;
}
static bool strip_escrow_payload(Bytes& payload, const Bytes& pin_bytes, Bytes& secret) {
    if (payload.size() < 6) return false;
    const auto crc = crc32(pin_bytes);
    Bytes trailer;
    for (unsigned i = 0; i < 4; ++i) trailer.push_back(static_cast<std::uint8_t>(crc >> (8*i)));
    if (!std::equal(trailer.begin(), trailer.end(), payload.end()-4)) return false;
    payload.resize(payload.size()-4);
    if (payload.size() < 2) return false;
    if (payload[payload.size()-1] != 0 || payload[payload.size()-2] != 0) return false;
    payload.resize(payload.size()-2);
    secret = std::move(payload);
    return true;
}
Bytes escrow_encrypt(const Bytes& secret, const std::string& pin) {
    const Bytes pin_bytes(pin.begin(), pin.end());
    const Bytes key = sha256(pin_bytes);
    Bytes payload = secret;
    payload.push_back(0);
    payload.push_back(0);
    const auto crc = crc32(pin_bytes);
    for (unsigned i = 0; i < 4; ++i) payload.push_back(static_cast<std::uint8_t>(crc >> (8*i)));
    return aes256_ecb_encrypt(payload, key);
}
bool escrow_decrypt(const Bytes& cipher, const std::string& pin, Bytes& secret) {
    const Bytes pin_bytes(pin.begin(), pin.end());
    const Bytes key = sha256(pin_bytes);
    Bytes payload;
    if (!aes256_ecb_decrypt(cipher, key, payload)) return false;
    return strip_escrow_payload(payload, pin_bytes, secret);
}
bool parse_escrow_mode(const std::string& text, EscrowMode& mode) {
    if (text == "ecb-ticket") { mode = EscrowMode::ecb_ticket; return true; }
    if (text == "ecb-password") { mode = EscrowMode::ecb_password; return true; }
    if (text == "ccrypto-ticket") { mode = EscrowMode::ccrypto_ticket; return true; }
    if (text == "ccrypto-password") { mode = EscrowMode::ccrypto_password; return true; }
    return false;
}
const char* escrow_mode_name(EscrowMode mode) {
    switch (mode) {
    case EscrowMode::ecb_ticket: return "ecb-ticket";
    case EscrowMode::ecb_password: return "ecb-password";
    case EscrowMode::ccrypto_ticket: return "ccrypto-ticket";
    case EscrowMode::ccrypto_password: return "ccrypto-password";
    }
    return "unknown";
}
Bytes escrow_encrypt_mode(const Bytes& ticket_password, const std::string& pin, EscrowMode mode) {
    const bool use_ticket = mode == EscrowMode::ecb_ticket || mode == EscrowMode::ccrypto_ticket;
    const bool use_ccrypto = mode == EscrowMode::ccrypto_ticket || mode == EscrowMode::ccrypto_password;
    Bytes secret;
    if (use_ticket) {
        secret = ticket_password;
    } else {
        const auto hex_password = hex(ticket_password);
        secret.assign(hex_password.begin(), hex_password.end());
    }
    const Bytes pin_bytes(pin.begin(), pin.end());
    const Bytes key = sha256(pin_bytes);
    Bytes payload = secret;
    payload.push_back(0);
    payload.push_back(0);
    const auto crc = crc32(pin_bytes);
    for (unsigned i = 0; i < 4; ++i) payload.push_back(static_cast<std::uint8_t>(crc >> (8*i)));
    return use_ccrypto ? steam_symmetric_encrypt(payload, key) : aes256_ecb_encrypt(payload, key);
}
bool escrow_decrypt_mode(const Bytes& cipher, const std::string& pin, EscrowMode mode, Bytes& secret) {
    const bool use_ccrypto = mode == EscrowMode::ccrypto_ticket || mode == EscrowMode::ccrypto_password;
    const Bytes pin_bytes(pin.begin(), pin.end());
    const Bytes key = sha256(pin_bytes);
    Bytes payload;
    const bool decrypted = use_ccrypto ? steam_symmetric_decrypt(cipher, key, payload)
                                       : aes256_ecb_decrypt(cipher, key, payload);
    if (!decrypted) return false;
    return strip_escrow_payload(payload, pin_bytes, secret);
}
Bytes encode_authorization_request(std::uint64_t client_id, std::uint64_t instance_id,
                                   std::uint32_t request_id, const Bytes& device_token,
                                   const std::string& device_name, const Bytes& encrypted_request,
                                   const Bytes& auth_key) {
    Bytes body;
    bytes_field(body, 1, device_token);
    string_field(body, 2, device_name);
    bytes_field(body, 3, encrypted_request);
    if (!auth_key.empty()) bytes_field(body, 4, auth_key);
    field(body, 5, request_id);
    return encode_packet(client_id, 3, instance_id, body);
}
bool decode_authorization_response(const Bytes& body, AuthorizationResponse& out, std::string& error) {
    error.clear();
    try {
        AuthorizationResponse result;
        Reader reader(body);
        while (!reader.done()) {
            const auto tag = reader.read_varint();
            const auto number = tag >> 3;
            const auto wire = tag & 7;
            switch (number) {
            case 1: {
                if (wire != 0) throw std::runtime_error("result must be varint");
                const auto value = reader.read_varint();
                if (value > 0xffffffffull) throw std::runtime_error("result overflow");
                result.result = static_cast<std::uint32_t>(value);
                break;
            }
            case 2:
                if (wire != 1) throw std::runtime_error("steamid must be fixed64");
                if (body.size() - reader.cursor < 8) throw std::runtime_error("truncated steamid");
                result.steamid = 0;
                for (unsigned i = 0; i < 8; ++i) result.steamid |= std::uint64_t(body[reader.cursor+i]) << (8*i);
                reader.cursor += 8;
                break;
            case 3:
            case 4: {
                if (wire != 2) throw std::runtime_error("expected length-delimited field");
                const auto length = reader.read_varint();
                if (length > body.size() - reader.cursor) throw std::runtime_error("truncated bytes field");
                Bytes value(body.begin()+reader.cursor, body.begin()+reader.cursor+length);
                reader.cursor += length;
                if (number == 3) result.auth_key = std::move(value);
                else result.device_token = std::move(value);
                break;
            }
            default:
                if (wire == 0) reader.read_varint();
                else if (wire == 2) { const auto length = reader.read_varint();
                    if (length > body.size() - reader.cursor) throw std::runtime_error("truncated field");
                    reader.cursor += length; }
                else if (wire == 1) reader.cursor += 8;
                else if (wire == 5) reader.cursor += 4;
                else throw std::runtime_error("unsupported wire type");
                break;
            }
        }
        out = std::move(result);
        return true;
    } catch (const std::runtime_error& e) { error = e.what(); return false; }
}
std::string authorization_result_name(std::uint32_t result) {
    switch (result) {
    case 0: return "success";
    case 1: return "denied";
    case 2: return "not-logged-in";
    case 3: return "offline";
    case 4: return "busy";
    case 5: return "in-progress";
    case 6: return "timed-out";
    case 7: return "failed";
    case 8: return "canceled";
    default: return "unknown";
    }
}
bool decode_authorization_confirmed(const Bytes& body, std::uint32_t& result, std::string& error) {
    error.clear();
    try {
        Reader reader(body);
        bool seen = false;
        while (!reader.done()) {
            const auto tag = reader.read_varint();
            const auto number = tag >> 3;
            const auto wire = tag & 7;
            if (number == 1 && wire == 0) {
                result = static_cast<std::uint32_t>(reader.read_varint());
                seen = true;
            } else if (wire == 0) reader.read_varint();
            else if (wire == 2) { const auto length = reader.read_varint();
                if (length > body.size() - reader.cursor) throw std::runtime_error("truncated field");
                reader.cursor += length; }
            else if (wire == 1) reader.cursor += 8;
            else if (wire == 5) reader.cursor += 4;
            else throw std::runtime_error("unsupported wire type");
        }
        return seen;
    } catch (const std::runtime_error& e) { error = e.what(); return false; }
}
bool decode_proof_request(const Bytes& body, ProofRequest& out, std::string& error) {
    error.clear();
    try {
        ProofRequest request;
        Reader reader(body);
        while (!reader.done()) {
            const auto tag = reader.read_varint();
            const auto number = tag >> 3;
            const auto wire = tag & 7;
            if (number == 1 && wire == 2) {
                const auto length = reader.read_varint();
                if (length > body.size() - reader.cursor) throw std::runtime_error("truncated challenge");
                request.challenge.assign(body.begin()+reader.cursor, body.begin()+reader.cursor+length);
                reader.cursor += length;
            } else if (number == 2 && wire == 0) {
                request.request_id = static_cast<std::uint32_t>(reader.read_varint());
            } else if (number == 3 && wire == 0) {
                request.update_secret = reader.read_varint() != 0;
            } else if (wire == 0) reader.read_varint();
            else if (wire == 2) { const auto length = reader.read_varint();
                if (length > body.size() - reader.cursor) throw std::runtime_error("truncated field");
                reader.cursor += length; }
            else if (wire == 1) reader.cursor += 8;
            else if (wire == 5) reader.cursor += 4;
            else throw std::runtime_error("unsupported wire type");
        }
        out = std::move(request);
        return true;
    } catch (const std::runtime_error& e) { error = e.what(); return false; }
}
// Exposed for the app: build the encrypted_request for the current hypothesis.
Bytes build_encrypted_request(const Bytes& ticket_password, const std::string& pin,
                              const std::string& device_name, const std::string& device_model,
                              const std::string& device_serial, std::uint32_t timestamp,
                              std::uint64_t identifier) {
    return build_encrypted_request_mode(ticket_password, pin, device_name, device_model,
                                        device_serial, timestamp, identifier, EscrowMode::ecb_ticket);
}
Bytes build_encrypted_request_mode(const Bytes& ticket_password, const std::string& pin,
                                   const std::string& device_name, const std::string& device_model,
                                   const std::string& device_serial, std::uint32_t timestamp,
                                   std::uint64_t identifier, EscrowMode mode) {
    const bool use_ticket = mode == EscrowMode::ecb_ticket || mode == EscrowMode::ccrypto_ticket;
    const bool use_ccrypto = mode == EscrowMode::ccrypto_ticket || mode == EscrowMode::ccrypto_password;
    const Bytes pin_bytes(pin.begin(), pin.end());
    const Bytes key = sha256(pin_bytes);
    Bytes payload;
    if (use_ticket) {
        payload = build_ticket(ticket_password, device_name, device_model, device_serial, timestamp, identifier);
    } else {
        const auto hex_password = hex(ticket_password);
        payload.assign(hex_password.begin(), hex_password.end());
    }
    payload.push_back(0);
    payload.push_back(0);
    const auto crc = crc32(pin_bytes);
    for (unsigned i = 0; i < 4; ++i) payload.push_back(static_cast<std::uint8_t>(crc >> (8*i)));
    return use_ccrypto ? steam_symmetric_encrypt(payload, key) : aes256_ecb_encrypt(payload, key);
}

const char* confirmed_rsa_modulus(int universe) {
    (void)universe; // only the public universe key is recovered so far
    return valve_universe1_public_key.modulus;
}
const char* confirmed_rsa_exponent(int universe) {
    (void)universe;
    return valve_universe1_public_key.exponent;
}
Bytes build_ticket_confirmed(const std::string& pin, std::uint64_t device_id,
                             const std::string& device_name, const std::string& device_model,
                             const std::string& device_serial) {
    // The client only sets password, identifier, device_name/model/serial;
    // timestamp and usage stay at their defaults and are not serialized.
    Bytes ticket;
    string_field(ticket, 1, pin);
    field(ticket, 2, device_id);
    string_field(ticket, 6, device_name);
    string_field(ticket, 7, device_model);
    string_field(ticket, 8, device_serial);
    return ticket;
}
Bytes build_device_token(std::uint64_t device_id, const Bytes& key) {
    if (key.size() != 32) return {};
    Bytes input(8, 0);
    for (unsigned i = 0; i < 8; ++i)
        input[i] = static_cast<std::uint8_t>(device_id >> (8 * i));
    return steam_symmetric_encrypt(input, key);
}
Bytes build_device_token_confirmed(std::uint64_t device_id, const std::string& serial) {
    return build_device_token(device_id, Bytes(serial.begin(), serial.end()));
}
Bytes wire_auth_key(const Bytes& secret) {
    if (secret.size() != 32) return {};
    const Bytes mask = sha256({});
    Bytes out(32, 0);
    for (std::size_t i = 0; i < 32; ++i) out[i] = secret[i] ^ mask[i];
    return out;
}
Bytes build_encrypted_request_confirmed(const std::string& pin, std::uint64_t device_id,
                                        const std::string& device_name,
                                        const std::string& device_model,
                                        const std::string& device_serial, std::uint64_t seed) {
    const Bytes ticket = build_ticket_confirmed(pin, device_id, device_name, device_model, device_serial);
    return rsa_pkcs1v15_encrypt(ticket, confirmed_rsa_modulus(), confirmed_rsa_exponent(), seed);
}

Bytes pairing_auth_key(const Bytes& client_public, const std::string& pin) {
    if (client_public.size() != 32) return {};
    const Bytes pin_bytes(pin.begin(), pin.end());
    const Bytes mask = sha256(pin_bytes);
    Bytes out(32, 0);
    for (std::size_t i = 0; i < 32; ++i) out[i] = client_public[i] ^ mask[i];
    return out;
}
Bytes pairing_persistent_key(const Bytes& shared) {
    if (shared.size() != 32) return {};
    return sha256(shared);
}
bool pairing_unmask_host_key(const Bytes& host_auth_key, const std::string& pin, Bytes& host_public) {
    if (host_auth_key.size() != 32) return false;
    const Bytes pin_bytes(pin.begin(), pin.end());
    const Bytes mask = sha256(pin_bytes);
    host_public.resize(32);
    for (std::size_t i = 0; i < 32; ++i) host_public[i] = host_auth_key[i] ^ mask[i];
    return true;
}
bool pairing_derive_shared_key(const Bytes& client_private, const std::string& pin,
                               const Bytes& host_auth_key, Bytes& shared) {
    Bytes host_public;
    if (!pairing_unmask_host_key(host_auth_key, pin, host_public)) return false;
    return x25519_scalarmult(client_private, host_public, shared);
}
bool pairing_confirm_shared_key(const Bytes& shared, std::uint64_t device_id,
                                const Bytes& host_device_token) {
    Bytes plain;
    if (shared.size() != 32) return false;
    if (!steam_symmetric_decrypt(host_device_token, shared, plain)) return false;
    if (plain.size() != 8) return false;
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t(plain[i]) << (8 * i);
    return value == device_id;
}
Bytes proof_response(const Bytes& challenge, const Bytes& persistent_key) {
    return steam_symmetric_encrypt(challenge, persistent_key);
}
Bytes encode_streaming_request(const StreamingRequest& request) {
    // Mirrors the official client packet (iPhone capture, type 5).
    Bytes body;
    field(body, 1, request.request_id);
    field(body, 2, static_cast<std::uint64_t>(request.maximum_resolution_x));
    field(body, 3, static_cast<std::uint64_t>(request.maximum_resolution_y));
    field(body, 4, static_cast<std::uint64_t>(request.audio_channel_count));
    string_field(body, 5, request.device_version);
    field(body, 6, request.stream_desktop ? 1 : 0); // false requests Steam shell/Big Picture
    bytes_field(body, 7, request.device_token);
    bytes_field(body, 8, {});           // pin (empty, set)
    field(body, 9, 1);                  // enable_video_streaming
    field(body, 10, 1);                 // enable_audio_streaming
    field(body, 11, 1);                 // enable_input_streaming
    field(body, 12, 0);                 // network_test
    field(body, 13, request.host_client_id);
    field(body, 14, 1);                 // k_EStreamTransportUDP
    field(body, 14, 4);                 // k_EStreamTransportSDR
    field(body, 15, 0);                 // restricted
    field(body, 16, 1);                 // form factor phone
    field(body, 17, request.gamepad_count);
    // ReservedGamepad { controller_type = 1, controller_subtype = 2 }.
    for (std::uint32_t i = 0; i < request.gamepad_count; ++i) {
        Bytes reserved;
        field(reserved, 1, request.gamepad_type);
        field(reserved, 2, request.gamepad_subtype);
        bytes_field(body, 18, reserved);
    }
    field(body, 19, 0);                 // gameid
    field(body, 20, request.stream_desktop ? 3 : 0); // Desktop or default Steam interface
    field(body, 21, 60); field(body, 22, 1);
    field(body, 23, 1);                 // display_hdr
    return body;
}
bool decode_streaming_response(const Bytes& body, StreamingResponse& out, std::string& error) {
    error.clear();
    try {
        StreamingResponse result;
        Reader reader(body);
        while (!reader.done()) {
            const auto tag = reader.read_varint();
            const auto number = tag >> 3;
            const auto wire = tag & 7;
            if (number == 4 && wire == 2) {
                const auto length = reader.read_varint();
                if (length > body.size() - reader.cursor) throw std::runtime_error("truncated session key");
                result.encrypted_session_key.assign(body.begin()+reader.cursor, body.begin()+reader.cursor+length);
                reader.cursor += length;
            } else if (wire == 0) {
                const auto value = reader.read_varint();
                if (number == 1) result.request_id = static_cast<std::uint32_t>(value);
                else if (number == 2) result.result = static_cast<std::uint32_t>(value);
                else if (number == 3) result.port = static_cast<std::uint32_t>(value);
                else if (number == 6) result.transport = static_cast<std::uint32_t>(value);
            } else if (wire == 2) { const auto length = reader.read_varint();
                if (length > body.size() - reader.cursor) throw std::runtime_error("truncated field");
                reader.cursor += length; }
            else if (wire == 1) reader.cursor += 8;
            else if (wire == 5) reader.cursor += 4;
            else throw std::runtime_error("unsupported wire type");
        }
        out = std::move(result);
        return true;
    } catch (const std::runtime_error& e) { error = e.what(); return false; }
}
std::string streaming_result_name(std::uint32_t result) {
    switch (result) {
    case 0: return "success";
    case 1: return "unauthorized";
    case 2: return "screen-locked";
    case 3: return "failed";
    case 4: return "busy";
    case 5: return "in-progress";
    case 6: return "canceled";
    case 7: return "drivers-not-installed";
    case 8: return "disabled";
    case 9: return "broadcasting-active";
    case 10: return "vr-active";
    case 11: return "pin-required";
    case 12: return "transport-unavailable";
    case 13: return "invisible";
    case 14: return "game-launch-failed";
    case 15: return "steamvr-not-installed";
    default: return "unknown";
    }
}
bool decode_streaming_progress(const Bytes& body, StreamingProgress& out, std::string& error) {
    error.clear();
    try {
        StreamingProgress result;
        Reader reader(body);
        while (!reader.done()) {
            const auto tag = reader.read_varint();
            const auto number = tag >> 3;
            const auto wire = tag & 7;
            if (wire == 0 && number == 1) result.request_id = static_cast<std::uint32_t>(reader.read_varint());
            else if (wire == 5 && number == 2) {
                if (body.size() - reader.cursor < 4) throw std::runtime_error("truncated progress");
                std::uint32_t bits = 0;
                for (unsigned i = 0; i < 4; ++i) bits |= std::uint32_t(body[reader.cursor+i]) << (8*i);
                reader.cursor += 4;
                float value = 0.0f;
                static_assert(sizeof(value) == sizeof(bits), "float size");
                std::memcpy(&value, &bits, sizeof(value));
                result.progress = value;
            }
            else if (wire == 0) reader.read_varint();
            else if (wire == 2) { const auto length = reader.read_varint();
                if (length > body.size() - reader.cursor) throw std::runtime_error("truncated field");
                reader.cursor += length; }
            else if (wire == 1) reader.cursor += 8;
            else throw std::runtime_error("unsupported wire type");
        }
        out = std::move(result);
        return true;
    } catch (const std::runtime_error& e) { error = e.what(); return false; }
}
Bytes encode_proof_response(std::uint32_t request_id, const Bytes& response, bool updated_secret) {
    Bytes body;
    bytes_field(body, 1, response);
    field(body, 2, request_id);
    field(body, 3, updated_secret ? 1 : 0);
    return body;
}
Bytes encode_streaming_cancel_request(std::uint32_t request_id) {
    Bytes body;
    field(body, 1, request_id);
    return body;
}
Bytes encode_authorization_confirmed(std::uint32_t result) {
    Bytes body;
    field(body, 1, result);
    return body;
}
} // namespace steamlink
