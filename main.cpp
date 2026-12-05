#include <winsock2.h>
#include <ws2tcpip.h>
#include <conio.h>

#include "apexnet.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto tick_interval = 50ms;
constexpr auto idle_timeout = 5s;
constexpr auto retry_interval = 200ms;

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
    SOCKET handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

    UdpSocket() {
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

    std::optional<apexnet::Bytes> receive(sockaddr_in& source) const {
        std::array<std::uint8_t, 512> buffer{};
        int source_length = sizeof(source);
        const int size = recvfrom(handle, reinterpret_cast<char*>(buffer.data()),
                                  static_cast<int>(buffer.size()), 0,
                                  reinterpret_cast<sockaddr*>(&source), &source_length);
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

    void send(const apexnet::Bytes& bytes, const sockaddr_in& destination) const {
        const int size = sendto(handle, reinterpret_cast<const char*>(bytes.data()),
                                static_cast<int>(bytes.size()), 0,
                                reinterpret_cast<const sockaddr*>(&destination),
                                sizeof(destination));
        if (size == SOCKET_ERROR) {
            const int error = WSAGetLastError();
            if (error != WSAEWOULDBLOCK && error != WSAENOBUFS &&
                error != WSAECONNRESET && error != WSAEHOSTUNREACH &&
                error != WSAENETUNREACH)
                socket_error("sendto");
        }
    }
};

sockaddr_in endpoint(const char* ip, std::uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &address.sin_addr) != 1)
        throw std::runtime_error("Expected an IPv4 address");
    return address;
}

bool same_endpoint(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_port == b.sin_port && a.sin_addr.s_addr == b.sin_addr.s_addr;
}

struct Peer {
    sockaddr_in address;
    apexnet::Player player;
    apexnet::Input input;
    Clock::time_point last_input;
    std::optional<std::uint32_t> last_reliable{};

    void accept(const UdpSocket& socket, apexnet::Reliable message) {
        if (message.id.player != player.id)
            return;
        if (message.id.sequence == last_reliable.value_or(0) + 1) {
            player.x = 400;
            player.y = 300;
            last_reliable = message.id.sequence;
        } else if (last_reliable != message.id.sequence) {
            return;
        }
        socket.send(apexnet::encode(message.id), address);
    }
};

void run_server(const char* ip, std::uint16_t port) {
    UdpSocket socket;
    const auto address = endpoint(ip, port);
    if (bind(socket.handle, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) == SOCKET_ERROR)
        socket_error("bind");
    socket.nonblocking();
    std::cout << "ApexNet server listening on " << ip << ':' << port << std::endl;

    std::vector<Peer> peers;
    std::uint32_t next_id = 1;
    std::uint32_t tick = 0;
    for (;;) {
        const auto now = Clock::now();
        peers.erase(std::remove_if(peers.begin(), peers.end(), [&](const Peer& peer) {
            return now - peer.last_input >= idle_timeout;
        }), peers.end());

        for (int i = 0; i < 256; ++i) {
            sockaddr_in source{};
            const auto bytes = socket.receive(source);
            if (!bytes)
                break;
            auto peer = std::find_if(peers.begin(), peers.end(), [&](const Peer& existing) {
                return same_endpoint(existing.address, source);
            });
            if (const auto message = apexnet::decode_reliable(*bytes)) {
                if (peer != peers.end())
                    peer->accept(socket, *message);
                continue;
            }
            const auto input = apexnet::decode_input(*bytes);
            if (!input)
                continue;
            if (peer == peers.end()) {
                if (peers.size() < apexnet::max_players) {
                    peers.push_back({source, {next_id++, 400, 300}, *input, now});
                    std::cout << "Player " << peers.back().player.id << " joined" << std::endl;
                }
            } else if (apexnet::newer(input->sequence, peer->input.sequence)) {
                peer->input = *input;
                peer->last_input = now;
            }
        }

        apexnet::Snapshot snapshot{++tick, 0, {}};
        for (auto& peer : peers) {
            const unsigned direction = now - peer.last_input < 250ms ? peer.input.direction : 0;
            const int dx = ((direction & 2) != 0) - ((direction & 1) != 0);
            const int dy = ((direction & 8) != 0) - ((direction & 4) != 0);
            const int speed = dx && dy ? 4 : 6;
            peer.player.x = static_cast<std::uint16_t>(std::clamp(peer.player.x + dx * speed, 0, 799));
            peer.player.y = static_cast<std::uint16_t>(std::clamp(peer.player.y + dy * speed, 0, 599));
            snapshot.players.push_back(peer.player);
        }
        for (const auto& peer : peers) {
            snapshot.recipient = peer.player.id;
            socket.send(apexnet::encode(snapshot), peer.address);
        }
        std::this_thread::sleep_until(now + tick_interval);
    }
}

