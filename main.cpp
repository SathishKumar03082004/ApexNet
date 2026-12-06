#include <winsock2.h>
#include <ws2tcpip.h>
#include <conio.h>

#include "transport.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <iostream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto client_interval = 20ms;
constexpr auto idle_timeout = 5s;
constexpr std::uint8_t state_channel = 0;
constexpr std::uint8_t reset_channel = 1;
constexpr std::uint8_t test_channel = 2;

struct Endpoint {
    sockaddr_storage storage{};
    int size = sizeof(storage);

    const sockaddr* address() const { return reinterpret_cast<const sockaddr*>(&storage); }
    sockaddr* address() { return reinterpret_cast<sockaddr*>(&storage); }
};

struct Winsock {
    Winsock() {
        WSADATA data{};
        const int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error != 0)
            throw std::runtime_error("WSAStartup failed (" + std::to_string(error) + ")");
    }
    ~Winsock() { WSACleanup(); }
};

[[noreturn]] void socket_error(const char* operation) {
    throw std::runtime_error(std::string(operation) + " failed (" +
                             std::to_string(WSAGetLastError()) + ")");
}

struct UdpSocket {
    SOCKET handle;

    explicit UdpSocket(int family) : handle(socket(family, SOCK_DGRAM, IPPROTO_UDP)) {
        if (handle == INVALID_SOCKET)
            socket_error("socket");
    }
    ~UdpSocket() { closesocket(handle); }
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    void nonblocking() const {
        unsigned long mode = 1;
        if (ioctlsocket(handle, FIONBIO, &mode) == SOCKET_ERROR)
            socket_error("ioctlsocket");
    }

    void bind_to(const Endpoint& endpoint) const {
        if (bind(handle, endpoint.address(), endpoint.size) == SOCKET_ERROR)
            socket_error("bind");
    }

    std::optional<apexnet::Bytes> receive(Endpoint& source) const {
        std::array<std::uint8_t, apexnet::datagram_limit> buffer{};
        const int size = recvfrom(handle, reinterpret_cast<char*>(buffer.data()),
                                  static_cast<int>(buffer.size()), 0,
                                  source.address(), &source.size);
        if (size >= 0)
            return apexnet::Bytes(buffer.begin(), buffer.begin() + size);
        const int error = WSAGetLastError();
        if (error == WSAEWOULDBLOCK)
            return std::nullopt;
        // Windows can report an oversized datagram or an ICMP port-unreachable here.
        if (error == WSAEMSGSIZE || error == WSAECONNRESET)
            return apexnet::Bytes{};
        socket_error("recvfrom");
    }

    void send(const apexnet::Bytes& bytes, const Endpoint& destination) const {
        const int size = sendto(handle, reinterpret_cast<const char*>(bytes.data()),
                                static_cast<int>(bytes.size()), 0,
                                destination.address(), destination.size);
        if (size == SOCKET_ERROR) {
            const int error = WSAGetLastError();
            if (error != WSAEWOULDBLOCK && error != WSAENOBUFS &&
                error != WSAECONNRESET && error != WSAEHOSTUNREACH &&
                error != WSAENETUNREACH)
                socket_error("sendto");
        }
    }
};

Endpoint endpoint(const char* ip, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    addrinfo* result = nullptr;
    const auto service = std::to_string(port);
    if (getaddrinfo(ip, service.c_str(), &hints, &result) != 0)
        throw std::runtime_error("Expected an IPv4 or IPv6 address");
    Endpoint address;
    address.size = static_cast<int>(result->ai_addrlen);
    std::memcpy(&address.storage, result->ai_addr, address.size);
    freeaddrinfo(result);
    return address;
}

bool same_endpoint(const Endpoint& a, const Endpoint& b) {
    if (a.storage.ss_family != b.storage.ss_family)
        return false;
    if (a.storage.ss_family == AF_INET) {
        const auto& lhs = *reinterpret_cast<const sockaddr_in*>(a.address());
        const auto& rhs = *reinterpret_cast<const sockaddr_in*>(b.address());
        return lhs.sin_port == rhs.sin_port && lhs.sin_addr.s_addr == rhs.sin_addr.s_addr;
    }
    const auto& lhs = *reinterpret_cast<const sockaddr_in6*>(a.address());
    const auto& rhs = *reinterpret_cast<const sockaddr_in6*>(b.address());
    return lhs.sin6_port == rhs.sin6_port && lhs.sin6_scope_id == rhs.sin6_scope_id &&
           std::memcmp(&lhs.sin6_addr, &rhs.sin6_addr, sizeof(lhs.sin6_addr)) == 0;
}

struct Peer {
    Endpoint address;
    apexnet::Player player;
    double x = 400;
    double y = 300;
    std::uint8_t direction = 0;
    Clock::time_point last_input;
    apexnet::Link link{};
    bool session_confirmed = false;
};

