#pragma once
#include "steamlink/ui.hpp"
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

class NativeDiscovery {
public:
    // The broadcast client id must be the device id (official behavior); the
    // single UDP socket carries discovery, pairing and the streaming session.
    void start(steamlink::UiState& state, std::uint64_t client_id);
    void tick(steamlink::UiState& state);
    void heartbeat();
    // Releases the discovery socket, pool and log. Called once from the ordered
    // shutdown path in main() (streaming stops first, so the socket it may have
    // taken from this object is already closed).
    void shutdown();
    const std::string& mac_hex() const { return mac_hex_; }
    // The selected host's broadcast client id (header field 1 of its status
    // replies); the streaming request carries it in body field 13.
    std::uint64_t host_client_id() const { return host_client_id_; }
    int take_socket();
    // More than one Steam machine answers the broadcast on this LAN (the
    // physical 0.37 test streamed to a second PC and the host answered
    // unauthorized). Every responder is kept, the client pairs/streams with
    // the selected one, and Square cycles the selection in the UI.
    unsigned host_count() const { return static_cast<unsigned>(hosts_.size()); }
    steamlink::UiHostEntry computer(unsigned index) const;
    unsigned host_index() const { return selected_; }
    void select_next(steamlink::UiState& state);
    // Select a specific discovered host (computers page).
    bool select_host(const steamlink::UiHostEntry& host, steamlink::UiState& state);
    // LAN round-trip test against the selected host: sends one directed
    // discovery query and measures how long the status reply takes.
    void start_network_test(steamlink::UiState& state);
    steamlink::NetTestState net_test_state() const { return net_test_state_; }
    unsigned net_test_ms() const { return net_test_ms_; }
    // The host the client is already paired with (address or hostname, chosen
    // at pairing time). It wins the automatic selection so a second Steam PC
    // cannot hijack the session, and a DHCP address change keeps working
    // through the hostname.
    void set_preferred(const std::string& address, const std::string& hostname);

private:
    struct HostInfo {
        std::string address;
        std::string hostname;
        std::uint16_t port = 0;
        bool streaming = false;
        std::uint64_t client_id = 0;
        std::uint64_t last_seen = 0;
    };
    std::vector<HostInfo> hosts_;
    unsigned selected_ = 0;
    bool manual_selection_ = false;
    std::string preferred_address_;
    std::string preferred_hostname_;
    FILE* log_ = nullptr;
    int socket_ = -1, pool_ = -1;
    std::uint64_t id_ = 0, instance_ = 0, next_query_ = 0;
    unsigned query_sequence_ = 0;
    std::uint64_t host_client_id_ = 0;
    std::uint32_t target_ = 0;
    unsigned heartbeats_ = 0;
    bool keep_socket_ = false;
    std::string mac_hex_;
    // Directed LAN round-trip test (Teste de rede).
    bool net_test_running_ = false;
    std::uint64_t net_test_host_id_ = 0;
    std::uint64_t net_test_send_us_ = 0;
    std::uint64_t net_test_deadline_us_ = 0;
    steamlink::NetTestState net_test_state_ = steamlink::NetTestState::idle;
    unsigned net_test_ms_ = 0;
    void finish(steamlink::UiState& state,int result);
    void publish(steamlink::UiState& state);
    bool matches_preferred(const std::string& address, const std::string& hostname) const;
};
