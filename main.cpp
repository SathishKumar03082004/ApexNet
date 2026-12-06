#include "demo_network.hpp"
#include "server_runtime.hpp"
#include "console_input.hpp"

namespace {

using namespace apexnet::runtime;

struct DirectRoute {
    std::uint32_t player;
    std::uint32_t session;
    Endpoint address;
    bool can_send;
    apexnet::AeadKey outgoing;
    apexnet::AeadKey incoming;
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
        if (length == 0 || data.size() - offset < length + 64u || permitted > 1 || port == 0)
            return std::nullopt;
        const std::string host(data.begin() + offset, data.begin() + offset + length);
        offset += length;
        apexnet::Secret outgoing{}, incoming{};
        std::copy_n(data.begin() + offset, 32, outgoing.begin());
        std::copy_n(data.begin() + offset + 32, 32, incoming.begin());
        offset += 64;
        if (family == AF_INET && host.find(':') != std::string::npos)
            continue;
        if (family == AF_INET6 && host.find(':') == std::string::npos)
            continue;
        try {
            status.routes.push_back({player, session, endpoint(host.c_str(), port), permitted != 0,
                                     apexnet::AeadKey(outgoing), apexnet::AeadKey(incoming)});
        } catch (const std::runtime_error&) {
            return std::nullopt;
        }
    }
    return status;
}

