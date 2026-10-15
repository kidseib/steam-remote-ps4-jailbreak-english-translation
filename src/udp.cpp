#include "steamlink/udp.hpp"
#include <array>
#include <stdexcept>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
using Socket = SOCKET;
using Socklen = int;
constexpr Socket invalid_socket = INVALID_SOCKET;
static void close_socket(Socket s) { closesocket(s); }
static int socket_error() { return WSAGetLastError(); }
#else
#include <arpa/inet.h>
#include <cerrno>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using Socket = int;
using Socklen = socklen_t;
constexpr Socket invalid_socket = -1;
static void close_socket(Socket s) { close(s); }
static int socket_error() { return errno; }
#endif

namespace steamlink {
namespace {
[[noreturn]] void fail(const std::string& operation) {
    throw std::runtime_error(operation + " (socket error " + std::to_string(socket_error()) + ")");
}
}
struct UdpSocket::Impl {
    Socket socket = invalid_socket;
#ifdef _WIN32
    bool initialized = false;
#endif
    ~Impl() {
        if (socket != invalid_socket) close_socket(socket);
#ifdef _WIN32
        if (initialized) WSACleanup();
#endif
    }
};
UdpSocket::UdpSocket(std::uint16_t port) : impl_(new Impl) {
#ifdef _WIN32
    WSADATA data{};
    const int result = WSAStartup(MAKEWORD(2,2), &data);
    if (result) throw std::runtime_error("WSAStartup failed: " + std::to_string(result));
    impl_->initialized = true;
#endif
    impl_->socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (impl_->socket == invalid_socket) fail("socket");
    const int enabled = 1;
    if (setsockopt(impl_->socket, SOL_SOCKET, SO_BROADCAST,
                  reinterpret_cast<const char*>(&enabled), sizeof(enabled)) != 0) fail("SO_BROADCAST");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(impl_->socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
        fail("bind port " + std::to_string(port) + "; close conflicting Steam/Steam Link or use --bind-port 0");
}
UdpSocket::~UdpSocket() = default;
std::uint16_t UdpSocket::local_port() const {
    sockaddr_in address{};
    Socklen length = sizeof(address);
    if (getsockname(impl_->socket, reinterpret_cast<sockaddr*>(&address), &length) != 0) fail("getsockname");
    return ntohs(address.sin_port);
}
void UdpSocket::send(const Bytes& bytes, const std::string& ipv4, std::uint16_t port) {
    if (bytes.size() > max_datagram) throw std::runtime_error("datagram exceeds IPv4 UDP limit");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, ipv4.c_str(), &address.sin_addr) != 1)
        throw std::runtime_error("expected numeric IPv4 address: " + ipv4);
    const auto sent = sendto(impl_->socket, reinterpret_cast<const char*>(bytes.data()),
                             static_cast<int>(bytes.size()), 0,
                             reinterpret_cast<sockaddr*>(&address), sizeof(address));
    if (sent < 0 || static_cast<std::size_t>(sent) != bytes.size()) fail("sendto");
}
bool UdpSocket::receive(Datagram& out, unsigned timeout_ms) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(impl_->socket, &set);
    timeval timeout{static_cast<long>(timeout_ms/1000), static_cast<long>((timeout_ms%1000)*1000)};
#ifdef _WIN32
    const int nfds = 0;
#else
    const int nfds = impl_->socket + 1;
#endif
    const int result = select(nfds, &set, nullptr, nullptr, &timeout);
    if (result < 0) fail("select");
    if (!result) return false;
    std::array<char, 65536> buffer{};
    sockaddr_in source{};
    Socklen length = sizeof(source);
    const auto size = recvfrom(impl_->socket, buffer.data(), static_cast<int>(buffer.size()), 0,
                               reinterpret_cast<sockaddr*>(&source), &length);
    if (size < 0) fail("recvfrom");
    char address[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &source.sin_addr, address, sizeof(address))) fail("inet_ntop");
    out.bytes.assign(buffer.data(), buffer.data()+size);
    out.address = address;
    out.port = ntohs(source.sin_port);
    return true;
}
} // namespace steamlink
