#include <winsock2.h>
#include <ws2tcpip.h>
#include <conio.h>

#include "transport.hpp"
#include "simulation.hpp"
#include "replication.hpp"
#include "lobby.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <iostream>
#include <iterator>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto client_interval = 20ms;
constexpr auto idle_timeout = 5s;
constexpr auto heartbeat_interval = 1s;
constexpr auto handshake_interval = 300ms;
constexpr auto recovery_window = 20s;
constexpr std::uint8_t state_channel = 0;
constexpr std::uint8_t reset_channel = 1;
constexpr std::uint8_t test_channel = 2;
constexpr std::uint8_t tag_channel = 4;
constexpr std::uint8_t receipt_channel = 3;
constexpr std::uint8_t event_channel = 5;
constexpr std::uint8_t rpc_channel = 6;
constexpr std::uint16_t lobby_rpc = 100;
constexpr std::uint16_t player_type = 1, marker_type = 2;
constexpr std::uint32_t interest_radius = 240000;
enum Method : std::uint16_t { spawn_marker = 1, delete_marker, transfer_marker, set_score };

double milliseconds(Clock::time_point time, Clock::time_point epoch) {
    return std::chrono::duration<double, std::milli>(time - epoch).count();
}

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

struct DirectRoute {
    std::uint32_t player;
    std::uint32_t session;
    Endpoint address;
    bool can_send;
    std::optional<std::uint32_t> last_wave;
};

struct RoomStatus {
    std::uint32_t room = 0;
    std::uint32_t host = 0;
    std::uint64_t key = 0;
    bool spectator = false;
    bool blue = false;
    std::vector<DirectRoute> routes;
};

void append_key(apexnet::Bytes& bytes, std::uint64_t key) {
    apexnet::append(bytes, static_cast<std::uint32_t>(key >> 32), 4);
    apexnet::append(bytes, static_cast<std::uint32_t>(key), 4);
}

std::uint64_t read_key(const apexnet::Bytes& bytes, std::size_t offset) {
    return (static_cast<std::uint64_t>(apexnet::read(bytes, offset, 4)) << 32) |
           apexnet::read(bytes, offset + 4, 4);
}

std::optional<RoomStatus> decode_status(const apexnet::Bytes& data, int family) {
    if (data.size() < 18 || data[0] != 'L' || data[17] > 3)
        return std::nullopt;
    RoomStatus status{apexnet::read(data, 1, 4), apexnet::read(data, 5, 4), read_key(data, 9),
                      (data[17] & 1) != 0, (data[17] & 2) != 0, {}};
    std::size_t offset = 18;
    while (offset < data.size()) {
        if (data.size() - offset < 12 || status.routes.size() >= 8)
            return std::nullopt;
        const auto player = apexnet::read(data, offset, 4);
        const auto session = apexnet::read(data, offset + 4, 4);
        const auto port = static_cast<std::uint16_t>(apexnet::read(data, offset + 8, 2));
        const auto permitted = data[offset + 10];
        const auto length = data[offset + 11];
        offset += 12;
        if (length == 0 || length > data.size() - offset || permitted > 1 || port == 0)
            return std::nullopt;
        const std::string host(data.begin() + offset, data.begin() + offset + length);
        offset += length;
        if (family == AF_INET && host.find(':') != std::string::npos)
            continue;
        if (family == AF_INET6 && host.find(':') == std::string::npos)
            continue;
        try {
            status.routes.push_back({player, session, endpoint(host.c_str(), port), permitted != 0, {}});
        } catch (const std::runtime_error&) {
            return std::nullopt;
        }
    }
    return status;
}

struct Peer {
    Endpoint address;
    apexnet::Player player;
    std::uint64_t nonce;
    Clock::time_point last_heartbeat;
    apexnet::MovementHistory movement{};
    apexnet::Link link{};
    bool session_confirmed = false;
    std::optional<std::uint32_t> last_probe;
    Clock::time_point next_tag{};
    Clock::time_point next_event{};
    apexnet::WorldPublisher publisher{};
    std::uint32_t transport_session = 0;
    std::uint64_t recovery_key = 0;
    std::optional<Clock::time_point> recovery_until;
    bool ever_confirmed = false;
};

apexnet::Bytes encode_status(const apexnet::Lobby& lobby, const Peer& viewer,
                             const std::vector<Peer>& peers) {
    const auto* room = lobby.room(viewer.player.id);
    const auto* member = lobby.member(viewer.player.id);
    apexnet::Bytes bytes{'L'};
    apexnet::append(bytes, room ? room->id : 0, 4);
    apexnet::append(bytes, room ? room->host : 0, 4);
    append_key(bytes, room ? room->direct_key : 0);
    bytes.push_back(member ? (member->spectator ? 1 : 0) |
                             (member->team == apexnet::Team::blue ? 2 : 0) : 0);
    if (!room || !room->direct)
        return bytes;
    for (const auto& peer : peers) {
        if (!peer.session_confirmed || peer.player.id == viewer.player.id ||
            !lobby.together(peer.player.id, viewer.player.id))
            continue;
        char host[NI_MAXHOST], service[NI_MAXSERV];
        if (getnameinfo(peer.address.address(), peer.address.size, host, sizeof(host), service,
                        sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV) != 0)
            continue;
        std::string name(host);
        if (viewer.address.storage.ss_family == AF_INET && name.substr(0, 7) == "::ffff:")
            name.erase(0, 7);
        if (name.size() > 255)
            continue;
        apexnet::append(bytes, peer.player.id, 4);
        apexnet::append(bytes, peer.transport_session, 4);
        apexnet::append(bytes, static_cast<std::uint32_t>(std::stoul(service)), 2);
        bytes.push_back(lobby.playing(peer.player.id) ? 1 : 0);
        bytes.push_back(static_cast<std::uint8_t>(name.size()));
        bytes.insert(bytes.end(), name.begin(), name.end());
    }
    return bytes;
}