void run_discovery(std::uint16_t port, const char* target) {
    using Kind = apexnet::ControlKind;
    const auto destination = endpoint(target ? target : "255.255.255.255", port);
    const auto family = destination.storage.ss_family;
    UdpSocket socket(family);
    if (!target) {
        socket.option(SOL_SOCKET, SO_BROADCAST, 1);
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

void run_client(const char* ip, std::uint16_t port, unsigned duration, std::uint8_t direction,
                bool exercise_reliable, bool exercise_replication, std::string initial_command) {
    const auto [account, credential] = local_credential();
    const auto bandwidth = setting("APEXNET_BANDWIDTH_KIB", apexnet::PacketPacer::default_kib, 8, 1024);
    const auto server = endpoint(ip, port);
    const auto family = server.storage.ss_family;
    UdpSocket socket(family, true);
    socket.bind_to(endpoint(family == AF_INET ? "0.0.0.0" : "::", 0));
    socket.nonblocking();

    apexnet::ConsoleInput keyboard(duration == 0);
    if (duration == 0)
        std::cout << "WASD moves, Space stops, P pings, F tags a nearby player, R resets, U tests echo, Q quits."
                  << "\nB spawns a marker, V sets its score, O transfers it, N destroys it, E waves."
                  << "\nPress : then type a lobby command. Try :rooms."
                  << std::endl;
    using Kind = apexnet::ControlKind;
    const auto start = Clock::now();
    auto last_heartbeat = start;
    auto next_control = start;
    auto next_input = start;
    auto next_print = start;
    auto next_speed = start;
    apexnet::SpeedMeter speed;
    apexnet::ByteRates client_rates;
    const auto deadline = start + std::chrono::seconds(duration);
    auto nonce = new_nonce();
    std::optional<apexnet::SecureChannel> crypto;
    apexnet::Bytes auth_context, auth_request;
    auto auth_started = start;
    std::uint32_t session = 0;
    std::uint32_t player_id = 0;
    std::uint64_t recovery_key = 0;
    bool resumed = false;
    RoomStatus room_status;
    std::uint64_t wave_sequence = 0;
    std::map<std::uint32_t, apexnet::ReplayWindow> direct_replay;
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
    std::map<std::uint32_t, double> probes;
    bool ping_requested = false;
    std::optional<std::uint32_t> manual_probe;
    double ping_ms = 0;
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
    apexnet::PacketPacer pacer(bandwidth);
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
        if (wave_sequence == std::numeric_limits<std::uint64_t>::max())
            return false;
        const auto counter = ++wave_sequence;
        const auto event = apexnet::encode_event({1, player_id, {42}});
        data.insert(data.end(), event.begin(), event.end());
        for (const auto& route : room_status.routes)
            socket.send(route.outgoing.seal(data, counter), route.address);
        event_received = true;
        std::cout << "Direct game event 1 from player " << player_id << '.' << std::endl;
        return true;
    };
    while (!quitting && (duration == 0 || Clock::now() < deadline)) {
        const auto now = Clock::now();
        if (now >= next_speed) {
            const auto traffic = socket.traffic();
            client_rates = speed.sample(milliseconds(now, start) / 1000, traffic.tx_bytes, traffic.rx_bytes);
            next_speed = now + 1s;
        }
        if (duration == 0) {
            for (int key = keyboard.next(); key >= 0; key = keyboard.next()) {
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
                case 'p':
                    if (connected && !manual_probe) {
                        ping_requested = true;
                        next_control = now;
                    }
                    break;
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
            const auto wire = socket.receive(source);
            if (!wire)
                break;
            if (!same_endpoint(server, source)) {
                if (connected && room_status.key && apexnet::AeadKey::envelope(*wire)) {
                    const auto counter = apexnet::read64(*wire, 3);
                    for (const auto& route : room_status.routes) {
                        if (!route.can_send || !same_endpoint(source, route.address))
                            continue;
                        auto replay = direct_replay.find(route.session);
                        if ((replay != direct_replay.end() && !replay->second.allows(counter)) ||
                            (replay == direct_replay.end() && direct_replay.size() >= 4096))
                            continue;
                        const auto data = route.incoming.open(*wire);
                        if (!data || data->size() < 29 || (*data)[0] != 'A' || (*data)[1] != 'P' ||
                            (*data)[2] != 1 || apexnet::read(*data, 3, 4) != room_status.room ||
                            read_key(*data, 7) != room_status.key ||
                            apexnet::read(*data, 15, 4) != route.player ||
                            apexnet::read(*data, 19, 4) != route.session)
                            continue;
                        const auto event = apexnet::decode_event(apexnet::Bytes(data->begin() + 23, data->end()));
                        if (event && event->sender == route.player) {
                            direct_replay[route.session].record(counter);
                            std::cout << "Direct game event " << event->type << " from player "
                                      << route.player << '.' << std::endl;
                            break;
                        }
                    }
                }
                continue;
            }
            if (session == 0 && auth_context.empty()) {
                const auto context = apexnet::use_challenge(*wire, nonce, account);
                if (context) {
                    auth_context = *context;
                    crypto = apexnet::session_crypto(credential, auth_context, false);
                    apexnet::Control hello{Kind::hello, nonce};
                    hello.recovery_key = recovery_key;
                    auth_request = apexnet::protect_hello(credential, auth_context, hello);
                    auth_started = next_control = now;
                }
                continue;
            }
            const auto bytes = crypto ? crypto->open(*wire) : std::nullopt;
            auto control = bytes ? apexnet::decode_control(*bytes) : std::nullopt;
            if (!control && session == 0)
                control = apexnet::open_handshake_status(credential, auth_context, *wire);
            if (control) {
                if (control->nonce != nonce)
                    continue;
                if (control->kind == Kind::incompatible && session == 0)
                    throw std::runtime_error("Server and client have no common transport version");
                if (control->kind == Kind::kicked && session && control->session == session)
                    throw std::runtime_error("Disconnected by the server administrator");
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
                const auto sent = probes.find(control->probe);
                if (control->kind == Kind::pong && session != 0 && control->session == session &&
                    sent != probes.end() &&
                    (!last_pong || apexnet::newer(control->probe, *last_pong))) {
                    last_pong = control->probe;
                    last_heartbeat = now;
                    const auto arrival = milliseconds(Clock::now(), start);
                    ping_ms = arrival - sent->second;
                    probes.erase(sent);
                    server_clock.observe(arrival - ping_ms, arrival,
                                         static_cast<double>(apexnet::clock_stamp(*control)));
                    if (manual_probe && *manual_probe == control->probe) {
                        std::cout << "Ping " << static_cast<unsigned>(ping_ms) << " ms." << std::endl;
                        manual_probe.reset();
                    } else if (manual_probe && apexnet::newer(control->probe, *manual_probe)) {
                        std::cout << "Ping did not receive a reply." << std::endl;
                        manual_probe.reset();
                    }
                    if (!connected)
                        std::cout << (resumed ? "Recovered" : "Connected") << " player " << player_id
                                  << " in session " << session << '.' << std::endl;
                    connected = true;
                }
                continue;
            }
            if (!bytes)
                continue;
            if (!connected)
                continue;
            auto frames = pacer.receive(now, *bytes, session);
            if (!frames)
                continue;
            for (auto& packet : *frames) for (auto& message : link.receive(std::move(packet))) {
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
                        if (socket.records_snapshots())
                            socket.record_snapshot(snapshot);
                        saw_snapshot = interpolation.push(std::move(snapshot), milliseconds(now, start));
                    }
                }
            }
        }
        if (session != 0 && (link.failed() || now - last_heartbeat >= idle_timeout)) {
            std::cout << "Connection timed out. Attempting session recovery." << std::endl;
            session = 0;
            nonce = new_nonce();
            crypto.reset();
            auth_context.clear();
            auth_request.clear();
            direct_replay.clear();
            probe = 0;
            probes.clear();
            manual_probe.reset();
            ping_requested = false;
            last_pong.reset();
            connected = false;
            reported_full = false;
            reset_sent = reset_confirmed = false;
            echo_sent = echo_confirmed = false;
            tag_requested = tag_sent = tag_confirmed = false;
            link = apexnet::Link{};
            pacer = apexnet::PacketPacer(bandwidth);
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
        if (session == 0 && !auth_request.empty() && now - auth_started >= 4s) {
            nonce = new_nonce();
            crypto.reset();
            auth_context.clear();
            auth_request.clear();
            next_control = now;
        }
        if (now >= next_control) {
            if (session == 0) {
                socket.send(auth_request.empty() ? apexnet::make_query(nonce, account) : auth_request, server);
            } else {
                apexnet::Control control{Kind::ping, nonce, session};
                control.probe = ++probe;
                probes[probe] = milliseconds(now, start);
                if (probes.size() > 16)
                    probes.erase(probes.begin());
                if (ping_requested) {
                    manual_probe = probe;
                    ping_requested = false;
                }
                socket.send(crypto->seal(apexnet::encode(control)), server);
            }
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
                    // Preserve input coverage within the prediction horizon at high tick rates.
                    const auto prediction_interval = std::chrono::milliseconds(6000 / tick_rate);
                    next_input = now + std::min(pacer.input_interval(), prediction_interval);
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
                        const auto& link = pacer.measurements();
                        std::cout << "Tick " << latest.tick << " | " << self.id << "* ("
                                  << self.x / 1000.0 << ", " << self.y / 1000.0 << ") | view "
                                  << render.tick << " | ping " << static_cast<unsigned>(ping_ms)
                                  << " ms | RTT " << static_cast<unsigned>(server_clock.rtt())
                                  << " ms | jitter " << static_cast<unsigned>(link.jitter_ms)
                                  << " ms | loss " << static_cast<unsigned>(link.loss_percent())
                                  << "% | up " << client_rates.upload / 1024 << " down "
                                  << client_rates.download / 1024 << " KiB/s | send target "
                                  << static_cast<unsigned>(pacer.bytes_per_second() / 1024) << " KiB/s";
                        for (const auto& player : render.players)
                            if (player.id != player_id)
                                std::cout << " | " << player.id << " (" << player.x / 1000.0
                                          << ", " << player.y / 1000.0 << ')';
                        std::cout << std::endl;
                        next_print = now + 250ms;
                    }
                }
            }
            flush_encrypted(socket, server, *crypto, pacer, link, now, session);
        }
        std::this_thread::sleep_until(now + 5ms);
    }
    if (session != 0) {
        const auto request = apexnet::encode(apexnet::Control{Kind::disconnect, nonce, session});
        bool confirmed = false;
        for (int attempt = 0; attempt < 3 && !confirmed; ++attempt) {
            socket.send(crypto->seal(request), server);
            const auto until = Clock::now() + 100ms + 2 * socket.simulated_latency();
            while (!confirmed && Clock::now() < until) {
                Endpoint source;
                if (const auto wire = socket.receive(source)) {
                    if (same_endpoint(server, source)) {
                        const auto bytes = crypto->open(*wire);
                        const auto response = bytes ? apexnet::decode_control(*bytes) : std::nullopt;
                        confirmed = response && response->kind == Kind::disconnected &&
                                    response->nonce == nonce && response->session == session;
                    }
                } else {
                    std::this_thread::sleep_for(5ms);
                }
            }
        }
        if (confirmed)
            std::cout << "Disconnected." << std::endl;
    }
    if (!quitting && !saw_snapshot)
        throw std::runtime_error("No authenticated game snapshot received before the client ended");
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

