#include <apexnet/apexnet.h>
#include <apexnet/serialization.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

struct Ping {
    std::uint32_t sequence = 0;
    std::string name;
};

apexnet::serialization::Bytes payload(const apexnet_event& event) {
    return event.size ? apexnet::serialization::Bytes(event.data, event.data + event.size)
                      : apexnet::serialization::Bytes{};
}

template<class Archive> void apexnet_fields(Archive& fields, Ping& ping) {
    fields(ping.sequence, ping.name);
}

struct Host {
    apexnet_server* server = nullptr;
    unsigned connections = 0, packets = 0, disconnected = 0;
    bool started = false, error = false, unknown = false;
};

void on_server(const apexnet_event* event, void* context) {
    auto& host = *static_cast<Host*>(context);
    if (event->type == APEXNET_EVENT_STARTED)
        host.started = true;
    else if (event->type == APEXNET_EVENT_CONNECTED)
        ++host.connections;
    else if (event->type == APEXNET_EVENT_DISCONNECTED)
        ++host.disconnected;
    else if (event->type == APEXNET_EVENT_ERROR) {
        host.error = true;
        std::cerr << std::string(reinterpret_cast<const char*>(event->data), event->size) << '\n';
    } else if (event->type == APEXNET_EVENT_PACKET) {
        if (event->packet_type != 10) {
            host.unknown = true;
            return;
        }
        const auto ping = apexnet::serialization::decode<Ping>(payload(*event));
        if (!ping || !apexnet_server_send_packet(host.server, event->peer, 11, event->data, event->size))
            host.error = true;
        else
            ++host.packets;
    }
}

using Client = std::unique_ptr<apexnet_client, decltype(&apexnet_client_destroy)>;
struct Session {
    Client client{nullptr, apexnet_client_destroy};
    unsigned received = 0;
    unsigned sent = 0;
    bool connected = false, snapshot = false, disconnected = false, failed = false;
    Clock::time_point sent_at{};
    double roundtrip_ms = 0;
};

void on_client(const apexnet_event* event, void* context) {
    auto& session = *static_cast<Session*>(context);
    if (event->type == APEXNET_EVENT_CONNECTED)
        session.connected = true;
    else if (event->type == APEXNET_EVENT_SNAPSHOT)
        session.snapshot = true;
    else if (event->type == APEXNET_EVENT_DISCONNECTED)
        session.disconnected = true;
    else if (event->type == APEXNET_EVENT_ERROR)
        session.failed = true;
    else if (event->type == APEXNET_EVENT_PACKET) {
        const auto ping = apexnet::serialization::decode<Ping>(payload(*event));
        if (!ping || event->packet_type != 11 || ping->sequence != session.sent) {
            session.failed = true;
        } else {
            ++session.received;
            session.roundtrip_ms += std::chrono::duration<double, std::milli>(Clock::now() - session.sent_at).count();
        }
    }
}

void check(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

unsigned count_arg(const char* value, unsigned maximum) {
    char* end = nullptr;
    const auto count = std::strtoul(value, &end, 10);
    if (!*value || *end || !count || count > maximum)
        throw std::runtime_error("Invalid load-test count");
    return static_cast<unsigned>(count);
}
}