apexnet::RpcRouter demo_rpcs(apexnet::EntityStore& markers, const std::vector<Peer>& peers,
                            const apexnet::Lobby& lobby) {
    using apexnet::Rpc;
    const auto reply = [](const Rpc& request, bool success) {
        return Rpc{request.method, request.request, request.entity, {static_cast<std::uint8_t>(success)}};
    };
    const auto find_peer = [&peers](std::uint32_t id) {
        return std::find_if(peers.begin(), peers.end(), [id](const Peer& peer) {
            return peer.session_confirmed && peer.player.id == id;
        });
    };
    apexnet::RpcRouter router;
    router.add(spawn_marker, [&, reply, find_peer](std::uint32_t caller, const Rpc& request) {
        const auto peer = find_peer(caller);
        if (peer == peers.end() || request.entity != 0 || !request.arguments.empty() ||
            markers.entities().size() >= apexnet::entity_limit - apexnet::max_players)
            return reply(request, false);
        const auto& player = peer->movement.latest();
        const auto id = markers.spawn(marker_type, player.id, player.x, player.y);
        auto response = reply(request, id.has_value());
        response.entity = id.value_or(0);
        return response;
    });
    router.add(delete_marker, [&markers, reply](std::uint32_t caller, const Rpc& request) {
        return reply(request, request.arguments.empty() && markers.destroy(request.entity, caller));
    });
    router.add(transfer_marker, [&, reply, find_peer](std::uint32_t caller, const Rpc& request) {
        if (request.arguments.size() != 4)
            return reply(request, false);
        const auto target = apexnet::read(request.arguments, 0, 4);
        const auto recipient = find_peer(target);
        const auto* marker = markers.find(request.entity);
        const bool allowed = target != caller && recipient != peers.end() && marker &&
            lobby.playing(target) && lobby.together(caller, target) &&
            apexnet::in_interest(*marker, recipient->movement.latest(), interest_radius);
        return reply(request, allowed && markers.transfer(request.entity, caller, target));
    });
    router.add(set_score, [&markers, reply](std::uint32_t caller, const Rpc& request) {
        if (request.arguments.size() != 4)
            return reply(request, false);
        const auto value = apexnet::read(request.arguments, 0, 4);
        return reply(request, value <= 1000000 && markers.set(request.entity, caller, 1,
                                                             static_cast<std::int32_t>(value)));
    });
    return router;
}

std::uint64_t new_nonce() {
    std::random_device random;
    const auto value = (static_cast<std::uint64_t>(random()) << 32) | random();
    return value == 0 ? 1 : value;
}