void inspect_capture(const std::string& path, unsigned limit) {
    apexnet::CaptureReader capture(path);
    unsigned shown = 0;
    while (!limit || shown < limit) {
        const auto entry = capture.next();
        if (!entry)
            break;
        apexnet::show_record(std::cout, *entry);
        ++shown;
    }
    std::cout << "Inspected " << shown << " records." << std::endl;
}

void replay_capture(const std::string& path, unsigned speed, std::string_view filter) {
    if (filter != "all" && filter != "traffic" && filter != "snapshots")
        throw std::runtime_error("Replay filter must be all, traffic, or snapshots");
    apexnet::CaptureReader capture(path);
    const auto start = Clock::now();
    std::optional<std::uint64_t> first;
    std::size_t played = 0;
    while (const auto entry = capture.next()) {
        const bool snapshot = entry->kind == apexnet::TrafficKind::snapshot;
        if ((filter == "snapshots" && !snapshot) || (filter == "traffic" && snapshot))
            continue;
        if (!first)
            first = entry->time_us;
        const auto elapsed = (entry->time_us - *first) / speed;
        if (elapsed > 24ULL * 60 * 60 * 1000000)
            throw std::runtime_error("Replay is longer than 24 hours at the selected speed");
        std::this_thread::sleep_until(start + std::chrono::microseconds(elapsed));
        apexnet::show_record(std::cout, *entry);
        std::cout.flush();
        ++played;
    }
    std::cout << "Replayed " << played << " records offline." << std::endl;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view mode = argc > 1 ? argv[1] : "";
        if (mode == "inspect" && (argc == 3 || argc == 4)) {
            inspect_capture(argv[2], argc == 4 ? number(argv[3], 0, 1000000) : 80);
        } else if (mode == "replay" && argc >= 3 && argc <= 5) {
            replay_capture(argv[2], argc > 3 ? number(argv[3], 1, 1000) : 1,
                           argc > 4 ? argv[4] : "all");
        } else if ((mode == "server" || mode == "dedicated") && argc <= 6) {
            const auto port = static_cast<std::uint16_t>(argc > 2 ? number(argv[2], 1, 65535) : 45000);
            const unsigned rate = argc > 4 ? number(argv[4], 1, 120) : 20;
            const unsigned capacity = argc > 5 ? number(argv[5], 1, apexnet::max_players) : 32;
            ServerOptions options;
            options.bind_address = argc > 3 ? argv[3] : "127.0.0.1";
            options.port = port;
            options.tick_rate = rate;
            options.capacity = capacity;
            run_server(options);
        } else if (mode == "discover" && argc <= 4) {
            apexnet::net::SocketSystem sockets;
            const auto port = static_cast<std::uint16_t>(argc > 2 ? number(argv[2], 1, 65535) : 45000);
            run_discovery(port, argc > 3 ? argv[3] : nullptr);
        } else if (mode == "client" && argc <= 8) {
            apexnet::net::SocketSystem sockets;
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
                      << "apexnet inspect CAPTURE [limit]\n"
                      << "apexnet replay CAPTURE [speed] [all|traffic|snapshots]\n"
                      << "apexnet client [server-ip] [port] [duration] [direction] "
                         "[verify|replicate|none] [lobby-command]\n";
            return argc == 1 ? 0 : 1;
        }
    } catch (const std::exception& error) {
        std::cerr << "ApexNet: " << error.what() << '\n';
        return 1;
    }
}
