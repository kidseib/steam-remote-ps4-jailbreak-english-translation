#pragma once
#include "steamlink/pairing.hpp"
#include "steamlink/ui.hpp"
#include <cstdio>
#include <string>
#include <vector>

// Owns one outbound pairing attempt using the flow recovered from the
// official Steam Link client: a 4-digit PIN escrowed in an RSA-2048
// PKCS#1 v1.5 CKeyEscrow_Ticket, an X25519 key exchange with the host public
// key recovered from the pin-masked auth_key, and a persistent client key
// (the ECDH secret) that later authorizes streaming requests. The request is
// resent every 3s like the official client until the host answers or the
// attempt times out.
class NativePairing {
public:
    // Loads or creates the stable device identity in /data/steamlink-device.txt.
    void load_identity(FILE* log, std::uint64_t seed);
    std::string paired_host() const { return peers_.empty() ? std::string() : peers_.front().address; }
    std::string paired_hostname() const { return peers_.empty() ? std::string() : peers_.front().hostname; }
    bool matches_host(const std::string& address, const std::string& hostname) const;
    steamlink::Bytes persistent_key(const std::string& address, const std::string& hostname) const;
    void list_computers(std::vector<steamlink::UiHostEntry>& computers) const;
    std::string alias(const std::string& address, const std::string& hostname) const;
    bool set_alias(const steamlink::UiHostEntry& host, std::string name, FILE* log);
    bool toggle_favorite(const steamlink::UiHostEntry& host, FILE* log);
    steamlink::PcPreferences preferences(const std::string& address, const std::string& hostname,
                                           steamlink::PcPreferences defaults) const;
    bool set_preferences(const steamlink::UiState& state, FILE* log);
    void remember_host(const std::string& address, const std::string& hostname, FILE* log);
    std::uint64_t device_id() const { return identity_.device_id; }
    const std::string& device_serial() const { return identity_.serial; }
    // The pairing request id is reused for the streaming request (official
    // client behavior).
    std::uint32_t request_id() const { return request_id_; }
    // After a successful pairing the UDP socket stays open so the streaming
    // session can reuse the same source address the host paired with.
    int take_socket();
    // The host may rotate the persistent key (proof update_secret): the new
    // key is SHA256 of the encrypted proof response, per the disassembly.
    void update_persistent_key(const std::string& address, const std::string& hostname,
                               const steamlink::Bytes& key, FILE* log);
    bool clear_authorization(const std::string& address, const std::string& hostname, FILE* log);

    // Starts a pairing attempt against a discovered host, reusing the
    // discovery UDP socket when provided (host authorization depends on the
    // source address). The PIN is generated here and exposed for the UI.
    bool start(FILE* log, steamlink::UiState& state, const std::string& host, std::uint16_t port,
               std::uint64_t seed, int reuse_socket = -1);
    // Manual resend (user pressed X). Rate-limited to one send every 2s.
    void resend(FILE* log, steamlink::UiState& state);
    void tick(FILE* log, steamlink::UiState& state);
    void stop();

private:
    struct Identity {
        std::uint64_t device_id = 0;
        std::string serial;              // exactly 32 chars: AES-256 key + ticket device_serial
    };
    struct Peer {
        std::string address;
        std::string hostname;
        steamlink::Bytes key;
        bool favorite = false, has_preferences = false;
        steamlink::PcPreferences preferences;
        std::string alias;
    };
    std::size_t find_peer(const std::string& address, const std::string& hostname) const;
    bool send_request(FILE* log, steamlink::UiState& state);
    void finish(steamlink::UiState& state, steamlink::PairStatus status, const std::string& detail);
    bool save_identity(FILE* log);

    FILE* log_ = nullptr;
    Identity identity_;
    steamlink::Bytes client_private_; // ephemeral, generated per attempt
    steamlink::Bytes client_public_;
    steamlink::Bytes auth_key_;       // client_public XOR SHA256("")
    std::vector<Peer> peers_;
    steamlink::Rng rng_{0xA5EEDC0DEull};
    int socket_ = -1;
    std::string host_;
    std::string hostname_;
    std::uint16_t port_ = 0;
    std::uint64_t client_id_ = 0x505300010000ull;
    std::uint64_t instance_ = 0;
    std::uint32_t request_id_ = 0;
    std::uint64_t last_send_ = 0;
    std::uint64_t deadline_ = 0;
    unsigned sends_ = 0;
    bool responded_ = false;
    bool keep_socket_ = false;
    std::string pin_;
};
