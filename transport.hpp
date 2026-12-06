#pragma once

#include "connection.hpp"

#include <array>
#include <chrono>
#include <deque>
#include <map>
#include <utility>

namespace apexnet {

enum class Delivery { unreliable_sequenced, reliable_ordered, reliable_unordered };
using Channels = std::array<Delivery, 8>;
inline constexpr Channels default_channels{
    Delivery::unreliable_sequenced, Delivery::reliable_ordered, Delivery::reliable_unordered,
    Delivery::unreliable_sequenced, Delivery::reliable_ordered, Delivery::reliable_unordered,
    Delivery::reliable_ordered, Delivery::reliable_unordered};

inline constexpr std::size_t datagram_limit = 1173;
inline constexpr std::size_t fragment_size = datagram_limit - 26;
inline constexpr std::size_t fragment_limit = 16;
inline constexpr std::size_t message_limit = fragment_limit * fragment_size;

struct Datagram {
    std::uint8_t channel;
    std::uint32_t session;
    std::uint8_t flags;
    std::uint32_t packet;
    std::uint32_t ack;
    std::uint32_t ack_bits;
    std::uint32_t message;
    std::uint8_t index;
    std::uint8_t count;
    Bytes payload;
};

inline std::optional<Datagram> decode_datagram(const Bytes& bytes) {
    if (bytes.size() < 26 || bytes.size() > datagram_limit ||
        bytes[0] != 'A' || bytes[1] != 'N' || bytes[2] != transport_version ||
        bytes[3] >= default_channels.size() || bytes[8] < 1 || bytes[8] > 3)
        return std::nullopt;
    // The high nibble stores count minus one and the low nibble stores index.
    const auto index = static_cast<std::uint8_t>(bytes[25] & 15);
    const auto count = static_cast<std::uint8_t>((bytes[25] >> 4) + 1);
    if (bytes[8] & 1) {
        if (bytes.size() == 26 || index >= count ||
            (index + 1 < count && bytes.size() != datagram_limit))
            return std::nullopt;
    } else if (bytes.size() != 26 || bytes[25] != 0) {
        return std::nullopt;
    }
    return Datagram{bytes[3], read(bytes, 4, 4), bytes[8], read(bytes, 9, 4),
                    read(bytes, 13, 4), read(bytes, 17, 4), read(bytes, 21, 4),
                    index, count, Bytes(bytes.begin() + 26, bytes.end())};
}

struct AckWindow {
    std::optional<std::uint32_t> latest;
    std::uint32_t bits = 0;

    static bool contains(std::uint32_t packet, std::uint32_t latest, std::uint32_t bits) {
        const auto distance = latest - packet;
        return distance == 0 || (distance <= 32 && (bits & (1u << (distance - 1))));
    }

    bool insert(std::uint32_t packet) {
        if (!latest) {
            latest = packet;
            return true;
        }
        if (newer(packet, *latest)) {
            const auto gap = packet - *latest;
            bits = gap < 32 ? bits << gap : 0;
            if (gap <= 32)
                bits |= 1u << (gap - 1);
            latest = packet;
            return true;
        }
        const auto distance = *latest - packet;
        if (distance == 0 || distance > 32 || contains(packet, *latest, bits))
            return false;
        bits |= 1u << (distance - 1);
        return true;
    }
};

struct Message {
    std::uint8_t channel;
    Bytes payload;
};

// One link per remote session. Supply a monotonic clock and route decoded
// datagrams to the link only after validating the endpoint and session.
class Link {
public:
    using Clock = std::chrono::steady_clock;

    explicit Link(Channels modes = default_channels) : modes_(modes) {}

    bool queue(std::uint8_t channel, Bytes payload) {
        if (failed_ || channel >= channels_.size() || payload.empty() ||
            payload.size() > message_limit)
            return false;
        auto& state = channels_[channel];
        if (modes_[channel] == Delivery::unreliable_sequenced)
            state.waiting.clear();
        if (state.waiting.size() >= 32)
            return false;
        state.waiting.push_back(std::move(payload));
        return true;
    }

    bool failed() const { return failed_; }

    template<class Send>
    void flush(Clock::time_point now, std::uint32_t session, Send send) {
        if (failed_)
            return;
        for (std::uint8_t channel = 0; channel < channels_.size(); ++channel) {
            auto& state = channels_[channel];
            const bool reliable = modes_[channel] != Delivery::unreliable_sequenced;
            for (auto& packet : state.in_flight) {
                if (now - packet.first >= std::chrono::seconds(5)) {
                    failed_ = true;
                    return;
                }
                if (now - packet.last >= std::chrono::milliseconds(200)) {
                    transmit(channel, session, state, &packet, send);
                    packet.last = now;
                }
            }
            while (!state.waiting.empty()) {
                const auto& bytes = state.waiting.front();
                const auto count = (bytes.size() + fragment_size - 1) / fragment_size;
                // Keep every outstanding packet inside the peer's ACK bitmap.
                if (reliable && !state.in_flight.empty() &&
                    state.next_packet - state.in_flight.front().sequence + count > 33)
                    break;
                const auto message = state.next_message++;
                for (std::size_t index = 0; index < count; ++index) {
                    const auto offset = index * fragment_size;
                    const auto end = offset + fragment_size < bytes.size()
                        ? offset + fragment_size : bytes.size();
                    Pending packet{state.next_packet++, message,
                                   static_cast<std::uint8_t>(index), static_cast<std::uint8_t>(count),
                                   Bytes(bytes.begin() + offset, bytes.begin() + end), now, now};
                    transmit(channel, session, state, &packet, send);
                    if (reliable)
                        state.in_flight.push_back(std::move(packet));
                }
                state.waiting.pop_front();
            }
            if (state.ack_due)
                transmit(channel, session, state, nullptr, send);
        }
    }