template<class Number>
bool parse_number(std::string_view text, Number& value) {
    if (text.empty())
        return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

std::string lobby_command(apexnet::Lobby& lobby, std::uint32_t player, const apexnet::Bytes& bytes) {
    if (bytes.empty() || bytes.size() > 80)
        return "Invalid lobby command.";
    std::istringstream input(std::string(bytes.begin(), bytes.end()));
    std::vector<std::string> words;
    for (std::string word; input >> word;)
        words.push_back(std::move(word));
    if (words.empty())
        return "Invalid lobby command.";
    const auto& command = words[0];
    if ((command == "rooms" || command == "members") && words.size() <= 2) {
        unsigned page = 1;
        if (words.size() == 2 && (!parse_number(words[1], page) || page == 0))
            return "Invalid page.";
        std::vector<std::string> lines;
        std::string result;
        if (command == "rooms") {
            result = "Public rooms";
            for (const auto& pair : lobby.rooms()) {
                const auto& room = pair.second;
                if (room.invite == 0)
                    lines.push_back(std::to_string(room.id) + " " + room.name + " " +
                                    std::to_string(room.members.size()) + "/" + std::to_string(room.capacity) +
                                    (room.direct ? " p2p" : ""));
            }
        } else {
            const auto* room = lobby.room(player);
            if (!room)
                return "Join a room to see its members.";
            result = "Members of " + room->name;
            for (const auto& member : room->members)
                lines.push_back(std::to_string(member.player) +
                    (member.spectator ? " spectator" : member.team == apexnet::Team::red ? " red" : " blue") +
                    (room->host == member.player ? " host" : "") + (member.online ? "" : " recovering"));
        }
        const std::size_t pages = std::max<std::size_t>(1, (lines.size() + 7) / 8);
        if (page > pages)
            return "Page does not exist.";
        result += " (page " + std::to_string(page) + "/" + std::to_string(pages) + ")";
        for (std::size_t i = (page - 1) * 8; i < std::min<std::size_t>(lines.size(), page * 8); ++i)
            result += "\n" + lines[i];
        return result;
    }
    if (command == "leave" && words.size() == 1) {
        lobby.leave(player);
        return "Left the room.";
    }
    if (command == "create" && (words.size() == 3 || words.size() == 4) &&
        (words[1] == "public" || words[1] == "private") &&
        (words.size() == 3 || words[3] == "p2p") &&
        words[2].find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
            == std::string::npos) {
        const auto key = words[1] == "private" ? new_nonce() : 0;
        const auto id = lobby.create(player, words[2], key, words.size() == 4, new_nonce());
        if (!id)
            return "Room could not be created.";
        return "Created room " + std::to_string(*id) +
               (key ? " invite " + std::to_string(key) : "") + ".";
    }
    if (command == "match" && (words.size() == 1 || (words.size() == 2 && words[1] == "p2p"))) {
        const auto id = lobby.match(player, words.size() == 2, new_nonce());
        return id ? "Matched room " + std::to_string(*id) + "." : "No match available.";
    }
    if ((command == "join" || command == "spectate") && (words.size() == 2 || words.size() == 3)) {
        std::uint32_t id = 0;
        std::uint64_t key = 0;
        if (!parse_number(words[1], id) || (words.size() == 3 && !parse_number(words[2], key)))
            return "Invalid room ID or invite.";
        return lobby.join(player, id, key, command == "spectate")
            ? "Joined room " + std::to_string(id) + (command == "spectate" ? " as spectator." : ".")
            : "Room unavailable or invite invalid.";
    }
    if (command == "team" && (words.size() == 2 || words.size() == 3) &&
        (words[1] == "red" || words[1] == "blue")) {
        auto target = player;
        if (words.size() == 3 && !parse_number(words[2], target))
            return "Invalid player ID.";
        return lobby.set_team(player, target, words[1] == "red" ? apexnet::Team::red : apexnet::Team::blue)
            ? "Team updated." : "Team change denied.";
    }
    return "Commands: rooms [PAGE], members [PAGE], create public|private NAME [p2p], join ID [INVITE], "
           "spectate ID [INVITE], match [p2p], team red|blue [PLAYER], leave";
}

void run_discovery(std::uint16_t port, const char* target) {
    using Kind = apexnet::ControlKind;
    const auto destination = endpoint(target ? target : "255.255.255.255", port);
    const auto family = destination.storage.ss_family;
    UdpSocket socket(family);
    if (!target) {
        const BOOL enabled = TRUE;
        if (setsockopt(socket.handle, SOL_SOCKET, SO_BROADCAST,
                       reinterpret_cast<const char*>(&enabled), sizeof(enabled)) == SOCKET_ERROR)
            socket_error("setsockopt SO_BROADCAST");
    }
    const auto local = endpoint(family == AF_INET ? "0.0.0.0" : "::", 0);
    socket.bind_to(local);
    socket.nonblocking();
    const auto nonce = new_nonce();
    const auto request = apexnet::encode(apexnet::Control{Kind::discover, nonce});
    const auto loopback = endpoint("127.0.0.1", port);
    std::vector<Endpoint> seen;
    auto next_probe = Clock::now();
    const auto deadline = next_probe + 1200ms;
    while (Clock::now() < deadline) {
        const auto now = Clock::now();
        if (now >= next_probe) {
            socket.send(request, destination);
            if (!target)
                socket.send(request, loopback);
            next_probe = now + 400ms;
        }
        for (int i = 0; i < 256; ++i) {
            Endpoint source;
            const auto bytes = socket.receive(source);
            if (!bytes)
                break;
            const auto offer = apexnet::decode_control(*bytes);
            if (!offer || offer->kind != Kind::offer || offer->nonce != nonce ||
                (target && !same_endpoint(source, destination)))
                continue;
            if (std::any_of(seen.begin(), seen.end(), [&](const Endpoint& address) {
                    return same_endpoint(address, source);
                }))
                continue;
            char host[NI_MAXHOST], service[NI_MAXSERV];
            if (getnameinfo(source.address(), source.size, host, sizeof(host), service,
                            sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV) != 0)
                continue;
            seen.push_back(source);
            std::cout << '[' << host << "]:" << service << " | " << offer->players << '/'
                      << offer->capacity << " players | " << offer->tick_rate << " Hz | "
                      << (apexnet::compatible(*offer) ? "compatible" : "incompatible") << std::endl;
        }
        std::this_thread::sleep_for(10ms);
    }
    if (seen.empty())
        std::cout << "No ApexNet servers replied." << std::endl;
}

void run_server(const char* ip, std::uint16_t port, unsigned tick_rate, unsigned capacity) {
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
              << " at " << tick_rate << " Hz, capacity " << capacity << std::endl;

    const auto interval = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(1.0 / tick_rate));
    std::vector<Peer> peers;
    apexnet::EntityStore markers;
    apexnet::Lobby lobby(capacity);
    const auto rpcs = demo_rpcs(markers, peers, lobby);
    std::uint32_t next_id = std::random_device{}() & (apexnet::game_entity_bit - 1);
    std::uint64_t issued_sessions = 0;
    const auto allocate_session = [&]() -> std::uint32_t {
        if (issued_sessions == apexnet::game_entity_bit - 1)
            return 0;
        if (++next_id == apexnet::game_entity_bit)
            next_id = 1;
        ++issued_sessions;
        return next_id;
    };
    std::uint32_t tick = 0;
    const auto epoch = Clock::now();
    auto next_tick = epoch;
    auto next_roster = epoch;
    for (;;) {
        const auto now = Clock::now();
        peers.erase(std::remove_if(peers.begin(), peers.end(), [&](Peer& peer) {
            if (!peer.recovery_until && (peer.link.failed() || now - peer.last_heartbeat >= idle_timeout)) {
                if (peer.ever_confirmed) {
                    lobby.set_online(peer.player.id, false);
                    peer.session_confirmed = false;
                    peer.recovery_until = now + recovery_window;
                } else {
                    return true;
                }
            }
            if (peer.recovery_until && now >= *peer.recovery_until) {
                markers.disconnect(peer.player.id);
                lobby.leave(peer.player.id);
                return true;
            }
            return false;
        }), peers.end());

        for (int i = 0; i < 256; ++i) {
            Endpoint source;
            const auto bytes = socket.receive(source);
            if (!bytes)
                break;
            auto peer = std::find_if(peers.begin(), peers.end(), [&](const Peer& existing) {
                return !existing.recovery_until && same_endpoint(existing.address, source);
            });
            if (const auto control = apexnet::decode_control(*bytes)) {
                using Kind = apexnet::ControlKind;
                const auto reply = [&](Kind kind, std::uint32_t id = 0, const Peer* identity = nullptr) {
                    apexnet::Control message{kind, control->nonce, id};
                    if (kind == Kind::offer) {
                        message.players = static_cast<std::uint16_t>(std::count_if(
                            peers.begin(), peers.end(), [](const Peer& p) { return p.session_confirmed; }));
                        message.capacity = static_cast<std::uint16_t>(capacity);
                        message.tick_rate = static_cast<std::uint16_t>(tick_rate);
                    }
                    if (identity) {
                        message.tick_rate = static_cast<std::uint16_t>(tick_rate);
                        message.player_id = identity->player.id;
                        message.recovery_key = identity->recovery_key;
                    }
                    if (kind == Kind::pong)
                        apexnet::set_clock_stamp(message, static_cast<std::uint64_t>(
                            milliseconds(Clock::now(), epoch)));
                    message.probe = control->probe;
                    socket.send(apexnet::encode(message), source);
                };
                const bool matches = peer != peers.end() && peer->nonce == control->nonce &&
                    peer->transport_session == control->session;
                switch (control->kind) {
                case Kind::discover:
                    if (control->session == 0)
                        reply(Kind::offer);
                    break;
                case Kind::hello:
                    if (control->session != 0)
                        break;
                    if (!apexnet::compatible(*control)) {
                        reply(Kind::incompatible);
                    } else if (peer != peers.end() && peer->nonce == control->nonce) {
                        reply(Kind::welcome, peer->transport_session, &*peer);
                    } else {
                        auto saved = std::find_if(peers.begin(), peers.end(), [&](const Peer& candidate) {
                            return control->recovery_key != 0 && candidate.recovery_key == control->recovery_key;
                        });
                        if (saved != peers.end() && (peer == peers.end() || peer == saved)) {
                            const auto id = allocate_session();
                            if (id == 0) {
                                reply(Kind::full);
                                break;
                            }
                            saved->address = source;
                            saved->nonce = control->nonce;
                            saved->transport_session = id;
                            saved->last_heartbeat = now;
                            saved->last_probe.reset();
                            saved->session_confirmed = false;
                            saved->recovery_until.reset();
                            saved->link = apexnet::Link{};
                            saved->publisher = apexnet::WorldPublisher{};
                            reply(Kind::welcome, id, &*saved);
                        } else if (peer == peers.end()) {
                            if (peers.size() >= capacity) {
                                reply(Kind::full);
                                break;
                            }
                            const auto id = allocate_session();
                            if (id == 0) {
                                reply(Kind::full);
                                break;
                            }
                            peers.push_back({source, apexnet::spawn(id), control->nonce, now});
                            auto& joined = peers.back();
                            joined.transport_session = id;
                            do {
                                joined.recovery_key = new_nonce();
                            } while (std::any_of(peers.begin(), std::prev(peers.end()), [&](const Peer& other) {
                                return other.recovery_key == joined.recovery_key;
                            }));
                            reply(Kind::welcome, id, &joined);
                        }
                    }
                    break;
                case Kind::ping:
                    if (matches && apexnet::compatible(*control)) {
                        if (!peer->last_probe || apexnet::newer(control->probe, *peer->last_probe)) {
                            if (!peer->session_confirmed) {
                                if (!peer->ever_confirmed) {
                                    peer->movement.reset(tick, peer->player);
                                    lobby.join(peer->player.id, 1, 0, false);
                                } else {
                                    peer->movement.reset(tick, peer->movement.latest());
                                }
                                lobby.set_online(peer->player.id, true);
                                peer->ever_confirmed = true;
                            }
                            peer->last_probe = control->probe;
                            peer->last_heartbeat = now;
                            peer->session_confirmed = true;
                        }
                        reply(Kind::pong, control->session);
                    }
                    break;
                case Kind::disconnect:
                    if (control->session != 0 && (matches || peer == peers.end()))
                        reply(Kind::disconnected, control->session);
                    if (matches) {
                        markers.disconnect(peer->player.id);
                        lobby.leave(peer->player.id);
                        peers.erase(peer);
                    }
                    break;
                default:
                    break;
                }
                continue;
            }
            auto packet = apexnet::decode_datagram(*bytes);
            if (!packet || peer == peers.end() || !peer->session_confirmed ||
                packet->session != peer->transport_session)
                continue;
            for (auto& message : peer->link.receive(std::move(*packet))) {
                if (message.channel == rpc_channel) {
                    if (const auto request = apexnet::decode_rpc(message.payload)) {
                        auto result = apexnet::Rpc{request->method, request->request, request->entity, {0}};
                        if (request->method == lobby_rpc) {
                            const auto id = peer->player.id;
                            const auto* previous = lobby.room(id);
                            const auto room_id = previous ? previous->id : 0;
                            const auto text = lobby_command(lobby, id, request->arguments);
                            result.arguments.assign(text.begin(), text.end());
                            const auto* current = lobby.room(id);
                            if (room_id != (current ? current->id : 0)) {
                                markers.disconnect(id);
                                peer->movement.reset(tick, apexnet::spawn(id));
                            }
                            next_roster = now;
                        } else if (lobby.playing(peer->player.id)) {
                            result = rpcs.invoke(peer->player.id, *request);
                        }
                        peer->link.queue(rpc_channel, apexnet::encode_rpc(result));
                    }
                    continue;
                }
                if (!lobby.playing(peer->player.id) && message.channel != receipt_channel &&
                    message.channel != test_channel)
                    continue;
                if (message.channel == state_channel) {
                    if (const auto inputs = apexnet::decode_inputs(message.payload))
                        for (const auto& input : *inputs)
                            peer->movement.submit(input, tick_rate);
                } else if (message.channel == receipt_channel) {
                    if (message.payload == apexnet::Bytes{0})
                        peer->publisher.acknowledge(std::nullopt);
                    else if (message.payload.size() == 5 && message.payload.front() == 1)
                        peer->publisher.acknowledge(apexnet::read(message.payload, 1, 4));
                } else if (message.channel == event_channel && now >= peer->next_event) {
                    const auto event = apexnet::decode_event(message.payload);
                    if (lobby.room(peer->player.id)->direct || !event || event->type != 1 ||
                        event->payload != apexnet::Bytes{42})
                        continue;
                    peer->next_event = now + 200ms;
                    const auto source = peer->movement.latest();
                    const apexnet::Entity origin{source.id, player_type, source.id, source.x, source.y, {}};
                    const auto payload = apexnet::encode_event({event->type, source.id, event->payload});
                    for (auto& recipient : peers)
                        if (recipient.session_confirmed && lobby.together(source.id, recipient.player.id) &&
                            apexnet::in_interest(origin, recipient.movement.latest(), interest_radius))
                            recipient.link.queue(event_channel, payload);
                } else if (message.channel == reset_channel && message.payload == apexnet::Bytes{1}) {
                    peer->movement.teleport(apexnet::spawn(peer->player.id));
                    peer->link.queue(reset_channel, {1});
                } else if (message.channel == test_channel && message.payload.size() == 2500) {
                    peer->link.queue(test_channel, std::move(message.payload));
                } else if (message.channel == tag_channel && message.payload.size() == 4 &&
                           now >= peer->next_tag) {
                    peer->next_tag = now + 200ms;
                    const auto view_tick = apexnet::read(message.payload, 0, 4);
                    std::uint32_t target = 0;
                    std::uint64_t best = 56000ULL * 56000;
                    if (tick - view_tick <= apexnet::rollback_window(tick_rate) + 1) {
                        if (const auto* player = peer->movement.at(view_tick)) {
                            for (const auto& other : peers) {
                                if (!other.session_confirmed || other.player.id == player->id ||
                                    !lobby.playing(other.player.id) || !lobby.together(player->id, other.player.id))
                                    continue;
                                if (const auto* historical = other.movement.at(view_tick)) {
                                    const auto distance = apexnet::distance_squared(*player, *historical);
                                    if (distance <= best) {
                                        target = historical->id;
                                        best = distance;
                                    }
                                }
                            }
                        }
                    }
                    apexnet::Bytes result;
                    apexnet::append(result, view_tick, 4);
                    apexnet::append(result, target, 4);
                    peer->link.queue(tag_channel, std::move(result));
                }
            }
        }

        if (now >= next_tick) {
            ++tick;
            const auto time_ms = static_cast<std::uint64_t>(milliseconds(now, epoch));
            auto world = markers.entities();
            for (auto& peer : peers) {
                if (!peer.session_confirmed)
                    continue;
                peer.movement.advance(tick, tick_rate);
                if (!lobby.playing(peer.player.id))
                    continue;
                const auto& player = peer.movement.latest();
                world.emplace(player.id, apexnet::Entity{
                    player.id, player_type, player.id, player.x, player.y, {}});
            }
            for (auto& peer : peers) {
                if (!peer.session_confirmed)
                    continue;
                apexnet::WorldFrame frame{tick, peer.player.id, time_ms, {}};
                const auto* member = lobby.member(peer.player.id);
                const bool spectator = member && member->spectator;
                for (const auto& entity : world)
                    if (lobby.together(peer.player.id, entity.second.owner) &&
                        (spectator || apexnet::in_interest(entity.second, peer.movement.latest(), interest_radius)))
                        frame.entities.insert(entity);
                if (!frame.entities.count(peer.player.id)) {
                    const auto& player = peer.movement.latest();
                    frame.entities.emplace(player.id, apexnet::Entity{
                        player.id, player_type, player.id, player.x, player.y, {}});
                }
                peer.link.queue(state_channel, peer.publisher.publish(std::move(frame), 2 * tick_rate));
            }
            next_tick += interval;
            if (next_tick <= now)
                next_tick = now + interval;
        }
        if (now >= next_roster) {
            for (auto& peer : peers)
                if (peer.session_confirmed)
                    peer.link.queue(receipt_channel, encode_status(lobby, peer, peers));
            next_roster = now + 350ms;
        }
        for (auto& peer : peers)
            if (peer.session_confirmed)
                peer.link.flush(now, peer.transport_session,
                                [&](const auto& bytes) { socket.send(bytes, peer.address); });
        std::this_thread::sleep_until(std::min(next_tick, now + 5ms));
    }
}

