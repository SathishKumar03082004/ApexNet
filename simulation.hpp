#pragma once

#include "apexnet.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <iterator>
#include <limits>
#include <map>

namespace apexnet {

inline constexpr unsigned prediction_limit = 8;
inline Player spawn(std::uint32_t id) { return {id, 400000, 300000}; }

inline Player move_player(Player player, unsigned direction, unsigned rate) {
    const int dx = ((direction & 2) != 0) - ((direction & 1) != 0);
    const int dy = ((direction & 8) != 0) - ((direction & 4) != 0);
    const int speed = static_cast<int>(((dx && dy ? 80000 : 120000) + rate / 2) / rate);
    player.x = std::clamp(static_cast<int>(player.x) + dx * speed, 0, 799000);
    player.y = std::clamp(static_cast<int>(player.y) + dy * speed, 0, 599000);
    return player;
}

inline unsigned rollback_window(unsigned rate) { return (rate + 3) / 4; }

struct InputValidation {
    std::uint32_t player;
    Input command;
    std::uint32_t current_tick;
    unsigned tick_rate;
    bool may_play;
};

// The game can attach its own check after the protocol's mandatory checks.
using AntiCheatHook = bool (*)(const InputValidation&);

inline bool validate_input(const InputValidation& input, AntiCheatHook hook = nullptr) {
    const auto direction = input.command.direction;
    if (!input.may_play || direction > 15 || (direction & 3) == 3 || (direction & 12) == 12)
        return false;
    const auto tick = input.command.tick;
    const auto current = input.current_tick;
    const bool in_window = newer(tick, current) ? tick - current <= prediction_limit
                                                : current - tick <= rollback_window(input.tick_rate);
    return in_window && (!hook || hook(input));
}

// The demo's movement is independent per player. Replaying a corrected
// trajectory therefore gives the same result as replaying the whole arena.
class MovementHistory {
public:
    void reset(std::uint32_t tick, Player player) {
        frames_.clear();
        future_.clear();
        frames_.push_back({tick, player, std::nullopt});
    }

    void advance(std::uint32_t tick, unsigned rate) {
        auto command = future_.extract(tick);
        std::optional<unsigned> direction;
        if (!command.empty())
            direction = command.mapped();
        frames_.push_back({tick, move_player(frames_.back().player, direction.value_or(0), rate),
                           direction});
        if (frames_.size() > rollback_window(rate) + 2)
            frames_.pop_front();
    }

    void teleport(Player player) {
        frames_.back().player = player;
        frames_.back().checkpoint = true;
    }

    bool submit(Input input, unsigned rate) {
        const auto current = frames_.back().tick;
        if (newer(input.tick, current)) {
            if (input.tick - current <= prediction_limit)
                future_.emplace(input.tick, input.direction);
            return false;
        }
        if (current - input.tick > rollback_window(rate))
            return false;
        // The first frame is the baseline from before the replayable commands.
        auto frame = std::find_if(std::next(frames_.begin()), frames_.end(),
                                  [&](const Frame& entry) { return entry.tick == input.tick; });
        if (frame == frames_.end() || frame->direction || frame->checkpoint)
            return false;
        frame->direction = input.direction;
        for (auto replay = frame; replay != frames_.end(); ++replay) {
            if (!replay->checkpoint)
                replay->player = move_player(std::prev(replay)->player, replay->direction.value_or(0), rate);
        }
        return true;
    }

    const Player& latest() const { return frames_.back().player; }

    const Player* at(std::uint32_t tick) const {
        for (const auto& frame : frames_)
            if (frame.tick == tick)
                return &frame.player;
        return nullptr;
    }

private:
    struct Frame {
        std::uint32_t tick;
        Player player;
        std::optional<unsigned> direction;
        bool checkpoint = false;
    };
    std::deque<Frame> frames_;
    std::map<std::uint32_t, unsigned> future_;
};

class Prediction {
public:
    void reconcile(std::uint32_t tick, Player authoritative, unsigned rate) {
        while (!pending_.empty() && !newer(pending_.front().tick, tick))
            pending_.erase(pending_.begin());
        tick_ = tick;
        player_ = authoritative;
        for (const auto& command : pending_)
            player_ = move_player(player_, command.direction, rate);
    }

    void advance(unsigned lead, std::uint8_t direction, unsigned rate) {
        while (pending_.size() < std::min<unsigned>(lead, prediction_limit)) {
            pending_.push_back({tick_ + static_cast<std::uint32_t>(pending_.size()) + 1, direction});
            player_ = move_player(player_, direction, rate);
        }
    }

