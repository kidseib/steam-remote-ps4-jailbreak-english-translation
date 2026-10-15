#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace steamlink {
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint16_t discovery_port = 27036;
constexpr std::size_t max_datagram = 65507;
enum class MessageType : std::uint32_t { discovery = 0, status = 1, offline = 2 };
struct Header {
    std::uint64_t client_id = 0;
    std::uint64_t instance_id = 0;
    std::uint32_t message_type = 0;
};
struct Status {
    std::string hostname;
    std::uint16_t connect_port = 0;
    std::uint32_t enabled_services = 0;
    std::uint32_t supported_services = 0;
    bool screen_locked = false;
    bool remoteplay_active = false;
    bool streaming_enabled() const { return (enabled_services & 2U) != 0; }
};
struct Packet { Header header; Bytes body; };

// On failure output remains unchanged. Unknown fields are skipped; groups rejected.
bool decode_packet(const Bytes& bytes, Packet& out, std::string& error);
bool decode_status(const Bytes& bytes, Status& out, std::string& error);
Bytes encode_discovery(std::uint64_t client_id, std::uint64_t instance_id,
                       std::uint32_t sequence);
// Generic discovery-channel framing: signature + header protobuf + body.
Bytes encode_packet(std::uint64_t client_id, std::uint32_t message_type,
                    std::uint64_t instance_id, const Bytes& body);
std::string printable(const std::string& value);
} // namespace steamlink
