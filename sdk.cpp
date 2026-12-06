#include "platform_network.hpp"
#include <apexnet/apexnet.h>

#include "authentication.hpp"
#include "pacing.hpp"
#include "replication.hpp"
#include "simulation.hpp"
#include "custom_packets.hpp"
#include "sdk_errors.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace {
using namespace std::chrono_literals;
using namespace apexnet;
using Clock = Link::Clock;


using apexnet::sdk::error;

std::uint64_t attempt_nonce() {
    const auto bytes = random_secret();
    std::uint64_t nonce = 0;
    std::memcpy(&nonce, bytes.data(), sizeof(nonce));
    return nonce == 0 ? 1 : nonce;
}
}

struct apexnet_client {
    apexnet_client(const char* address, std::uint16_t port, const char* user, Secret key)
        : remote(net::endpoint(address, port)), socket(remote.storage.ss_family),
          account(user), credential(key) {
        socket.bind_to(net::endpoint(remote.storage.ss_family == AF_INET ? "0.0.0.0" : "::", 0));
        socket.nonblocking();
    }

    ~apexnet_client() {
        if (session && crypto && status != APEXNET_CLOSED) {
            try { send_control({ControlKind::disconnect, nonce, session}); } catch (...) {}
        }
    }

    void send(const Bytes& bytes) {
        if (!bytes.empty())
            socket.send(bytes.data(), bytes.size(), remote);
    }
    void send_control(const Control& control) { send(crypto->seal(encode(control))); }

    void emit(int type, std::uint8_t channel = 0, std::uint16_t custom_type = 0,
              const std::uint8_t* data = nullptr, std::size_t size = 0) const {
        if (callback) {
            const apexnet_event event{type, player, world.latest() ? world.latest()->tick : 0,
                                      custom_type, channel, data, size};
            callback(&event, userdata);
        }
    }

    void restart(Clock::time_point now) {
        const auto old_status = status;
        status = player ? APEXNET_RECONNECTING : APEXNET_CONNECTING;
        if (old_status == APEXNET_CONNECTED)
            emit(APEXNET_EVENT_DISCONNECTED);
        nonce = attempt_nonce();
        session = probe = 0;
        context.clear();
        proof.clear();
        crypto.reset();
        probes.clear();
        latest_probe.reset();
        may_play = false;
        next_control = next_input = now;
        link = Link{};
        pace = PacketPacer{};
        world = WorldSubscriber{};
        prediction = Prediction{};
        messages.clear();
    }

    void process_control(const Control& control, Clock::time_point now) {
        if (control.nonce != nonce)
            return;
        if (control.kind == ControlKind::kicked && session && control.session == session) {
            session = 0;
            status = APEXNET_CLOSED;
            emit(APEXNET_EVENT_DISCONNECTED);
            return;
        }
        if (status == APEXNET_CLOSING) {
            if (control.kind == ControlKind::disconnected && control.session == session) {
                status = APEXNET_CLOSED;
                session = 0;
                emit(APEXNET_EVENT_DISCONNECTED);
            }
            return;
        }
        if (control.kind == ControlKind::incompatible && session == 0)
            throw std::runtime_error("Server rejected this ApexNet wire version");
        if (control.kind == ControlKind::welcome && session == 0 && control.session && control.player_id &&
            control.recovery_key && compatible(control) && control.tick_rate >= 1 && control.tick_rate <= 120) {
            session = control.session;
            player = control.player_id;
            recovery = control.recovery_key;
            tick_rate = control.tick_rate;
            last_pong = next_control = now;
        }
        if (control.kind == ControlKind::pong && session && control.session == session) {
            const auto sent = probes.find(control.probe);
            if (sent != probes.end() && (!latest_probe || newer(control.probe, *latest_probe))) {
                const bool was_connected = status == APEXNET_CONNECTED;
                latest_probe = control.probe;
                last_pong = now;
                probes.erase(sent);
                status = APEXNET_CONNECTED;
                if (!was_connected) {
                    emit(last_connected_player == player ? APEXNET_EVENT_RECONNECTED : APEXNET_EVENT_CONNECTED);
                    last_connected_player = player;
                }
            }
        }
    }

