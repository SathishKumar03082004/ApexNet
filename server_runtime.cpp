#include "demo_network.hpp"
#include "server_runtime.hpp"
#include "dashboard.hpp"

namespace apexnet::runtime {

void ServerBridge::publish(ServerEvent event) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (event.type == APEXNET_EVENT_TELEMETRY) {
        telemetry_ = std::move(event);
        return;
    }
    if (event.type == APEXNET_EVENT_TRACE && events_.size() >= 256) {
        ++missed_traces;
        return;
    }
    if (events_.size() >= 1024) {
        if (event.type == APEXNET_EVENT_PACKET)
            return;
        const auto packet = std::find_if(events_.begin(), events_.end(),
            [](const ServerEvent& queued) {
                return queued.type == APEXNET_EVENT_PACKET || queued.type == APEXNET_EVENT_TRACE;
            });
        events_.erase(packet == events_.end() ? events_.begin() : packet);
    }
    events_.push_back(std::move(event));
}

std::deque<ServerEvent> ServerBridge::events(std::size_t limit) {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::deque<ServerEvent> output;
    if (!limit) {
        output.swap(events_);
        if (telemetry_)
            output.push_front(std::move(*telemetry_));
    } else {
        if (telemetry_)
            output.push_back(std::move(*telemetry_));
        while (output.size() < limit && !events_.empty()) {
            output.push_back(std::move(events_.front()));
            events_.pop_front();
        }
    }
    telemetry_.reset();
    return output;
}

void ServerBridge::simulate(SimulationSettings value) {
    const std::lock_guard<std::mutex> lock(mutex_);
    simulation_ = value;
}

std::optional<SimulationSettings> ServerBridge::simulation() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return std::exchange(simulation_, std::nullopt);
}

bool ServerBridge::admin(AdminCommand command) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (commands_.size() >= 64)
        return false;
    commands_.push_back(command);
    return true;
}

std::deque<AdminCommand> ServerBridge::commands() {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::deque<AdminCommand> result;
    result.swap(commands_);
    return result;
}

bool ServerBridge::send(std::uint32_t peer, std::uint16_t type, const std::uint8_t* data, std::size_t size) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!peer || (size && !data) || !registry_.accepts(type, size) || outgoing_.size() >= 256)
        return false;
    Bytes payload;
    if (size)
        payload.assign(data, data + size);
    outgoing_.push_back({peer, type, std::move(payload)});
    return true;
}

std::deque<OutgoingPacket> ServerBridge::outgoing() {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::deque<OutgoingPacket> output;
    output.swap(outgoing_);
    return output;
}