    const Player& player() const { return player_; }
    const std::vector<Input>& pending() const { return pending_; }

private:
    std::uint32_t tick_ = 0;
    Player player_{};
    std::vector<Input> pending_;
};

class ServerClock {
public:
    bool observe(double sent, double received, double remote) {
        const double rtt = received - sent;
        if (rtt < 0 || rtt > 5000)
            return false;
        const double offset = remote - (sent + received) / 2;
        if (!offset_) {
            offset_ = offset;
            rtt_ = rtt;
        } else {
            // Give faster samples more weight because queuing can skew the midpoint.
            const double weight = rtt <= rtt_ + 10 ? 0.25 : 0.05;
            *offset_ += weight * (offset - *offset_);
            rtt_ += 0.125 * (rtt - rtt_);
        }
        return true;
    }

    double server_time(double local) const { return local + offset_.value_or(0); }
    double rtt() const { return rtt_; }

private:
    std::optional<double> offset_;
    double rtt_ = 0;
};

inline const Player* find_player(const Snapshot& snapshot, std::uint32_t id) {
    for (const auto& player : snapshot.players)
        if (player.id == id)
            return &player;
    return nullptr;
}

class InterpolationBuffer {
public:
    bool push(Snapshot snapshot, double received) {
        if (!frames_.empty()) {
            const auto& previous = frames_.back();
            if (!newer(snapshot.tick, previous.tick) || snapshot.time_ms < previous.time_ms)
                return false;
            const double period = static_cast<double>(snapshot.time_ms - previous.time_ms);
            const double variation = std::abs((received - last_arrival_) - period);
            jitter_ += 0.125 * (std::min(variation, 500.0) - jitter_);
            if (period > 0)
                period_ms_ = period_ms_ ? 0.875 * *period_ms_ + 0.125 * period : period;
        }
        last_arrival_ = received;
        frames_.push_back(std::move(snapshot));
        if (frames_.size() > 96)
            frames_.pop_front();
        return true;
    }

    bool empty() const { return frames_.empty(); }
    const Snapshot& latest() const { return frames_.back(); }

    double delay(unsigned rate, double rtt) const {
        const double tick_ms = 1000.0 / rate;
        const auto cadence = std::clamp(period_ms_.value_or(tick_ms), tick_ms, std::max(tick_ms, 250.0));
        return 2 * cadence + std::min(250.0, 3 * jitter_ + rtt / 2);
    }

    Snapshot sample(double time) const {
        if (time <= frames_.front().time_ms || frames_.size() == 1)
            return frames_.front();
        const auto after = std::upper_bound(frames_.begin(), frames_.end(), time,
            [](double target, const Snapshot& frame) { return target < frame.time_ms; });
        if (after != frames_.end()) {
            const auto& before = *std::prev(after);
            Snapshot result = before;
            const double fraction = (time - before.time_ms) / (after->time_ms - before.time_ms);
            for (auto& player : result.players) {
                if (const auto* next = find_player(*after, player.id)) {
                    player.x = static_cast<std::uint32_t>(player.x + fraction * (double(next->x) - player.x));
                    player.y = static_cast<std::uint32_t>(player.y + fraction * (double(next->y) - player.y));
                }
            }
            return result;
        }
        const auto& before = *std::prev(frames_.end(), 2);
        Snapshot result = frames_.back();
        const auto elapsed = result.time_ms - before.time_ms;
        if (elapsed == 0)
            return result;
        const double forecast = std::min(100.0, time - result.time_ms);
        const auto project = [&](double current, double previous, double edge) {
            const double velocity = std::clamp((current - previous) / elapsed, -120.0, 120.0);
            return static_cast<std::uint32_t>(std::clamp(current + velocity * forecast, 0.0, edge));
        };
        for (auto& player : result.players) {
            if (const auto* previous = find_player(before, player.id)) {
                player.x = project(player.x, previous->x, 799000);
                player.y = project(player.y, previous->y, 599000);
            }
        }
        return result;
    }

private:
    std::deque<Snapshot> frames_;
    double last_arrival_ = 0;
    double jitter_ = 0;
    std::optional<double> period_ms_;
};

inline std::uint64_t distance_squared(const Player& first, const Player& second) {
    const auto dx = static_cast<std::int64_t>(first.x) - second.x;
    const auto dy = static_cast<std::int64_t>(first.y) - second.y;
    return static_cast<std::uint64_t>(dx * dx + dy * dy);
}

} // namespace apexnet
