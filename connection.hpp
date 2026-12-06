#pragma once

#include "apexnet.hpp"

namespace apexnet {

inline constexpr std::uint8_t control_version = 1;
inline constexpr std::uint8_t transport_version = 7;
inline constexpr std::size_t udp_payload_limit = 1200;
inline constexpr std::size_t security_overhead = 27;

enum class ControlKind : std::uint8_t {
    hello = 1, welcome, ping, pong, disconnect, disconnected, incompatible, full,
    discover, offer, kicked
};

struct Control {
    ControlKind kind;
    std::uint64_t nonce;
    std::uint32_t session = 0;
    std::uint8_t minimum = transport_version;
    std::uint8_t maximum = transport_version;
    std::uint16_t players = 0;
    std::uint16_t capacity = 0;
    std::uint16_t tick_rate = 0;
    std::uint32_t probe = 0;
    std::uint32_t player_id = 0;
    std::uint64_t recovery_key = 0;
};

inline bool compatible(const Control& control) {
    return control.minimum <= transport_version && transport_version <= control.maximum;
}

// Pong has no discovery metadata. Its three metadata fields carry server time.
inline void set_clock_stamp(Control& control, std::uint64_t time_ms) {
    control.players = static_cast<std::uint16_t>(time_ms >> 32);
    control.capacity = static_cast<std::uint16_t>(time_ms >> 16);
    control.tick_rate = static_cast<std::uint16_t>(time_ms);
}

inline std::uint64_t clock_stamp(const Control& control) {
    return (static_cast<std::uint64_t>(control.players) << 32) |
           (static_cast<std::uint64_t>(control.capacity) << 16) | control.tick_rate;
}

inline Bytes encode(const Control& control) {
    Bytes bytes{'A', 'C', control_version, static_cast<std::uint8_t>(control.kind)};
    append(bytes, static_cast<std::uint32_t>(control.nonce >> 32), 4);
    append(bytes, static_cast<std::uint32_t>(control.nonce), 4);
    append(bytes, control.session, 4);
    bytes.push_back(control.minimum);
    bytes.push_back(control.maximum);
    append(bytes, control.players, 2);
    append(bytes, control.capacity, 2);
    append(bytes, control.tick_rate, 2);
    append(bytes, control.probe, 4);
    if (control.kind == ControlKind::hello || control.kind == ControlKind::welcome) {
        if (control.player_id != 0 || control.recovery_key != 0) {
            append(bytes, control.player_id, 4);
            append(bytes, static_cast<std::uint32_t>(control.recovery_key >> 32), 4);
            append(bytes, static_cast<std::uint32_t>(control.recovery_key), 4);
        }
    }
    return bytes;
}

inline std::optional<Control> decode_control(const Bytes& bytes) {
    if ((bytes.size() != 28 && bytes.size() != 40) || bytes[0] != 'A' || bytes[1] != 'C' ||
        bytes[2] != control_version || bytes[3] < 1 ||
        bytes[3] > static_cast<std::uint8_t>(ControlKind::kicked) ||
        bytes[16] == 0 || bytes[16] > bytes[17])
        return std::nullopt;
    const auto nonce = (static_cast<std::uint64_t>(read(bytes, 4, 4)) << 32) |
                       read(bytes, 8, 4);
    if (nonce == 0)
        return std::nullopt;
    const auto kind = static_cast<ControlKind>(bytes[3]);
    if (bytes.size() == 40 && kind != ControlKind::hello && kind != ControlKind::welcome)
        return std::nullopt;
    Control control{kind, nonce, read(bytes, 12, 4),
                   bytes[16], bytes[17], static_cast<std::uint16_t>(read(bytes, 18, 2)),
                   static_cast<std::uint16_t>(read(bytes, 20, 2)),
                   static_cast<std::uint16_t>(read(bytes, 22, 2)), read(bytes, 24, 4)};
    if (bytes.size() == 40) {
        control.player_id = read(bytes, 28, 4);
        control.recovery_key = (static_cast<std::uint64_t>(read(bytes, 32, 4)) << 32) | read(bytes, 36, 4);
    }
    return control;
}

} // namespace apexnet
