#pragma once

#include "transport.hpp"

#include <deque>
#include <functional>
#include <map>
#include <utility>

namespace apexnet {

inline constexpr std::size_t entity_limit = 300;
inline constexpr std::size_t variable_limit = 8;
inline constexpr std::uint32_t game_entity_bit = 0x80000000u;
using Variables = std::map<std::uint8_t, std::int32_t>;

struct Entity {
    std::uint32_t id;
    std::uint16_t type;
    std::uint32_t owner;
    std::uint32_t x;
    std::uint32_t y;
    Variables variables;
};

using Entities = std::map<std::uint32_t, Entity>;

inline bool in_interest(const Entity& entity, Player viewer, std::uint32_t radius) {
    if (entity.owner == viewer.id)
        return true;
    const std::uint64_t dx = entity.x >= viewer.x ? entity.x - viewer.x : viewer.x - entity.x;
    const std::uint64_t dy = entity.y >= viewer.y ? entity.y - viewer.y : viewer.y - entity.y;
    return dx <= radius && dy <= radius && dx * dx <= std::uint64_t{radius} * radius - dy * dy;
}

class EntityStore {
public:
    std::optional<std::uint32_t> spawn(std::uint16_t type, std::uint32_t owner,
                                       std::uint32_t x, std::uint32_t y) {
        if (type == 0 || entities_.size() >= entity_limit || next_id_ == 0)
            return std::nullopt;
        const auto id = next_id_++;
        entities_.emplace(id, Entity{id, type, owner, x, y, {}});
        return id;
    }

    const Entity* find(std::uint32_t id) const {
        auto entry = entities_.find(id);
        return entry == entities_.end() ? nullptr : &entry->second;
    }

    bool destroy(std::uint32_t id, std::uint32_t owner) {
        return owned(id, owner) && entities_.erase(id) != 0;
    }

    bool transfer(std::uint32_t id, std::uint32_t owner, std::uint32_t recipient) {
        auto* entity = owned(id, owner);
        if (!entity || recipient == 0)
            return false;
        entity->owner = recipient;
        return true;
    }

    bool set(std::uint32_t id, std::uint32_t owner, std::uint8_t key, std::int32_t value) {
        auto* entity = owned(id, owner);
        if (!entity || (entity->variables.size() == variable_limit && !entity->variables.count(key)))
            return false;
        entity->variables[key] = value;
        return true;
    }

    void disconnect(std::uint32_t owner) {
        for (auto entry = entities_.begin(); entry != entities_.end();) {
            if (entry->second.owner == owner)
                entry = entities_.erase(entry);
            else
                ++entry;
        }
    }

    const Entities& entities() const { return entities_; }

private:
    Entity* owned(std::uint32_t id, std::uint32_t owner) {
        auto entry = entities_.find(id);
        return entry != entities_.end() && entry->second.owner == owner ? &entry->second : nullptr;
    }

    Entities entities_;
    std::uint32_t next_id_ = game_entity_bit;
};

struct WorldFrame {
    std::uint32_t tick;
    std::uint32_t recipient;
    std::uint64_t time_ms;
    Entities entities;
};

inline constexpr std::uint8_t type_field = 1, owner_field = 2, x_field = 4,
    y_field = 8, variables_field = 16, all_fields = 31;

class BitWriter {
public:
    explicit BitWriter(Bytes& bytes) : bytes_(bytes), bit_(bytes.size() * 8) {}

    void put(std::uint32_t value, unsigned width) {
        while (width != 0) {
            const auto offset = static_cast<unsigned>(bit_ % 8);
            if (offset == 0)
                bytes_.push_back(0);
            const auto take = std::min(width, 8u - offset);
            bytes_.back() |= static_cast<std::uint8_t>((value & ((1u << take) - 1)) << offset);
            value >>= take;
            bit_ += take;
            width -= take;
        }
    }

    void var(std::uint32_t value) {
        while (value >= 128) {
            put((value & 127) | 128, 8);
            value >>= 7;
        }
        put(value, 8);
    }

private:
    Bytes& bytes_;
    std::size_t bit_;
};

class BitReader {
public:
    BitReader(const Bytes& bytes, std::size_t offset) : bytes_(bytes), bit_(offset * 8) {}

