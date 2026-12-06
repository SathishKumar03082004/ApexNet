#pragma once

#include "authentication.hpp"
#include "custom_packets.hpp"
#include "simulation.hpp"
#include <apexnet/apexnet.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <string>

namespace apexnet::runtime {

struct ServerOptions {
    std::string bind_address = "127.0.0.1";
    std::uint16_t port = 45000;
    unsigned tick_rate = 20, capacity = 32, bandwidth_kib = 0, packet_threads = 0;
    unsigned idle_timeout_ms = 5000, recovery_window_ms = 20000;
    Credentials credentials;
    bool console = true;
    AntiCheatHook anti_cheat = nullptr;
};

struct ServerEvent {
    int type;
    std::uint32_t peer = 0, tick = 0;
    std::uint16_t packet_type = 0;
    Bytes data{};
};

struct OutgoingPacket {
    std::uint32_t peer;
    std::uint16_t type;
    Bytes payload;
};

struct SimulationSettings { unsigned latency, jitter, loss; };
struct AdminCommand { std::uint32_t peer; int action; };

class ServerBridge {
public:
    std::atomic<bool> stopping{false};
    std::atomic<int> state{APEXNET_SERVER_IDLE};
    std::atomic<std::uint16_t> port{0};
    std::atomic<unsigned> observation{0};
    std::atomic<std::uint64_t> missed_traces{0};

    bool register_packet(std::uint16_t type, std::size_t maximum) {
        const std::lock_guard<std::mutex> lock(mutex_);
        return registry_.register_type(type, maximum);
    }
    bool accepts(std::uint16_t type, std::size_t size) {
        const std::lock_guard<std::mutex> lock(mutex_);
        return registry_.accepts(type, size);
    }
    void publish(ServerEvent event);
    std::deque<ServerEvent> events(std::size_t limit);
    bool send(std::uint32_t peer, std::uint16_t type, const std::uint8_t* data, std::size_t size);
    std::deque<OutgoingPacket> outgoing();
    void simulate(SimulationSettings value);
    std::optional<SimulationSettings> simulation();
    bool admin(AdminCommand command);
    std::deque<AdminCommand> commands();

private:
    std::mutex mutex_;
    PacketRegistry registry_;
    std::deque<ServerEvent> events_;
    std::deque<OutgoingPacket> outgoing_;
    std::optional<ServerEvent> telemetry_;
    std::optional<SimulationSettings> simulation_;
    std::deque<AdminCommand> commands_;
};

void run_server(const ServerOptions& options, ServerBridge* bridge = nullptr);

} // namespace apexnet::runtime