void run_server(const char* ip, std::uint16_t port, unsigned tick_rate) {
    const auto address = endpoint(ip, port);
    UdpSocket socket(address.storage.ss_family);
    if (std::string_view(ip) == "::") {
        const DWORD ipv6_only = 0;
        if (setsockopt(socket.handle, IPPROTO_IPV6, IPV6_V6ONLY,
                       reinterpret_cast<const char*>(&ipv6_only), sizeof(ipv6_only)) == SOCKET_ERROR)
            socket_error("setsockopt IPV6_V6ONLY");
    }
    socket.bind_to(address);
    socket.nonblocking();
    std::cout << "ApexNet server listening on [" << ip << "]:" << port
              << " at " << tick_rate << " Hz" << std::endl;

    const auto interval = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(1.0 / tick_rate));
    std::vector<Peer> peers;
    std::uint32_t next_id = std::random_device{}();
    std::uint32_t tick = 0;
    auto next_tick = Clock::now();
    for (;;) {
        const auto now = Clock::now();
        peers.erase(std::remove_if(peers.begin(), peers.end(), [&](const Peer& peer) {
            return peer.link.failed() || now - peer.last_input >= idle_timeout;
        }), peers.end());

        for (int i = 0; i < 256; ++i) {
            Endpoint source;
            const auto bytes = socket.receive(source);
            if (!bytes)
                break;
            auto packet = apexnet::decode_datagram(*bytes);
            if (!packet)
                continue;
            auto peer = std::find_if(peers.begin(), peers.end(), [&](const Peer& existing) {
                return same_endpoint(existing.address, source);
            });
            const bool initial_input = packet->session == 0 && packet->channel == state_channel &&
                packet->flags == 1 && packet->count == 1 && apexnet::decode_input(packet->payload);
            if (peer == peers.end()) {
                if (!initial_input || peers.size() >= apexnet::max_players)
                    continue;
                if (++next_id == 0)
                    ++next_id;
                peers.push_back({source, {next_id, 400, 300}, 400, 300, 0, now});
                peer = std::prev(peers.end());
            }
            if (packet->session == peer->player.id) {
                peer->session_confirmed = true;
            } else if (!initial_input || peer->session_confirmed) {
                continue;
            }
            for (auto& message : peer->link.receive(std::move(*packet))) {
                if (message.channel == state_channel) {
                    if (const auto input = apexnet::decode_input(message.payload)) {
                        peer->direction = input->direction;
                        peer->last_input = now;
                    }
                } else if (message.channel == reset_channel && message.payload == apexnet::Bytes{1}) {
                    peer->x = 400;
                    peer->y = 300;
                    peer->link.queue(reset_channel, {1});
                } else if (message.channel == test_channel && message.payload.size() == 2500) {
                    peer->link.queue(test_channel, std::move(message.payload));
                }
            }
        }

        if (now >= next_tick) {
            apexnet::Snapshot snapshot{++tick, 0, {}};
            for (auto& peer : peers) {
                const unsigned direction = now - peer.last_input < 250ms ? peer.direction : 0;
                const int dx = ((direction & 2) != 0) - ((direction & 1) != 0);
                const int dy = ((direction & 8) != 0) - ((direction & 4) != 0);
                const double speed = (dx && dy ? 80.0 : 120.0) / tick_rate;
                peer.x = std::clamp(peer.x + dx * speed, 0.0, 799.0);
                peer.y = std::clamp(peer.y + dy * speed, 0.0, 599.0);
                peer.player.x = static_cast<std::uint16_t>(peer.x);
                peer.player.y = static_cast<std::uint16_t>(peer.y);
                snapshot.players.push_back(peer.player);
            }
            for (auto& peer : peers) {
                snapshot.recipient = peer.player.id;
                peer.link.queue(state_channel, apexnet::encode(snapshot));
            }
            next_tick += interval;
            if (next_tick <= now)
                next_tick = now + interval;
        }
        for (auto& peer : peers)
            peer.link.flush(now, peer.player.id, [&](const auto& bytes) { socket.send(bytes, peer.address); });
        std::this_thread::sleep_until(std::min(next_tick, now + 5ms));
    }
}

