#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace apexnet {

enum class Team : std::uint8_t { red, blue };

struct RoomMember {
    std::uint32_t player;
    Team team;
    bool spectator;
    bool online = true;
};

struct Room {
    std::uint32_t id;
    std::string name;
    std::uint64_t invite;
    bool direct;
    unsigned capacity;
    std::uint32_t host = 0;
    std::vector<RoomMember> members;
    std::uint64_t direct_key = 0;
};

class Lobby {
public:
    explicit Lobby(unsigned capacity) {
        rooms_.emplace(1, Room{1, "Lobby", 0, false, capacity, 0, {}});
    }

    const std::map<std::uint32_t, Room>& rooms() const { return rooms_; }

    const Room* room(std::uint32_t player) const {
        return room_for(player);
    }

    const RoomMember* member(std::uint32_t player) const {
        const auto* current = room_for(player);
        if (!current)
            return nullptr;
        const auto it = find(*current, player);
        return &*it;
    }

    bool together(std::uint32_t first, std::uint32_t second) const {
        const auto* current = room_for(first);
        return current && current == room_for(second);
    }

    bool playing(std::uint32_t player) const {
        const auto* entry = member(player);
        return entry && entry->online && !entry->spectator;
    }

    std::optional<std::uint32_t> create(std::uint32_t player, std::string name,
                                        std::uint64_t invite, bool direct, std::uint64_t direct_key = 0) {
        if (name.empty() || name.size() > 16 || rooms_.size() >= 16 || next_room_ == 0)
            return std::nullopt;
        const auto id = next_room_++;
        rooms_.emplace(id, Room{id, std::move(name), invite, direct, direct ? 8u : 16u, 0, {}});
        rooms_.at(id).direct_key = direct ? direct_key : 0;
        join(player, id, invite, false);
        return id;
    }

    bool join(std::uint32_t player, std::uint32_t id, std::uint64_t invite, bool spectator) {
        auto target = rooms_.find(id);
        if (target == rooms_.end() || target->second.invite != invite)
            return false;
        auto& destination = target->second;
        if (room_for(player) == &destination) {
            auto& entry = *find(destination, player);
            entry.spectator = spectator;
            elect(destination);
            return true;
        }
        if (destination.members.size() >= destination.capacity)
            return false;
        leave(player);
        const auto red = std::count_if(destination.members.begin(), destination.members.end(),
            [](const RoomMember& member) { return !member.spectator && member.team == Team::red; });
        const auto blue = std::count_if(destination.members.begin(), destination.members.end(),
            [](const RoomMember& member) { return !member.spectator && member.team == Team::blue; });
        destination.members.push_back({player, red <= blue ? Team::red : Team::blue, spectator});
        membership_[player] = id;
        elect(destination);
        return true;
    }

    std::optional<std::uint32_t> match(std::uint32_t player, bool direct, std::uint64_t direct_key = 0) {
        const Room* best = nullptr;
        for (const auto& pair : rooms_) {
            const auto& room = pair.second;
            if (room.id == 1 || room.invite || room.direct != direct || room.members.size() >= room.capacity)
                continue;
            if (!best || room.members.size() > best->members.size())
                best = &room;
        }
        if (!best)
            return create(player, "Match", 0, direct, direct_key);
        const auto id = best->id;
        return join(player, id, 0, false) ? std::optional<std::uint32_t>{id} : std::nullopt;
    }

    void leave(std::uint32_t player) {
        auto found = membership_.find(player);
        if (found == membership_.end())
            return;
        auto room = rooms_.find(found->second);
        room->second.members.erase(find(room->second, player));
        membership_.erase(found);
        if (room->first != 1 && room->second.members.empty())
            rooms_.erase(room);
        else
            elect(room->second);
    }

    void set_online(std::uint32_t player, bool online) {
        if (auto* current = room_for(player)) {
            find(*current, player)->online = online;
            elect(*current);
        }
    }

    bool set_team(std::uint32_t caller, std::uint32_t player, Team team) {
        auto* current = room_for(caller);
        if (!current || (caller != player && current->host != caller))
            return false;
        const auto entry = find(*current, player);
        if (entry == current->members.end() || entry->spectator)
            return false;
        entry->team = team;
        return true;
    }

    bool admin_team(std::uint32_t player, Team team) {
        auto* current = room_for(player);
        if (!current)
            return false;
        auto& entry = *find(*current, player);
        if (entry.spectator)
            return false;
        entry.team = team;
        return true;
    }

    bool admin_spectator(std::uint32_t player, bool spectator) {
        auto* current = room_for(player);
        if (!current)
            return false;
        find(*current, player)->spectator = spectator;
        elect(*current);
        return true;
    }

private:
    template<class Entry>
    static auto find(Entry& room, std::uint32_t player) -> decltype(room.members.begin()) {
        return std::find_if(room.members.begin(), room.members.end(),
            [player](const RoomMember& member) { return member.player == player; });
    }

    template<class Self>
    static auto find_room(Self& self, std::uint32_t player) -> decltype(&self.rooms_.begin()->second) {
        const auto it = self.membership_.find(player);
        return it == self.membership_.end() ? nullptr : &self.rooms_.at(it->second);
    }
    Room* room_for(std::uint32_t player) { return find_room(*this, player); }
    const Room* room_for(std::uint32_t player) const { return find_room(*this, player); }

    static void elect(Room& room) {
        const auto eligible = [](const RoomMember& member) { return member.online && !member.spectator; };
        const auto old = find(room, room.host);
        if (old != room.members.end() && eligible(*old))
            return;
        const auto next = std::find_if(room.members.begin(), room.members.end(), eligible);
        room.host = next == room.members.end() ? 0 : next->player;
    }

    std::map<std::uint32_t, Room> rooms_;
    std::map<std::uint32_t, std::uint32_t> membership_;
    std::uint32_t next_room_ = 2;
};

} // namespace apexnet