void run_client(const char* ip, std::uint16_t port, unsigned duration, std::uint8_t direction,
                bool exercise_reliable, bool exercise_replication, std::string initial_command) {
    const auto server = endpoint(ip, port);
    const auto family = server.storage.ss_family;
    UdpSocket socket(family);
    socket.bind_to(endpoint(family == AF_INET ? "0.0.0.0" : "::", 0));
    socket.nonblocking();

    if (duration == 0)
        std::cout << "WASD moves, Space stops, F tags a nearby player, R resets, U tests echo, Q quits."
                  << "\nB spawns a marker, V sets its score, O transfers it, N destroys it, E waves."
                  << "\nPress : then type a lobby command. Try :rooms."
                  << std::endl;
    using Kind = apexnet::ControlKind;
    const auto start = Clock::now();
    auto last_heartbeat = start;
    auto next_control = start;
    auto next_input = start;
    auto next_print = start;
    const auto deadline = start + std::chrono::seconds(duration);
    auto nonce = new_nonce();
    std::uint32_t session = 0;
    std::uint32_t player_id = 0;
    std::uint64_t recovery_key = 0;
    bool resumed = false;
    RoomStatus room_status;
    std::uint32_t wave_sequence = 0;
    bool entering_command = false;
    std::string command;
    bool initial_sent = false;
    bool initial_done = initial_command.empty();
    std::uint32_t probe = 0;
    std::optional<std::uint32_t> last_pong;
    bool connected = false;
    bool saw_snapshot = false;
    bool reported_full = false;
    bool quitting = false;
    unsigned tick_rate = 20;
    apexnet::ServerClock server_clock;
    apexnet::Prediction prediction;
    apexnet::InterpolationBuffer interpolation;
    apexnet::WorldSubscriber subscriber;
    std::uint32_t rpc_request = 0;
    std::uint32_t exercise_marker = 0;
    bool marker_requested = false, score_requested = false, event_requested = false;
    bool event_received = false, delete_requested = false, marker_removed = false;
    std::optional<Clock::time_point> marker_ready;
    double probe_sent = 0;
    double view_time = 0;
    bool tag_requested = false;
    bool tag_sent = false;
    bool tag_confirmed = false;
    bool reset_sent = false;
    bool echo_sent = false;
    bool reset_confirmed = false;
    bool echo_confirmed = false;
    const apexnet::Bytes echo(2500, 42);
    apexnet::Link link;
    const auto call = [&](Method method, std::uint32_t entity = 0, apexnet::Bytes args = {}) {
        if (++rpc_request == 0)
            ++rpc_request;
        return link.queue(rpc_channel, apexnet::encode_rpc({method, rpc_request, entity, std::move(args)}));
    };
    const auto word = [](std::uint32_t value) {
        apexnet::Bytes bytes;
        apexnet::append(bytes, value, 4);
        return bytes;
    };
    const auto send_lobby = [&](const std::string& text) {
        return call(static_cast<Method>(lobby_rpc), 0, apexnet::Bytes(text.begin(), text.end()));
    };
    const auto wave = [&]() {
        if (!connected || room_status.room == 0 || room_status.spectator)
            return false;
        if (room_status.key == 0)
            return link.queue(event_channel, apexnet::encode_event({1, 0, {42}}));
        apexnet::Bytes data{'A', 'P', 1};
        apexnet::append(data, room_status.room, 4);
        append_key(data, room_status.key);
        apexnet::append(data, player_id, 4);
        apexnet::append(data, session, 4);
        apexnet::append(data, ++wave_sequence, 4);
        const auto event = apexnet::encode_event({1, player_id, {42}});
        data.insert(data.end(), event.begin(), event.end());
        for (const auto& route : room_status.routes)
            socket.send(data, route.address);
        event_received = true;
        std::cout << "Direct game event 1 from player " << player_id << '.' << std::endl;
        return true;
    };
    while (!quitting && (duration == 0 || Clock::now() < deadline)) {
        const auto now = Clock::now();
        if (duration == 0) {
            while (_kbhit()) {
                const int key = _getch();
                if (entering_command) {
                    if (key == '\r' || key == 27) {
                        std::cout << '\n';
                        if (key == '\r' && (!connected || !send_lobby(command)))
                            std::cout << "Lobby command could not be queued." << std::endl;
                        entering_command = false;
                    } else if (key == '\b' && !command.empty()) {
                        command.pop_back();
                        std::cout << "\b \b" << std::flush;
                    } else if (key >= 32 && key < 127 && command.size() < 80) {
                        command.push_back(static_cast<char>(key));
                        std::cout << static_cast<char>(key) << std::flush;
                    }
                    continue;
                }
                switch (key) {
                case ':':
                    command.clear();
                    entering_command = true;
                    std::cout << ':' << std::flush;
                    break;
                case 'a': direction = 1; break;
                case 'd': direction = 2; break;
                case 'w': direction = 4; break;
                case 's': direction = 8; break;
                case ' ': direction = 0; break;
                case 'f': tag_requested = true; break;
                case 'r':
                    if (!connected)
                        std::cout << "Waiting for the server." << std::endl;
                    else if (link.queue(reset_channel, {1}))
                        direction = 0;
                    else
                        std::cout << "Reset queue is full." << std::endl;
                    break;
                case 'u':
                    if (!connected)
                        std::cout << "Waiting for the server." << std::endl;
                    else if (!link.queue(test_channel, echo))
                        std::cout << "Test queue is full." << std::endl;
                    break;
                case 'b': case 'v': case 'o': case 'n': case 'e': {
                    const auto* frame = subscriber.latest();
                    if (!connected || !frame) {
                        std::cout << "Waiting for world state." << std::endl;
                        break;
                    }
                    if (key == 'b' || key == 'e') {
                        if (!(key == 'b' ? call(spawn_marker) : wave()))
                            std::cout << "Action queue is full." << std::endl;
                        break;
                    }
                    const auto marker = std::find_if(frame->entities.begin(), frame->entities.end(),
                        [&](const auto& entry) {
                            return entry.second.type == marker_type && entry.second.owner == player_id;
                        });
                    if (marker == frame->entities.end()) {
                        std::cout << "Spawn or receive an owned marker first." << std::endl;
                        break;
                    }
                    if (key == 'n') {
                        call(delete_marker, marker->first);
                    } else if (key == 'v') {
                        const auto& variables = marker->second.variables;
                        const auto score = variables.count(1) ? variables.at(1) : 0;
                        call(set_score, marker->first, word(static_cast<std::uint32_t>(score) + 1));
                    } else {
                        const auto recipient = std::find_if(frame->entities.begin(), frame->entities.end(),
                            [&](const auto& entry) {
                                const auto& other = entry.second;
                                return other.id != player_id && other.type == player_type &&
                                    apexnet::in_interest(marker->second,
                                        {other.id, other.x, other.y}, interest_radius);
                            });
                        if (recipient != frame->entities.end())
                            call(transfer_marker, marker->first, word(recipient->first));
                        else
                            std::cout << "No nearby recipient for this marker." << std::endl;
                    }
                    break;
                }
                case 'q': quitting = true; break;
                }
            }
        }
        if (quitting)
            break;
        for (int i = 0; i < 256; ++i) {
            Endpoint source;
            const auto bytes = socket.receive(source);
            if (!bytes)
                break;
            if (connected && room_status.key != 0 && bytes->size() >= 33 &&
                (*bytes)[0] == 'A' && (*bytes)[1] == 'P' && (*bytes)[2] == 1 &&
                apexnet::read(*bytes, 3, 4) == room_status.room && read_key(*bytes, 7) == room_status.key) {
                const auto sender = apexnet::read(*bytes, 15, 4);
                const auto sender_session = apexnet::read(*bytes, 19, 4);
                const auto sequence = apexnet::read(*bytes, 23, 4);
                const auto event = apexnet::decode_event(apexnet::Bytes(bytes->begin() + 27, bytes->end()));
                if (!event || event->sender != sender)
                    continue;
                for (auto& route : room_status.routes) {
                    if (route.can_send && route.player == sender && route.session == sender_session &&
                        same_endpoint(source, route.address) &&
                        (!route.last_wave || apexnet::newer(sequence, *route.last_wave))) {
                        route.last_wave = sequence;
                        std::cout << "Direct game event " << event->type << " from player "
                                  << sender << '.' << std::endl;
                        break;
                    }
                }
                continue;
            }
            if (!same_endpoint(server, source))
                continue;
            if (const auto control = apexnet::decode_control(*bytes)) {
                if (control->nonce != nonce)
                    continue;
                if (control->kind == Kind::incompatible && session == 0)
                    throw std::runtime_error("Server and client have no common transport version");
                if (control->kind == Kind::full && session == 0 && !reported_full) {
                    std::cout << "Server is full. Waiting for a slot." << std::endl;
                    reported_full = true;
                }
                if (control->kind == Kind::welcome && session == 0 && control->session != 0 &&
                    control->player_id != 0 && control->recovery_key != 0 &&
                    apexnet::compatible(*control) && control->tick_rate >= 1 && control->tick_rate <= 120) {
                    resumed = player_id == control->player_id && recovery_key == control->recovery_key;
                    if (!resumed && player_id != 0) {
                        initial_sent = false;
                        initial_done = initial_command.empty();
                    }
                    player_id = control->player_id;
                    recovery_key = control->recovery_key;
                    session = control->session;
                    tick_rate = control->tick_rate;
                    last_heartbeat = now;
                    next_control = now;
                }
                if (control->kind == Kind::pong && session != 0 && control->session == session &&
                    control->probe == probe &&
                    (!last_pong || apexnet::newer(control->probe, *last_pong))) {
                    last_pong = control->probe;
                    last_heartbeat = now;
                    server_clock.observe(probe_sent, milliseconds(now, start),
                                         static_cast<double>(apexnet::clock_stamp(*control)));
                    if (!connected)
                        std::cout << (resumed ? "Recovered" : "Connected") << " player " << player_id
                                  << " in session " << session << '.' << std::endl;
                    connected = true;
                }
                continue;
            }
            auto packet = apexnet::decode_datagram(*bytes);
            if (!packet || !connected || packet->session != session)
                continue;
            for (auto& message : link.receive(std::move(*packet))) {
                if (message.channel == reset_channel && message.payload == apexnet::Bytes{1}) {
                    reset_confirmed = true;
                    std::cout << "Ordered reset confirmed." << std::endl;
                } else if (message.channel == test_channel && message.payload == echo) {
                    echo_confirmed = true;
                    std::cout << "Unordered fragmented echo confirmed." << std::endl;
                } else if (message.channel == tag_channel && message.payload.size() == 8) {
                    const auto target = apexnet::read(message.payload, 4, 4);
                    tag_confirmed = true;
                    std::cout << "Historical tag at tick " << apexnet::read(message.payload, 0, 4)
                              << (target ? " reached player " + std::to_string(target) : " missed")
                              << '.' << std::endl;
                } else if (message.channel == rpc_channel) {
                    const auto reply = apexnet::decode_rpc(message.payload);
                    if (reply && reply->method == lobby_rpc) {
                        std::cout << std::string(reply->arguments.begin(), reply->arguments.end()) << std::endl;
                        if (initial_sent)
                            initial_done = true;
                    } else if (reply && reply->arguments.size() == 1) {
                        const bool accepted = reply->arguments[0] == 1;
                        std::cout << "RPC " << reply->method << (accepted ? " accepted" : " denied")
                                  << " for entity " << reply->entity << '.' << std::endl;
                        if (accepted && exercise_replication && reply->method == spawn_marker)
                            exercise_marker = reply->entity;
                    }
                } else if (message.channel == event_channel) {
                    if (const auto event = apexnet::decode_event(message.payload)) {
                        std::cout << "Game event " << event->type << " from player "
                                  << event->sender << '.' << std::endl;
                        event_received |= event->type == 1 && event->sender == player_id;
                    }
                } else if (message.channel == receipt_channel) {
                    auto status = decode_status(message.payload, family);
                    if (!status)
                        continue;
                    for (auto& incoming : status->routes)
                        for (const auto& existing : room_status.routes)
                            if (incoming.player == existing.player && incoming.session == existing.session &&
                                same_endpoint(incoming.address, existing.address))
                                incoming.last_wave = existing.last_wave;
                    if (status->room != room_status.room || status->host != room_status.host ||
                        status->spectator != room_status.spectator || status->blue != room_status.blue) {
                        if (status->room == 0) {
                            std::cout << "In the lobby with no active room." << std::endl;
                        } else {
                            std::cout << "Room " << status->room << " host " << status->host
                                      << (status->spectator ? " spectator" : status->blue ? " blue" : " red")
                                      << (status->key ? " p2p" : " dedicated") << '.' << std::endl;
                        }
                    }
                    room_status = std::move(*status);
                } else if (message.channel == state_channel) {
                    const auto* previous = subscriber.latest();
                    if (!subscriber.receive(message.payload, player_id))
                        continue;
                    const auto& frame = *subscriber.latest();
                    apexnet::Snapshot snapshot{frame.tick, frame.recipient, {}, frame.time_ms};
                    for (const auto& entry : frame.entities) {
                        const auto& entity = entry.second;
                        if (entity.type == player_type && entity.x <= 799000 && entity.y <= 599000) {
                            snapshot.players.push_back({entity.id, entity.x, entity.y});
                        } else if (entity.type == marker_type) {
                            const auto score = entity.variables.count(1) ? entity.variables.at(1) : 0;
                            const auto* old = [&]() -> const apexnet::Entity* {
                                if (!previous)
                                    return nullptr;
                                const auto found = previous->entities.find(entity.id);
                                return found == previous->entities.end() ? nullptr : &found->second;
                            }();
                            if (!old || old->owner != entity.owner || old->variables != entity.variables)
                                std::cout << "Marker " << entity.id << " owner " << entity.owner
                                          << " score " << score << '.' << std::endl;
                            if (entity.id == exercise_marker && score == 7 && !marker_ready)
                                marker_ready = now;
                        }
                    }
                    if (previous) {
                        for (const auto& entry : previous->entities) {
                            if (entry.second.type == marker_type && frame.entities.count(entry.first) == 0) {
                                std::cout << "Marker " << entry.first << " left the replica." << std::endl;
                                marker_removed |= entry.first == exercise_marker;
                            }
                        }
                    }
                    if (const auto* self = apexnet::find_player(snapshot, player_id)) {
                        prediction.reconcile(snapshot.tick, *self, tick_rate);
                        saw_snapshot = interpolation.push(std::move(snapshot), milliseconds(now, start));
                    }
                }
            }
        }
        if (session != 0 && (link.failed() || now - last_heartbeat >= idle_timeout)) {
            std::cout << "Connection timed out. Attempting session recovery." << std::endl;
            session = 0;
            nonce = new_nonce();
            probe = 0;
            last_pong.reset();
            connected = false;
            reported_full = false;
            reset_sent = reset_confirmed = false;
            echo_sent = echo_confirmed = false;
            tag_requested = tag_sent = tag_confirmed = false;
            link = apexnet::Link{};
            server_clock = apexnet::ServerClock{};
            prediction = apexnet::Prediction{};
            interpolation = apexnet::InterpolationBuffer{};
            subscriber = apexnet::WorldSubscriber{};
            room_status = RoomStatus{};
            if (!initial_done)
                initial_sent = false;
            exercise_marker = 0;
            marker_requested = score_requested = event_requested = false;
            event_received = delete_requested = marker_removed = false;
            marker_ready.reset();
            view_time = 0;
            next_control = now;
        }
        if (now >= next_control) {
            apexnet::Control control{session == 0 ? Kind::hello : Kind::ping, nonce, session};
            if (session != 0) {
                control.probe = ++probe;
                probe_sent = milliseconds(now, start);
            } else {
                control.recovery_key = recovery_key;
            }
            socket.send(apexnet::encode(control), server);
            next_control = now + (session == 0 ? handshake_interval : heartbeat_interval);
        }
        if (connected) {
            if (!initial_sent && !initial_done)
                initial_sent = send_lobby(initial_command);
            const bool playing = initial_done && room_status.room != 0 && !room_status.spectator;
            if (playing && exercise_reliable && !reset_sent)
                reset_sent = link.queue(reset_channel, {1});
            if (exercise_reliable && !echo_sent)
                echo_sent = link.queue(test_channel, echo);
            if (playing && exercise_replication && subscriber.latest()) {
                if (!marker_requested)
                    marker_requested = call(spawn_marker);
                if (exercise_marker && !score_requested)
                    score_requested = call(set_score, exercise_marker, word(7));
                if (marker_ready && !event_requested && now - *marker_ready >= 750ms)
                    event_requested = wave();
                if (marker_ready && !delete_requested && now - *marker_ready >= 2s)
                    delete_requested = call(delete_marker, exercise_marker);
            }
            if (!interpolation.empty()) {
                const auto& latest = interpolation.latest();
                const double server_now = server_clock.server_time(milliseconds(now, start));
                const double ahead = (server_now - static_cast<double>(latest.time_ms) +
                                      server_clock.rtt() / 2) * tick_rate / 1000.0;
                const auto lead = static_cast<unsigned>(std::clamp(std::floor(ahead) + 1,
                    1.0, double(apexnet::prediction_limit)));
                if (playing)
                    prediction.advance(lead, direction, tick_rate);
                if (now >= next_input) {
                    if (playing)
                        link.queue(state_channel, apexnet::encode_inputs(prediction.pending()));
                    link.queue(receipt_channel, subscriber.receipt());
                    next_input = now + client_interval;
                }
                if (now >= next_print || tag_requested || (playing && exercise_reliable && !tag_sent)) {
                    view_time = std::max(view_time,
                        server_now - interpolation.delay(tick_rate, server_clock.rtt()));
                    const auto render = interpolation.sample(view_time);
                    if (playing && (tag_requested || (exercise_reliable && !tag_sent))) {
                        apexnet::Bytes request;
                        apexnet::append(request, render.tick, 4);
                        tag_sent = link.queue(tag_channel, std::move(request));
                        tag_requested = false;
                    }
                    if (now >= next_print) {
                        const auto& self = prediction.player();
                        std::cout << "Tick " << latest.tick << " | " << self.id << "* ("
                                  << self.x / 1000.0 << ", " << self.y / 1000.0 << ") | view "
                                  << render.tick << " | RTT " << static_cast<unsigned>(server_clock.rtt())
                                  << " ms";
                        for (const auto& player : render.players)
                            if (player.id != player_id)
                                std::cout << " | " << player.id << " (" << player.x / 1000.0
                                          << ", " << player.y / 1000.0 << ')';
                        std::cout << std::endl;
                        next_print = now + 250ms;
                    }
                }
            }
            link.flush(now, session, [&](const auto& bytes) { socket.send(bytes, server); });
        }
        std::this_thread::sleep_until(now + 5ms);
    }
    if (session != 0) {
        const auto request = apexnet::encode(apexnet::Control{Kind::disconnect, nonce, session});
        bool confirmed = false;
        for (int attempt = 0; attempt < 3 && !confirmed; ++attempt) {
            socket.send(request, server);
            const auto until = Clock::now() + 100ms;
            while (!confirmed && Clock::now() < until) {
                Endpoint source;
                if (const auto bytes = socket.receive(source)) {
                    const auto response = apexnet::decode_control(*bytes);
                    confirmed = same_endpoint(server, source) && response &&
                        response->kind == Kind::disconnected && response->nonce == nonce &&
                        response->session == session;
                } else {
                    std::this_thread::sleep_for(5ms);
                }
            }
        }
        if (confirmed)
            std::cout << "Disconnected." << std::endl;
    }
    if (!quitting && !saw_snapshot)
        throw std::runtime_error("No snapshot received before the client ended");
    if (exercise_reliable && !(reset_confirmed && echo_confirmed && tag_confirmed))
        throw std::runtime_error("Demo did not receive all three confirmations");
    if (exercise_replication && !(marker_ready && event_received && marker_removed))
        throw std::runtime_error("Replication demo did not observe the score, event, and removal");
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
        if ((mode == "server" || mode == "dedicated") && argc <= 6) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 2 ? number(argv[2], 1, 65535) : 45000);
            const unsigned rate = argc > 4 ? number(argv[4], 1, 120) : 20;
            const unsigned capacity = argc > 5 ? number(argv[5], 1, apexnet::max_players) : 32;
            run_server(argc > 3 ? argv[3] : "127.0.0.1", port, rate, capacity);
        } else if (mode == "discover" && argc <= 4) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 2 ? number(argv[2], 1, 65535) : 45000);
            run_discovery(port, argc > 3 ? argv[3] : nullptr);
        } else if (mode == "client" && argc <= 8) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 3 ? number(argv[3], 1, 65535) : 45000);
            const unsigned duration = argc > 4 ? number(argv[4], 1, 86400) : 0;
            const auto direction = static_cast<std::uint8_t>(argc > 5 ? number(argv[5], 0, 15) : 0);
            const std::string_view exercise = argc > 6 ? argv[6] : "";
            if (!exercise.empty() && exercise != "verify" && exercise != "replicate" && exercise != "none")
                throw std::runtime_error("Expected verify, replicate, or none as the exercise");
            run_client(argc > 2 ? argv[2] : "127.0.0.1", port, duration, direction,
                       exercise == "verify", exercise == "replicate", argc > 7 ? argv[7] : "");
        } else {
            std::cout << "apexnet dedicated [port] [bind-ip] [tick-hz] [capacity]\n"
                      << "apexnet discover [port] [target-ip]\n"
                      << "apexnet client [server-ip] [port] [duration] [direction] "
                         "[verify|replicate|none] [lobby-command]\n";
            return argc == 1 ? 0 : 1;
        }
    } catch (const std::exception& error) {
        std::cerr << "ApexNet: " << error.what() << '\n';
        return 1;
    }
}