    std::vector<Message> receive(Datagram packet) {
        std::vector<Message> output;
        auto& state = channels_[packet.channel];
        const auto mode = modes_[packet.channel];
        if (packet.flags & 2) {
            for (auto it = state.in_flight.begin(); it != state.in_flight.end();) {
                if (AckWindow::contains(it->sequence, packet.ack, packet.ack_bits))
                    it = state.in_flight.erase(it);
                else
                    ++it;
            }
        }
        if (!(packet.flags & 1))
            return output;

        if (mode == Delivery::unreliable_sequenced) {
            if (!state.latest_message || newer(packet.message, *state.latest_message)) {
                state.latest_message = packet.message;
                state.assemblies.clear();
            } else if (packet.message != *state.latest_message ||
                       state.delivered_message == packet.message) {
                return output;
            }
        }
        if (state.received.latest && !newer(packet.packet, *state.received.latest) &&
            *state.received.latest - packet.packet > 32)
            return output;
        auto it = state.assemblies.find(packet.message);
        if (it != state.assemblies.end() && it->second.parts.size() != packet.count)
            return output;
        if (it == state.assemblies.end() && state.assemblies.size() >= 33)
            return output;
        if (mode != Delivery::unreliable_sequenced)
            state.ack_due = true;
        if (!state.received.insert(packet.packet))
            return output;
        if (it == state.assemblies.end())
            it = state.assemblies.try_emplace(packet.message, packet.count).first;
        auto& assembly = it->second;
        if (!assembly.parts[packet.index]) {
            assembly.parts[packet.index] = std::move(packet.payload);
            --assembly.remaining;
        }
        if (assembly.remaining != 0)
            return output;
        if (mode != Delivery::reliable_ordered) {
            output.push_back({packet.channel, assemble(assembly)});
            state.delivered_message = packet.message;
            state.assemblies.erase(it);
            return output;
        }
        while ((it = state.assemblies.find(state.next_delivery)) != state.assemblies.end() &&
               it->second.remaining == 0) {
            output.push_back({packet.channel, assemble(it->second)});
            state.assemblies.erase(it);
            ++state.next_delivery;
        }
        return output;
    }

private:
    struct Pending {
        std::uint32_t sequence;
        std::uint32_t message;
        std::uint8_t index;
        std::uint8_t count;
        Bytes payload;
        Clock::time_point first;
        Clock::time_point last;
    };

    struct Assembly {
        explicit Assembly(std::uint8_t count) : parts(count), remaining(count) {}
        std::vector<std::optional<Bytes>> parts;
        unsigned remaining;
    };

    struct Channel {
        std::uint32_t next_packet = 0;
        std::uint32_t next_message = 0;
        std::uint32_t next_delivery = 0;
        AckWindow received;
        bool ack_due = false;
        std::optional<std::uint32_t> latest_message;
        std::optional<std::uint32_t> delivered_message;
        std::deque<Bytes> waiting;
        std::deque<Pending> in_flight;
        std::map<std::uint32_t, Assembly> assemblies;
    };

    static Bytes assemble(Assembly& assembly) {
        Bytes result;
        for (auto& part : assembly.parts)
            result.insert(result.end(), part->begin(), part->end());
        return result;
    }

    template<class Send>
    static void transmit(std::uint8_t channel, std::uint32_t session, Channel& state,
                         const Pending* packet, const Send& send) {
        const bool ack = state.ack_due;
        Bytes bytes{'A', 'N', transport_version, channel};
        append(bytes, session, 4);
        bytes.push_back(static_cast<std::uint8_t>((packet ? 1 : 0) | (ack ? 2 : 0)));
        append(bytes, packet ? packet->sequence : 0, 4);
        append(bytes, ack ? *state.received.latest : 0, 4);
        append(bytes, ack ? state.received.bits : 0, 4);
        append(bytes, packet ? packet->message : 0, 4);
        bytes.push_back(packet ? static_cast<std::uint8_t>((packet->count - 1) * 16 + packet->index) : 0);
        if (packet)
            bytes.insert(bytes.end(), packet->payload.begin(), packet->payload.end());
        send(bytes);
        state.ack_due = false;
    }

    Channels modes_;
    std::array<Channel, 8> channels_;
    bool failed_ = false;
};

} // namespace apexnet
