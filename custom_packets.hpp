#pragma once

#include "apexnet.hpp"

#include <map>
#include <utility>

namespace apexnet {

inline constexpr std::uint8_t custom_channel = 7;
inline constexpr std::size_t custom_payload_limit = 1024;

struct CustomPacket {
    std::uint16_t type;
    Bytes payload;
};

class PacketRegistry {
public:
    bool register_type(std::uint16_t type, std::size_t maximum) {
        if (!type || maximum > custom_payload_limit || types_.size() >= 256)
            return false;
        return types_.emplace(type, maximum).second;
    }

    bool accepts(std::uint16_t type, std::size_t length) const {
        const auto match = types_.find(type);
        return match != types_.end() && length <= match->second;
    }

private:
    std::map<std::uint16_t, std::size_t> types_;
};

inline Bytes encode_custom(std::uint16_t type, const Bytes& payload) {
    if (!type || payload.size() > custom_payload_limit)
        return {};
    Bytes bytes;
    bytes.reserve(2 + payload.size());
    append(bytes, type, 2);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

inline std::optional<CustomPacket> decode_custom(const Bytes& bytes) {
    if (bytes.size() < 2 || bytes.size() > 2 + custom_payload_limit)
        return std::nullopt;
    const auto type = static_cast<std::uint16_t>(read(bytes, 0, 2));
    if (!type)
        return std::nullopt;
    return CustomPacket{type, Bytes(bytes.begin() + 2, bytes.end())};
}

} // namespace apexnet
