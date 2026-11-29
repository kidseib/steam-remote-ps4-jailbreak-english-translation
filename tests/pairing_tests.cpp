#include "steamlink/pairing.hpp"
#include "steamlink/discovery.hpp"
#include "steamlink/x25519.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>

using steamlink::Bytes;
static void check(bool condition, const char* message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; std::exit(1); }
}
int main() {
    // PIN format and determinism.
    steamlink::Rng rng(42);
    const auto pin = steamlink::make_pin(rng);
    check(pin.size() == 4, "pin length");
    for (const char c : pin)
        check(c >= '0' && c <= '9', "pin is four digits");
    steamlink::Rng same_seed(42);
    check(steamlink::make_pin(same_seed) == pin, "pin deterministic for same seed");
    bool pin_varies = false;
    for (std::uint64_t seed = 43; seed < 64 && !pin_varies; ++seed) {
        steamlink::Rng candidate(seed);
        if (steamlink::make_pin(candidate) != pin) pin_varies = true;
    }
    check(pin_varies, "pin varies across seeds");
    // Key escrow round trip and failure modes.
    const Bytes secret{'s','e','c','r','e','t','-','3','2','-','b','y','t','e','s'};
    const auto cipher = steamlink::escrow_encrypt(secret, pin);
    check(!cipher.empty() && cipher.size() % 16 == 0, "escrow padded ciphertext");
    Bytes recovered;
    check(steamlink::escrow_decrypt(cipher, pin, recovered) && recovered == secret, "escrow round trip");
    check(!steamlink::escrow_decrypt(cipher, "ZZZZ", recovered), "wrong pin rejected");
    Bytes tampered = cipher; tampered[2] ^= 0x80;
    check(!steamlink::escrow_decrypt(tampered, pin, recovered), "corrupted ciphertext rejected");
    check(!steamlink::escrow_decrypt(Bytes(13, 0), pin, recovered), "unaligned input rejected");
    // Escrow format variants selected on the device.
    steamlink::EscrowMode mode;
    check(steamlink::parse_escrow_mode("ecb-ticket", mode) && mode == steamlink::EscrowMode::ecb_ticket, "mode ecb-ticket");
    check(steamlink::parse_escrow_mode("ecb-password", mode) && mode == steamlink::EscrowMode::ecb_password, "mode ecb-password");
    check(steamlink::parse_escrow_mode("ccrypto-ticket", mode) && mode == steamlink::EscrowMode::ccrypto_ticket, "mode ccrypto-ticket");
    check(steamlink::parse_escrow_mode("ccrypto-password", mode) && mode == steamlink::EscrowMode::ccrypto_password, "mode ccrypto-password");
    check(!steamlink::parse_escrow_mode("nope", mode), "mode invalid rejected");
    const steamlink::Bytes ticket_password{'a','b','c','d'};
    for (const auto candidate : {steamlink::EscrowMode::ecb_ticket, steamlink::EscrowMode::ecb_password,
                                 steamlink::EscrowMode::ccrypto_ticket, steamlink::EscrowMode::ccrypto_password}) {
        const auto cipher_mode = steamlink::escrow_encrypt_mode(ticket_password, pin, candidate);
        check(!cipher_mode.empty(), "variant cipher non-empty");
        steamlink::Bytes recovered_mode;
        check(steamlink::escrow_decrypt_mode(cipher_mode, pin, candidate, recovered_mode), "variant round trip");
        const bool password_variant = candidate == steamlink::EscrowMode::ecb_password ||
                                      candidate == steamlink::EscrowMode::ccrypto_password;
        if (password_variant) {
            const auto hex_password = steamlink::hex(ticket_password);
            check(recovered_mode == steamlink::Bytes(hex_password.begin(), hex_password.end()),
                "password variant recovers hex password");
        } else {
            check(recovered_mode == ticket_password, "ticket variant recovers password bytes");
        }
        check(!steamlink::escrow_decrypt_mode(cipher_mode, "0000", candidate, recovered_mode), "variant wrong pin rejected");
    }
    // CCrypto wire format places a 16-byte encrypted IV before the CBC body.
    const auto ccrypto = steamlink::escrow_encrypt_mode(ticket_password, pin, steamlink::EscrowMode::ccrypto_ticket);
    const auto ecb = steamlink::escrow_encrypt_mode(ticket_password, pin, steamlink::EscrowMode::ecb_ticket);
    check(ccrypto.size() > ecb.size(), "ccrypto variant carries the IV prefix");
    // Authorization request framing.
    steamlink::Rng material_rng(7);
    const auto material = steamlink::make_pairing_material(material_rng);
    check(material.device_token.size() == 16 && material.ticket_password.size() == 32, "material sizes");
    const auto encrypted_request = steamlink::build_encrypted_request(
        material.ticket_password, pin, "Steam Link PS4", "PS4 Slim", "aabbccddeeff", 1700000000, 9);
    const auto request = steamlink::encode_authorization_request(0x50530001, 77, material.request_id,
        material.device_token, "Steam Link PS4", encrypted_request);
    steamlink::Packet packet;
    std::string error;
    check(steamlink::decode_packet(request, packet, error), "request decodes");
    check(packet.header.client_id == 0x50530001 && packet.header.instance_id == 0, "request header identity (official headers omit instance)");
    check(packet.header.message_type == 3, "request message type is authorization");
    check(std::search(packet.body.begin(), packet.body.end(), material.device_token.begin(), material.device_token.end()) != packet.body.end(),
        "device token embedded");
    check(std::search(packet.body.begin(), packet.body.end(), encrypted_request.begin(), encrypted_request.end()) != packet.body.end(),
        "encrypted request embedded");
    // Confirmed flow (recovered from SteamLink.apkm and verified against a
    // real host on 2026-10-14): golden ticket serialization.
    const std::string serial32 = "0123456789abcdef0123456789abcdef";
    const auto ticket = steamlink::build_ticket_confirmed("0421", 0x1122334455667788ull,
        "Steam Link PS4", "PS4 Slim", serial32);
    check(steamlink::hex(ticket) ==
        "0a04303432311088ef99abc5e88c9111"
        "320e537465616d204c696e6b20505334"
        "3a0850533420536c696d"
        "42203031323334353637383961626364656630313233343536373839616263646566",
        "golden confirmed ticket");
    // device_token = CCrypto(device_id_le8, key=serial32) and decrypts back.
    const auto confirmed_token = steamlink::build_device_token_confirmed(0x1122334455667788ull, serial32);
    check(confirmed_token.size() == 32, "confirmed device token size");
    Bytes token_plain;
    check(steamlink::steam_symmetric_decrypt(confirmed_token,
            steamlink::Bytes(serial32.begin(), serial32.end()), token_plain), "confirmed device token decrypts");
    check(token_plain == steamlink::Bytes({0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11}),
        "confirmed device token payload is little-endian device id");
    check(steamlink::build_device_token_confirmed(7, "short").empty(), "non-32-char serial rejected");
    // auth_key = secret XOR SHA256("").
    steamlink::Bytes client_secret(32);
    for (unsigned i = 0; i < 32; ++i) client_secret[i] = static_cast<std::uint8_t>(i);
    const auto mask = steamlink::sha256({});
    const auto wire_key = steamlink::wire_auth_key(client_secret);
    check(wire_key.size() == 32, "wire auth key size");
    bool auth_key_ok = true;
    for (unsigned i = 0; i < 32; ++i)
        if (wire_key[i] != (client_secret[i] ^ mask[i])) auth_key_ok = false;
    check(auth_key_ok, "wire auth key is secret xor sha256-empty");
    check(steamlink::wire_auth_key(steamlink::Bytes(31, 0)).empty(), "non-32-byte secret rejected");
    // The confirmed encrypted_request is a 256-byte RSA block.
    const auto confirmed_encrypted = steamlink::build_encrypted_request_confirmed(
        "0421", 0x1122334455667788ull, "Steam Link PS4", "PS4 Slim", serial32, 99);
    check(confirmed_encrypted.size() == 256, "confirmed encrypted request is 2048-bit");
    check(confirmed_encrypted != ticket, "encrypted request differs from ticket");
    // The request carries auth_key in field 4 and request_id in field 5.
    const auto confirmed_packet = steamlink::encode_authorization_request(
        0x50530001, 77, 7, confirmed_token, "Steam Link PS4", confirmed_encrypted, wire_key);
    steamlink::Packet confirmed_decoded;
    check(steamlink::decode_packet(confirmed_packet, confirmed_decoded, error), "confirmed request decodes");
    check(std::search(confirmed_decoded.body.begin(), confirmed_decoded.body.end(),
            wire_key.begin(), wire_key.end()) != confirmed_decoded.body.end(), "auth key embedded");
    check(std::search(confirmed_decoded.body.begin(), confirmed_decoded.body.end(),
            confirmed_token.begin(), confirmed_token.end()) != confirmed_decoded.body.end(),
        "confirmed device token embedded");
    // Authorization response fixture, written from the documented fields.
    Bytes body;
    body.push_back(0x08); body.push_back(0x00);                       // result = success
    body.push_back(0x11);                                              // steamid fixed64
    for (unsigned i = 0; i < 8; ++i) body.push_back(static_cast<std::uint8_t>(i + 1));
    body.push_back(0x1a); body.push_back(0x04); body.push_back(1); body.push_back(2); body.push_back(3); body.push_back(4);
    body.push_back(0x22); body.push_back(0x02); body.push_back(9); body.push_back(8);
    steamlink::AuthorizationResponse response;
    check(steamlink::decode_authorization_response(body, response, error), "response decodes");
    check(response.result == 0 && response.steamid == 0x0807060504030201ull, "response result and steamid");
    check(response.auth_key.size() == 4 && response.auth_key[3] == 4, "response auth_key");
    check(response.device_token.size() == 2 && response.device_token[0] == 9, "response device_token");
    check(steamlink::authorization_result_name(0) == "success", "result name success");
    check(steamlink::authorization_result_name(5) == "in-progress", "result name in-progress");
    check(steamlink::authorization_result_name(99) == "unknown", "result name unknown");
    for (std::size_t length = 0; length < body.size(); ++length) {
        steamlink::Bytes truncated(body.begin(), body.begin()+length);
        steamlink::AuthorizationResponse candidate;
        candidate.steamid = 1234;
        std::string trunc_error;
        const bool ok = steamlink::decode_authorization_response(truncated, candidate, trunc_error);
        if (!ok) check(candidate.steamid == 1234, "failed decode leaves output unchanged");
    }
    steamlink::AuthorizationResponse preserved;
    preserved.result = 42;
    check(!steamlink::decode_authorization_response(Bytes{0x11, 0x01}, preserved, error) && preserved.result == 42,
        "truncated fixed64 rejected without mutating output");
    std::uint32_t confirmed = 0;
    check(steamlink::decode_authorization_confirmed(Bytes{0x08, 0x05}, confirmed, error) && confirmed == 5,
        "confirmed result decodes");
    check(!steamlink::decode_authorization_confirmed(Bytes{0x0a, 0x01, 0x00}, confirmed, error),
        "confirmed requires the result field");
    steamlink::ProofRequest proof;
    check(steamlink::decode_proof_request(Bytes{0x0a, 0x03, 0xaa, 0xbb, 0xcc, 0x10, 0x07, 0x18, 0x01}, proof, error), "proof request decodes");
    check(proof.challenge.size() == 3 && proof.challenge[0] == 0xaa && proof.request_id == 7 && proof.update_secret,
        "proof fields");
    check(!steamlink::decode_proof_request(Bytes{0x0a, 0xff}, proof, error), "truncated proof rejected");
    // Confirmed key exchange: X25519 with the pin-masked host key; the
    // persistent client key is SHA256(shared) and the host confirms it by
    // encrypting the device id with it.
    const std::string pair_pin = "8157";
    const auto client_private = steamlink::Bytes(32, 0x11);
    steamlink::Bytes client_public;
    check(steamlink::x25519_base(client_private, client_public), "client keypair");
    const auto auth_wire = steamlink::pairing_auth_key(client_public, pair_pin);
    check(auth_wire.size() == 32, "auth wire size");
    const auto auth_mask = steamlink::sha256(steamlink::Bytes(pair_pin.begin(), pair_pin.end()));
    check(auth_wire[0] == (client_public[0] ^ auth_mask[0]), "auth wire is xor sha256-pin");
    const auto host_private = steamlink::Bytes(32, 0x77);
    steamlink::Bytes host_public;
    check(steamlink::x25519_base(host_private, host_public), "host keypair");
    const auto pin_mask = steamlink::sha256(steamlink::Bytes(pair_pin.begin(), pair_pin.end()));
    steamlink::Bytes host_auth_wire(32);
    for (unsigned i = 0; i < 32; ++i) host_auth_wire[i] = host_public[i] ^ pin_mask[i];
    steamlink::Bytes shared;
    check(steamlink::pairing_derive_shared_key(client_private, pair_pin, host_auth_wire, shared),
        "shared key derives");
    steamlink::Bytes expected_shared;
    check(steamlink::x25519_scalarmult(client_private, host_public, expected_shared) && shared == expected_shared,
        "shared key matches direct ecdh");
    check(!steamlink::pairing_derive_shared_key(client_private, "0000", host_auth_wire, shared) ||
        shared != expected_shared, "wrong pin breaks the shared key");
    check(steamlink::pairing_derive_shared_key(client_private, pair_pin, host_auth_wire, shared), "recompute shared");
    const std::uint64_t device_id = 0x1122334455667788ull;
    steamlink::Bytes id_plain(8);
    for (unsigned i = 0; i < 8; ++i) id_plain[i] = static_cast<std::uint8_t>(device_id >> (8 * i));
    const auto persistent = steamlink::pairing_persistent_key(shared);
    check(persistent.size() == 32 && persistent == steamlink::sha256(shared), "persistent is sha256(shared)");
    const auto host_confirm = steamlink::steam_symmetric_encrypt(id_plain, persistent);
    check(host_confirm.size() == 32, "host confirmation size");
    check(steamlink::pairing_confirm_shared_key(persistent, device_id, host_confirm), "host confirmation verifies");
    check(!steamlink::pairing_confirm_shared_key(persistent, device_id + 1, host_confirm), "wrong device id rejected");
    check(steamlink::hex(steamlink::encode_authorization_confirmed(0)) == "0800", "confirmed body");
    // Streaming proof: response = SymEnc(challenge, persistent key).
    steamlink::Bytes challenge;
    check(steamlink::from_hex("00112233445566778899aabbccddeeff", challenge), "challenge hex");
    const auto proof_reply = steamlink::proof_response(challenge, persistent);
    check(proof_reply.size() == 48, "proof response size");
    steamlink::Bytes proof_plain;
    check(steamlink::steam_symmetric_decrypt(proof_reply, persistent, proof_plain) && proof_plain == challenge,
        "proof response round trip");
    // Streaming request/response messages.
    steamlink::StreamingRequest streaming;
    streaming.request_id = 7;
    streaming.host_client_id = 0x50530001;
    streaming.device_version = "SteamLink PS4 0.12";
    streaming.device_token = steamlink::Bytes(32, 0x33);
    const auto streaming_body = steamlink::encode_streaming_request(streaming);
    check(std::search(streaming_body.begin(), streaming_body.end(), streaming.device_token.begin(),
            streaming.device_token.end()) != streaming_body.end(), "streaming token embedded");
    const auto version = steamlink::Bytes(streaming.device_version.begin(), streaming.device_version.end());
    check(std::search(streaming_body.begin(), streaming_body.end(), version.begin(), version.end()) != streaming_body.end(),
        "device version embedded");
    auto desktop = streaming;
    desktop.stream_desktop = true;
    const auto desktop_body = steamlink::encode_streaming_request(desktop);
    const steamlink::Bytes legacy_desktop_flag{0x30, 0x01};
    const steamlink::Bytes desktop_interface{0xa0, 0x01, 0x03};
    const steamlink::Bytes big_picture_interface{0xa0, 0x01, 0x02};
    check(std::search(desktop_body.begin(), desktop_body.end(), legacy_desktop_flag.begin(), legacy_desktop_flag.end()) ==
        desktop_body.end(), "desktop startup omits the legacy stream_desktop flag");
    check(std::search(desktop_body.begin(), desktop_body.end(), desktop_interface.begin(), desktop_interface.end()) !=
        desktop_body.end(), "desktop startup specifies the Desktop interface");
    check(std::search(streaming_body.begin(), streaming_body.end(), big_picture_interface.begin(), big_picture_interface.end()) !=
        streaming_body.end(), "Big Picture startup specifies the Big Picture interface");
    // The request reserves gamepad slots only for the diagnostic legacy path
    // (gamepad_count=1 + ReservedGamepad{controller_type=2}); the default
    // Remote HID path must not reserve anything.
    {
        const steamlink::Bytes count_one{0x88, 0x01, 0x01};
        const steamlink::Bytes reserved{0x92, 0x01, 0x04, 0x08, 0x02, 0x10, 0x00};
        check(std::search(streaming_body.begin(), streaming_body.end(), count_one.begin(), count_one.end()) == streaming_body.end(),
            "default streaming request reserves no gamepad");
        check(std::search(streaming_body.begin(), streaming_body.end(), reserved.begin(), reserved.end()) == streaming_body.end(),
            "default streaming request carries no gamepad descriptor");
        steamlink::StreamingRequest legacy = streaming;
        legacy.gamepad_count = 1;
        const auto legacy_body = steamlink::encode_streaming_request(legacy);
        check(std::search(legacy_body.begin(), legacy_body.end(), count_one.begin(), count_one.end()) != legacy_body.end(),
            "legacy request reserves one gamepad");
        check(std::search(legacy_body.begin(), legacy_body.end(), reserved.begin(), reserved.end()) != legacy_body.end(),
            "legacy request carries the reserved gamepad descriptor");
    }
    // Response fixture: request_id=7, result=0, port=27031, key[2], transport=1.
    steamlink::Bytes stream_body;
    stream_body.push_back(0x08); stream_body.push_back(0x07);
    stream_body.push_back(0x10); stream_body.push_back(0x00);
    stream_body.push_back(0x18); stream_body.push_back(0x97); stream_body.push_back(0xd3); stream_body.push_back(0x01);
    stream_body.push_back(0x22); stream_body.push_back(0x02); stream_body.push_back(0xaa); stream_body.push_back(0xbb);
    stream_body.push_back(0x30); stream_body.push_back(0x01);
    steamlink::StreamingResponse stream_response;
    check(steamlink::decode_streaming_response(stream_body, stream_response, error), "streaming response decodes");
    check(stream_response.request_id == 7 && stream_response.result == 0 && stream_response.port == 27031 &&
        stream_response.encrypted_session_key.size() == 2 && stream_response.transport == 1,
        "streaming response fields");
    check(steamlink::streaming_result_name(0) == "success" &&
        steamlink::streaming_result_name(11) == "pin-required", "streaming result names");
    steamlink::StreamingProgress progress;
    steamlink::Bytes progress_body{0x08, 0x07, 0x15, 0x00, 0x00, 0x80, 0x3f};
    check(steamlink::decode_streaming_progress(progress_body, progress, error) &&
        progress.request_id == 7 && progress.progress == 1.0f, "streaming progress decodes");
    const auto proof_body = steamlink::encode_proof_response(7, proof_reply, true);
    check(proof_body.size() > proof_reply.size(), "proof response body carries fields");
    std::cout << "PASS: PIN, escrow, RSA ticket, key exchange, proof and streaming messages\n";
}
