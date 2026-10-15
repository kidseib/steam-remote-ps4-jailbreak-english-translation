#pragma once
#include "steamlink/crypto.hpp"
#include <cstdint>
#include <string>

namespace steamlink {
// Small deterministic RNG; callers seed from real entropy when available.
struct Rng {
    std::uint64_t state = 0x9e3779b97f4a7c15ull;
    explicit Rng(std::uint64_t seed = 0x9e3779b97f4a7c15ull);
    std::uint32_t next();
    Bytes bytes(std::size_t count);
};
std::string make_pin(Rng& rng); // 4 digits "%4.4u"; the client redraws while it is 0000

// Best-effort pairing material. `auth_key`/`device_token` are persisted.
struct PairingMaterial {
    Bytes device_token;     // stable per device, 16 bytes
    Bytes ticket_password;  // random secret escrowed with the PIN
    std::uint32_t request_id = 0;
};
PairingMaterial make_pairing_material(Rng& rng);

// Key escrow hypothesis following SteamKit's KeyEscrow: AES-256-ECB with
// SHA256(pin) and a CRC32(pin) trailer. Used to build `encrypted_request`.
// This is an unverified hypothesis for the streaming-device pairing; the
// host response during real testing decides whether it must change.
Bytes escrow_encrypt(const Bytes& secret, const std::string& pin);
bool escrow_decrypt(const Bytes& cipher, const std::string& pin, Bytes& secret);

// Format variants selectable on the device without rebuilding:
//   ecb-ticket      escrow(serialized ticket) in raw AES-256-ECB (default)
//   ecb-password    escrow(hex(password) string) in raw AES-256-ECB
//   ccrypto-ticket  escrow(serialized ticket) in Steam CCrypto IV||CBC format
//   ccrypto-password escrow(hex(password) string) in the CCrypto format
enum class EscrowMode { ecb_ticket, ecb_password, ccrypto_ticket, ccrypto_password };
bool parse_escrow_mode(const std::string& text, EscrowMode& mode);
const char* escrow_mode_name(EscrowMode mode);
Bytes escrow_encrypt_mode(const Bytes& ticket_password, const std::string& pin, EscrowMode mode);
bool escrow_decrypt_mode(const Bytes& cipher, const std::string& pin, EscrowMode mode, Bytes& secret);

// CMsgRemoteDeviceAuthorizationRequest (broadcast msg type 3).
// auth_key (field 4) carries secret32 XOR SHA256("") for the recovered flow.
Bytes encode_authorization_request(std::uint64_t client_id, std::uint64_t instance_id,
                                   std::uint32_t request_id, const Bytes& device_token,
                                   const std::string& device_name, const Bytes& encrypted_request,
                                   const Bytes& auth_key = {});

struct AuthorizationResponse {
    std::uint32_t result = 0;
    std::uint64_t steamid = 0;
    Bytes auth_key;
    Bytes device_token;
};
bool decode_authorization_response(const Bytes& body, AuthorizationResponse& out, std::string& error);
std::string authorization_result_name(std::uint32_t result);

// CMsgRemoteDeviceAuthorizationConfirmed (type 14) only carries a result.
bool decode_authorization_confirmed(const Bytes& body, std::uint32_t& result, std::string& error);

// CMsgRemoteDeviceProofRequest (type 7): we cannot answer yet; decode for logs.
struct ProofRequest {
    Bytes challenge;
    std::uint32_t request_id = 0;
    bool update_secret = false;
};
bool decode_proof_request(const Bytes& body, ProofRequest& out, std::string& error);

// Current hypothesis: encrypted_request = escrow_encrypt(serialize(CKeyEscrow_Ticket), pin),
// where the ticket carries a random password, usage=StreamingDevice and device identity.
Bytes build_encrypted_request(const Bytes& ticket_password, const std::string& pin,
                              const std::string& device_name, const std::string& device_model,
                              const std::string& device_serial, std::uint32_t timestamp,
                              std::uint64_t identifier);
// Mode-aware variant used by the on-device switch.
Bytes build_encrypted_request_mode(const Bytes& ticket_password, const std::string& pin,
                                   const std::string& device_name, const std::string& device_model,
                                   const std::string& device_serial, std::uint32_t timestamp,
                                   std::uint64_t identifier, EscrowMode mode);

// --- Confirmed streaming-device pairing (recovered from SteamLink.apkm) ---
// The PIN travels as ticket.password; the whole ticket is RSA-2048 PKCS#1 v1.5
// encrypted under Valve's per-universe public key. Verified end to end against
// a real Steam host: result=5 (in-progress) until the PIN is typed, then 0.
Bytes build_ticket_confirmed(const std::string& pin, std::uint64_t device_id,
                             const std::string& device_name, const std::string& device_model,
                             const std::string& device_serial);
// CCrypto(AES-256, key=serial) of the big-endian device id; 32 bytes.
Bytes build_device_token_confirmed(std::uint64_t device_id, const std::string& serial);
// Same construction with an explicit 32-byte key; after pairing the client
// uses the persistent client key (BGetDeviceToken reads CServerManager+0x218).
Bytes build_device_token(std::uint64_t device_id, const Bytes& key);
// The wire auth_key: 32-byte client secret XOR SHA256("").
Bytes wire_auth_key(const Bytes& secret);
Bytes build_encrypted_request_confirmed(const std::string& pin, std::uint64_t device_id,
                                        const std::string& device_name,
                                        const std::string& device_model,
                                        const std::string& device_serial, std::uint64_t seed);
// Confirmed key for a given Steam universe (defaults to 1 = public).
const char* confirmed_rsa_modulus(int universe = 1);
const char* confirmed_rsa_exponent(int universe = 1);

// --- Key exchange and session messages (confirmed from the client) ---
// BHandleKeyExchangeAuthorization: host auth_key is masked with SHA256(pin),
// the recovered point is run through X25519 (curve25519_donna) with the
// private key generated at pairing start, and the shared secret is confirmed
// by SymmetricDecrypt(response.device_token, key=shared) == device_id.
Bytes pairing_auth_key(const Bytes& client_public, const std::string& pin);
bool pairing_unmask_host_key(const Bytes& host_auth_key, const std::string& pin, Bytes& host_public);
bool pairing_derive_shared_key(const Bytes& client_private, const std::string& pin,
                               const Bytes& host_auth_key, Bytes& shared);
// The host stores/accepts SHA256(shared) as the persistent client key
// (verified against localconfig.vdf on a real pairing).
Bytes pairing_persistent_key(const Bytes& shared);
bool pairing_confirm_shared_key(const Bytes& shared, std::uint64_t device_id,
                                const Bytes& host_device_token);
// HandleStreamingProofRequest: response = SymEnc(challenge, key=persistent).
Bytes proof_response(const Bytes& challenge, const Bytes& persistent_key);
// CMsgRemoteDeviceAuthorizationConfirmed body (type 14): field 1 = result.
Bytes encode_authorization_confirmed(std::uint32_t result);

// CMsgRemoteDeviceStreamingRequest (type 5), built like SendStartStreamingRequest:
// request_id, resolutions, audio channels, device_version, per-device token,
// streaming enabled flags, host_client_id (the HOST's broadcast id, field 13),
// UDP+SDR transports, phone form factor — mirrors the official client.
// The request also reserves the local controller slots (gamepad_count +
// one ReservedGamepad each): the host only creates gamepads for reserved
// slots, and the legacy XInput-style events (control 60/61) drive them.
struct StreamingRequest {
    std::uint32_t request_id = 0;
    std::uint64_t host_client_id = 0;
    std::int32_t maximum_resolution_x = 2532;
    std::int32_t maximum_resolution_y = 1170;
    std::int32_t audio_channel_count = 2;
    std::string device_version;
    Bytes device_token;
    bool stream_desktop = false;
    // Diagnostic only: the legacy XInput-style path (control 60/61) needs
    // gamepad slots reserved here, but the current Steam host rejects the
    // legacy messages in the Streaming state ("unexpected packet ... in state
    // Streaming"), so the client announces its pad through Remote HID (106)
    // and leaves this at zero.
    std::uint32_t gamepad_count = 0;
    std::uint32_t gamepad_type = 2;
    std::uint32_t gamepad_subtype = 0;
};
Bytes encode_streaming_request(const StreamingRequest& request);

struct StreamingResponse {
    std::uint32_t request_id = 0;
    std::uint32_t result = 0;
    std::uint32_t port = 0;
    Bytes encrypted_session_key;
    std::uint32_t transport = 0;
};
bool decode_streaming_response(const Bytes& body, StreamingResponse& out, std::string& error);
std::string streaming_result_name(std::uint32_t result);
struct StreamingProgress {
    std::uint32_t request_id = 0;
    float progress = 0.0f;
};
bool decode_streaming_progress(const Bytes& body, StreamingProgress& out, std::string& error);
Bytes encode_proof_response(std::uint32_t request_id, const Bytes& response, bool updated_secret);
Bytes encode_streaming_cancel_request(std::uint32_t request_id);
} // namespace steamlink