namespace {

std::string ip_identity(const Endpoint& endpoint) {
    if (endpoint.storage.ss_family == AF_INET) {
        const auto& address = *reinterpret_cast<const sockaddr_in*>(endpoint.address());
        return std::string(1, '4') +
               std::string(reinterpret_cast<const char*>(&address.sin_addr), 4);
    }
    const auto& address = *reinterpret_cast<const sockaddr_in6*>(endpoint.address());
    const auto* bytes = reinterpret_cast<const char*>(&address.sin6_addr);
    if (IN6_IS_ADDR_V4MAPPED(&address.sin6_addr))
        return std::string(1, '4') + std::string(bytes + 12, 4);
    return std::string(1, '6') + std::string(bytes, 16);
}

std::string endpoint_identity(const Endpoint& endpoint, std::string ip) {
    const auto port = endpoint.storage.ss_family == AF_INET
        ? reinterpret_cast<const sockaddr_in*>(endpoint.address())->sin_port
        : reinterpret_cast<const sockaddr_in6*>(endpoint.address())->sin6_port;
    ip.append(reinterpret_cast<const char*>(&port), sizeof(port));
    if (endpoint.storage.ss_family == AF_INET6) {
        const auto scope = reinterpret_cast<const sockaddr_in6*>(endpoint.address())->sin6_scope_id;
        ip.append(reinterpret_cast<const char*>(&scope), sizeof(scope));
    }
    return ip;
}

apexnet::Credentials server_credentials() {
    const char* path = std::getenv("APEXNET_CREDENTIALS");
    if (!path || !*path)
        return {local_credential()};
    std::ifstream file(path);
    if (!file)
        throw std::runtime_error("Cannot open APEXNET_CREDENTIALS");
    apexnet::Credentials result;
    for (std::string line; std::getline(file, line);) {
        if (line.empty() || line.front() == '#')
            continue;
        const auto colon = line.find(':');
        if (colon == std::string::npos)
            throw std::runtime_error("Invalid credential record");
        const auto user = line.substr(0, colon);
        const auto key = apexnet::parse_secret(line.substr(colon + 1));
        if (!apexnet::valid_username(user) || !key || !result.emplace(user, *key).second)
            throw std::runtime_error("Invalid or duplicate credential record");
    }
    if (result.empty())
        throw std::runtime_error("No server credentials configured");
    return result;
}

std::set<std::string> read_bans() {
    const char* path = std::getenv("APEXNET_BAN_FILE");
    if (!path || !*path)
        return {};
    std::ifstream file(path);
    if (!file)
        throw std::runtime_error("Cannot open APEXNET_BAN_FILE");
    std::set<std::string> result;
    for (std::string line; std::getline(file, line);) {
        const auto end = line.find('#');
        std::istringstream entry(line.substr(0, end));
        std::string address, extra;
        if (entry >> address) {
            if (entry >> extra)
                throw std::runtime_error("Invalid address record in APEXNET_BAN_FILE");
            result.insert(ip_identity(endpoint(address.c_str(), 0)));
        }
    }
    return result;
}

class IngressLimits {
public:
    bool allow(const std::string& ip, bool bootstrap, double now) {
        if (!global_.allow(now, 40000, 8000) ||
            (bootstrap && !global_handshake_.allow(now, 400, 128)))
            return false;
        auto entry = sources_.find(ip);
        if (entry == sources_.end()) {
            if (sources_.size() >= 4096)
                return false;
            entry = sources_.try_emplace(ip).first;
        }
        return entry->second.packets.allow(now, 1200, 320) &&
               (!bootstrap || entry->second.handshake.allow(now, 15, 12));
    }

    void prune(double now) {
        for (auto entry = sources_.begin(); entry != sources_.end();) {
            if (now - entry->second.packets.last > 15)
                entry = sources_.erase(entry);
            else
                ++entry;
        }
    }
private:
    struct Source {
        apexnet::PacketBudget packets, handshake;
    };
    apexnet::PacketBudget global_, global_handshake_;
    std::map<std::string, Source> sources_;
};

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
    std::string account;
    apexnet::Bytes auth_context;
    std::optional<apexnet::SecureChannel> crypto;
    apexnet::PacketBudget action_budget;
    apexnet::PacketPacer pacer{};
    double snapshot_credit = 1;
    double snapshot_wire_bytes = 0;
    apexnet::SpeedMeter dashboard_speed;
};

void log_event(ServerBridge* bridge, std::string message) {
    if (bridge)
        bridge->publish({APEXNET_EVENT_LOG, 0, 0, 0, Bytes(message.begin(), message.end())});
}

void json_text(std::ostream& output, std::string_view value) {
    output << '"';
    for (const unsigned char ch : value) {
        if (ch == '"' || ch == '\\')
            output << '\\' << ch;
        else if (ch >= 32 && ch < 127)
            output << ch;
        else {
            constexpr char digits[] = "0123456789abcdef";
            output << "\\u00" << digits[ch >> 4] << digits[ch & 15];
        }
    }
    output << '"';
}

