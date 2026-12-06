#include <winsock2.h>
#include <ws2tcpip.h>
#include <conio.h>

#include "transport.hpp"
#include "simulation.hpp"
#include "replication.hpp"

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
constexpr auto heartbeat_interval = 1s;
constexpr auto handshake_interval = 300ms;
constexpr std::uint8_t state_channel = 0;
constexpr std::uint8_t reset_channel = 1;
constexpr std::uint8_t test_channel = 2;
constexpr std::uint8_t tag_channel = 4;
constexpr std::uint8_t receipt_channel = 3;
constexpr std::uint8_t event_channel = 5;
constexpr std::uint8_t rpc_channel = 6;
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
};

apexnet::RpcRouter demo_rpcs(apexnet::EntityStore& markers, const std::vector<Peer>& peers) {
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
    const auto rpcs = demo_rpcs(markers, peers);
    std::uint32_t next_id = std::random_device{}() & (apexnet::game_entity_bit - 1);
    std::uint64_t issued_sessions = 0;
    std::uint32_t tick = 0;
    const auto epoch = Clock::now();
    auto next_tick = epoch;
    for (;;) {
        const auto now = Clock::now();
        peers.erase(std::remove_if(peers.begin(), peers.end(), [&](const Peer& peer) {
            const bool expired = peer.link.failed() || now - peer.last_heartbeat >= idle_timeout;
            if (expired)
                markers.disconnect(peer.player.id);
            return expired;
        }), peers.end());

        for (int i = 0; i < 256; ++i) {
            Endpoint source;
            const auto bytes = socket.receive(source);
            if (!bytes)
                break;
            auto peer = std::find_if(peers.begin(), peers.end(), [&](const Peer& existing) {
                return same_endpoint(existing.address, source);
            });
            if (const auto control = apexnet::decode_control(*bytes)) {
                using Kind = apexnet::ControlKind;
                const auto reply = [&](Kind kind, std::uint32_t id = 0) {
                    apexnet::Control message{kind, control->nonce, id};
                    if (kind == Kind::offer) {
                        message.players = static_cast<std::uint16_t>(std::count_if(
                            peers.begin(), peers.end(), [](const Peer& p) { return p.session_confirmed; }));
                        message.capacity = static_cast<std::uint16_t>(capacity);
                        message.tick_rate = static_cast<std::uint16_t>(tick_rate);
                    }
                    if (kind == Kind::welcome)
                        message.tick_rate = static_cast<std::uint16_t>(tick_rate);
                    if (kind == Kind::pong)
                        apexnet::set_clock_stamp(message, static_cast<std::uint64_t>(
                            milliseconds(Clock::now(), epoch)));
                    message.probe = control->probe;
                    socket.send(apexnet::encode(message), source);
                };
                const bool matches = peer != peers.end() && peer->nonce == control->nonce &&
                    peer->player.id == control->session;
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
                    } else if (peer != peers.end()) {
                        if (peer->nonce == control->nonce)
                            reply(Kind::welcome, peer->player.id);
                    } else if (peers.size() >= capacity ||
                               issued_sessions == apexnet::game_entity_bit - 1) {
                        reply(Kind::full);
                    } else {
                        if (++next_id == apexnet::game_entity_bit)
                            next_id = 1;
                        ++issued_sessions;
                        peers.push_back({source, apexnet::spawn(next_id), control->nonce, now});
                        reply(Kind::welcome, next_id);
                    }
                    break;
                case Kind::ping:
                    if (matches && apexnet::compatible(*control)) {
                        if (!peer->last_probe || apexnet::newer(control->probe, *peer->last_probe)) {
                            if (!peer->session_confirmed)
                                peer->movement.reset(tick, peer->player);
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
                packet->session != peer->player.id)
                continue;
            for (auto& message : peer->link.receive(std::move(*packet))) {
                if (message.channel == state_channel) {
                    if (const auto inputs = apexnet::decode_inputs(message.payload))
                        for (const auto& input : *inputs)
                            peer->movement.submit(input, tick_rate);
                } else if (message.channel == receipt_channel) {
                    if (message.payload == apexnet::Bytes{0})
                        peer->publisher.acknowledge(std::nullopt);
                    else if (message.payload.size() == 5 && message.payload.front() == 1)
                        peer->publisher.acknowledge(apexnet::read(message.payload, 1, 4));
                } else if (message.channel == rpc_channel) {
                    if (const auto request = apexnet::decode_rpc(message.payload))
                        peer->link.queue(rpc_channel, apexnet::encode_rpc(rpcs.invoke(peer->player.id, *request)));
                } else if (message.channel == event_channel && now >= peer->next_event) {
                    const auto event = apexnet::decode_event(message.payload);
                    if (!event || event->type != 1 || event->payload != apexnet::Bytes{42})
                        continue;
                    peer->next_event = now + 200ms;
                    const auto source = peer->movement.latest();
                    const apexnet::Entity origin{source.id, player_type, source.id, source.x, source.y, {}};
                    const auto payload = apexnet::encode_event({event->type, source.id, event->payload});
                    for (auto& recipient : peers)
                        if (recipient.session_confirmed &&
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
                                if (!other.session_confirmed || other.player.id == player->id)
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
                const auto& player = peer.movement.latest();
                world.emplace(player.id, apexnet::Entity{
                    player.id, player_type, player.id, player.x, player.y, {}});
            }
            for (auto& peer : peers) {
                if (!peer.session_confirmed)
                    continue;
                apexnet::WorldFrame frame{tick, peer.player.id, time_ms, {}};
                for (const auto& entity : world)
                    if (apexnet::in_interest(entity.second, peer.movement.latest(), interest_radius))
                        frame.entities.insert(entity);
                peer.link.queue(state_channel, peer.publisher.publish(std::move(frame), 2 * tick_rate));
            }
            next_tick += interval;
            if (next_tick <= now)
                next_tick = now + interval;
        }
        for (auto& peer : peers)
            if (peer.session_confirmed)
                peer.link.flush(now, peer.player.id, [&](const auto& bytes) { socket.send(bytes, peer.address); });
        std::this_thread::sleep_until(std::min(next_tick, now + 5ms));
    }
}

void run_client(const char* ip, std::uint16_t port, unsigned duration, std::uint8_t direction,
                bool exercise_reliable, bool exercise_replication) {
    const auto server = endpoint(ip, port);
    const auto family = server.storage.ss_family;
    UdpSocket socket(family);
    socket.bind_to(endpoint(family == AF_INET ? "0.0.0.0" : "::", 0));
    socket.nonblocking();

    if (duration == 0)
        std::cout << "WASD moves, Space stops, F tags a nearby player, R resets, U tests echo, Q quits."
                  << "\nB spawns a marker, V sets its score, O transfers it, N destroys it, E waves."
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
    const auto wave = [&] {
        return link.queue(event_channel, apexnet::encode_event({1, 0, {42}}));
    };
    while (!quitting && (duration == 0 || Clock::now() < deadline)) {
        const auto now = Clock::now();
        if (duration == 0) {
            while (_kbhit()) {
                const int key = _getch();
                switch (key) {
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
                            return entry.second.type == marker_type && entry.second.owner == session;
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
                                return other.id != session && other.type == player_type &&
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
                    apexnet::compatible(*control) && control->tick_rate >= 1 && control->tick_rate <= 120) {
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
                        std::cout << "Connected. Session " << session << '.' << std::endl;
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
                    if (reply && reply->arguments.size() == 1) {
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
                        event_received |= event->type == 1 && event->sender == session;
                    }
                } else if (message.channel == state_channel) {
                    const auto* previous = subscriber.latest();
                    if (!subscriber.receive(message.payload, session))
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
                    if (const auto* self = apexnet::find_player(snapshot, session)) {
                        prediction.reconcile(snapshot.tick, *self, tick_rate);
                        saw_snapshot = interpolation.push(std::move(snapshot), milliseconds(now, start));
                    }
                }
            }
        }
        if (session != 0 && (link.failed() || now - last_heartbeat >= idle_timeout)) {
            socket.send(apexnet::encode(apexnet::Control{Kind::disconnect, nonce, session}), server);
            std::cout << "Connection timed out. Reconnecting with a new session." << std::endl;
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
            }
            socket.send(apexnet::encode(control), server);
            next_control = now + (session == 0 ? handshake_interval : heartbeat_interval);
        }
        if (connected) {
            if (exercise_reliable && !reset_sent)
                reset_sent = link.queue(reset_channel, {1});
            if (exercise_reliable && !echo_sent)
                echo_sent = link.queue(test_channel, echo);
            if (exercise_replication && subscriber.latest()) {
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
                prediction.advance(lead, direction, tick_rate);
                if (now >= next_input) {
                    link.queue(state_channel, apexnet::encode_inputs(prediction.pending()));
                    link.queue(receipt_channel, subscriber.receipt());
                    next_input = now + client_interval;
                }
                if (now >= next_print || tag_requested || (exercise_reliable && !tag_sent)) {
                    view_time = std::max(view_time,
                        server_now - interpolation.delay(tick_rate, server_clock.rtt()));
                    const auto render = interpolation.sample(view_time);
                    if (tag_requested || (exercise_reliable && !tag_sent)) {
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
                            if (player.id != session)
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
        if (mode == "server" && argc <= 6) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 2 ? number(argv[2], 1, 65535) : 45000);
            const unsigned rate = argc > 4 ? number(argv[4], 1, 120) : 20;
            const unsigned capacity = argc > 5 ? number(argv[5], 1, apexnet::max_players) : 32;
            run_server(argc > 3 ? argv[3] : "127.0.0.1", port, rate, capacity);
        } else if (mode == "discover" && argc <= 4) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 2 ? number(argv[2], 1, 65535) : 45000);
            run_discovery(port, argc > 3 ? argv[3] : nullptr);
        } else if (mode == "client" && argc <= 7) {
            Winsock winsock;
            const auto port = static_cast<std::uint16_t>(argc > 3 ? number(argv[3], 1, 65535) : 45000);
            const unsigned duration = argc > 4 ? number(argv[4], 1, 86400) : 0;
            const auto direction = static_cast<std::uint8_t>(argc > 5 ? number(argv[5], 0, 15) : 0);
            const std::string_view exercise = argc > 6 ? argv[6] : "";
            if (!exercise.empty() && exercise != "verify" && exercise != "replicate")
                throw std::runtime_error("Expected verify or replicate as the final argument");
            run_client(argc > 2 ? argv[2] : "127.0.0.1", port, duration, direction,
                       exercise == "verify", exercise == "replicate");
        } else {
            std::cout << "apexnet server [port] [bind-ip] [tick-hz] [capacity]\n"
                      << "apexnet discover [port] [target-ip]\n"
                      << "apexnet client [server-ip] [port] [duration-seconds] [direction-mask] [verify|replicate]\n";
            return argc == 1 ? 0 : 1;
        }
    } catch (const std::exception& error) {
        std::cerr << "ApexNet: " << error.what() << '\n';
        return 1;
    }
}