    std::uint32_t get(unsigned width) {
        if (!valid_ || bit_ + width > bytes_.size() * 8) {
            valid_ = false;
            return 0;
        }
        std::uint32_t value = 0;
        for (unsigned consumed = 0; consumed < width;) {
            const auto offset = static_cast<unsigned>(bit_ % 8);
            const auto take = std::min(width - consumed, 8u - offset);
            const auto part = (bytes_[bit_ / 8] >> offset) & ((1u << take) - 1);
            value |= part << consumed;
            bit_ += take;
            consumed += take;
        }
        return value;
    }

    std::uint32_t var() {
        std::uint32_t value = 0;
        for (unsigned shift = 0; shift <= 28; shift += 7) {
            const auto part = get(8);
            if (!valid_ || (shift == 28 && part > 15))
                break;
            value |= (part & 127) << shift;
            if ((part & 128) == 0) {
                if (shift != 0 && part == 0)
                    valid_ = false;
                return value;
            }
        }
        valid_ = false;
        return 0;
    }

    bool valid() const { return valid_; }
    bool finished() {
        const auto padding = (8 - bit_ % 8) % 8;
        return valid_ && bit_ + padding == bytes_.size() * 8 && get(static_cast<unsigned>(padding)) == 0;
    }

private:
    const Bytes& bytes_;
    std::size_t bit_;
    bool valid_ = true;
};

inline std::uint32_t zigzag(std::uint32_t value) {
    return (value << 1) ^ (0u - (value >> 31));
}

inline std::uint32_t unzigzag(std::uint32_t value) {
    return (value >> 1) ^ (0u - (value & 1u));
}

inline Bytes encode_world_fields(const WorldFrame& frame, const WorldFrame* baseline, bool fixed) {
    if (frame.entities.size() > entity_limit)
        return {};
    Bytes bytes{'W', static_cast<std::uint8_t>((baseline ? 1 : 0) | (fixed ? 2 : 0))};
    append(bytes, frame.tick, 4);
    append(bytes, baseline ? baseline->tick : 0, 4);
    append(bytes, frame.recipient, 4);
    append(bytes, static_cast<std::uint32_t>(frame.time_ms >> 32), 4);
    append(bytes, static_cast<std::uint32_t>(frame.time_ms), 4);
    append(bytes, 0, 2);
    BitWriter writer(bytes);
    const auto number = [&](std::uint32_t value, unsigned width = 32) {
        if (fixed)
            writer.put(value, width);
        else
            writer.var(value);
    };
    unsigned count = 0;
    std::uint32_t previous_id = 0;
    const auto record = [&](std::uint32_t id, unsigned mask) {
        number(id - previous_id);
        writer.put(mask, 5);
        previous_id = id;
        ++count;
    };
    const Entities empty;
    const auto& old_entities = baseline ? baseline->entities : empty;
    auto old = old_entities.begin();
    for (const auto& pair : frame.entities) {
        const auto& entity = pair.second;
        while (old != old_entities.end() && old->first < entity.id) {
            record(old->first, 0);
            ++old;
        }
        const Entity* before = nullptr;
        unsigned mask = all_fields;
        if (old != old_entities.end() && old->first == entity.id) {
            before = &old->second;
            mask = (entity.type != before->type ? type_field : 0) |
                   (entity.owner != before->owner ? owner_field : 0) |
                   (entity.x != before->x ? x_field : 0) |
                   (entity.y != before->y ? y_field : 0) |
                   (entity.variables != before->variables ? variables_field : 0);
            ++old;
        }
        if (!mask)
            continue;
        record(entity.id, mask);
        if (mask & type_field)
            number(entity.type, 16);
        if (mask & owner_field)
            number(entity.owner);
        if (mask & x_field)
            number(before ? zigzag(entity.x - before->x) : entity.x);
        if (mask & y_field)
            number(before ? zigzag(entity.y - before->y) : entity.y);
        if (mask & variables_field) {
            if (entity.variables.size() > variable_limit)
                return {};
            writer.put(static_cast<std::uint32_t>(entity.variables.size()), 4);
            for (const auto& variable : entity.variables) {
                writer.put(variable.first, 8);
                number(zigzag(static_cast<std::uint32_t>(variable.second)));
            }
        }
    }
    while (old != old_entities.end()) {
        record(old->first, 0);
        ++old;
    }
    bytes[22] = static_cast<std::uint8_t>(count >> 8);
    bytes[23] = static_cast<std::uint8_t>(count);
    return bytes;
}

inline Bytes encode_world(const WorldFrame& frame, const WorldFrame* baseline = nullptr) {
    auto bytes = encode_world_fields(frame, baseline, false);
    if (bytes.size() > message_limit)
        bytes = encode_world_fields(frame, baseline, true);
    if (bytes.size() > message_limit)
        return {};
    return bytes;
}

inline std::optional<WorldFrame> decode_world(const Bytes& bytes, const WorldFrame* baseline) {
    if (bytes.size() < 24 || bytes[0] != 'W' || bytes[1] > 3)
        return std::nullopt;
    const bool delta = (bytes[1] & 1) != 0;
    const bool fixed = (bytes[1] & 2) != 0;
    const auto tick = read(bytes, 2, 4);
    const auto recipient = read(bytes, 10, 4);
    if (delta && (!baseline || baseline->tick != read(bytes, 6, 4) ||
                     baseline->recipient != recipient || !newer(tick, baseline->tick)))
        return std::nullopt;
    WorldFrame frame{tick, recipient,
        (static_cast<std::uint64_t>(read(bytes, 14, 4)) << 32) | read(bytes, 18, 4),
        delta ? baseline->entities : Entities{}};
    const auto count = read(bytes, 22, 2);
    if (count > 2 * entity_limit)
        return std::nullopt;

    BitReader reader(bytes, 24);
    const auto number = [&](unsigned width = 32) {
        return fixed ? reader.get(width) : reader.var();
    };
    std::uint32_t id = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto gap = number();
        const auto fields = reader.get(5);
        if (!reader.valid() || gap == 0 || id + gap < id)
            return std::nullopt;
        id += gap;
        if (fields == 0) {
            if (!delta || frame.entities.erase(id) != 1)
                return std::nullopt;
            continue;
        }
        const auto existing = frame.entities.find(id);
        const bool known = existing != frame.entities.end();
        if (!known && fields != all_fields)
            return std::nullopt;
        Entity entity = known ? existing->second : Entity{id, 0, 0, 0, 0, {}};
        if (fields & type_field) {
            const auto type = number(16);
            if (type == 0 || type > 65535)
                return std::nullopt;
            entity.type = static_cast<std::uint16_t>(type);
        }
        if (fields & owner_field)
            entity.owner = number();
        if (fields & x_field) {
            const auto value = number();
            entity.x = known ? entity.x + unzigzag(value) : value;
        }
        if (fields & y_field) {
            const auto value = number();
            entity.y = known ? entity.y + unzigzag(value) : value;
        }
        if (fields & variables_field) {
            const auto variables = reader.get(4);
            if (variables > variable_limit)
                return std::nullopt;
            entity.variables.clear();
            for (unsigned j = 0; j < variables; ++j) {
                const auto key = static_cast<std::uint8_t>(reader.get(8));
                const auto value = unzigzag(number());
                const auto signed_value = static_cast<std::int64_t>(value) -
                    (value >= 0x80000000u ? 0x100000000LL : 0);
                if (!entity.variables.emplace(key, static_cast<std::int32_t>(signed_value)).second)
                    return std::nullopt;
            }
        }
        if (!reader.valid())
            return std::nullopt;
        frame.entities.insert_or_assign(id, std::move(entity));
    }
    if (!reader.finished() || frame.entities.size() > entity_limit ||
        frame.entities.count(frame.recipient) == 0)
        return std::nullopt;
    return frame;
}

