#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace apexnet::net {

#ifdef _WIN32
using SocketHandle = SOCKET;
using SocketLength = int;
inline constexpr SocketHandle invalid_socket = INVALID_SOCKET;
inline int last_error() { return WSAGetLastError(); }
#else
using SocketHandle = int;
using SocketLength = socklen_t;
inline constexpr SocketHandle invalid_socket = -1;
inline int last_error() { return errno; }
#endif

[[noreturn]] inline void socket_error(const char* operation, int error = last_error()) {
    throw std::runtime_error(std::string(operation) + " failed (" + std::to_string(error) + ")");
}

struct SocketSystem {
#ifdef _WIN32
    SocketSystem() {
        WSADATA data{};
        const int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error)
            socket_error("WSAStartup", error);
    }
    ~SocketSystem() { WSACleanup(); }
#else
    SocketSystem() = default;
#endif
    SocketSystem(const SocketSystem&) = delete;
    SocketSystem& operator=(const SocketSystem&) = delete;
};

struct Endpoint {
    sockaddr_storage storage{};
    SocketLength size = sizeof(storage);

    const sockaddr* address() const { return reinterpret_cast<const sockaddr*>(&storage); }
    sockaddr* address() { return reinterpret_cast<sockaddr*>(&storage); }
};

inline Endpoint endpoint(const char* ip, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    addrinfo* result = nullptr;
    const auto service = std::to_string(port);
    if (getaddrinfo(ip, service.c_str(), &hints, &result) != 0)
        throw std::runtime_error("Expected a numeric IPv4 or IPv6 address");
    Endpoint out;
    out.size = static_cast<SocketLength>(result->ai_addrlen);
    std::memcpy(&out.storage, result->ai_addr, out.size);
    freeaddrinfo(result);
    return out;
}

inline bool same_endpoint(const Endpoint& a, const Endpoint& b) {
    if (a.storage.ss_family != b.storage.ss_family)
        return false;
    if (a.storage.ss_family == AF_INET) {
        const auto& lhs = *reinterpret_cast<const sockaddr_in*>(a.address());
        const auto& rhs = *reinterpret_cast<const sockaddr_in*>(b.address());
        return lhs.sin_port == rhs.sin_port && lhs.sin_addr.s_addr == rhs.sin_addr.s_addr;
    }
    if (a.storage.ss_family != AF_INET6)
        return false;
    const auto& lhs = *reinterpret_cast<const sockaddr_in6*>(a.address());
    const auto& rhs = *reinterpret_cast<const sockaddr_in6*>(b.address());
    return lhs.sin6_port == rhs.sin6_port && lhs.sin6_scope_id == rhs.sin6_scope_id &&
           std::memcmp(&lhs.sin6_addr, &rhs.sin6_addr, sizeof(lhs.sin6_addr)) == 0;
}

class DatagramSocket {
public:
    explicit DatagramSocket(int family) : handle_(::socket(family, SOCK_DGRAM, IPPROTO_UDP)) {
        if (handle_ == invalid_socket)
            socket_error("socket");
    }
    ~DatagramSocket() {
#ifdef _WIN32
        closesocket(handle_);
#else
        close(handle_);
#endif
    }
    DatagramSocket(const DatagramSocket&) = delete;
    DatagramSocket& operator=(const DatagramSocket&) = delete;

    void nonblocking() const {
#ifdef _WIN32
        unsigned long mode = 1;
        if (ioctlsocket(handle_, FIONBIO, &mode) != 0)
            socket_error("ioctlsocket");
#else
        const auto flags = fcntl(handle_, F_GETFL, 0);
        if (flags < 0 || fcntl(handle_, F_SETFL, flags | O_NONBLOCK) < 0)
            socket_error("fcntl");
#endif
    }

    void bind_to(const Endpoint& address) const {
        if (::bind(handle_, address.address(), address.size) != 0)
            socket_error("bind");
    }

    void option(int level, int option_name, int value) const {
        if (setsockopt(handle_, level, option_name, reinterpret_cast<const char*>(&value),
                       sizeof(value)) != 0)
            socket_error("setsockopt");
    }

    std::uint16_t bound_port() const {
        Endpoint address;
        if (getsockname(handle_, address.address(), &address.size) != 0)
            socket_error("getsockname");
        const auto network_port = address.storage.ss_family == AF_INET
            ? reinterpret_cast<const sockaddr_in*>(address.address())->sin_port
            : reinterpret_cast<const sockaddr_in6*>(address.address())->sin6_port;
        return ntohs(network_port);
    }

    // -1 means no packet is ready; zero represents an empty or oversized packet.
    int receive(std::uint8_t* buffer, std::size_t capacity, Endpoint& source) const {
        source.size = sizeof(source.storage);
#ifdef _WIN32
        const auto size = recvfrom(handle_, reinterpret_cast<char*>(buffer),
            static_cast<int>(capacity), 0, source.address(), &source.size);
        if (size >= 0)
            return size;
        const int error = last_error();
        if (error == WSAEWOULDBLOCK || error == WSAEINTR)
            return -1;
        if (error == WSAEMSGSIZE || error == WSAECONNRESET)
            return 0;
#else
        iovec body{buffer, capacity};
        msghdr message{};
        message.msg_name = source.address();
        message.msg_namelen = source.size;
        message.msg_iov = &body;
        message.msg_iovlen = 1;
        const auto size = recvmsg(handle_, &message, 0);
        source.size = message.msg_namelen;
        if (size >= 0)
            return (message.msg_flags & MSG_TRUNC) ? 0 : static_cast<int>(size);
        const int error = last_error();
        if (error == EWOULDBLOCK || error == EAGAIN || error == EINTR)
            return -1;
        if (error == EMSGSIZE || error == ECONNREFUSED)
            return 0;
#endif
        socket_error("receive", error);
    }

    bool send(const std::uint8_t* bytes, std::size_t size, const Endpoint& destination) const {
        if (sendto(handle_, reinterpret_cast<const char*>(bytes), static_cast<int>(size), 0,
                   destination.address(), destination.size) >= 0)
            return true;
        const int error = last_error();
#ifdef _WIN32
        if (error == WSAEWOULDBLOCK || error == WSAENOBUFS || error == WSAECONNRESET ||
            error == WSAEHOSTUNREACH || error == WSAENETUNREACH || error == WSAEINTR)
            return false;
#else
        if (error == EWOULDBLOCK || error == EAGAIN || error == ENOBUFS || error == ECONNREFUSED ||
            error == EHOSTUNREACH || error == ENETUNREACH || error == EINTR)
            return false;
#endif
        socket_error("sendto", error);
    }

private:
    SocketHandle handle_;
};

} // namespace apexnet::net
