#pragma once

#include "apexnet.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace apexnet {

enum class TrafficKind : std::uint8_t { received, sent, dropped, snapshot };

inline const char* traffic_name(TrafficKind kind) {
    switch (kind) {
    case TrafficKind::received: return "rx";
    case TrafficKind::sent: return "tx";
    case TrafficKind::dropped: return "drop";
    case TrafficKind::snapshot: return "snapshot";
    }
    return "unknown";
}

inline std::string inspect_packet(const Bytes& bytes) {
    if (bytes.size() < 2 || bytes[0] != 'A')
        return "unknown";
    if (bytes[1] == 'S' && bytes.size() > 27 && bytes[2] == 1) {
        const auto counter = (static_cast<std::uint64_t>(read(bytes, 3, 4)) << 32) | read(bytes, 7, 4);
        return "AES-GCM counter=" + std::to_string(counter);
    }
    if (bytes[1] == 'C' && (bytes.size() == 28 || bytes.size() == 40))
        return "control type=" + std::to_string(bytes[3]);
    if (bytes[1] == 'Q' && bytes.size() >= 33 && bytes.size() == 32u + bytes[11] && bytes[2] == 1)
        return "authentication query";
    if (bytes[1] == 'K' && bytes.size() == 31 && bytes[2] == 1)
        return "authentication challenge";
    if (bytes[1] == 'B' && bytes.size() >= 88 && bytes[2] == 1)
        return "encrypted authentication proof";
    if (bytes[1] == 'F' && bytes.size() > 29 && bytes[2] == 'A' && bytes[3] == 'S')
        return "encrypted handshake status";
    return "malformed or unknown framing";
}

struct CaptureRecord {
    std::uint64_t time_us = 0;
    TrafficKind kind = TrafficKind::received;
    std::string endpoint;
    Bytes payload;
};

inline constexpr std::string_view capture_magic = "APXCAP01";
inline constexpr std::size_t capture_payload_limit = 4096;

class TrafficCapture {
public:
    using Clock = std::chrono::steady_clock;
    TrafficCapture(const std::string& binary_path, const std::string& log_path)
        : binary_enabled_(!binary_path.empty()), log_enabled_(!log_path.empty()) {
        if (!binary_path.empty() && binary_path == log_path)
            throw std::runtime_error("Capture and traffic log require separate paths");
        if (!binary_path.empty()) {
            binary_.open(binary_path, std::ios::binary | std::ios::trunc);
            if (!binary_)
                throw std::runtime_error("Cannot open ApexNet capture file");
            binary_.write(capture_magic.data(), capture_magic.size());
        }
        if (!log_path.empty()) {
            log_.open(log_path, std::ios::trunc);
            if (!log_)
                throw std::runtime_error("Cannot open ApexNet traffic log");
            log_ << "time_us,direction,endpoint,bytes,description\n";
        }
    }

    bool enabled() const { return binary_enabled_ || log_enabled_; }
    bool records_snapshots() const { return binary_enabled_; }

    void record(TrafficKind kind, std::string_view endpoint, const Bytes& payload) {
        if (!enabled() || endpoint.size() > 255 || payload.size() > capture_payload_limit)
            return;
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto now = Clock::now();
        const auto elapsed = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - start_).count());
        if (binary_.is_open()) {
            const char header[] = {
                static_cast<char>(elapsed >> 56), static_cast<char>(elapsed >> 48),
                static_cast<char>(elapsed >> 40), static_cast<char>(elapsed >> 32),
                static_cast<char>(elapsed >> 24), static_cast<char>(elapsed >> 16),
                static_cast<char>(elapsed >> 8), static_cast<char>(elapsed),
                static_cast<char>(kind), static_cast<char>(endpoint.size()),
                static_cast<char>(payload.size() >> 8), static_cast<char>(payload.size())
            };
            binary_.write(header, sizeof(header));
            if (!endpoint.empty())
                binary_.write(endpoint.data(), endpoint.size());
            if (!payload.empty())
                binary_.write(reinterpret_cast<const char*>(payload.data()), payload.size());
        }
        if (log_.is_open() && kind != TrafficKind::snapshot)
            log_ << elapsed << ',' << traffic_name(kind) << ',' << endpoint << ','
                 << payload.size() << ',' << inspect_packet(payload) << '\n';
        if (now >= next_flush_) {
            if (binary_.is_open())
                binary_.flush();
            if (log_.is_open())
                log_.flush();
            if ((binary_.is_open() && !binary_) || (log_.is_open() && !log_))
                throw std::runtime_error("Cannot write network diagnostics");
            next_flush_ = now + std::chrono::seconds(1);
        }
    }

private:
    std::mutex mutex_;
    std::ofstream binary_, log_;
    const bool binary_enabled_, log_enabled_;
    const Clock::time_point start_ = Clock::now();
    Clock::time_point next_flush_ = start_;
};