Bytes studio_telemetry(const ServerDashboard& stats, const Lobby& lobby,
                       const std::vector<Peer>& peers, const EntityStore& markers, std::uint64_t skipped) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << "{\"tick\":" << stats.tick << ",\"uptime\":" << stats.uptime
           << ",\"tick_hz\":" << stats.actual_tick_rate << ",\"target_hz\":" << stats.tick_rate
           << ",\"capacity\":" << stats.capacity << ",\"tick_ms\":" << stats.work_ms
           << ",\"up\":" << stats.rates.upload << ",\"down\":" << stats.rates.download
           << ",\"sent\":" << stats.traffic.tx_packets << ",\"received\":" << stats.traffic.rx_packets
           << ",\"drops\":" << stats.traffic.drops << ",\"skipped_trace\":" << skipped
           << ",\"rejected\":" << stats.rejected << ",\"players\":[";
    bool first = true;
    for (const auto& row : stats.clients) {
        if (!first)
            output << ',';
        first = false;
        const auto* member = lobby.member(row.player);
        output << "{\"id\":" << row.player << ",\"room\":" << row.room << ",\"role\":";
        json_text(output, row.role);
        output << ",\"team\":";
        json_text(output, member && !member->spectator ? (member->team == Team::blue ? "Blue" : "Red") : "");
        output << ",\"endpoint\":";
        json_text(output, row.endpoint);
        output << ",\"rtt\":" << row.link.smoothed_rtt_ms << ",\"jitter\":" << row.link.jitter_ms
               << ",\"loss\":" << row.link.loss_percent() << ",\"up\":" << row.rates.upload
               << ",\"down\":" << row.rates.download << '}';
    }
    output << "],\"entities\":[";
    first = true;
    const auto entity = [&](std::uint32_t id, std::uint32_t owner, std::uint16_t type,
                             std::uint32_t x, std::uint32_t y) {
        const auto* room = lobby.room(owner);
        if (!room)
            return;
        if (!first)
            output << ',';
        first = false;
        output << "{\"id\":" << id << ",\"owner\":" << owner << ",\"type\":" << type
               << ",\"room\":" << room->id << ",\"x\":" << x / 1000.0 << ",\"y\":" << y / 1000.0 << '}';
    };
    for (const auto& peer : peers) {
        if (peer.session_confirmed && lobby.playing(peer.player.id)) {
            const auto& player = peer.movement.latest();
            entity(player.id, player.id, player_type, player.x, player.y);
        }
    }
    for (const auto& entry : markers.entities()) {
        const auto& marker = entry.second;
        entity(marker.id, marker.owner, marker.type, marker.x, marker.y);
    }
    output << "]}";
    const auto text = output.str();
    return Bytes(text.begin(), text.end());
}

apexnet::Bytes encode_status(const apexnet::Lobby& lobby, const Peer& viewer,
                             const std::vector<Peer>& peers, const apexnet::Secret& server_secret) {
    const auto* room = lobby.room(viewer.player.id);
    const auto* member = lobby.member(viewer.player.id);
    apexnet::Bytes bytes{'L'};
    apexnet::append(bytes, room ? room->id : 0, 4);
    apexnet::append(bytes, room ? room->host : 0, 4);
    append64(bytes, room ? room->direct_key : 0);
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
        const auto pair_key = [&](std::uint32_t from, std::uint32_t to) {
            apexnet::Bytes context;
            apexnet::append(context, from, 4);
            apexnet::append(context, to, 4);
            return apexnet::derive(server_secret, "ApexNet v6 direct event", context);
        };
        const auto outgoing = pair_key(viewer.transport_session, peer.transport_session);
        const auto incoming = pair_key(peer.transport_session, viewer.transport_session);
        bytes.insert(bytes.end(), outgoing.begin(), outgoing.end());
        bytes.insert(bytes.end(), incoming.begin(), incoming.end());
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

} // namespace

