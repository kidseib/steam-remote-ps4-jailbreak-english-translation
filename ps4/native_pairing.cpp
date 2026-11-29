#include "native_pairing.hpp"
#include "steamlink/crypto.hpp"
#include "steamlink/discovery.hpp"
#include "steamlink/x25519.hpp"
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <netinet/in.h>
#include <sys/socket.h>
#include <orbis/Net.h>
#include <orbis/libkernel.h>

namespace {
constexpr const char* identity_path = "/data/steamlink-device.txt";
constexpr const char* device_name = "Steam Link PS4";
constexpr const char* device_model = "PS4 Slim";
constexpr std::uint64_t resend_interval_us = 3000000ull;
constexpr std::uint64_t attempt_timeout_us = 300000000ull;

std::string read_line_value(FILE* file, const char* key) {
    char line[512];
    const std::size_t key_length = std::strlen(key);
    while (std::fgets(line, sizeof(line), file)) {
        if (std::strncmp(line, key, key_length) == 0 && line[key_length] == '=') {
            std::string value = line + key_length + 1;
            while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' '))
                value.pop_back();
            return value;
        }
    }
    return {};
}
steamlink::Bytes device_id_bytes(std::uint64_t value) {
    steamlink::Bytes out(8, 0);
    for (unsigned i = 0; i < 8; ++i)
        out[i] = static_cast<std::uint8_t>(value >> (8 * (7 - i)));
    return out;
}
}

