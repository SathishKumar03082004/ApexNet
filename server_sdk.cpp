#include "platform_network.hpp"
#include "server_runtime.hpp"
#include "sdk_errors.hpp"

#include <memory>
#include <thread>

using apexnet::sdk::error;

struct apexnet_server {
    apexnet::runtime::ServerOptions options;
    apexnet::runtime::ServerBridge bridge;
    std::thread worker;
    apexnet_event_callback callback = nullptr;
    void* userdata = nullptr;
    bool dispatching = false;
};

extern "C" {

void apexnet_server_config_init(apexnet_server_config* config) {
    if (config)
        *config = {"127.0.0.1", nullptr, nullptr, 45000, 20, 32, 128, 2, 5000, 20000};
}

apexnet_server* apexnet_server_create(const apexnet_server_config* config) {
    try {
        if (!config || !config->bind_address || !*config->bind_address ||
            config->tick_rate < 1 || config->tick_rate > 120 ||
            config->capacity < 1 || config->capacity > apexnet::max_players ||
            config->bandwidth_kib < 8 || config->bandwidth_kib > 1024 ||
            config->packet_threads < 1 || config->packet_threads > 8 ||
            config->idle_timeout_ms < 1000 || config->idle_timeout_ms > 60000 ||
            config->recovery_window_ms > 120000)
            throw std::runtime_error("Invalid ApexNet server configuration");
        auto server = std::make_unique<apexnet_server>();
        auto& options = server->options;
        options.bind_address = config->bind_address;
        options.port = config->port;
        options.tick_rate = config->tick_rate;
        options.capacity = config->capacity;
        options.bandwidth_kib = config->bandwidth_kib;
        options.packet_threads = config->packet_threads;
        options.idle_timeout_ms = config->idle_timeout_ms;
        options.recovery_window_ms = config->recovery_window_ms;
        options.console = false;
        if (config->account || config->key_hex) {
            const auto key = config->key_hex ? apexnet::parse_secret(config->key_hex) : std::nullopt;
            if (!key || !config->account || !apexnet::valid_username(config->account))
                throw std::runtime_error("Invalid ApexNet server credential");
            options.credentials.emplace(config->account, *key);
        }
        return server.release();
    } catch (const std::exception& ex) { error(ex.what()); return nullptr; }
}

int apexnet_server_start(apexnet_server* server) {
    if (!server || server->bridge.state != APEXNET_SERVER_IDLE)
        return 0;
    server->bridge.state = APEXNET_SERVER_STARTING;
    try {
        server->worker = std::thread([server] {
            try {
                apexnet::runtime::run_server(server->options, &server->bridge);
                server->bridge.state = APEXNET_SERVER_STOPPED;
                server->bridge.publish({APEXNET_EVENT_STOPPED});
            } catch (const std::exception& ex) {
                const std::string message(ex.what());
                server->bridge.state = APEXNET_SERVER_FAILED;
                server->bridge.publish({APEXNET_EVENT_ERROR, 0, 0, 0,
                                        apexnet::Bytes(message.begin(), message.end())});
            }
        });
        return 1;
    } catch (const std::exception& ex) {
        error(ex.what());
        server->bridge.state = APEXNET_SERVER_FAILED;
        return 0;
    }
}

void apexnet_server_stop(apexnet_server* server) {
    if (server && server->worker.joinable()) {
        server->bridge.stopping = true;
        server->worker.join();
    }
}

void apexnet_server_destroy(apexnet_server* server) {
    if (!server || server->dispatching)
        return;
    apexnet_server_stop(server);
    delete server;
}

int apexnet_server_state(const apexnet_server* server) {
    return server ? server->bridge.state.load() : APEXNET_SERVER_FAILED;
}

std::uint16_t apexnet_server_port(const apexnet_server* server) {
    return server ? server->bridge.port.load() : 0;
}

void apexnet_server_set_callback(apexnet_server* server, apexnet_event_callback callback, void* userdata) {
    if (server) {
        server->callback = callback;
        server->userdata = userdata;
    }
}

std::size_t apexnet_server_poll(apexnet_server* server, std::size_t limit) {
    if (!server || server->dispatching || !server->callback)
        return 0;
    server->dispatching = true;
    std::size_t count = 0;
    try {
        const auto callback = server->callback;
        void* userdata = server->userdata;
        for (const auto& event : server->bridge.events(limit)) {
            const apexnet_event info{event.type, event.peer, event.tick, event.packet_type,
                static_cast<std::uint8_t>(event.packet_type ? apexnet::custom_channel : 0),
                event.data.data(), event.data.size()};
            callback(&info, userdata);
            ++count;
        }
    } catch (const std::exception& ex) { error(ex.what()); }
      catch (...) { error("ApexNet server callback failed"); }
    server->dispatching = false;
    return count;
}

int apexnet_server_register_packet(apexnet_server* server, std::uint16_t type, std::size_t maximum) {
    try { return server && server->bridge.register_packet(type, maximum); }
    catch (const std::exception& ex) { error(ex.what()); return 0; }
}

int apexnet_server_send_packet(apexnet_server* server, std::uint32_t peer, std::uint16_t type,
                               const std::uint8_t* data, std::size_t size) {
    try { return server && server->bridge.state == APEXNET_SERVER_RUNNING &&
                 server->bridge.send(peer, type, data, size); }
    catch (const std::exception& ex) { error(ex.what()); return 0; }
}

void apexnet_server_observe(apexnet_server* server, unsigned flags) {
    if (server)
        server->bridge.observation = flags & (APEXNET_OBSERVE_TELEMETRY | APEXNET_OBSERVE_PACKETS);
}

int apexnet_server_set_simulation(apexnet_server* server, unsigned latency, unsigned jitter, unsigned loss) {
    if (!server || latency > 1000 || jitter > 1000 || loss > 100)
        return 0;
    try { server->bridge.simulate({latency, jitter, loss}); return 1; }
    catch (const std::exception& ex) { error(ex.what()); return 0; }
}

int apexnet_server_admin(apexnet_server* server, std::uint32_t peer, int action) {
    if (!server || server->bridge.state != APEXNET_SERVER_RUNNING || !peer ||
        action < APEXNET_ADMIN_KICK || action > APEXNET_ADMIN_PLAY)
        return 0;
    try { return server->bridge.admin({peer, action}); }
    catch (const std::exception& ex) { error(ex.what()); return 0; }
}

}
