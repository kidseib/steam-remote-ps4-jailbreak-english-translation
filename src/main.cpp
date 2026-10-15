#include "steamlink/discovery.hpp"
#include "steamlink/udp.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <random>
#include <stdexcept>

namespace {
unsigned number(const std::string& value, unsigned limit) {
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("expected unsigned decimal number: " + value);
    const auto parsed = std::stoull(value);
    if (parsed > limit) throw std::runtime_error("number outside allowed range: " + value);
    return static_cast<unsigned>(parsed);
}
void show(const steamlink::Packet& packet, const std::string& ip) {
    std::cout << "address=" << ip << " client_id=" << packet.header.client_id
              << " type=" << packet.header.message_type;
    if (packet.header.message_type == 1) {
        steamlink::Status status;
        std::string error;
        if (!steamlink::decode_status(packet.body, status, error))
            throw std::runtime_error("invalid status: " + error);
        std::cout << " hostname=\"" << steamlink::printable(status.hostname)
                  << "\" connect_port=" << status.connect_port
                  << " streaming=" << (status.streaming_enabled() ? "enabled" : "disabled")
                  << " screen_locked=" << status.screen_locked;
    } else if (packet.header.message_type == 2) std::cout << " offline";
    std::cout << std::endl;
}
}
int main(int argc, char** argv) {
    try {
        std::string target = "255.255.255.255", capture, decode;
        unsigned seconds = 5, port = steamlink::discovery_port, target_port = steamlink::discovery_port;
        for (int i = 1; i < argc; ++i) {
            const std::string option = argv[i];
            if (option == "--help") {
                std::cout << "SteamLink PS4 host probe 1.0.35\n"
                    "  --probe IPV4       Destination host or broadcast (default 255.255.255.255)\n"
                    "  --seconds N        Duration 1..300 (default 5)\n"
                    "  --bind-port N      Local UDP port (default 27036; 0 = ephemeral)\n"
                    "  --target-port N    Destination UDP port (default 27036; override for test fixtures)\n"
                    "  --capture DIR      Save valid received datagrams in a NEW directory\n"
                    "  --decode FILE      Decode one saved datagram without network activity\n";
                return 0;
            }
            if (i+1 == argc) throw std::runtime_error("missing value for " + option);
            const std::string value = argv[++i];
            if (option == "--probe") target = value;
            else if (option == "--seconds") { seconds = number(value, 300); if (!seconds) throw std::runtime_error("seconds must be positive"); }
            else if (option == "--bind-port") port = number(value, 65535);
            else if (option == "--target-port") { target_port = number(value, 65535); if (!target_port) throw std::runtime_error("target port must be positive"); }
            else if (option == "--capture") capture = value;
            else if (option == "--decode") decode = value;
            else throw std::runtime_error("unknown option " + option);
        }
        if (!decode.empty()) {
            if (!capture.empty()) throw std::runtime_error("--decode and --capture cannot be combined");
            std::ifstream file(decode, std::ios::binary);
            if (!file) throw std::runtime_error("cannot open datagram file");
            steamlink::Bytes bytes;
            char c;
            while (file.get(c)) {
                bytes.push_back(static_cast<std::uint8_t>(c));
                if (bytes.size() > steamlink::max_datagram) throw std::runtime_error("file exceeds datagram limit");
            }
            steamlink::Packet packet;
            std::string error;
            if (!steamlink::decode_packet(bytes, packet, error)) throw std::runtime_error(error);
            show(packet, "file");
            return 0;
        }
        steamlink::UdpSocket socket(static_cast<std::uint16_t>(port));
        if (!capture.empty() && !std::filesystem::create_directory(capture))
            throw std::runtime_error("capture directory must be new and its parent must exist");
        std::random_device random;
        const std::uint64_t id = (std::uint64_t(random()) << 32) | random();
        const std::uint64_t instance = (std::uint64_t(random()) << 32) | random();
        using Clock = std::chrono::steady_clock;
        const auto end = Clock::now() + std::chrono::seconds(seconds);
        auto next = Clock::now();
        std::uint32_t sequence = 0;
        unsigned received = 0, malformed = 0;
        std::map<std::uint64_t, std::string> hosts;
        std::cout << "Listening UDP " << socket.local_port() << "; discovery target " << target << std::endl;
        if (!port) std::cout << "Ephemeral port: some Steam versions may only answer port 27036.\n";
        while (Clock::now() < end) {
            if (Clock::now() >= next) {
                socket.send(steamlink::encode_discovery(id, instance, ++sequence), target, static_cast<std::uint16_t>(target_port));
                next = Clock::now() + std::chrono::seconds(1);
            }
            steamlink::Datagram datagram;
            if (!socket.receive(datagram, 100)) continue;
            steamlink::Packet packet;
            std::string error;
            if (!steamlink::decode_packet(datagram.bytes, packet, error)) { ++malformed; continue; }
            if (packet.header.client_id == id) continue;
            if (packet.header.message_type == 1) {
                steamlink::Status status;
                if (!steamlink::decode_status(packet.body, status, error)) { ++malformed; continue; }
                if (!packet.header.client_id) { ++malformed; continue; }
                hosts[packet.header.client_id] = datagram.address;
            } else if (packet.header.message_type == 2) hosts.erase(packet.header.client_id);
            else continue;
            show(packet, datagram.address);
            ++received;
            if (!capture.empty()) {
                const auto path = std::filesystem::path(capture) / (std::to_string(received) + ".bin");
                std::ofstream file(path, std::ios::binary);
                file.write(reinterpret_cast<const char*>(datagram.bytes.data()), static_cast<std::streamsize>(datagram.bytes.size()));
                if (!file) throw std::runtime_error("failed to save capture");
            }
        }
        std::cout << "active_hosts=" << hosts.size() << " received=" << received << " malformed=" << malformed << std::endl;
        if (hosts.empty()) std::cout << "No active host observed. Check Remote Play, firewall and target IP.\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << "Error: " << e.what() << '\n'; return 1; }
}
