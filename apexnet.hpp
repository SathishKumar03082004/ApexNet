#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace apexnet {

using Bytes = std::vector<std::uint8_t>;
constexpr std::size_t max_players = 255;
constexpr std::uint8_t version = 2;
enum class Kind : std::uint8_t { input = 1, snapshot = 2 };

struct Input {
    std::uint32_t tick;
    std::uint8_t direction;
};

// Position is measured in thousandths of a pixel.
struct Player {
    std::uint32_t id;
    std::uint32_t x;
    std::uint32_t y;
};

struct Snapshot {
    std::uint32_t tick;
    std::uint32_t recipient;
    std::vector<Player> players;
    std::uint64_t time_ms = 0;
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

inline Bytes encode_inputs(const std::vector<Input>& inputs) {
    if (inputs.empty() || inputs.size() > 8)
        return {};
    auto bytes = header(Kind::input);
    for (const auto& input : inputs) {
        append(bytes, input.tick, 4);
        bytes.push_back(input.direction);
    }
    return bytes;
}

inline std::optional<std::vector<Input>> decode_inputs(const Bytes& bytes) {
    if (bytes.size() < 9 || bytes.size() > 44 || (bytes.size() - 4) % 5 != 0 ||
        !has_header(bytes, Kind::input))
        return std::nullopt;
    std::vector<Input> inputs;
    for (std::size_t offset = 4; offset < bytes.size(); offset += 5) {
        if (bytes[offset + 4] > 15)
            return std::nullopt;
        const auto tick = read(bytes, offset, 4);
        if (!inputs.empty() && tick != inputs.back().tick + 1)
            return std::nullopt;
        inputs.push_back({tick, bytes[offset + 4]});
    }
    return inputs;
}

inline Bytes encode(const Snapshot& snapshot) {
    if (snapshot.players.size() > max_players)
        return {};
    auto bytes = header(Kind::snapshot);
    append(bytes, snapshot.tick, 4);
    append(bytes, snapshot.recipient, 4);
    append(bytes, static_cast<std::uint32_t>(snapshot.time_ms >> 32), 4);
    append(bytes, static_cast<std::uint32_t>(snapshot.time_ms), 4);
    bytes.push_back(static_cast<std::uint8_t>(snapshot.players.size()));
    for (const auto& player : snapshot.players) {
        append(bytes, player.id, 4);
        append(bytes, player.x, 4);
        append(bytes, player.y, 4);
    }
    return bytes;
}

inline std::optional<Snapshot> decode_snapshot(const Bytes& bytes) {
    if (bytes.size() < 21 || !has_header(bytes, Kind::snapshot))
        return std::nullopt;
    const std::size_t count = bytes[20];
    if (count == 0 || bytes.size() != 21 + count * 12)
        return std::nullopt;
    Snapshot snapshot{read(bytes, 4, 4), read(bytes, 8, 4), {},
        (static_cast<std::uint64_t>(read(bytes, 12, 4)) << 32) | read(bytes, 16, 4)};
    bool has_recipient = false;
    for (std::size_t i = 21; i < bytes.size(); i += 12) {
        const auto id = read(bytes, i, 4);
        const auto x = read(bytes, i + 4, 4);
        const auto y = read(bytes, i + 8, 4);
        if (x > 799000 || y > 599000)
            return std::nullopt;
        snapshot.players.push_back({id, x, y});
        has_recipient |= id == snapshot.recipient;
    }
    if (!has_recipient)
        return std::nullopt;
    return snapshot;
}

} // namespace apexnet
