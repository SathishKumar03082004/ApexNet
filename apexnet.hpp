#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace apexnet {

using Bytes = std::vector<std::uint8_t>;
constexpr std::size_t max_players = 32;
constexpr std::uint8_t version = 1;
enum class Kind : std::uint8_t { input = 1, snapshot = 2, reliable = 3, ack = 4 };
enum class Action : std::uint8_t { reset_spawn = 1 };

struct Ack {
    std::uint32_t player;
    std::uint32_t sequence;
};

struct Reliable {
    Ack id;
    Action action;
};

struct Input {
    std::uint32_t sequence;
    std::uint8_t direction;
};

// Position is measured in pixels within the demo arena.
struct Player {
    std::uint32_t id;
    std::uint16_t x;
    std::uint16_t y;
};

struct Snapshot {
    std::uint32_t tick;
    std::uint32_t recipient;
    std::vector<Player> players;
};

inline bool newer(std::uint32_t candidate, std::uint32_t previous) {
    const auto distance = candidate - previous;
    return distance != 0 && distance < 0x80000000u;
}

inline Bytes header(Kind kind) {
    return {'A', 'N', version, static_cast<std::uint8_t>(kind)};
}

inline void append(Bytes& bytes, std::uint32_t value, unsigned width) {
    for (unsigned i = width; i > 0; --i)
        bytes.push_back(static_cast<std::uint8_t>(value >> ((i - 1) * 8)));
}

inline std::uint32_t read(const Bytes& bytes, std::size_t offset, unsigned width) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value = (value << 8) | bytes[offset + i];
    return value;
}

inline bool has_header(const Bytes& bytes, Kind kind) {
    return bytes.size() >= 4 && bytes[0] == 'A' && bytes[1] == 'N'
        && bytes[2] == version && bytes[3] == static_cast<std::uint8_t>(kind);
}

inline Bytes encode(Input input) {
    auto bytes = header(Kind::input);
    append(bytes, input.sequence, 4);
    bytes.push_back(input.direction);
    return bytes;
}

inline std::optional<Input> decode_input(const Bytes& bytes) {
    if (bytes.size() != 9 || !has_header(bytes, Kind::input) || bytes[8] > 15)
        return std::nullopt;
    return Input{read(bytes, 4, 4), bytes[8]};
}

inline Bytes encode(Ack ack) {
    auto bytes = header(Kind::ack);
    append(bytes, ack.player, 4);
    append(bytes, ack.sequence, 4);
    return bytes;
}

inline Bytes encode(Reliable message) {
    auto bytes = header(Kind::reliable);
    append(bytes, message.id.player, 4);
    append(bytes, message.id.sequence, 4);
    bytes.push_back(static_cast<std::uint8_t>(message.action));
    return bytes;
}

inline std::optional<Ack> decode_ack(const Bytes& bytes) {
    if (bytes.size() != 12 || !has_header(bytes, Kind::ack))
        return std::nullopt;
    return Ack{read(bytes, 4, 4), read(bytes, 8, 4)};
}

inline std::optional<Reliable> decode_reliable(const Bytes& bytes) {
    if (bytes.size() != 13 || !has_header(bytes, Kind::reliable) ||
        bytes[12] != static_cast<std::uint8_t>(Action::reset_spawn))
        return std::nullopt;
    return Reliable{{read(bytes, 4, 4), read(bytes, 8, 4)}, Action::reset_spawn};
}

inline Bytes encode(const Snapshot& snapshot) {
    if (snapshot.players.size() > max_players)
        return {};
    auto bytes = header(Kind::snapshot);
    append(bytes, snapshot.tick, 4);
    append(bytes, snapshot.recipient, 4);
    bytes.push_back(static_cast<std::uint8_t>(snapshot.players.size()));
    for (const auto& player : snapshot.players) {
        append(bytes, player.id, 4);
        append(bytes, player.x, 2);
        append(bytes, player.y, 2);
    }
    return bytes;
}

inline std::optional<Snapshot> decode_snapshot(const Bytes& bytes) {
    if (bytes.size() < 13 || !has_header(bytes, Kind::snapshot))
        return std::nullopt;
    const std::size_t count = bytes[12];
    if (count == 0 || count > max_players || bytes.size() != 13 + count * 8)
        return std::nullopt;
    Snapshot snapshot{read(bytes, 4, 4), read(bytes, 8, 4), {}};
    bool has_recipient = false;
    for (std::size_t i = 13; i < bytes.size(); i += 8) {
        const auto id = read(bytes, i, 4);
        snapshot.players.push_back({id, static_cast<std::uint16_t>(read(bytes, i + 4, 2)),
                                    static_cast<std::uint16_t>(read(bytes, i + 6, 2))});
        has_recipient |= id == snapshot.recipient;
    }
    if (!has_recipient)
        return std::nullopt;
    return snapshot;
}

} // namespace apexnet
