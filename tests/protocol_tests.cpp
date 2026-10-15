#include "steamlink/discovery.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <random>

namespace {
void check(bool value, const char* message) {
    if (!value) { std::cerr << "FAIL: " << message << '\n'; std::exit(1); }
}
// Independent fixture, written directly from the documented wire format.
const steamlink::Bytes status_packet{
    0xff,0xff,0xff,0xff,0x21,0x4c,0x5f,0xa0,
    6,0,0,0, 0x08,0x2a,0x10,0x01,0x18,0x07,
    17,0,0,0,
    0x18,0x9d,0xd3,0x01, // connect_port=27037
    0x22,0x04,'H','O','S','T',
    0x30,0x02, 0x68,0x00, 0xb8,0x01,0x02
};
}
int main() {
    steamlink::Packet packet;
    steamlink::Status status;
    std::string error;
    check(steamlink::decode_packet(status_packet, packet, error), "independent status packet");
    check(packet.header.client_id == 42 && packet.header.instance_id == 7 && packet.header.message_type == 1, "header fields");
    check(steamlink::decode_status(packet.body, status, error), "status body");
    check(status.hostname == "HOST" && status.connect_port == 27037 && status.streaming_enabled(), "status fields");
    check(status.supported_services == 2 && !status.screen_locked, "supported services and lock state");
    const steamlink::Bytes expected_discovery{
        0xff,0xff,0xff,0xff,0x21,0x4c,0x5f,0xa0,
        4,0,0,0, 8,42,16,0, 2,0,0,0, 8,1
    };
    check(steamlink::encode_discovery(42,7,1) == expected_discovery, "discovery exact wire bytes");
    for (std::size_t length = 0; length < status_packet.size(); ++length) {
        steamlink::Bytes truncated(status_packet.begin(), status_packet.begin()+length);
        packet.header.client_id = 123;
        check(!steamlink::decode_packet(truncated, packet, error), "reject every truncated prefix");
        check(packet.header.client_id == 123, "failed decode leaves output unchanged");
    }
    auto mutated = status_packet;
    mutated.push_back(0);
    check(!steamlink::decode_packet(mutated, packet, error), "reject trailing bytes");
    mutated = status_packet; mutated[8] = 255;
    check(!steamlink::decode_packet(mutated, packet, error), "reject oversized header");
    mutated = status_packet; mutated[0] = 0;
    check(!steamlink::decode_packet(mutated, packet, error), "reject wrong magic");
    status.hostname = "preserved";
    check(!steamlink::decode_status({0x22,0xff}, status, error), "reject truncated length varint");
    check(status.hostname == "preserved", "status decode atomicity");
    check(!steamlink::decode_status({0x30,0xff,0xff,0xff,0xff,0x10}, status, error), "uint32 overflow");
    check(!steamlink::decode_status({0x18,0x80,0x80,0x04}, status, error), "port overflow");
    check(!steamlink::decode_status({0x32,0}, status, error), "wrong wire type");
    check(!steamlink::decode_status({0}, status, error), "field zero invalid");
    check(!steamlink::decode_status({0x0b}, status, error), "unsupported groups rejected");
    check(!steamlink::decode_status({0x80,0x80,0x80,0x80,0x10,0}, status, error), "oversized field number");
    check(!steamlink::decode_status({0x68,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x02}, status, error), "uint64 varint overflow");
    check(steamlink::decode_status({0x50,7, 0x59,0,0,0,0,0,0,0,0, 0x62,2,1,2, 0x7d,0,0,0,0, 0x30,2}, status, error), "unknown fields of every supported wire type");
    check(status.streaming_enabled(), "known field after unknown fields");
    check(steamlink::decode_status({0x30,0,0x30,2}, status, error) && status.streaming_enabled(), "duplicate scalar last value wins");
    check(steamlink::decode_packet(steamlink::encode_discovery(std::numeric_limits<std::uint64_t>::max(),7,1), packet,error), "uint64 max client id");
    check(packet.header.client_id == std::numeric_limits<std::uint64_t>::max(), "uint64 retained exactly");
    check(steamlink::printable("host\x1b[31m") == "host?[31m", "terminal escape sanitization");
    std::mt19937 random(0x53544d);
    for (unsigned i = 0; i < 20000; ++i) {
        steamlink::Bytes bytes(random()%128);
        for (auto& byte : bytes) byte = static_cast<std::uint8_t>(random());
        steamlink::decode_packet(bytes, packet, error);
        steamlink::decode_status(bytes, status, error);
    }
    std::cout << "PASS: protocol fixtures, malformed input, atomicity and 20000 deterministic parser probes\n";
}