int main(int argc, char** argv) {
    try {
        const auto clients = argc > 1 ? count_arg(argv[1], 128) : 2;
        const auto rounds = argc > 2 ? count_arg(argv[2], 100) : 3;
        auto config = apexnet_server_config{};
        apexnet_server_config_init(&config);
        config.port = 0;
        config.capacity = static_cast<std::uint16_t>(clients);
        config.account = "integration";
        const std::string key = "ad126f33878438205bd40e56f645cb202db4d09215f9dd781fb21db8cf5d9655";
        config.key_hex = key.c_str();
        const std::unique_ptr<apexnet_server, decltype(&apexnet_server_destroy)>
            server(apexnet_server_create(&config), apexnet_server_destroy);
        check(server != nullptr, apexnet_last_error());
        Host host{server.get()};
        apexnet_server_set_callback(server.get(), on_server, &host);
        check(apexnet_server_register_packet(server.get(), 10, 128), "server request registration failed");
        check(apexnet_server_register_packet(server.get(), 11, 128), "server response registration failed");
        check(!apexnet_server_register_packet(server.get(), 10, 128), "duplicate registration accepted");
        check(apexnet_server_start(server.get()), apexnet_last_error());
        auto start_deadline = Clock::now() + 3s;
        while (Clock::now() < start_deadline && !host.started && !host.error) {
            apexnet_server_poll(server.get(), 0);
            std::this_thread::sleep_for(5ms);
        }
        check(host.started && apexnet_server_port(server.get()) != 0, "server did not bind an ephemeral port");

        std::vector<Session> sessions(clients);
        const auto start = Clock::now();
        const auto deadline = start + 8s + 300ms * clients + 200ms * rounds;
        auto next_client = start;
        unsigned launched = 0, completed = 0;
        while (Clock::now() < deadline && completed != clients && !host.error) {
            apexnet_server_poll(server.get(), 0);
            if (launched < clients && Clock::now() >= next_client) {
                auto& session = sessions[launched++];
                session.client.reset(apexnet_client_create(config.bind_address,
                    apexnet_server_port(server.get()), config.account, config.key_hex));
                check(session.client != nullptr, apexnet_last_error());
                apexnet_client_set_callback(session.client.get(), on_client, &session);
                check(apexnet_client_register_packet(session.client.get(), 10, 128) &&
                      apexnet_client_register_packet(session.client.get(), 11, 128) &&
                      apexnet_client_register_packet(session.client.get(), 20, 0), "client registration failed");
                next_client = Clock::now() + 220ms;
            }
            completed = 0;
            for (unsigned i = 0; i < launched; ++i) {
                auto& session = sessions[i];
                const int state = apexnet_client_pump(session.client.get());
                check(state != APEXNET_FAILED && !session.failed, apexnet_last_error());
                if (session.connected && session.snapshot && session.received == rounds) {
                    ++completed;
                } else if (state == APEXNET_CONNECTED && session.snapshot && session.sent == session.received) {
                    const auto payload = apexnet::serialization::encode(Ping{session.sent + 1, "load"});
                    check(payload && apexnet_client_send_packet(session.client.get(), 10,
                        payload->data(), payload->size()), "could not queue a custom packet");
                    if (session.sent == 0)
                        check(apexnet_client_send_packet(session.client.get(), 20, nullptr, 0),
                              "could not submit a locally registered but unknown server packet");
                    ++session.sent;
                    session.sent_at = Clock::now();
                }
            }
            std::this_thread::sleep_for(5ms);
        }
        check(completed == clients && host.connections == clients && host.packets == clients * rounds &&
              !host.error && !host.unknown, "not all clients completed the event and custom packet exchange");
        double total_ms = 0;
        for (auto& session : sessions) {
            apexnet_client_disconnect(session.client.get());
            total_ms += session.roundtrip_ms;
        }
        const auto stop_deadline = Clock::now() + 2s;
        while (Clock::now() < stop_deadline &&
               (host.disconnected != clients || std::any_of(sessions.begin(), sessions.end(),
                    [](const Session& session) { return !session.disconnected; }))) {
            for (auto& session : sessions)
                apexnet_client_pump(session.client.get());
            apexnet_server_poll(server.get(), 0);
            std::this_thread::sleep_for(5ms);
        }
        check(host.disconnected == clients && std::all_of(sessions.begin(), sessions.end(),
            [](const Session& session) { return session.disconnected; }), "disconnect callbacks missing");
        apexnet_server_stop(server.get());
        check(apexnet_server_state(server.get()) == APEXNET_SERVER_STOPPED, "SDK server did not stop");
        std::cout << clients << " clients | " << host.packets << " custom replies | "
                  << total_ms / host.packets << " ms average application round trip\n";
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