void run_client(const char* ip, std::uint16_t port, unsigned duration, std::uint8_t direction,
                bool exercise_reliable) {
    const auto server = endpoint(ip, port);
    const auto family = server.storage.ss_family;
    UdpSocket socket(family);
    socket.bind_to(endpoint(family == AF_INET ? "0.0.0.0" : "::", 0));
    socket.nonblocking();

    if (duration == 0)
        std::cout << "WASD moves, Space stops, R resets, U sends a fragmented test, Q quits." << std::endl;
    auto last_snapshot = Clock::now();
    auto next_input = last_snapshot;
    auto next_print = last_snapshot;
    const auto deadline = last_snapshot + std::chrono::seconds(duration);
    std::uint32_t session = 0;
    std::uint32_t sequence = 0;
    bool reset_sent = false;
    bool echo_sent = false;
    bool reset_confirmed = false;
    bool echo_confirmed = false;
    const apexnet::Bytes echo(2500, 42);
    apexnet::Link link;
    while (duration == 0 || Clock::now() < deadline) {
        const auto now = Clock::now();
        if (duration == 0) {
            while (_kbhit()) {
                switch (_getch()) {
                case 'a': direction = 1; break;
                case 'd': direction = 2; break;
                case 'w': direction = 4; break;
                case 's': direction = 8; break;
                case ' ': direction = 0; break;
                case 'r':
                    if (session == 0)
                        std::cout << "Waiting for the server." << std::endl;
                    else if (link.queue(reset_channel, {1}))
                        direction = 0;
                    else
                        std::cout << "Reset queue is full." << std::endl;
                    break;
                case 'u':
                    if (session == 0)
                        std::cout << "Waiting for the server." << std::endl;
                    else if (!link.queue(test_channel, echo))
                        std::cout << "Test queue is full." << std::endl;
                    break;
                case 'q': return;
                }
            }
        }
        if (now >= next_input) {
            link.queue(state_channel, apexnet::encode(apexnet::Input{++sequence, direction}));
            next_input = now + client_interval;
        }
        for (int i = 0; i < 256; ++i) {
            Endpoint source;
            const auto bytes = socket.receive(source);
            if (!bytes)
                break;
            if (!same_endpoint(server, source))
                continue;
            auto packet = apexnet::decode_datagram(*bytes);
            if (!packet || packet->session == 0 || (session != 0 && packet->session != session))
                continue;
            if (session == 0) {
                if (packet->channel != state_channel || packet->flags != 1 || packet->count != 1)
                    continue;
                const auto snapshot = apexnet::decode_snapshot(packet->payload);
                if (!snapshot || snapshot->recipient != packet->session)
                    continue;
                session = packet->session;
            }
            for (auto& message : link.receive(std::move(*packet))) {
                if (message.channel == reset_channel && message.payload == apexnet::Bytes{1}) {
                    reset_confirmed = true;
                    std::cout << "Ordered reset confirmed." << std::endl;
                } else if (message.channel == test_channel && message.payload == echo) {
                    echo_confirmed = true;
                    std::cout << "Unordered fragmented echo confirmed." << std::endl;
                } else if (message.channel == state_channel) {
                    if (const auto snapshot = apexnet::decode_snapshot(message.payload)) {
                        last_snapshot = now;
                        if (now >= next_print) {
                            std::cout << "Tick " << snapshot->tick << " | " << snapshot->players.size()
                                      << " player(s)";
                            for (const auto& player : snapshot->players)
                                std::cout << " | " << player.id << (player.id == session ? "*" : "")
                                          << " (" << player.x << ", " << player.y << ')';
                            std::cout << std::endl;
                            next_print = now + 250ms;
                        }
                    }
                }
            }
        }
        if (session != 0) {
            if (exercise_reliable && !reset_sent)
                reset_sent = link.queue(reset_channel, {1});
            if (exercise_reliable && !echo_sent)
                echo_sent = link.queue(test_channel, echo);
        }
        link.flush(now, session, [&](const auto& bytes) { socket.send(bytes, server); });
        if (link.failed())
            throw std::runtime_error("Reliable packet delivery could not be confirmed within five seconds");
        if (now - last_snapshot >= idle_timeout)
            throw std::runtime_error("No snapshots received for five seconds");
        std::this_thread::sleep_until(now + 5ms);
    }
    if (session == 0)
        throw std::runtime_error("No snapshot received before the client ended");
    if (exercise_reliable && !(reset_confirmed && echo_confirmed))
        throw std::runtime_error("Reliable demo did not receive both confirmations");
}

unsigned number(std::string_view value, unsigned min, unsigned max) {
    unsigned result{};
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end || result < min || result > max)
        throw std::runtime_error("Numeric argument out of range: " + std::string(value));
    return result;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view mode = argc > 1 ? argv[1] : "";
        if (mode == "server" && argc <= 5) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 2 ? number(argv[2], 1, 65535) : 45000);
            const unsigned rate = argc > 4 ? number(argv[4], 1, 120) : 20;
            run_server(argc > 3 ? argv[3] : "127.0.0.1", port, rate);
        } else if (mode == "client" && argc <= 7) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 3 ? number(argv[3], 1, 65535) : 45000);
            const unsigned duration = argc > 4 ? number(argv[4], 1, 86400) : 0;
            const auto direction = static_cast<std::uint8_t>(argc > 5 ? number(argv[5], 0, 15) : 0);
            if (argc > 6 && std::string_view(argv[6]) != "verify")
                throw std::runtime_error("Expected verify as the final argument");
            run_client(argc > 2 ? argv[2] : "127.0.0.1", port, duration, direction, argc > 6);
        } else {
            std::cout << "apexnet server [port] [bind-ip] [tick-hz]\n"
                      << "apexnet client [server-ip] [port] [duration-seconds] [direction-mask] [verify]\n";
            return argc == 1 ? 0 : 1;
        }
    } catch (const std::exception& error) {
        std::cerr << "ApexNet: " << error.what() << '\n';
        return 1;
    }
}