    void receive(Clock::time_point now) {
        for (int i = 0; i < 128; ++i) {
            net::Endpoint sender;
            const int size = socket.receive(scratch.data(), scratch.size(), sender);
            if (size < 0)
                break;
            if (size == 0 || !net::same_endpoint(sender, remote))
                continue;
            const Bytes wire(scratch.begin(), scratch.begin() + size);
            if (session == 0 && context.empty()) {
                if (auto cookie = use_challenge(wire, nonce, account)) {
                    context = std::move(*cookie);
                    crypto = session_crypto(credential, context, false);
                    Control hello{ControlKind::hello, nonce};
                    hello.recovery_key = recovery;
                    proof = protect_hello(credential, context, hello);
                    proof_started = next_control = now;
                }
                continue;
            }
            auto data = crypto->open(wire);
            if (!data) {
                if (!session)
                    if (auto control = open_handshake_status(credential, context, wire))
                        process_control(*control, now);
                continue;
            }
            if (auto control = decode_control(*data)) {
                process_control(*control, now);
                continue;
            }
            if (status != APEXNET_CONNECTED)
                continue;
            auto frames = pace.receive(now, *data, session);
            if (!frames)
                continue;
            for (auto& frame : *frames) {
                for (auto& message : link.receive(std::move(frame))) {
                    if (message.channel == 0) {
                        if (world.receive(message.payload, player)) {
                            const auto& state = *world.latest();
                            const auto& self = state.entities.at(player);
                            if (self.x <= 799000 && self.y <= 599000)
                                prediction.reconcile(state.tick, {self.id, self.x, self.y}, tick_rate);
                            emit(APEXNET_EVENT_SNAPSHOT);
                        }
                    } else if (message.channel == 3) {
                        if (message.payload.size() >= 18 && message.payload[0] == 'L' &&
                            message.payload[17] <= 3)
                            may_play = read(message.payload, 1, 4) != 0 && !(message.payload[17] & 1);
                    } else if (message.channel == custom_channel) {
                        const auto packet = decode_custom(message.payload);
                        if (packet && custom.accepts(packet->type, packet->payload.size()))
                            emit(APEXNET_EVENT_PACKET, message.channel, packet->type,
                                 packet->payload.data(), packet->payload.size());
                    } else {
                        emit(APEXNET_EVENT_MESSAGE, message.channel, 0,
                             message.payload.data(), message.payload.size());
                        if (messages.size() >= 128)
                            messages.pop_front();
                        messages.push_back(std::move(message));
                    }
                }
            }
        }
    }

    int pump() {
        if (status == APEXNET_CLOSED || status == APEXNET_FAILED)
            return status;
        const auto now = Clock::now();
        receive(now);
        if (status == APEXNET_CLOSING) {
            if (now >= close_at) {
                status = APEXNET_CLOSED;
                session = 0;
                emit(APEXNET_EVENT_DISCONNECTED);
            } else if (now >= next_control) {
                send_control({ControlKind::disconnect, nonce, session});
                next_control = now + 100ms;
            }
            return status;
        }
        if (status == APEXNET_CLOSED)
            return status;
        if ((session && (now - last_pong >= 5s || link.failed())) ||
            (!session && !proof.empty() && now - proof_started >= 4s))
            restart(now);
        if (now >= next_control) {
            if (!session) {
                send(proof.empty() ? make_query(nonce, account) : proof);
                next_control = now + 300ms;
            } else {
                Control ping{ControlKind::ping, nonce, session};
                ping.probe = ++probe;
                probes.emplace(probe, now);
                if (probes.size() > 16)
                    probes.erase(probes.begin());
                send_control(ping);
                next_control = now + 1s;
            }
        }
        if (status == APEXNET_CONNECTED) {
            if (world.latest() && now >= next_input) {
                const auto ahead = static_cast<unsigned>(std::clamp(
                    1.0 + std::ceil(pace.rtt_ms() * tick_rate / 2000.0),
                    1.0, static_cast<double>(prediction_limit)));
                if (may_play) {
                    prediction.advance(ahead, direction, tick_rate);
                    link.queue(0, encode_inputs(prediction.pending()));
                }
                link.queue(3, world.receipt());
                next_input = now + std::min(pace.input_interval(),
                                            std::chrono::milliseconds(6000 / tick_rate));
            }
            pace.flush(now, link, session, [&](const Bytes& batch) {
                PacketPool::Lease packet(PacketPool::local());
                crypto->seal_into(batch, packet.get());
                send(packet.get());
            });
        }
        return status;
    }

