#pragma once

#include "platform_network.hpp"

#include "transport.hpp"
#include "simulation.hpp"
#include "replication.hpp"
#include "lobby.hpp"
#include "authentication.hpp"
#include "pacing.hpp"
#include "packet_workers.hpp"
#include "diagnostics.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace apexnet::runtime {

using namespace std::chrono_literals;
using apexnet::net::Endpoint;
using apexnet::net::endpoint;
using apexnet::net::same_endpoint;
using Clock = std::chrono::steady_clock;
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

inline double milliseconds(Clock::time_point time, Clock::time_point epoch) {
    return std::chrono::duration<double, std::milli>(time - epoch).count();
}

inline std::string endpoint_label(const Endpoint& value) {
    char host[NI_MAXHOST]{}, service[NI_MAXSERV]{};
    if (getnameinfo(value.address(), value.size, host, sizeof(host), service, sizeof(service),
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0)
        return "unknown";
    return "[" + std::string(host) + "]:" + service;
}

inline std::string environment(const char* name) {
    if (const auto* value = std::getenv(name))
        return value;
    return {};
}

inline unsigned setting(const char* name, unsigned default_value, unsigned min, unsigned max);

struct UdpSocket {
    explicit UdpSocket(int family, bool diagnostics = false)
        : raw_(family), capture_(diagnostics ? environment("APEXNET_CAPTURE") : "",
                   diagnostics ? environment("APEXNET_TRAFFIC_LOG") : ""),
          latency_(diagnostics ? setting("APEXNET_SIM_LATENCY_MS", 0, 0, 1000) : 0),
          jitter_(diagnostics ? setting("APEXNET_SIM_JITTER_MS", 0, 0, 1000) : 0),
          loss_(diagnostics ? setting("APEXNET_SIM_LOSS_PERCENT", 0, 0, 100) : 0),
          random_(diagnostics ? setting("APEXNET_SIM_SEED", std::random_device{}(), 0,
                                        std::numeric_limits<unsigned>::max()) : 0) {}
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    void nonblocking() const { raw_.nonblocking(); }
    void bind_to(const Endpoint& destination) const { raw_.bind_to(destination); }
    void option(int level, int name, int value) const { raw_.option(level, name, value); }
    std::uint16_t bound_port() const { return raw_.bound_port(); }
    // Set these from the socket's owning thread between packet phases.
    void set_simulation(unsigned latency, unsigned jitter, unsigned loss) {
        latency_ = std::chrono::milliseconds(latency);
        jitter_ = std::chrono::milliseconds(jitter);
        loss_ = loss;
    }
    using Trace = std::function<void(apexnet::TrafficKind, const Endpoint&, const apexnet::Bytes&)>;
    void set_trace(Trace trace) { trace_ = std::move(trace); }

    const apexnet::Bytes* receive(Endpoint& source) {
        pump();
        const int size = raw_.receive(receive_scratch.data(), receive_scratch.size(), source);
        if (size < 0)
            return nullptr;
        receive_buffer.assign(receive_scratch.begin(), receive_scratch.begin() + size);
        traffic_.received(receive_buffer.size());
        record(apexnet::TrafficKind::received, source, receive_buffer);
        return &receive_buffer;
    }

    void send(const apexnet::Bytes& bytes, const Endpoint& destination) const {
        if (loss_ || latency_.count() || jitter_.count()) {
            const std::lock_guard<std::mutex> lock(simulation_mutex_);
            if ((loss_ && std::uniform_int_distribution<unsigned>(0, 99)(random_) < loss_) ||
                pending_.size() >= 4096) {
                traffic_.dropped();
                record(apexnet::TrafficKind::dropped, destination, bytes);
                return;
            }
            const int jitter = static_cast<int>(jitter_.count());
            const int variation = jitter ? std::uniform_int_distribution<int>(-jitter, jitter)(random_) : 0;
            const auto delay = std::max(0ms, latency_ + std::chrono::milliseconds(variation));
            if (delay.count()) {
                pending_.emplace(Clock::now() + delay, DelayedDatagram{destination, bytes});
                return;
            }
        }
        send_now(bytes, destination);
    }

    apexnet::TrafficTotals traffic() const { return traffic_.totals(); }
    std::chrono::milliseconds simulated_latency() const { return latency_ + jitter_; }
    bool records_snapshots() const { return capture_.records_snapshots(); }
    void record_snapshot(const apexnet::Snapshot& snapshot) {
        capture_.record(apexnet::TrafficKind::snapshot, {}, apexnet::encode(snapshot));
    }

private:
    struct DelayedDatagram {
        Endpoint destination;
        apexnet::Bytes bytes;
    };

    void pump() {
        if (!latency_.count() && !jitter_.count() && pending_.empty())
            return;
        for (;;) {
            std::optional<DelayedDatagram> packet;
            {
                const std::lock_guard<std::mutex> lock(simulation_mutex_);
                if (pending_.empty() || pending_.begin()->first > Clock::now())
                    return;
                packet.emplace(std::move(pending_.begin()->second));
                pending_.erase(pending_.begin());
            }
            send_now(packet->bytes, packet->destination);
        }
    }

    void record(apexnet::TrafficKind kind, const Endpoint& address, const apexnet::Bytes& bytes) const {
        if (capture_.enabled())
            capture_.record(kind, endpoint_label(address), bytes);
        if (trace_)
            trace_(kind, address, bytes);
    }

    void send_now(const apexnet::Bytes& bytes, const Endpoint& destination) const {
        if (raw_.send(bytes.data(), bytes.size(), destination)) {
            traffic_.sent(bytes.size());
            record(apexnet::TrafficKind::sent, destination, bytes);
        }
    }

    apexnet::net::DatagramSocket raw_;
    mutable apexnet::TrafficCapture capture_;
    mutable apexnet::TrafficTracker traffic_;
    std::chrono::milliseconds latency_, jitter_;
    unsigned loss_;
    Trace trace_;
    mutable std::mutex simulation_mutex_;
    mutable std::mt19937 random_;
    mutable std::multimap<Clock::time_point, DelayedDatagram> pending_;
    std::array<std::uint8_t, apexnet::udp_payload_limit> receive_scratch;
    apexnet::Bytes receive_buffer;
};

inline std::pair<std::string, apexnet::Secret> local_credential() {
    const char* account = std::getenv("APEXNET_USER");
    const char* raw = std::getenv("APEXNET_KEY");
    const std::string username = account && *account ? account : "player";
    const auto key = raw ? apexnet::parse_secret(raw) : std::nullopt;
    if (!apexnet::valid_username(username) || !key)
        throw std::runtime_error("Set APEXNET_KEY to a 32-byte hexadecimal key and optionally APEXNET_USER");
    return {username, *key};
}

inline std::uint64_t new_nonce() {
    const auto secret = apexnet::random_secret();
    auto value = std::uint64_t{0};
    std::memcpy(&value, secret.data(), sizeof(value));
    return value == 0 ? 1 : value;
}

template<class Number>
bool parse_number(std::string_view text, Number& value) {
    if (text.empty())
        return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

inline unsigned setting(const char* name, unsigned default_value, unsigned min, unsigned max) {
    const auto* raw = std::getenv(name);
    if (!raw || !*raw)
        return default_value;
    unsigned value = 0;
    if (!parse_number(raw, value) || value < min || value > max)
        throw std::runtime_error(std::string("Invalid setting ") + name);
    return value;
}

inline void flush_encrypted(const UdpSocket& socket, const Endpoint& destination,
                     apexnet::SecureChannel& crypto, apexnet::PacketPacer& pacer,
                     apexnet::Link& link, Clock::time_point now, std::uint32_t session) {
    pacer.flush(now, link, session, [&](const auto& batch) {
        apexnet::PacketPool::Lease buffer(apexnet::PacketPool::local());
        crypto.seal_into(batch, buffer.get());
        socket.send(buffer.get(), destination);
    });
}

} // namespace apexnet::runtime