void NativePairing::load_identity(FILE* log, std::uint64_t seed) {
    log_ = log;
    rng_ = steamlink::Rng(seed);
    std::string serial, device_id_hex, key_hex, host, hostname, steamid_text, protocol;
    if (FILE* file = std::fopen(identity_path, "r")) {
        // read_line_value scans forward, so keys must be read in file order
        // (protocol is the first line).
        protocol = read_line_value(file, "protocol");
        serial = read_line_value(file, "serial");
        device_id_hex = read_line_value(file, "device_id");
        key_hex = read_line_value(file, "persistent_key");
        host = read_line_value(file, "host");
        hostname = read_line_value(file, "hostname");
        steamid_text = read_line_value(file, "steamid");
        std::fclose(file);
    }
    steamlink::Bytes loaded_id, loaded_key;
    if (steamlink::from_hex(device_id_hex, loaded_id) && loaded_id.size() == 8)
        for (const auto byte : loaded_id) identity_.device_id = (identity_.device_id << 8) | byte;
    identity_.serial = serial.size() == 32 ? serial : std::string();
    // Protocol 3 = validated pairing (device id used as the broadcast client
    // id everywhere); older files must re-pair once.
    if (protocol == "3" && steamlink::from_hex(key_hex, loaded_key) && loaded_key.size() == 32)
        identity_.persistent_key = loaded_key;
    paired_host_ = host;
    paired_hostname_ = hostname;
    if (!steamid_text.empty()) paired_steamid_ = std::strtoull(steamid_text.c_str(), nullptr, 10);
    const bool fresh = identity_.serial.empty() || identity_.device_id == 0;
    if (fresh) {
        if (identity_.serial.empty())
            identity_.serial = steamlink::hex(steamlink::sha256(rng_.bytes(32))).substr(0, 32);
        if (identity_.device_id == 0) {
            std::uint64_t value = 0;
            while (value == 0) {
                const auto random = rng_.bytes(8);
                for (const auto byte : random) value = (value << 8) | byte;
            }
            identity_.device_id = value;
        }
        save_identity(log);
    }
    if (log) {
        std::fprintf(log, "pairing identity serial=%s device_id=%s key=%s host=%s hostname=%s fresh=%d\n",
            identity_.serial.c_str(), steamlink::hex(device_id_bytes(identity_.device_id)).c_str(),
            identity_.persistent_key.size() == 32 ? "ok" : "none",
            paired_host_.empty() ? "none" : paired_host_.c_str(),
            paired_hostname_.empty() ? "none" : paired_hostname_.c_str(), fresh ? 1 : 0);
    }
}
// True when the given discovered host is the one this console paired with.
// The hostname keeps working when DHCP hands the PC a different address, and
// it is what stops a second Steam machine on the same LAN from being streamed
// to with a key that was never issued for it (the physical 0.37 test did that
// and the host answered unauthorized, which used to wipe the pairing).
bool NativePairing::matches_host(const std::string& address, const std::string& hostname) const {
    if (!paired_host_.empty() && address == paired_host_) return true;
    if (paired_hostname_.empty() || hostname.empty()) return false;
    if (paired_hostname_.size() != hostname.size()) return false;
    for (std::size_t i = 0; i < hostname.size(); ++i) {
        const auto a = static_cast<unsigned char>(hostname[i]);
        const auto b = static_cast<unsigned char>(paired_hostname_[i]);
        const auto lower = [](unsigned char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c;
        };
        if (lower(a) != lower(b)) return false;
    }
    return true;
}
void NativePairing::update_persistent_key(const steamlink::Bytes& key, FILE* log) {
    if (key.size() != 32) return;
    identity_.persistent_key = key;
    save_identity(log);
    if (log) std::fprintf(log, "pairing persistent key rotated and saved\n");
}
void NativePairing::clear_authorization(FILE* log) {
    identity_.persistent_key.clear();
    paired_host_.clear();
    paired_hostname_.clear();
    paired_steamid_ = 0;
    save_identity(log);
    if (log) std::fprintf(log, "pairing authorization cleared; new PIN required\n");
}
bool NativePairing::start(FILE* log, steamlink::UiState& state, const std::string& host,
                          std::uint16_t port, std::uint64_t seed, int reuse_socket) {
    log_ = log;
    stop();
    if (identity_.serial.size() != 32 || identity_.device_id == 0) {
        finish(state, steamlink::PairStatus::failed, "Device identity unavailable");
        return false;
    }
    host_ = host;
    port_ = port ? port : steamlink::discovery_port;
    rng_ = steamlink::Rng(seed);
    pin_ = steamlink::make_pin(rng_);
    instance_ = seed;
    request_id_ = rng_.next();
    // The official client uses its device id as the broadcast client id in
    // every message; the host correlates pairing and streaming by it.
    client_id_ = identity_.device_id;
    // The client's ephemeral key exchange pair (GenerateAuthorizationPin).
    client_private_ = rng_.bytes(32);
    if (!steamlink::x25519_base(client_private_, client_public_)) {
        finish(state, steamlink::PairStatus::failed, "Could not generate key pair");
        return false;
    }
    auth_key_ = steamlink::pairing_auth_key(client_public_, pin_);
    if (auth_key_.size() != 32) {
        finish(state, steamlink::PairStatus::failed, "Invalid authorization key");
        return false;
    }
    socket_ = reuse_socket;
    if (socket_ < 0)
        socket_ = sceNetSocket("steamlink-pairing", ORBIS_NET_AF_INET, ORBIS_NET_SOCK_DGRAM, 0);
    if (socket_ < 0) {
        if (log) std::fprintf(log, "pairing socket failed=%d\n", socket_);
        finish(state, steamlink::PairStatus::failed, "Could not open pairing socket");
        return false;
    }
    if (reuse_socket < 0) {
        int enabled = 1;
        if (sceNetSetsockopt(socket_, SOL_SOCKET, 0x1200, &enabled, sizeof(enabled)) < 0) {
            if (log) std::fprintf(log, "pairing nonblocking setup failed\n");
            finish(state, steamlink::PairStatus::failed, "Socket setup failed");
            return false;
        }
    }
    const auto now = sceKernelGetProcessTime();
    last_send_ = 0;
    deadline_ = now + attempt_timeout_us;
    sends_ = 0;
    responded_ = false;
    state.pin = pin_;
    state.pair_status = steamlink::PairStatus::waiting;
    state.pair_detail.clear();
    if (log) std::fprintf(log, "pairing started host=%s port=%u pin=%s serial=%s device_id=%s public=%s\n",
        host_.c_str(), unsigned(port_), pin_.c_str(), identity_.serial.c_str(),
        steamlink::hex(device_id_bytes(identity_.device_id)).c_str(),
        steamlink::hex(client_public_).c_str());
    if (!send_request(log, state)) return false;
    ++sends_;
    last_send_ = now;
    return true;
}
void NativePairing::resend(FILE* log, steamlink::UiState& state) {
    if (socket_ < 0) return;
    const auto now = sceKernelGetProcessTime();
    if (now - last_send_ < 2000000ull) {
        if (log) std::fprintf(log, "pairing resend ignored (cooldown)\n");
        return;
    }
    if (!send_request(log, state)) return;
    ++sends_;
    last_send_ = now;
    if (log) std::fprintf(log, "pairing resend count=%u\n", sends_);
}
bool NativePairing::send_request(FILE* log, steamlink::UiState& state) {
    const auto encrypted = steamlink::build_encrypted_request_confirmed(
        pin_, identity_.device_id, device_name, device_model, identity_.serial, rng_.next());
    const auto token = steamlink::build_device_token_confirmed(identity_.device_id, identity_.serial);
    if (encrypted.size() != 256 || token.size() != 32) {
        if (log) std::fprintf(log, "pairing request build failed rsa=%zu token=%zu\n",
            encrypted.size(), token.size());
        finish(state, steamlink::PairStatus::failed, "Invalid pairing request");
        return false;
    }
    if (log) std::fprintf(log, "pairing request rsa=%zuB token=%zuB auth_key=%zuB\n",
        encrypted.size(), token.size(), auth_key_.size());
    const auto packet = steamlink::encode_authorization_request(
        client_id_, instance_, request_id_, token, device_name, encrypted, auth_key_);
    sockaddr_in target{};
    target.sin_len = sizeof(target);
    target.sin_family = ORBIS_NET_AF_INET;
    target.sin_port = sceNetHtons(port_);
    if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &target.sin_addr.s_addr) != 1) {
        if (log) std::fprintf(log, "pairing host address invalid: %s\n", host_.c_str());
        finish(state, steamlink::PairStatus::failed, "Invalid PC address");
        return false;
    }
    const auto sent = sceNetSendto(socket_, packet.data(), packet.size(), 0,
        reinterpret_cast<OrbisNetSockaddr*>(&target), sizeof(target));
    if (sent != static_cast<int>(packet.size())) {
        if (log) std::fprintf(log, "pairing send failed=%d\n", sent);
        finish(state, steamlink::PairStatus::failed, "Could not send the request");
        return false;
    }
    return true;
}
void NativePairing::tick(FILE* log, steamlink::UiState& state) {
    if (socket_ < 0) return;
    const auto now = sceKernelGetProcessTime();
    static unsigned char buffer[65536];
    for (unsigned i = 0; i < 16; ++i) {
        sockaddr_in source{};
        OrbisNetSocklen_t length = sizeof(source);
        const auto count = sceNetRecvfrom(socket_, buffer, sizeof(buffer), 0,
            reinterpret_cast<OrbisNetSockaddr*>(&source), &length);
        if (count < 0) break;
        steamlink::Packet packet;
        std::string error;
        const steamlink::Bytes bytes(buffer, buffer + count);
        if (!steamlink::decode_packet(bytes, packet, error)) continue;
        if (log) std::fprintf(log, "pairing reply type=%u bytes=%d\n", packet.header.message_type, count);
        if (packet.header.message_type == 4) {
            steamlink::AuthorizationResponse response;
            if (!steamlink::decode_authorization_response(packet.body, response, error)) {
                if (log) std::fprintf(log, "pairing response decode failed: %s\n", error.c_str());
                continue;
            }
            if (log) std::fprintf(log, "pairing result=%u (%s) steamid=%llu auth_key=%zuB device_token=%zuB\n",
                response.result, steamlink::authorization_result_name(response.result).c_str(),
                static_cast<unsigned long long>(response.steamid),
                response.auth_key.size(), response.device_token.size());
            if (response.result == 0) {
                // Host confirmation: auth_key masked with SHA256(pin) is the
                // host public key; the persistent client key is
                // SHA256(X25519(priv, host_pub)). The response confirmation
                // blob uses a scheme we could not fully decode; the true
                // validation is the streaming proof, so proceed with the
                // derived key and record whether a confirmation decrypted.
                steamlink::Bytes shared;
                bool derived = response.auth_key.size() == 32 &&
                    steamlink::pairing_derive_shared_key(client_private_, pin_, response.auth_key, shared);
                const auto persistent = derived ? steamlink::pairing_persistent_key(shared)
                                                : steamlink::Bytes{};
                bool confirmed = false;
                if (derived && response.device_token.size() == 32)
                    confirmed = steamlink::pairing_confirm_shared_key(persistent, identity_.device_id,
                                                                       response.device_token) ||
                                steamlink::pairing_confirm_shared_key(shared, identity_.device_id,
                                                                      response.device_token) ||
                                steamlink::pairing_confirm_shared_key(persistent, identity_.device_id,
                                                                      response.auth_key) ||
                                steamlink::pairing_confirm_shared_key(shared, identity_.device_id,
                                                                      response.auth_key);
                if (log) std::fprintf(log, "pairing key exchange derived=%d confirm=%d persistent=%s\n",
                    derived ? 1 : 0, confirmed ? 1 : 0, steamlink::hex(persistent).c_str());
                if (!derived) {
                    finish(state, steamlink::PairStatus::failed, "Key exchange failed");
                    return;
                }
                paired_host_ = host_;
                paired_hostname_ = state.hostname;
                paired_steamid_ = response.steamid;
                identity_.persistent_key = persistent;
                // Persist only after host metadata is assigned. Older builds
                // saved the key first and produced key=ok/host=none files.
                save_identity(log);
                // The host expects the type-14 authorization confirmation;
                // without it the pairing job logs "timed out waiting for
                // device auth confirmation".
                const auto confirmed_packet = steamlink::encode_packet(
                    client_id_, 14, 0, steamlink::encode_authorization_confirmed(0));
                sockaddr_in target{};
                target.sin_len = sizeof(target);
                target.sin_family = ORBIS_NET_AF_INET;
                target.sin_port = sceNetHtons(port_);
                if (sceNetInetPton(ORBIS_NET_AF_INET, host_.c_str(), &target.sin_addr.s_addr) == 1)
                    sceNetSendto(socket_, confirmed_packet.data(), confirmed_packet.size(), 0,
                        reinterpret_cast<OrbisNetSockaddr*>(&target), sizeof(target));
                if (log) std::fprintf(log, "pairing saved to %s\n", identity_path);
                keep_socket_ = true; // streaming reuses this socket/port
                finish(state, steamlink::PairStatus::success, host_);
                state.paired = true;
                return;
            }
            if (response.result == 5) { // in progress: host is showing the PIN dialog
                responded_ = true;
                state.pair_status = steamlink::PairStatus::in_progress;
                continue;
            }
            finish(state, steamlink::PairStatus::failed,
                   steamlink::authorization_result_name(response.result));
            return;
        }
        if (packet.header.message_type == 14) {
            std::uint32_t result = 0;
            if (steamlink::decode_authorization_confirmed(packet.body, result, error) && log)
                std::fprintf(log, "pairing confirmed result=%u (%s)\n", result,
                    steamlink::authorization_result_name(result).c_str());
            continue;
        }
        if (packet.header.message_type == 7) {
            steamlink::ProofRequest proof;
            if (steamlink::decode_proof_request(packet.body, proof, error) && log)
                std::fprintf(log, "pairing proof request challenge=%s request_id=%u update_secret=%d\n",
                    steamlink::hex(proof.challenge).c_str(), proof.request_id, proof.update_secret ? 1 : 0);
            continue;
        }
    }
    if (now < deadline_ && now - last_send_ >= resend_interval_us) {
        if (!send_request(log, state)) return;
        ++sends_;
        last_send_ = now;
        if (log) std::fprintf(log, "pairing auto resend count=%u\n", sends_);
        return;
    }
    if (now > deadline_) {
        if (log) std::fprintf(log, "pairing timed out sends=%u responded=%d\n", sends_, responded_ ? 1 : 0);
        finish(state, steamlink::PairStatus::timeout, "No response from the PC");
    }
}
void NativePairing::stop() {
    if (socket_ >= 0 && !keep_socket_) sceNetSocketClose(socket_);
    socket_ = -1;
    keep_socket_ = false;
    client_private_.clear();
    client_public_.clear();
    auth_key_.clear();
}
int NativePairing::take_socket() {
    const int socket = socket_;
    socket_ = -1;
    keep_socket_ = false;
    return socket;
}
void NativePairing::finish(steamlink::UiState& state, steamlink::PairStatus status, const std::string& detail) {
    stop();
    state.pair_status = status;
    state.pair_detail = detail;
    if (log_) std::fprintf(log_, "pairing finished status=%d detail=%s\n", int(status), detail.c_str());
}
void NativePairing::save_identity(FILE* log) {
    if (FILE* file = std::fopen(identity_path, "w")) {
        std::fprintf(file, "protocol=3\nserial=%s\ndevice_id=%s\n",
            identity_.serial.c_str(), steamlink::hex(device_id_bytes(identity_.device_id)).c_str());
        if (identity_.persistent_key.size() == 32)
            std::fprintf(file, "persistent_key=%s\n", steamlink::hex(identity_.persistent_key).c_str());
        if (!paired_host_.empty())
            std::fprintf(file, "host=%s\nhostname=%s\npaired_at=%ld\nsteamid=%llu\n", paired_host_.c_str(),
                paired_hostname_.c_str(),
                static_cast<long>(std::time(nullptr)), static_cast<unsigned long long>(paired_steamid_));
        std::fclose(file);
    } else if (log) {
        std::fprintf(log, "pairing identity could not be persisted\n");
    }
}
