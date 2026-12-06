#pragma once

#include "apexnet.hpp"

#include <deque>
#include <functional>
#include <map>
#include <set>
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

inline Bytes encode_world(const WorldFrame& frame, const WorldFrame* baseline = nullptr) {
    if (frame.entities.size() > entity_limit)
        return {};
    Bytes bytes{'W', static_cast<std::uint8_t>(baseline != nullptr)};
    append(bytes, frame.tick, 4);
    append(bytes, baseline ? baseline->tick : 0, 4);
    append(bytes, frame.recipient, 4);
    append(bytes, static_cast<std::uint32_t>(frame.time_ms >> 32), 4);
    append(bytes, static_cast<std::uint32_t>(frame.time_ms), 4);
    append(bytes, 0, 2);
    unsigned count = 0;
    for (const auto& pair : frame.entities) {
        const auto& entity = pair.second;
        std::uint8_t fields = all_fields;
        if (baseline) {
            const auto previous = baseline->entities.find(entity.id);
            if (previous != baseline->entities.end()) {
                const auto& old = previous->second;
                fields = (entity.type != old.type ? type_field : 0) |
                         (entity.owner != old.owner ? owner_field : 0) |
                         (entity.x != old.x ? x_field : 0) | (entity.y != old.y ? y_field : 0) |
                         (entity.variables != old.variables ? variables_field : 0);
            }
        }
        if (fields == 0)
            continue;
        ++count;
        append(bytes, entity.id, 4);
        bytes.push_back(fields);
        if (fields & type_field)
            append(bytes, entity.type, 2);
        if (fields & owner_field)
            append(bytes, entity.owner, 4);
        if (fields & x_field)
            append(bytes, entity.x, 4);
        if (fields & y_field)
            append(bytes, entity.y, 4);
        if (fields & variables_field) {
            if (entity.variables.size() > variable_limit)
                return {};
            bytes.push_back(static_cast<std::uint8_t>(entity.variables.size()));
            for (const auto& variable : entity.variables) {
                bytes.push_back(variable.first);
                append(bytes, static_cast<std::uint32_t>(variable.second), 4);
            }
        }
    }
    if (baseline) {
        for (const auto& previous : baseline->entities) {
            if (frame.entities.count(previous.first) == 0) {
                ++count;
                append(bytes, previous.first, 4);
                bytes.push_back(0);
            }
        }
    }
    bytes[22] = static_cast<std::uint8_t>(count >> 8);
    bytes[23] = static_cast<std::uint8_t>(count);
    return bytes;
}

inline std::optional<WorldFrame> decode_world(const Bytes& bytes, const WorldFrame* baseline) {
    if (bytes.size() < 24 || bytes[0] != 'W' || bytes[1] > 1)
        return std::nullopt;
    const auto tick = read(bytes, 2, 4);
    const auto recipient = read(bytes, 10, 4);
    if (bytes[1] && (!baseline || baseline->tick != read(bytes, 6, 4) ||
                     baseline->recipient != recipient || !newer(tick, baseline->tick)))
        return std::nullopt;
    WorldFrame frame{tick, recipient,
        (static_cast<std::uint64_t>(read(bytes, 14, 4)) << 32) | read(bytes, 18, 4),
        bytes[1] ? baseline->entities : Entities{}};
    const auto count = read(bytes, 22, 2);
    if (count > 2 * entity_limit)
        return std::nullopt;

    std::set<std::uint32_t> seen;
    std::size_t offset = 24;
    for (unsigned i = 0; i < count; ++i) {
        if (bytes.size() - offset < 5)
            return std::nullopt;
        const auto id = read(bytes, offset, 4);
        const auto fields = bytes[offset + 4];
        offset += 5;
        if (id == 0 || fields > all_fields || !seen.insert(id).second)
            return std::nullopt;
        if (fields == 0) {
            if (!bytes[1] || frame.entities.erase(id) != 1)
                return std::nullopt;
            continue;
        }
        const auto existing = frame.entities.find(id);
        if (existing == frame.entities.end() && fields != all_fields)
            return std::nullopt;
        Entity entity = existing == frame.entities.end() ? Entity{id, 0, 0, 0, 0, {}} : existing->second;
        const std::size_t fixed = ((fields & type_field) ? 2 : 0) + ((fields & owner_field) ? 4 : 0) +
            ((fields & x_field) ? 4 : 0) + ((fields & y_field) ? 4 : 0);
        if (bytes.size() - offset < fixed)
            return std::nullopt;
        const auto field = [&](unsigned width) {
            const auto value = read(bytes, offset, width);
            offset += width;
            return value;
        };
        if (fields & type_field)
            entity.type = static_cast<std::uint16_t>(field(2));
        if (fields & owner_field)
            entity.owner = field(4);
        if (fields & x_field)
            entity.x = field(4);
        if (fields & y_field)
            entity.y = field(4);
        if (fields & variables_field) {
            if (offset == bytes.size())
                return std::nullopt;
            const auto variables = bytes[offset++];
            if (variables > variable_limit || bytes.size() - offset < variables * 5u)
                return std::nullopt;
            entity.variables.clear();
            for (unsigned j = 0; j < variables; ++j) {
                const auto key = bytes[offset++];
                const auto value = field(4);
                // Convert the two's-complement wire representation portably.
                const auto signed_value = static_cast<std::int64_t>(value) -
                    (value >= 0x80000000u ? 0x100000000LL : 0);
                if (!entity.variables.emplace(key, static_cast<std::int32_t>(signed_value)).second)
                    return std::nullopt;
            }
        }
        if (entity.type == 0)
            return std::nullopt;
        frame.entities.insert_or_assign(id, std::move(entity));
    }
    if (offset != bytes.size() || frame.entities.size() > entity_limit ||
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
        auto bytes = encode_world(frame);
        if (baseline_ && last_full_ && frame.tick - *last_full_ < refresh_ticks) {
            auto delta = encode_world(frame, &*baseline_);
            if (!delta.empty() && delta.size() < bytes.size())
                bytes = std::move(delta);
        }
        if (!bytes.empty() && bytes[1] == 0)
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
        if (bytes[1] == 1) {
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