class WorldPublisher {
public:
    void acknowledge(std::optional<std::uint32_t> tick) {
        if (!tick) {
            baseline_.reset();
            return;
        }
        if (baseline_ && !newer(*tick, baseline_->tick))
            return;
        for (const auto& frame : sent_)
            if (frame.tick == *tick) {
                baseline_ = frame;
                return;
            }
    }

    Bytes publish(WorldFrame frame, unsigned refresh_ticks) {
        Bytes bytes;
        Bytes delta;
        if (baseline_ && last_full_ && frame.tick - *last_full_ < refresh_ticks) {
            delta = encode_world(frame, &*baseline_);
            // Even an all-small full record needs five single-byte numbers,
            // a five-bit mask, and a four-bit variable count.
            const auto smallest_full = 24 + (frame.entities.size() * 49 + 7) / 8;
            if (!delta.empty() && delta.size() < smallest_full)
                bytes = std::move(delta);
        }
        if (bytes.empty()) {
            bytes = encode_world(frame);
            if (!delta.empty() && delta.size() < bytes.size())
                bytes = std::move(delta);
        }
        if (!bytes.empty() && (bytes[1] & 1) == 0)
            last_full_ = frame.tick;
        sent_.push_back(std::move(frame));
        if (sent_.size() > 16)
            sent_.pop_front();
        return bytes;
    }

private:
    std::optional<WorldFrame> baseline_;
    std::optional<std::uint32_t> last_full_;
    std::deque<WorldFrame> sent_;
};