void run_client(const char* ip, std::uint16_t port, unsigned duration, std::uint8_t direction) {
    UdpSocket socket;
    socket.nonblocking();
    auto server = endpoint(ip, port);
    // Bind before the first receive, including on Winsock implementations that
    // require an explicit bind for an unconnected socket.
    auto local = endpoint("0.0.0.0", 0);
    if (bind(socket.handle, reinterpret_cast<const sockaddr*>(&local),
             sizeof(local)) == SOCKET_ERROR)
        socket_error("bind");

    if (duration == 0)
        std::cout << "WASD sets direction, Space stops, R resets to spawn, Q quits." << std::endl;
    auto last_snapshot = Clock::now();
    auto next_print = last_snapshot;
    const auto deadline = last_snapshot + std::chrono::seconds(duration);
    std::optional<std::uint32_t> previous_tick;
    std::optional<std::uint32_t> player_id;
    std::uint32_t reliable_sequence = 1;
    unsigned queued_resets = 0;
    auto next_retry = last_snapshot;
    auto first_attempt = last_snapshot;
    bool awaiting_ack = false;
    std::uint32_t sequence = 0;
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
                    if (queued_resets < 32) {
                        ++queued_resets;
                        direction = 0;
                    } else {
                        std::cout << "Reset queue is full." << std::endl;
                    }
                    break;
                case 'q': return;
                }
            }
        }
        socket.send(apexnet::encode(apexnet::Input{++sequence, direction}), server);
        if (player_id && queued_resets > 0 && now >= next_retry) {
            if (!awaiting_ack) {
                first_attempt = now;
                awaiting_ack = true;
            }
            socket.send(apexnet::encode(apexnet::Reliable{
                {*player_id, reliable_sequence}, apexnet::Action::reset_spawn}), server);
            next_retry = now + retry_interval;
        }
        for (int i = 0; i < 256; ++i) {
            sockaddr_in source{};
            const auto bytes = socket.receive(source);
            if (!bytes)
                break;
            if (!same_endpoint(server, source))
                continue;
            if (const auto ack = apexnet::decode_ack(*bytes)) {
                if (awaiting_ack && player_id == ack->player && reliable_sequence == ack->sequence) {
                    ++reliable_sequence;
                    --queued_resets;
                    awaiting_ack = false;
                    next_retry = now;
                    std::cout << "Reset acknowledged." << std::endl;
                }
                continue;
            }
            const auto snapshot = apexnet::decode_snapshot(*bytes);
            if (!snapshot || (previous_tick && !apexnet::newer(snapshot->tick, *previous_tick)))
                continue;
            previous_tick = snapshot->tick;
            last_snapshot = now;
            if (player_id && *player_id != snapshot->recipient) {
                if (awaiting_ack) {
                    --queued_resets;
                    std::cout << "Player session changed. Reset delivery is unconfirmed." << std::endl;
                }
                awaiting_ack = false;
                reliable_sequence = 1;
                next_retry = now;
            }
            player_id = snapshot->recipient;
            if (now >= next_print) {
                std::cout << "Tick " << snapshot->tick << " | " << snapshot->players.size()
                          << " player(s)";
                for (const auto& player : snapshot->players)
                    std::cout << " | " << player.id << (player.id == snapshot->recipient ? "*" : "")
                              << " (" << player.x << ", " << player.y << ')';
                std::cout << std::endl;
                next_print = now + 250ms;
            }
        }
        if (awaiting_ack && now - first_attempt >= idle_timeout)
            throw std::runtime_error("Reset delivery could not be confirmed within five seconds");
        if (now - last_snapshot >= idle_timeout)
            throw std::runtime_error("No snapshots received for five seconds");
        std::this_thread::sleep_until(now + tick_interval);
    }
    if (!previous_tick)
        throw std::runtime_error("No snapshot received before the client ended");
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
        if (mode == "server" && argc <= 4) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 2 ? number(argv[2], 1, 65535) : 45000);
            run_server(argc > 3 ? argv[3] : "127.0.0.1", port);
        } else if (mode == "client" && argc <= 6) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 3 ? number(argv[3], 1, 65535) : 45000);
            const unsigned duration = argc > 4 ? number(argv[4], 1, 86400) : 0;
            const auto direction = static_cast<std::uint8_t>(argc > 5 ? number(argv[5], 0, 15) : 0);
            run_client(argc > 2 ? argv[2] : "127.0.0.1", port, duration, direction);
        } else {
            std::cout << "apexnet server [port] [bind-ipv4]\n"
                      << "apexnet client [server-ipv4] [port] [duration-seconds] [direction-mask]\n";
            return argc == 1 ? 0 : 1;
        }
    } catch (const std::exception& error) {
        std::cerr << "ApexNet: " << error.what() << '\n';
        return 1;
    }
}
