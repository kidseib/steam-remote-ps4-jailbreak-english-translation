#pragma once
#include "discovery.hpp"
#include <memory>

namespace steamlink {
struct Datagram { Bytes bytes; std::string address; std::uint16_t port = 0; };
class UdpSocket {
public:
    explicit UdpSocket(std::uint16_t bind_port);
    ~UdpSocket();
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    void send(const Bytes& bytes, const std::string& ipv4, std::uint16_t port);
    bool receive(Datagram& out, unsigned timeout_ms);
    std::uint16_t local_port() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace steamlink