class WorldSubscriber {
public:
    bool receive(const Bytes& bytes, std::uint32_t recipient) {
        if (bytes.size() < 24 || read(bytes, 10, 4) != recipient ||
            (!received_.empty() && !newer(read(bytes, 2, 4), latest()->tick)))
            return false;
        const WorldFrame* baseline = nullptr;
        if (bytes[1] & 1) {
            for (const auto& frame : received_)
                if (frame.tick == read(bytes, 6, 4)) {
                    baseline = &frame;
                    break;
                }
        }
        auto frame = decode_world(bytes, baseline);
        if (!frame) {
            request_full_ = true;
            return false;
        }
        request_full_ = false;
        received_.push_back(std::move(*frame));
        if (received_.size() > 32)
            received_.pop_front();
        return true;
    }

    const WorldFrame* latest() const { return received_.empty() ? nullptr : &received_.back(); }

    Bytes receipt() const {
        Bytes bytes{static_cast<std::uint8_t>(latest() && !request_full_)};
        if (bytes.front())
            append(bytes, latest()->tick, 4);
        return bytes;
    }

private:
    std::deque<WorldFrame> received_;
    bool request_full_ = true;
};

struct Rpc {
    std::uint16_t method;
    std::uint32_t request;
    std::uint32_t entity;
    Bytes arguments;
};

inline constexpr std::size_t application_payload_limit = 512;

inline Bytes encode_rpc(const Rpc& rpc) {
    if (rpc.method == 0 || rpc.request == 0 || rpc.arguments.size() > application_payload_limit)
        return {};
    Bytes bytes;
    append(bytes, rpc.method, 2);
    append(bytes, rpc.request, 4);
    append(bytes, rpc.entity, 4);
    bytes.insert(bytes.end(), rpc.arguments.begin(), rpc.arguments.end());
    return bytes;
}

inline std::optional<Rpc> decode_rpc(const Bytes& bytes) {
    if (bytes.size() < 10 || bytes.size() > 10 + application_payload_limit ||
        read(bytes, 0, 2) == 0 || read(bytes, 2, 4) == 0)
        return std::nullopt;
    return Rpc{static_cast<std::uint16_t>(read(bytes, 0, 2)), read(bytes, 2, 4),
               read(bytes, 6, 4), Bytes(bytes.begin() + 10, bytes.end())};
}

class RpcRouter {
public:
    using Handler = std::function<Rpc(std::uint32_t, const Rpc&)>;
    bool add(std::uint16_t method, Handler handler) {
        return method != 0 && handler && handlers_.emplace(method, std::move(handler)).second;
    }
    Rpc invoke(std::uint32_t caller, const Rpc& request) const {
        const auto handler = handlers_.find(request.method);
        if (handler == handlers_.end())
            return {request.method, request.request, request.entity, {0}};
        return handler->second(caller, request);
    }
private:
    std::map<std::uint16_t, Handler> handlers_;
};

struct GameEvent {
    std::uint16_t type;
    std::uint32_t sender;
    Bytes payload;
};

inline Bytes encode_event(const GameEvent& event) {
    if (event.type == 0 || event.payload.size() > application_payload_limit)
        return {};
    Bytes bytes;
    append(bytes, event.type, 2);
    append(bytes, event.sender, 4);
    bytes.insert(bytes.end(), event.payload.begin(), event.payload.end());
    return bytes;
}

inline std::optional<GameEvent> decode_event(const Bytes& bytes) {
    if (bytes.size() < 6 || bytes.size() > 6 + application_payload_limit || read(bytes, 0, 2) == 0)
        return std::nullopt;
    return GameEvent{static_cast<std::uint16_t>(read(bytes, 0, 2)), read(bytes, 2, 4),
                     Bytes(bytes.begin() + 6, bytes.end())};
}

} // namespace apexnet
