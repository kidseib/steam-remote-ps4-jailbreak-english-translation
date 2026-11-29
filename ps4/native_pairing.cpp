#include "native_pairing.hpp"
#include <algorithm>
#include "steamlink/crypto.hpp"
#include "steamlink/discovery.hpp"
#include "steamlink/x25519.hpp"
#include <cstdlib>
#include <cstring>
#include <utility>
#include <netinet/in.h>
#include <sys/socket.h>
#include <orbis/Net.h>
#include <orbis/libkernel.h>

namespace {
constexpr const char* identity_path = "/data/steamlink-device.txt";
constexpr const char* identity_temp_path = "/data/steamlink-device.tmp";
constexpr const char* device_name = "Steam Link PS4";
constexpr const char* device_model = "PS4 Slim";
constexpr std::uint64_t resend_interval_us = 3000000ull;
constexpr std::uint64_t attempt_timeout_us = 300000000ull;

std::string read_line_value(FILE* file, const char* key) {
    char line[4096];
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
bool same_hostname(const std::string& first, const std::string& second) {
    if (first.empty() || first.size() != second.size()) return false;
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
    for (std::size_t i = 0; i < first.size(); ++i)
        if (lower(first[i]) != lower(second[i])) return false;
    return true;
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
    identity_ = {};
    peers_.clear();
    std::string serial, device_id_hex, protocol;
    if (FILE* file = std::fopen(identity_path, "r")) {
        // read_line_value scans forward, so keys must be read in file order
        // (protocol is the first line).
        protocol = read_line_value(file, "protocol");
        serial = read_line_value(file, "serial");
        device_id_hex = read_line_value(file, "device_id");
        const auto key_hex = read_line_value(file, "persistent_key");
        const auto address = read_line_value(file, "host");
        const auto hostname = read_line_value(file, "hostname");
        read_line_value(file, "steamid"); // legacy metadata, before additional peers
        if (protocol == "3") {
            steamlink::Bytes key;
            if (!address.empty() && steamlink::from_hex(key_hex, key) && key.size() == 32)
                peers_.push_back({address, hostname, std::move(key), false, false, {}, {}});
            // Additional records use hex for the hostname so delimiters and
            // whitespace never affect parsing.
            for (auto record = read_line_value(file, "peer"); !record.empty();
                 record = read_line_value(file, "peer")) {
                const auto first = record.find('|');
                const auto last = record.rfind('|');
                if (first == std::string::npos || first == last || first == 0) continue;
                steamlink::Bytes name, peer_key;
                if (last != first + 1 &&
                    !steamlink::from_hex(record.substr(first + 1, last - first - 1), name)) continue;
                if (!steamlink::from_hex(record.substr(last + 1), peer_key) || peer_key.size() != 32) continue;
                peers_.push_back({record.substr(0, first), std::string(name.begin(), name.end()),
                    std::move(peer_key), false, false, {}, {}});
            }

            // Profiles are optional trailing records. Older builds still read
            // all pairing keys, and existing installs inherit their defaults.
            std::rewind(file);
            for (auto record = read_line_value(file, "pc_profile"); !record.empty();
                 record = read_line_value(file, "pc_profile")) {
                unsigned index = 0, flags = 0, sensitivity = 0, preset = 0;
                int name_start = 0;
                if (std::sscanf(record.c_str(), "%u|%u|%u|%u|%n",
                                &index, &flags, &sensitivity, &preset, &name_start) != 4 ||
                    !name_start || index >= peers_.size() || flags > 15 || sensitivity > 150 || preset > 2)
                    continue;
                const auto name = record.substr(name_start);
                steamlink::Bytes alias;
                if (name.size() > 48 || (!name.empty() && !steamlink::from_hex(name, alias))) continue;
                auto& peer = peers_[index];
                peer.favorite = flags & 1;
                peer.has_preferences = flags & 2;
                peer.preferences = {bool(flags & 4), bool(flags & 8), sensitivity,
                    static_cast<steamlink::VideoPreset>(preset)};
                peer.alias = steamlink::printable(std::string(alias.begin(), alias.end()));
            }
        }
        std::fclose(file);
    }
    steamlink::Bytes loaded_id;
    if (steamlink::from_hex(device_id_hex, loaded_id) && loaded_id.size() == 8)
        for (const auto byte : loaded_id) identity_.device_id = (identity_.device_id << 8) | byte;
    identity_.serial = serial.size() == 32 ? serial : std::string();
    const bool fresh = identity_.serial.empty() || identity_.device_id == 0;
    if (fresh) {
        peers_.clear(); // keys are only valid for the original device identity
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
    if (log) std::fprintf(log, "pairing identity saved_hosts=%zu fresh=%d\n", peers_.size(), fresh ? 1 : 0);
}

std::size_t NativePairing::find_peer(const std::string& address, const std::string& hostname) const {
    if (address.empty()) return peers_.size();
    auto name_match = peers_.size();
    bool ambiguous = false;
    for (std::size_t i = 0; i < peers_.size(); ++i) {
        const auto& peer = peers_[i];
        const bool same_name = same_hostname(hostname, peer.hostname);
        if (address == peer.address && (same_name || hostname.empty() || peer.hostname.empty()))
            return i;
        if (same_name) {
            if (name_match != peers_.size()) ambiguous = true;
            name_match = i;
        }
    }
    return ambiguous ? peers_.size() : name_match;
}

bool NativePairing::matches_host(const std::string& address, const std::string& hostname) const {
    return find_peer(address, hostname) != peers_.size();
}

steamlink::Bytes NativePairing::persistent_key(const std::string& address, const std::string& hostname) const {
    const auto peer = find_peer(address, hostname);
    return peer == peers_.size() ? steamlink::Bytes{} : peers_[peer].key;
}

void NativePairing::update_persistent_key(const std::string& address, const std::string& hostname,
                                          const steamlink::Bytes& key, FILE* log) {
    const auto peer = find_peer(address, hostname);
    if (peer == peers_.size() || key.size() != 32) return;
    peers_[peer].key = key;
    peers_[peer].address = address;
    save_identity(log);
}

bool NativePairing::clear_authorization(const std::string& address, const std::string& hostname, FILE* log) {
    const auto peer = find_peer(address, hostname);
    if (peer == peers_.size()) return false;
    peers_.erase(peers_.begin() + peer);
    save_identity(log);
    if (log) std::fprintf(log, "pairing authorization cleared for one PC; new PIN required\n");
    return true;
}
void NativePairing::list_computers(std::vector<steamlink::UiHostEntry>& computers) const {
    std::vector<bool> seen(peers_.size(), false);
    for (auto& host : computers) {
        const auto index = find_peer(host.address, host.hostname);
        if (index == peers_.size()) continue;
        seen[index] = true;
        host.paired = true;
        host.favorite = peers_[index].favorite;
        host.alias = peers_[index].alias;
        host.saved_address = peers_[index].address;
    }
    for (std::size_t i = 0; i < peers_.size(); ++i) {
        const auto& peer = peers_[i];
        if (!seen[i])
            computers.push_back({peer.hostname, peer.address, false, true, false, peer.favorite, 0, peer.alias, peer.address});
    }
    std::stable_sort(computers.begin(), computers.end(), [](const auto& a, const auto& b) {
        if (a.favorite != b.favorite) return a.favorite;
        if (a.online != b.online) return a.online;
        return a.paired && !b.paired;
    });
}

std::string NativePairing::alias(const std::string& address, const std::string& hostname) const {
    const auto index = find_peer(address, hostname);
    return index == peers_.size() ? std::string{} : peers_[index].alias;
}

bool NativePairing::set_alias(const steamlink::UiHostEntry& host, std::string name, FILE* log) {
    const auto index = find_peer(host.address, host.hostname);
    if (index == peers_.size()) return false;
    auto& alias = peers_[index].alias;
    const auto old = alias;
    alias = std::move(name);
    if (save_identity(log)) return true;
    alias = old;
    return false;
}

bool NativePairing::toggle_favorite(const steamlink::UiHostEntry& host, FILE* log) {
    const auto index = find_peer(host.address, host.hostname);
    if (index == peers_.size()) return false;
    auto& favorite = peers_[index].favorite;
    favorite = !favorite;
    if (save_identity(log)) return true;
    favorite = !favorite;
    return false;
}

steamlink::PcPreferences NativePairing::preferences(const std::string& address, const std::string& hostname,
                                                    steamlink::PcPreferences defaults) const {
    const auto index = find_peer(address, hostname);
    return index < peers_.size() && peers_[index].has_preferences ? peers_[index].preferences : defaults;
}

bool NativePairing::set_preferences(const steamlink::UiState& state, FILE* log) {
    const auto index = find_peer(state.address, state.hostname);
    if (index == peers_.size()) return false;
    auto& peer = peers_[index];
    const auto old = peer.preferences;
    const bool had_preferences = peer.has_preferences;
    peer.preferences = {state.start_in_big_picture, state.small_cursor, state.touchpad_mouse, state.video_preset};
    peer.has_preferences = true;
    if (save_identity(log)) return true;
    peer.preferences = old;
    peer.has_preferences = had_preferences;
    return false;
}

void NativePairing::remember_host(const std::string& address, const std::string& hostname, FILE* log) {
    const auto index = find_peer(address, hostname);
    if (index >= peers_.size()) return;
    const auto saved_address = peers_[index].address;
    if (!index && saved_address == address) return;
    peers_[index].address = address;
    std::rotate(peers_.begin(), peers_.begin() + index, peers_.begin() + index + 1);
    if (save_identity(log)) return;
    std::rotate(peers_.begin(), peers_.begin() + 1, peers_.begin() + index + 1);
    peers_[index].address = saved_address;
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
    hostname_ = state.hostname;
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
    if (log) std::fprintf(log, "pairing started port=%u\n", unsigned(port_));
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
        if (log) std::fprintf(log, "pairing host address invalid\n");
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
            if (log) std::fprintf(log, "pairing result=%u (%s) auth_key=%zuB device_token=%zuB\n",
                response.result, steamlink::authorization_result_name(response.result).c_str(),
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
                if (log) std::fprintf(log, "pairing key exchange derived=%d confirm=%d\n",
                    derived ? 1 : 0, confirmed ? 1 : 0);
                if (!derived) {
                    finish(state, steamlink::PairStatus::failed, "Key exchange failed");
                    return;
                }
                const auto peer = find_peer(host_, hostname_);
                if (peer == peers_.size())
                    peers_.push_back({host_, hostname_, std::move(persistent), false, false, {}, {}});
                else {
                    peers_[peer].address = host_;
                    peers_[peer].hostname = hostname_;
                    peers_[peer].key = std::move(persistent);
                }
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
                std::fprintf(log, "pairing proof request challenge=%zuB request_id=%u update_secret=%d\n",
                    proof.challenge.size(), proof.request_id, proof.update_secret ? 1 : 0);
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
    if (log_) std::fprintf(log_, "pairing finished status=%d detail=%s\n", int(status), status == steamlink::PairStatus::success ? "paired" : detail.c_str());
}
bool NativePairing::save_identity(FILE* log) {
    if (FILE* file = std::fopen(identity_temp_path, "w")) {
        std::fprintf(file, "protocol=3\nserial=%s\ndevice_id=%s\n",
            identity_.serial.c_str(), steamlink::hex(device_id_bytes(identity_.device_id)).c_str());
        if (!peers_.empty()) {
            const auto& first = peers_.front();
            // Keep the first record readable by old versions.
            std::fprintf(file, "persistent_key=%s\nhost=%s\nhostname=%s\nsteamid=0\n",
                steamlink::hex(first.key).c_str(), first.address.c_str(), first.hostname.c_str());
            for (std::size_t i = 1; i < peers_.size(); ++i) {
                const auto& peer = peers_[i];
                const steamlink::Bytes name(peer.hostname.begin(), peer.hostname.end());
                std::fprintf(file, "peer=%s|%s|%s\n", peer.address.c_str(),
                    steamlink::hex(name).c_str(), steamlink::hex(peer.key).c_str());
            }
        }
        for (std::size_t i = 0; i < peers_.size(); ++i) {
            const auto& peer = peers_[i];
            if (!peer.favorite && !peer.has_preferences && peer.alias.empty()) continue;
            const auto& settings = peer.preferences;
            const unsigned flags = (peer.favorite ? 1u : 0u) | (peer.has_preferences ? 2u : 0u) |
                (settings.start_in_big_picture ? 4u : 0u) | (settings.small_cursor ? 8u : 0u);
            const steamlink::Bytes alias(peer.alias.begin(), peer.alias.end());
            std::fprintf(file, "pc_profile=%zu|%u|%u|%u|%s\n",
                i, flags, settings.touchpad_mouse, unsigned(settings.video_preset), steamlink::hex(alias).c_str());
        }
        const bool written = std::ferror(file) == 0;
        const bool closed = std::fclose(file) == 0;
        if (written && closed && std::rename(identity_temp_path, identity_path) == 0) return true;
        std::remove(identity_temp_path);
    }
    if (log) std::fprintf(log, "pairing identity could not be persisted\n");
    return false;
}
