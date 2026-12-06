#pragma once

#include "transport.hpp"
#include "diagnostics.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>

namespace apexnet {

class PacketPool {
public:
    class Lease {
    public:
        explicit Lease(PacketPool& owner) : owner_(owner), bytes_(owner.take()) {}
        ~Lease() { owner_.recycle(std::move(bytes_)); }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Bytes& get() { return bytes_; }
    private:
        PacketPool& owner_;
        Bytes bytes_;
    };

    static PacketPool& local() {
        thread_local PacketPool pool;
        return pool;
    }

private:
    Bytes take() {
        if (cached_ != 0)
            return std::move(buffers_[--cached_]);
        Bytes bytes;
        bytes.reserve(udp_payload_limit);
        return bytes;
    }
    void recycle(Bytes bytes) {
        if (cached_ < buffers_.size()) {
            bytes.clear();
            buffers_[cached_++] = std::move(bytes);
        }
    }
    std::array<Bytes, 8> buffers_;
    std::size_t cached_ = 0;
};

struct PacketBatch {
    std::uint32_t sequence;
    std::optional<std::uint32_t> ack;
    std::uint32_t ack_bits;
    std::vector<Datagram> frames;
};

inline std::optional<PacketBatch> decode_batch(const Bytes& bytes, std::uint32_t session) {
    if (bytes.size() < batch_header || bytes.size() > batch_limit ||
        bytes[0] != 'A' || bytes[1] != 'T' || bytes[2] != 1 || bytes[3] < 1 || bytes[3] > 3)
        return std::nullopt;
    const bool has_data = (bytes[3] & 1) != 0;
    if (has_data != (bytes.size() > batch_header) || (!has_data && read(bytes, 4, 4) != 0) ||
        (!(bytes[3] & 2) && (read(bytes, 8, 4) != 0 || read(bytes, 12, 4) != 0)))
        return std::nullopt;
    PacketBatch batch{read(bytes, 4, 4), std::nullopt, read(bytes, 12, 4), {}};
    if (bytes[3] & 2)
        batch.ack = read(bytes, 8, 4);
    for (std::size_t offset = batch_header; offset < bytes.size();) {
        if (bytes.size() - offset < 2)
            return std::nullopt;
        const auto length = read(bytes, offset, 2);
        offset += 2;
        if (length < 26 || bytes.size() - offset < length)
            return std::nullopt;
        auto packet = decode_datagram(Bytes(bytes.begin() + offset, bytes.begin() + offset + length));
        if (!packet || packet->session != session)
            return std::nullopt;
        batch.frames.push_back(std::move(*packet));
        offset += length;
    }
    return batch;
}

class PacketPacer {
public:
    using Clock = Link::Clock;
    static constexpr unsigned default_kib = 128;

    explicit PacketPacer(unsigned ceiling_kib = default_kib)
        : ceiling_(std::max(8u, ceiling_kib) * 1024.0),
          rate_(std::max(8192.0, ceiling_ / 2)) {}

    double bytes_per_second() const { return rate_; }
    double rtt_ms() const { return measurements_.smoothed_rtt_ms; }
    std::size_t sent_datagrams() const { return measurements_.tx_packets; }
    std::size_t sent_bytes() const { return measurements_.tx_bytes; }
    const LinkMeasurements& measurements() const { return measurements_; }

    double snapshot_hz(unsigned simulation_hz, double snapshot_wire_bytes) const {
        const auto affordable = 0.55 * rate_ / std::max(1.0, snapshot_wire_bytes);
        // Sustained loss lowers frequency even when the snapshots are tiny.
        return std::clamp(std::min(simulation_hz * snapshot_scale_, affordable), 1.0,
                          static_cast<double>(simulation_hz));
    }

    std::chrono::milliseconds input_interval() const {
        return std::chrono::milliseconds(static_cast<int>(
            std::clamp(20.0 / snapshot_scale_, 20.0, 100.0)));
    }

    std::optional<std::vector<Datagram>> receive(Clock::time_point now, const Bytes& bytes,
                                                  std::uint32_t session) {
        auto batch = decode_batch(bytes, session);
        if (!batch)
            return std::nullopt;
        measurements_.received(bytes.size() + security_overhead);
        if (batch->ack) {
            for (auto packet = outstanding_.begin(); packet != outstanding_.end();) {
                if (AckWindow::contains(packet->first, *batch->ack, batch->ack_bits)) {
                    observe(now, packet->second);
                    packet = outstanding_.erase(packet);
                } else if (newer(*batch->ack, packet->first) && *batch->ack - packet->first > 32) {
                    record_loss();
                    packet = outstanding_.erase(packet);
                } else {
                    ++packet;
                }
            }
        }
        if (!batch->frames.empty()) {
            ack_due_ = true;
            if (!received_.insert(batch->sequence))
                batch->frames.clear();
        }
        return std::move(batch->frames);
    }