class CaptureReader {
public:
    explicit CaptureReader(const std::string& path) : file_(path, std::ios::binary) {
        std::string magic(capture_magic.size(), '\0');
        if (!file_.read(magic.data(), magic.size()) || magic != capture_magic)
            throw std::runtime_error("Invalid ApexNet capture header");
    }

    std::optional<CaptureRecord> next() {
        Bytes header(12);
        if (!file_.read(reinterpret_cast<char*>(header.data()), header.size())) {
            if (file_.eof() && file_.gcount() == 0)
                return std::nullopt;
            throw std::runtime_error("Truncated ApexNet capture record");
        }
        const auto time = (static_cast<std::uint64_t>(read(header, 0, 4)) << 32) | read(header, 4, 4);
        const auto payload_size = read(header, 10, 2);
        if (time < last_time_ || header[8] > static_cast<std::uint8_t>(TrafficKind::snapshot) ||
            payload_size > capture_payload_limit)
            throw std::runtime_error("Invalid ApexNet capture record");
        CaptureRecord record{time, static_cast<TrafficKind>(header[8]),
                             std::string(header[9], '\0'), Bytes(payload_size)};
        if ((!record.endpoint.empty() && !file_.read(record.endpoint.data(), record.endpoint.size())) ||
            (!record.payload.empty() &&
             !file_.read(reinterpret_cast<char*>(record.payload.data()), record.payload.size())))
            throw std::runtime_error("Truncated ApexNet capture payload");
        for (const unsigned char ch : record.endpoint)
            if (ch < 32 || ch > 126)
                throw std::runtime_error("Invalid endpoint text in capture");
        last_time_ = time;
        return record;
    }

private:
    std::ifstream file_;
    std::uint64_t last_time_ = 0;
};

inline void show_record(std::ostream& out, const CaptureRecord& record) {
    out << std::fixed << std::setprecision(3) << record.time_us / 1000.0 << " ms "
        << traffic_name(record.kind) << ' ';
    if (record.kind == TrafficKind::snapshot) {
        const auto snapshot = decode_snapshot(record.payload);
        if (!snapshot) {
            out << "malformed snapshot\n";
            return;
        }
        out << "tick " << snapshot->tick;
        for (const auto& player : snapshot->players)
            out << " | " << player.id << " (" << player.x / 1000.0 << ", " << player.y / 1000.0 << ')';
        out << '\n';
        return;
    }
    out << record.endpoint << " " << record.payload.size() << " B "
        << inspect_packet(record.payload) << '\n';
}

struct TrafficTotals {
    std::uint64_t tx_bytes = 0, rx_bytes = 0, tx_packets = 0, rx_packets = 0, drops = 0;
};

struct ByteRates {
    double upload = 0, download = 0;
};

class SpeedMeter {
public:
    ByteRates sample(double seconds, std::uint64_t tx, std::uint64_t rx) {
        if (last_ && seconds > *last_) {
            const double elapsed = seconds - *last_;
            rates_ = {(tx >= tx_ ? tx - tx_ : 0) / elapsed,
                      (rx >= rx_ ? rx - rx_ : 0) / elapsed};
        }
        last_ = seconds;
        tx_ = tx;
        rx_ = rx;
        return rates_;
    }
private:
    std::optional<double> last_;
    std::uint64_t tx_ = 0, rx_ = 0;
    ByteRates rates_;
};

class TrafficTracker {
public:
    void sent(std::size_t bytes) { tx_bytes_.fetch_add(bytes); ++tx_packets_; }
    void received(std::size_t bytes) { rx_bytes_.fetch_add(bytes); ++rx_packets_; }
    void dropped() { ++drops_; }
    TrafficTotals totals() const { return {tx_bytes_, rx_bytes_, tx_packets_, rx_packets_, drops_}; }
private:
    std::atomic<std::uint64_t> tx_bytes_{0}, rx_bytes_{0}, tx_packets_{0}, rx_packets_{0}, drops_{0};
};

class LinkMeasurements {
public:
    void received(std::size_t bytes) { rx_bytes += bytes; ++rx_packets; }
    void sent(std::size_t bytes) { tx_bytes += bytes; ++tx_packets; }
    void lost() { ++lost_packets; }
    void ack(double sample_ms) {
        if (acknowledged) {
            jitter_ms += 0.125 * (std::abs(sample_ms - latest_rtt_ms) - jitter_ms);
            smoothed_rtt_ms += 0.125 * (sample_ms - smoothed_rtt_ms);
        } else {
            smoothed_rtt_ms = sample_ms;
        }
        latest_rtt_ms = sample_ms;
        ++acknowledged;
    }
    double loss_percent() const {
        return acknowledged + lost_packets ? 100.0 * lost_packets / (acknowledged + lost_packets) : 0.0;
    }
    std::uint64_t tx_bytes = 0, rx_bytes = 0, tx_packets = 0, rx_packets = 0;
    std::uint64_t acknowledged = 0, lost_packets = 0;
    double latest_rtt_ms = 0, smoothed_rtt_ms = 0, jitter_ms = 0;
};

} // namespace apexnet