void run_server(const ServerOptions& options, ServerBridge* bridge) {
    net::SocketSystem sockets;
    const auto credentials = options.credentials.empty() ? server_credentials() : options.credentials;
    const char* ip = options.bind_address.c_str();
    const auto tick_rate = options.tick_rate;
    const auto capacity = options.capacity;
    const auto disconnect_after = std::chrono::milliseconds(options.idle_timeout_ms);
    const auto recover_for = std::chrono::milliseconds(options.recovery_window_ms);
    const auto banned = read_bans();
    const auto server_secret = apexnet::random_secret();
    const auto bandwidth = options.bandwidth_kib ? options.bandwidth_kib :
        setting("APEXNET_BANDWIDTH_KIB", apexnet::PacketPacer::default_kib, 8, 1024);
    const auto dashboard_path = environment("APEXNET_DASHBOARD");
    if (!dashboard_path.empty() && (dashboard_path == environment("APEXNET_CAPTURE") ||
                                    dashboard_path == environment("APEXNET_TRAFFIC_LOG")))
        throw std::runtime_error("Dashboard, capture and traffic log require separate paths");
    const auto threads = options.packet_threads ? options.packet_threads : setting("APEXNET_PACKET_THREADS",
        std::clamp(std::thread::hardware_concurrency(), 1u, 4u), 1, 8);
    apexnet::PacketWorkers packet_workers(threads);
    IngressLimits ingress;
    std::map<apexnet::Bytes, std::uint32_t> used_tickets;
    const auto address = endpoint(ip, options.port);
    UdpSocket socket(address.storage.ss_family, true);
    if (std::string_view(ip) == "::") {
        socket.option(IPPROTO_IPV6, IPV6_V6ONLY, 0);
    }
    socket.bind_to(address);
    socket.nonblocking();
    const auto port = socket.bound_port();
    if (options.console)
        std::cout << "ApexNet server listening on [" << ip << "]:" << port
                  << " at " << tick_rate << " Hz, capacity " << capacity << std::endl;
    if (bridge) {
        bridge->port = port;
        bridge->state = APEXNET_SERVER_RUNNING;
        bridge->publish({APEXNET_EVENT_STARTED});
    }

    const auto interval = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(1.0 / tick_rate));
    std::vector<Peer> peers;
    apexnet::EntityStore markers;
    apexnet::Lobby lobby(capacity);
    const auto rpcs = demo_rpcs(markers, peers, lobby);
    std::uint32_t next_id = static_cast<std::uint32_t>(new_nonce()) & (apexnet::game_entity_bit - 1);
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
    if (bridge) {
        socket.set_trace([bridge, epoch](TrafficKind kind, const Endpoint& endpoint, const Bytes& bytes) {
            if (!(bridge->observation.load(std::memory_order_relaxed) & APEXNET_OBSERVE_PACKETS))
                return;
            const auto address = endpoint_label(endpoint);
            if (address.size() > 255)
                return;
            Bytes data{static_cast<std::uint8_t>(kind)};
            data.reserve(10 + address.size() + bytes.size());
            append64(data, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                Clock::now() - epoch).count()));
            data.push_back(static_cast<std::uint8_t>(address.size()));
            data.insert(data.end(), address.begin(), address.end());
            data.insert(data.end(), bytes.begin(), bytes.end());
            bridge->publish({APEXNET_EVENT_TRACE, 0, 0, 0, std::move(data)});
        });
    }
    auto next_tick = epoch;
    auto next_roster = epoch;
    auto next_cleanup = epoch;
    auto next_report = epoch + 5s;
    auto next_dashboard = epoch;
    auto last_dashboard = epoch;
    std::uint32_t dashboard_tick = 0;
    double tick_work_ms = 0;
    bool dashboard_error_reported = false;
    apexnet::SpeedMeter server_speed;
    unsigned rejected = 0, limited = 0, invalid_input = 0;
    std::uint64_t total_rejected = 0, total_limited = 0, total_invalid = 0;
    while (!bridge || !bridge->stopping) {
        const auto now = Clock::now();
        if (bridge) {
            if (const auto settings = bridge->simulation())
                socket.set_simulation(settings->latency, settings->jitter, settings->loss);
        }
        const auto seconds = milliseconds(now, epoch) / 1000;
        const auto bucket = static_cast<std::uint32_t>(seconds / 5);
        if (now >= next_cleanup) {
            ingress.prune(seconds);
            for (auto it = used_tickets.begin(); it != used_tickets.end();) {
                if (bucket - it->second > 1)
                    it = used_tickets.erase(it);
                else
                    ++it;
            }
            next_cleanup = now + 1s;
        }
        if (now >= next_report) {
            if (options.console && (rejected || limited || invalid_input))
                std::cout << "Rejected datagrams: " << rejected << ", blocked or rate-limited: "
                          << limited << ", invalid inputs: " << invalid_input << std::endl;
            if (bridge && (rejected || limited || invalid_input))
                log_event(bridge, "Rejected " + std::to_string(rejected) + ", limited " +
                    std::to_string(limited) + ", invalid input " + std::to_string(invalid_input));
            total_rejected += rejected;
            total_limited += limited;
            total_invalid += invalid_input;
            rejected = limited = invalid_input = 0;
            next_report = now + 5s;
        }
        peers.erase(std::remove_if(peers.begin(), peers.end(), [&](Peer& peer) {
            if (!peer.recovery_until && (peer.link.failed() || now - peer.last_heartbeat >= disconnect_after)) {
                if (peer.ever_confirmed) {
                    if (bridge && peer.session_confirmed)
                        bridge->publish({APEXNET_EVENT_DISCONNECTED, peer.player.id, tick});
                    lobby.set_online(peer.player.id, false);
                    peer.session_confirmed = false;
                    peer.recovery_until = now + recover_for;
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
            const auto wire = socket.receive(source);
            if (!wire)
                break;
            if (wire->empty()) {
                ++rejected;
                continue;
            }
            const auto source_ip = ip_identity(source);
            const bool encrypted = apexnet::AeadKey::envelope(*wire);
            if (banned.count(source_ip) || !ingress.allow(source_ip, !encrypted, seconds)) {
                ++limited;
                continue;
            }
            const auto source_identity = endpoint_identity(source, source_ip);
            if (wire->size() >= 3 && (*wire)[0] == 'A' && (*wire)[1] == 'Q') {
                if (const auto reply = apexnet::challenge(server_secret, *wire, source_identity, bucket))
                    socket.send(*reply, source);
                else
                    ++rejected;
                continue;
            }
            auto peer = std::find_if(peers.begin(), peers.end(), [&](const Peer& existing) {
                return !existing.recovery_until && same_endpoint(existing.address, source);
            });
            std::optional<apexnet::AuthenticatedHello> authenticated;
            std::optional<apexnet::Bytes> bytes;
            std::optional<apexnet::Control> control;
            if (encrypted && peer != peers.end() && peer->crypto) {
                bytes = peer->crypto->open(*wire);
                if (bytes)
                    control = apexnet::decode_control(*bytes);
            } else if (!encrypted && wire->size() >= 3 && (*wire)[0] == 'A' && (*wire)[1] == 'B') {
                authenticated = apexnet::authenticate(server_secret, credentials, *wire, source_identity, bucket);
                if (authenticated)
                    control = authenticated->hello;
            } else if (const auto discovery = apexnet::decode_control(*wire);
                       discovery && discovery->kind == apexnet::ControlKind::discover) {
                control = discovery;
            }
            if (control) {
                using Kind = apexnet::ControlKind;
                const auto reply = [&](Kind kind, std::uint32_t id = 0, Peer* identity = nullptr) {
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
                    const auto payload = apexnet::encode(message);
                    if (kind == Kind::offer)
                        socket.send(payload, source);
                    else if (identity && identity->crypto)
                        socket.send(identity->crypto->seal(payload), source);
                    else if (authenticated)
                        socket.send(apexnet::protect_handshake_status(*authenticated->credential,
                            authenticated->ticket.context, message), source);
                    else if (peer != peers.end() && peer->crypto)
                        socket.send(peer->crypto->seal(payload), source);
                };
                const bool matches = peer != peers.end() && peer->nonce == control->nonce &&
                    peer->transport_session == control->session;
                switch (control->kind) {
                case Kind::discover:
                    if (!encrypted && control->session == 0)
                        reply(Kind::offer);
                    break;
                case Kind::hello:
                    if (!authenticated)
                        break;
                    if (!apexnet::compatible(*control)) {
                        reply(Kind::incompatible);
                    } else if (peer != peers.end() && peer->nonce == control->nonce) {
                        if (peer->auth_context == authenticated->ticket.context)
                            reply(Kind::welcome, peer->transport_session, &*peer);
                    } else if (used_tickets.count(authenticated->ticket.context) || used_tickets.size() >= 4096) {
                        ++rejected;
                    } else {
                        const auto secure = [&](Peer& connection) {
                            connection.account = authenticated->ticket.user;
                            connection.auth_context = authenticated->ticket.context;
                            connection.crypto = apexnet::session_crypto(*authenticated->credential,
                                connection.auth_context, true);
                            used_tickets.emplace(connection.auth_context, bucket);
                        };
                        auto saved = std::find_if(peers.begin(), peers.end(), [&](const Peer& candidate) {
                            return control->recovery_key != 0 && candidate.recovery_key == control->recovery_key &&
                                   candidate.account == authenticated->ticket.user;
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
                            saved->pacer = apexnet::PacketPacer(bandwidth);
                            saved->snapshot_credit = 1;
                            saved->snapshot_wire_bytes = 0;
                            saved->dashboard_speed = apexnet::SpeedMeter{};
                            saved->publisher = apexnet::WorldPublisher{};
                            secure(*saved);
                            reply(Kind::welcome, id, &*saved);
                        } else if (peer == peers.end()) {
                            unsigned pending = 0, from_ip = 0;
                            for (const auto& connection : peers) {
                                if (!connection.session_confirmed && !connection.recovery_until) {
                                    ++pending;
                                    if (ip_identity(connection.address) == source_ip)
                                        ++from_ip;
                                }
                            }
                            if (peers.size() >= capacity || pending >= 32 || from_ip >= 8) {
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
                            joined.pacer = apexnet::PacketPacer(bandwidth);
                            secure(joined);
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
                                const auto event = peer->ever_confirmed ? APEXNET_EVENT_RECONNECTED :
                                    APEXNET_EVENT_CONNECTED;
                                if (!peer->ever_confirmed) {
                                    peer->movement.reset(tick, peer->player);
                                    lobby.join(peer->player.id, 1, 0, false);
                                } else {
                                    peer->movement.reset(tick, peer->movement.latest());
                                }
                                lobby.set_online(peer->player.id, true);
                                peer->ever_confirmed = true;
                                if (bridge)
                                    bridge->publish({event, peer->player.id, tick});
                            }
                            peer->last_probe = control->probe;
                            peer->last_heartbeat = now;
                            peer->session_confirmed = true;
                        }
                        reply(Kind::pong, control->session);
                    }
                    break;
                case Kind::disconnect:
                    if (matches) {
                        for (int copy = 0; copy < 3; ++copy)
                            reply(Kind::disconnected, control->session);
                        markers.disconnect(peer->player.id);
                        lobby.leave(peer->player.id);
                        if (bridge && peer->session_confirmed)
                            bridge->publish({APEXNET_EVENT_DISCONNECTED, peer->player.id, tick});
                        peers.erase(peer);
                    }
                    break;
                default:
                    break;
                }
                continue;
            }
            if (!bytes) {
                ++rejected;
                continue;
            }
            if (peer == peers.end() || !peer->session_confirmed) {
                ++rejected;
                continue;
            }
            auto frames = peer->pacer.receive(now, *bytes, peer->transport_session);
            if (!frames) {
                ++rejected;
                continue;
            }
            for (auto& packet : *frames) for (auto& message : peer->link.receive(std::move(packet))) {
                if (bridge && message.channel == custom_channel) {
                    if (!peer->action_budget.allow(seconds, 20, 12)) {
                        ++limited;
                        continue;
                    }
                    auto payload = decode_custom(message.payload);
                    if (payload && bridge->accepts(payload->type, payload->payload.size()))
                        bridge->publish({APEXNET_EVENT_PACKET, peer->player.id, tick,
                                         payload->type, std::move(payload->payload)});
                    else
                        ++rejected;
                    continue;
                }
                if (message.channel == rpc_channel) {
                    if (!peer->action_budget.allow(seconds, 20, 12)) {
                        ++limited;
                        continue;
                    }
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
                    } else {
                        ++rejected;
                    }
                    continue;
                }
                if (!lobby.playing(peer->player.id) && message.channel != receipt_channel &&
                    message.channel != test_channel) {
                    ++invalid_input;
                    continue;
                }
                if (message.channel == state_channel) {
                    if (const auto inputs = apexnet::decode_inputs(message.payload)) {
                        for (const auto& input : *inputs) {
                            if (apexnet::validate_input({peer->player.id, input, tick, tick_rate, true},
                                                        options.anti_cheat))
                                peer->movement.submit(input, tick_rate);
                            else
                                ++invalid_input;
                        }
                    } else {
                        ++rejected;
                    }
                } else if (message.channel == receipt_channel) {
                    if (message.payload == apexnet::Bytes{0})
                        peer->publisher.acknowledge(std::nullopt);
                    else if (message.payload.size() == 5 && message.payload.front() == 1)
                        peer->publisher.acknowledge(apexnet::read(message.payload, 1, 4));
                    else
                        ++rejected;
                } else if (message.channel == event_channel) {
                    if (now < peer->next_event) {
                        ++limited;
                        continue;
                    }
                    const auto event = apexnet::decode_event(message.payload);
                    if (lobby.room(peer->player.id)->direct || !event || event->type != 1 ||
                        event->sender != 0 || event->payload != apexnet::Bytes{42}) {
                        ++rejected;
                        continue;
                    }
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
                } else if (message.channel == tag_channel && message.payload.size() == 4) {
                    if (now < peer->next_tag) {
                        ++limited;
                        continue;
                    }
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
                } else {
                    ++rejected;
                }
            }
        }

        if (bridge) {
            for (const auto& command : bridge->commands()) {
                const auto peer = std::find_if(peers.begin(), peers.end(), [&](const Peer& other) {
                    return other.session_confirmed && other.player.id == command.peer;
                });
                const auto id = std::to_string(command.peer);
                if (peer == peers.end()) {
                    log_event(bridge, "Player " + id + " is no longer connected.");
                    continue;
                }
                if (command.action == APEXNET_ADMIN_KICK) {
                    const auto payload = encode(Control{ControlKind::kicked, peer->nonce, peer->transport_session});
                    for (int copy = 0; copy < 3; ++copy)
                        socket.send(peer->crypto->seal(payload), peer->address);
                    markers.disconnect(command.peer);
                    lobby.leave(command.peer);
                    bridge->publish({APEXNET_EVENT_DISCONNECTED, command.peer, tick});
                    peers.erase(peer);
                    log_event(bridge, "Kicked player " + id + ".");
                } else if (command.action == APEXNET_ADMIN_RED || command.action == APEXNET_ADMIN_BLUE) {
                    const bool red = command.action == APEXNET_ADMIN_RED;
                    const bool changed = lobby.admin_team(command.peer, red ? Team::red : Team::blue);
                    log_event(bridge, changed ? "Assigned player " + id + " to " + (red ? "Red." : "Blue.")
                                              : "Cannot assign a team to player " + id + ".");
                } else {
                    const bool spectator = command.action == APEXNET_ADMIN_SPECTATE;
                    if (lobby.admin_spectator(command.peer, spectator)) {
                        peer->movement.reset(tick, peer->movement.latest());
                        log_event(bridge, "Set player " + id + (spectator ? " to spectator." : " to active player."));
                    } else {
                        log_event(bridge, "Player " + id + " is outside a room.");
                    }
                }
                next_roster = now;
            }
            for (auto& message : bridge->outgoing()) {
                const auto peer = std::find_if(peers.begin(), peers.end(), [&](const Peer& other) {
                    return other.session_confirmed && other.player.id == message.peer;
                });
                if (peer == peers.end() || !peer->link.queue(custom_channel, encode_custom(message.type, message.payload))) {
                    const std::string error = "Custom packet destination or queue unavailable";
                    bridge->publish({APEXNET_EVENT_ERROR, message.peer, tick, message.type,
                                     Bytes(error.begin(), error.end())});
                }
            }
        }
        const bool advanced = now >= next_tick;
        if (advanced) {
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
            packet_workers.for_each(peers.size(), [&](std::size_t index) {
                auto& peer = peers[index];
                if (!peer.session_confirmed)
                    return;
                peer.snapshot_credit += peer.pacer.snapshot_hz(tick_rate, peer.snapshot_wire_bytes) / tick_rate;
                if (peer.snapshot_credit < 1)
                    return;
                peer.snapshot_credit = std::min(1.0, peer.snapshot_credit - 1);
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
                auto payload = peer.publisher.publish(std::move(frame), 2 * tick_rate);
                constexpr auto per_fragment = apexnet::datagram_header + apexnet::batch_header +
                    apexnet::frame_length_size + apexnet::security_overhead;
                const double wire_bytes = payload.size() + per_fragment *
                    ((payload.size() + apexnet::fragment_size - 1) / apexnet::fragment_size);
                peer.snapshot_wire_bytes = peer.snapshot_wire_bytes == 0 ? wire_bytes :
                    0.875 * peer.snapshot_wire_bytes + 0.125 * wire_bytes;
                peer.link.queue(state_channel, std::move(payload));
            });
            next_tick += interval;
            if (next_tick <= now)
                next_tick = now + interval;
        }
        if (now >= next_roster) {
            for (auto& peer : peers)
                if (peer.session_confirmed)
                    peer.link.queue(receipt_channel, encode_status(lobby, peer, peers, server_secret));
            next_roster = now + 350ms;
        }
        packet_workers.for_each(peers.size(), [&](std::size_t index) {
            auto& peer = peers[index];
            if (peer.session_confirmed)
                flush_encrypted(socket, peer.address, *peer.crypto, peer.pacer, peer.link,
                                now, peer.transport_session);
        });
        if (advanced) {
            const auto work = milliseconds(Clock::now(), now);
            tick_work_ms = tick_work_ms == 0 ? work : 0.875 * tick_work_ms + 0.125 * work;
        }
        const bool observing = bridge && (bridge->observation & APEXNET_OBSERVE_TELEMETRY);
        if ((!dashboard_path.empty() || observing) && now >= next_dashboard) {
            apexnet::ServerDashboard stats;
            stats.capacity = capacity;
            stats.tick_rate = tick_rate;
            stats.packet_threads = threads;
            stats.tick = tick;
            stats.uptime = seconds;
            stats.actual_tick_rate = dashboard_tick != 0 && now > last_dashboard
                ? (tick - dashboard_tick) / std::chrono::duration<double>(now - last_dashboard).count() : 0;
            stats.work_ms = tick_work_ms;
            stats.traffic = socket.traffic();
            stats.rates = server_speed.sample(seconds, stats.traffic.tx_bytes, stats.traffic.rx_bytes);
            stats.rejected = total_rejected + rejected;
            stats.limited = total_limited + limited;
            stats.invalid_input = total_invalid + invalid_input;
            for (auto& peer : peers) {
                if (!peer.session_confirmed)
                    continue;
                ++stats.active;
                const auto* room = lobby.room(peer.player.id);
                const auto* member = lobby.member(peer.player.id);
                const auto& link = peer.pacer.measurements();
                stats.clients.push_back({peer.player.id, room ? room->id : 0, endpoint_label(peer.address),
                    member && member->spectator ? "Spectator" : member ? "Player" : "Lobby",
                    link, peer.dashboard_speed.sample(seconds, link.tx_bytes, link.rx_bytes),
                    peer.pacer.bytes_per_second(), peer.pacer.snapshot_hz(tick_rate, peer.snapshot_wire_bytes)});
            }
            if (observing)
                bridge->publish({APEXNET_EVENT_TELEMETRY, 0, tick, 0,
                    studio_telemetry(stats, lobby, peers, markers, bridge->missed_traces)});
            if (!dashboard_path.empty()) {
                try {
                    apexnet::write_dashboard(dashboard_path, stats);
                    dashboard_error_reported = false;
                } catch (const std::runtime_error& error) {
                    if (!dashboard_error_reported) {
                        std::cerr << "Dashboard: " << error.what() << '\n';
                        log_event(bridge, std::string("Dashboard: ") + error.what());
                    }
                    dashboard_error_reported = true;
                }
            }
            dashboard_tick = tick;
            last_dashboard = now;
            next_dashboard = now + (observing ? 200ms : 1s);
        }
        std::this_thread::sleep_until(std::min(next_tick, now + 5ms));
    }
}

} // namespace apexnet::runtime