    template<class Send>
    void flush(Clock::time_point now, Link& link, std::uint32_t session, Send send) {
        update(now);
        PacketPool::Lease lease(PacketPool::local());
        auto& batch = lease.get();
        batch.resize(batch_header);
        const auto transmit = [&](bool data) {
            const auto sequence = data ? next_sequence_++ : 0;
            batch[0] = 'A';
            batch[1] = 'T';
            batch[2] = 1;
            batch[3] = static_cast<std::uint8_t>((data ? 1 : 0) | (ack_due_ ? 2 : 0));
            const auto field = [&](std::size_t offset, std::uint32_t value) {
                for (unsigned i = 0; i < 4; ++i)
                    batch[offset + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
            };
            field(4, sequence);
            field(8, ack_due_ ? *received_.latest : 0);
            field(12, ack_due_ ? received_.bits : 0);
            send(batch);
            measurements_.sent(batch.size() + security_overhead);
            if (data)
                outstanding_.insert_or_assign(sequence, now);
            ack_due_ = false;
            batch.resize(batch_header);
        };
        link.flush_paced(now, session, [&](const Bytes& frame, bool ack_only) {
            if (batch.size() + frame.size() + 2 > batch_limit)
                transmit(true);
            const auto per_frame = frame.size() + 2;
            const auto cost = per_frame + (batch.size() == batch_header ? batch_header + security_overhead : 0);
            if (!spend(cost, ack_only))
                return false;
            append(batch, static_cast<std::uint32_t>(frame.size()), 2);
            batch.insert(batch.end(), frame.begin(), frame.end());
            return true;
        });
        if (batch.size() > batch_header)
            transmit(true);
        if (ack_due_ && spend(batch_header + security_overhead, true))
            transmit(false);
    }

private:
    bool spend(std::size_t bytes, bool control) {
        if (credit_ >= bytes) {
            credit_ -= bytes;
            return true;
        }
        if (control && reserve_ >= bytes) {
            reserve_ -= bytes;
            return true;
        }
        return false;
    }

    void observe(Clock::time_point received, Clock::time_point sent) {
        const auto sample = std::max(0.0, std::chrono::duration<double, std::milli>(received - sent).count());
        best_ms_ = std::min(best_ms_, sample);
        measurements_.ack(sample);
        ++acknowledged_;
    }

    void record_loss() {
        ++losses_;
        measurements_.lost();
    }

    void update(Clock::time_point now) {
        if (!last_update_) {
            last_update_ = last_adjustment_ = now;
            return;
        }
        const double elapsed = std::max(0.0, std::chrono::duration<double>(now - *last_update_).count());
        last_update_ = now;
        credit_ = std::min(std::clamp(rate_ * 0.06, 1200.0, 4800.0), credit_ + rate_ * elapsed);
        reserve_ = std::min(1200.0, reserve_ + elapsed * 2400);
        const auto timeout = std::chrono::duration<double, std::milli>(std::max(350.0, rtt_ms() * 4));
        for (auto packet = outstanding_.begin(); packet != outstanding_.end();) {
            if (now - packet->second >= timeout || outstanding_.size() > 256) {
                record_loss();
                packet = outstanding_.erase(packet);
            } else {
                ++packet;
            }
        }
        if (now - last_adjustment_ < std::chrono::milliseconds(250))
            return;
        if (losses_ || (acknowledged_ && rtt_ms() > best_ms_ * 1.5 + 25)) {
            rate_ = std::max(8192.0, rate_ * 0.7);
            snapshot_scale_ = std::max(0.2, snapshot_scale_ * 0.8);
            // Allow the RTT floor to recover after a route change.
            best_ms_ = std::min(rtt_ms(), best_ms_ * 1.05 + 1);
        } else if (acknowledged_) {
            rate_ = std::min(ceiling_, rate_ + 4096);
            snapshot_scale_ = std::min(1.0, snapshot_scale_ + 0.05);
        }
        acknowledged_ = losses_ = 0;
        last_adjustment_ = now;
    }

    double ceiling_, rate_;
    double credit_ = 2400, reserve_ = 1200;
    double snapshot_scale_ = 1, best_ms_ = 1e9;
    std::uint32_t next_sequence_ = 0;
    std::optional<Clock::time_point> last_update_;
    Clock::time_point last_adjustment_{};
    std::map<std::uint32_t, Clock::time_point> outstanding_;
    AckWindow received_;
    bool ack_due_ = false;
    unsigned acknowledged_ = 0, losses_ = 0;
    LinkMeasurements measurements_;
};

} // namespace apexnet