    net::SocketSystem network;
    net::Endpoint remote;
    net::DatagramSocket socket;
    std::string account;
    Secret credential;
    std::uint64_t nonce = attempt_nonce(), recovery = 0;
    std::uint32_t session = 0, player = 0, probe = 0, request = 0;
    std::uint32_t last_connected_player = 0;
    unsigned tick_rate = 20;
    std::uint8_t direction = 0;
    bool may_play = false;
    bool pumping = false;
    apexnet_event_callback callback = nullptr;
    void* userdata = nullptr;
    int status = APEXNET_CONNECTING;
    Bytes context, proof;
    std::optional<SecureChannel> crypto;
    Link link;
    PacketRegistry custom;
    PacketPacer pace;
    WorldSubscriber world;
    Prediction prediction;
    std::array<std::uint8_t, udp_payload_limit> scratch{};
    std::deque<Message> messages;
    std::map<std::uint32_t, Clock::time_point> probes;
    std::optional<std::uint32_t> latest_probe;
    Clock::time_point next_control{}, proof_started{}, last_pong{}, next_input{}, close_at{};
};

extern "C" {
std::uint32_t apexnet_abi_version(void) { return 1; }
std::uint32_t apexnet_wire_version(void) { return apexnet::transport_version; }
const char* apexnet_last_error(void) { return apexnet::sdk::error_text; }

apexnet_client* apexnet_client_create(const char* address, std::uint16_t port,
                                     const char* account, const char* key_hex) {
    try {
        const auto key = key_hex ? apexnet::parse_secret(key_hex) : std::nullopt;
        if (!address || !*address || !port || !account || !apexnet::valid_username(account) || !key)
            throw std::runtime_error("Expected address, port, account and a 64-digit hex key");
        return new apexnet_client(address, port, account, *key);
    } catch (const std::exception& ex) { error(ex.what()); return nullptr; }
}

void apexnet_client_destroy(apexnet_client* client) {
    if (client && !client->pumping)
        delete client;
}

int apexnet_client_pump(apexnet_client* client) {
    if (!client || client->pumping)
        return APEXNET_FAILED;
    client->pumping = true;
    try {
        const int status = client->pump();
        client->pumping = false;
        return status;
    }
    catch (const std::exception& ex) {
        error(ex.what());
    } catch (...) {
        error("ApexNet client callback failed");
    }
    client->status = APEXNET_FAILED;
    try {
        const auto* message = apexnet_last_error();
        client->emit(APEXNET_EVENT_ERROR, 0, 0, reinterpret_cast<const std::uint8_t*>(message),
                     std::strlen(message));
    } catch (...) {}
    client->pumping = false;
    return APEXNET_FAILED;
}

void apexnet_client_disconnect(apexnet_client* client) {
    if (!client || client->status == APEXNET_CLOSED || client->status == APEXNET_CLOSING)
        return;
    if (!client->session) {
        client->status = APEXNET_CLOSED;
        return;
    }
    client->status = APEXNET_CLOSING;
    client->next_control = Clock::now();
    client->close_at = client->next_control + 500ms;
}

int apexnet_client_set_input(apexnet_client* client, std::uint8_t direction) {
    if (!client || direction > 15 || (direction & 3) == 3 || (direction & 12) == 12)
        return 0;
    client->direction = direction;
    return 1;
}

std::uint32_t apexnet_client_player_id(const apexnet_client* client) {
    return client ? client->player : 0;
}
std::uint32_t apexnet_client_snapshot_tick(const apexnet_client* client) {
    return client && client->world.latest() ? client->world.latest()->tick : 0;
}

std::size_t apexnet_client_entities(const apexnet_client* client, apexnet_entity* out, std::size_t capacity) {
    if (!client || !client->world.latest())
        return 0;
    const auto& entities = client->world.latest()->entities;
    std::size_t index = 0;
    for (const auto& entry : entities) {
        if (!out || index >= capacity)
            break;
        const auto& e = entry.second;
        const auto& self = client->prediction.player();
        out[index++] = {e.id, e.owner, e.id == self.id ? self.x : e.x,
                        e.id == self.id ? self.y : e.y, e.type, 0};
    }
    return entities.size();
}

int apexnet_client_variable(const apexnet_client* client, std::uint32_t entity,
                            std::uint8_t key, std::int32_t* value) {
    if (!client || !value || !client->world.latest())
        return 0;
    const auto& entities = client->world.latest()->entities;
    const auto entry = entities.find(entity);
    if (entry == entities.end())
        return 0;
    const auto variable = entry->second.variables.find(key);
    if (variable == entry->second.variables.end())
        return 0;
    *value = variable->second;
    return 1;
}

int apexnet_client_stats(const apexnet_client* client, apexnet_stats* out) {
    if (!client || !out)
        return 0;
    const auto& stats = client->pace.measurements();
    *out = {stats.tx_bytes, stats.rx_bytes, stats.acknowledged, stats.lost_packets,
            stats.smoothed_rtt_ms, stats.jitter_ms, client->pace.bytes_per_second()};
    return 1;
}

std::uint32_t apexnet_client_rpc(apexnet_client* client, std::uint16_t method, std::uint32_t entity,
                                const std::uint8_t* arguments, std::size_t length) {
    if (!client || client->status != APEXNET_CONNECTED || !method ||
        length > application_payload_limit || (length && !arguments))
        return 0;
    try {
        if (++client->request == 0)
            ++client->request;
        Bytes payload;
        if (length)
            payload.assign(arguments, arguments + length);
        return client->link.queue(6, encode_rpc({method, client->request, entity, std::move(payload)}))
            ? client->request : 0;
    } catch (const std::exception& ex) { error(ex.what()); return 0; }
}

int apexnet_client_receive(apexnet_client* client, std::uint8_t* channel,
                          std::uint8_t* data, std::size_t capacity, std::size_t* length) {
    if (!client || !channel || !length || client->messages.empty())
        return 0;
    const auto& message = client->messages.front();
    *channel = message.channel;
    *length = message.payload.size();
    if (*length > capacity || !data)
        return -1;
    std::copy(message.payload.begin(), message.payload.end(), data);
    client->messages.pop_front();
    return 1;
}

void apexnet_client_set_callback(apexnet_client* client, apexnet_event_callback callback, void* userdata) {
    if (client) {
        client->callback = callback;
        client->userdata = userdata;
    }
}

int apexnet_client_register_packet(apexnet_client* client, std::uint16_t type, std::size_t maximum) {
    try { return client && client->custom.register_type(type, maximum); }
    catch (const std::exception& ex) { error(ex.what()); return 0; }
}

int apexnet_client_send_packet(apexnet_client* client, std::uint16_t type,
                               const std::uint8_t* data, std::size_t size) {
    if (!client || client->status != APEXNET_CONNECTED || (size && !data) ||
        !client->custom.accepts(type, size))
        return 0;
    try {
        Bytes payload;
        if (size)
            payload.assign(data, data + size);
        return client->link.queue(custom_channel, encode_custom(type, payload));
    } catch (const std::exception& ex) { error(ex.what()); return 0; }
}
}
