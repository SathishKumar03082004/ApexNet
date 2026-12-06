#include "transport.hpp"
#include "simulation.hpp"

#include <iostream>
#include <stdexcept>

using namespace apexnet;
using namespace std::chrono_literals;

void check(bool condition, const char* failure) {
    if (!condition)
        throw std::runtime_error(failure);
}

std::vector<Datagram> drain(Link& link, Link::Clock::time_point now) {
    std::vector<Datagram> packets;
    link.flush(now, 1, [&](const Bytes& bytes) {
        auto decoded = decode_datagram(bytes);
        check(decoded.has_value(), "encoder produced an invalid datagram");
        packets.push_back(std::move(*decoded));
    });
    return packets;
}

void check_modes_and_retries() {
    Link sender;
    Link receiver;
    const Link::Clock::time_point now{};
    const Bytes large(2500, 42);
    check(sender.queue(1, large) && sender.queue(1, {9}), "ordered enqueue");
    check(sender.queue(2, {4}) && sender.queue(2, {5}), "unordered enqueue");
    check(sender.queue(3, {6}), "sequenced enqueue");
    const auto packets = drain(sender, now);
    check(packets.size() == 7, "unexpected packet count");

    // Drop the middle fragment, then deliver the following ordered message first.
    for (const auto index : {3, 2, 0})
        check(receiver.receive(packets[index]).empty(), "ordered message escaped the gap");
    check(receiver.receive(packets[5]).at(0).payload == Bytes{5}, "unordered message blocked");
    check(receiver.receive(packets[4]).at(0).payload == Bytes{4}, "late unordered message lost");
    check(receiver.receive(packets[5]).empty(), "duplicate unordered message delivered");
    const auto acks = drain(receiver, now);
    check(acks.size() == 2 && acks[0].ack == 3 && acks[0].ack_bits == 0b101,
          "wrong selective ACK mask");
    for (const auto& ack : acks)
        sender.receive(ack);

    check(sender.queue(3, {7}), "second sequenced enqueue");
    const auto fresh = drain(sender, now);
    check(fresh.size() == 1 && receiver.receive(fresh[0]).at(0).payload == Bytes{7},
          "independent channel stalled");
    check(receiver.receive(packets[6]).empty(), "stale sequenced message delivered");

    auto retry = drain(sender, now + 200ms);
    check(retry.size() == 1 && retry[0].packet == packets[1].packet, "wrong fragment retransmitted");
    const auto output = receiver.receive(retry[0]);
    check(output.size() == 2 && output[0].payload == large && output[1].payload == Bytes{9},
          "reassembly or in-order release failed");
    drain(receiver, now + 200ms); // Lose the ACK.
    retry = drain(sender, now + 400ms);
    check(retry.size() == 1 && receiver.receive(retry[0]).empty(), "retry duplicated delivery");
    const auto repeated_ack = drain(receiver, now + 400ms);
    check(repeated_ack.size() == 1, "duplicate did not regenerate ACK");
    sender.receive(repeated_ack[0]);
    check(drain(sender, now + 600ms).empty(), "ACK did not retire packet");
}

void check_window_and_limits() {
    AckWindow window;
    check(window.insert(0xffffffffu) && window.insert(0) && !window.insert(0xffffffffu),
          "packet window failed across wrap");
    check(window.insert(32) && window.bits == 0x80000000u, "32-packet boundary failed");

    Link sender;
    Link receiver;
    const Link::Clock::time_point now{};
    check(!sender.queue(8, {0}) && !sender.queue(1, {}) &&
          !sender.queue(1, Bytes(message_limit + 1)), "invalid enqueue accepted");
    for (int i = 0; i < 32; ++i)
        check(sender.queue(1, {1}), "queue filled early");
    check(!sender.queue(1, {1}), "queue exceeded limit");
    const auto first = drain(sender, now);
    for (std::size_t i = 1; i < first.size(); ++i)
        receiver.receive(first[i]);
    sender.receive(drain(receiver, now).at(0));
    check(sender.queue(1, {2}) && sender.queue(1, {3}), "second batch enqueue");
    const auto next = drain(sender, now);
    check(next.size() == 1 && next[0].packet == 32, "sender exceeded ACK window");
    check(drain(sender, now + 5s).empty() && sender.failed(), "missing delivery timeout");
}

void check_unreliable_fragments() {
    Link sender;
    Link receiver;
    const Link::Clock::time_point now{};
    check(sender.queue(0, Bytes(2500, 0)), "first fragmented snapshot enqueue");
    const auto old = drain(sender, now);
    check(receiver.receive(old[0]).empty(), "partial snapshot delivered");

    const Bytes payload(2500, 1);
    check(sender.queue(0, payload), "second fragmented snapshot enqueue");
    const auto fresh = drain(sender, now);
    check(receiver.receive(fresh[2]).empty(), "last fragment delivered alone");
    check(receiver.receive(old[1]).empty() && receiver.receive(old[2]).empty(),
          "superseded snapshot delivered");
    check(receiver.receive(fresh[0]).empty(), "incomplete new snapshot delivered");
    check(receiver.receive(fresh[1]).at(0).payload == payload, "new snapshot reassembly failed");
    check(receiver.receive(fresh[1]).empty() && drain(receiver, now).empty(),
          "unreliable snapshot duplicate delivered or acknowledged");
    check(drain(sender, now + 200ms).empty(), "unreliable snapshot retransmitted");
}

void check_control_frames() {
    const Control offer{ControlKind::offer, 0xfedcba9876543210ULL, 0, 1, 3, 35, 255, 60, 9};
    auto bytes = encode(offer);
    const auto decoded = decode_control(bytes);
    check(decoded && decoded->kind == offer.kind && decoded->nonce == offer.nonce &&
          decoded->players == 35 && decoded->capacity == 255 && decoded->tick_rate == 60 &&
          decoded->probe == 9 && compatible(*decoded), "control frame round trip failed");

    bytes[16] = transport_version + 1;
    bytes[17] = transport_version + 1;
    check(!compatible(decode_control(bytes).value()), "unsupported version range accepted");
    bytes[16] = transport_version + 2;
    check(!decode_control(bytes), "inverted version range accepted");
    bytes.pop_back();
    check(!decode_control(bytes), "truncated control frame accepted");

    Snapshot snapshot{1, 1, {}};
    for (std::uint32_t id = 1; id <= max_players; ++id)
        snapshot.players.push_back({id, 400, 300});
    const auto decoded_snapshot = decode_snapshot(encode(snapshot));
    check(decoded_snapshot && decoded_snapshot->players.size() == max_players,
          "maximum-capacity snapshot failed to round trip");
}

void check_prediction_and_rollback() {
    const auto original = spawn(1);
    Prediction client;
    client.reconcile(100, original, 20);
    client.advance(2, 2, 20);
    check(client.player().x == 412000 && client.pending().size() == 2, "local input was not predicted");
    client.reconcile(101, original, 20);
    check(client.player().x == 406000 && client.pending().size() == 1 &&
          client.pending().front().tick == 102, "prediction was not reconciled and replayed");
    const auto batch = decode_inputs(encode_inputs(client.pending()));
    check(batch && batch->front().tick == 102 && batch->front().direction == 2, "input batch round trip");
    check(!decode_inputs(encode_inputs({{100, 0}, {102, 1}})), "non-contiguous input accepted");

    MovementHistory server;
    server.reset(100, original);
    server.submit({102, 8}, 20);
    server.advance(101, 20);
    server.advance(102, 20);
    check(server.latest().x == 400000 && server.latest().y == 306000, "server simulated wrong inputs");
    check(server.submit({101, 2}, 20) && server.latest().x == 406000 &&
          server.latest().y == 306000 && server.at(101)->x == 406000,
          "late input did not roll back and replay subsequent state");
    check(!server.submit({101, 1}, 20), "duplicate overwrote accepted input");
    for (unsigned tick = 103; tick <= 110; ++tick)
        server.advance(tick, 20);
    check(!server.at(101) && !server.submit({101, 1}, 20), "rollback window failed to expire");
    server.advance(111, 20);
    server.teleport(original);
    check(server.submit({109, 2}, 20) && server.at(109)->x > 406000 &&
          server.latest().x == original.x, "rollback overwrote a spawn reset");
}

void check_synchronization_and_rendering() {
    ServerClock clock;
    check(clock.observe(100, 140, 620) && clock.rtt() == 40 &&
          clock.server_time(150) == 650 && !clock.observe(160, 159, 0),
          "clock synchronization sample failed");
    Control pong{ControlKind::pong, 123, 1};
    set_clock_stamp(pong, 0x123456789abULL);
    check(clock_stamp(decode_control(encode(pong)).value()) == 0x123456789abULL,
          "clock stamp was truncated");

    InterpolationBuffer buffer;
    check(buffer.push({50, 1, {{1, 100000, 100000}}, 1000}, 600) &&
          buffer.push({51, 1, {{1, 106000, 100000}}, 1050}, 650),
          "snapshot buffer rejected fresh state");
    check(buffer.sample(1025).players.front().x == 103000, "interpolation midpoint mismatch");
    check(buffer.sample(1100).players.front().x == 112000 &&
          buffer.sample(3000).players.front().x == 118000, "extrapolation was not bounded");
    const auto initial_delay = buffer.delay(20, 40);
    check(buffer.push({52, 1, {{1, 112000, 100000}}, 1100}, 750) &&
          buffer.delay(20, 40) > initial_delay, "buffer did not adapt to jitter");
    check(!buffer.push({51, 1, {{1, 0, 0}}, 1050}, 770), "stale render state accepted");
}

int main() {
    try {
        check_modes_and_retries();
        check_window_and_limits();
        check_unreliable_fragments();
        check_control_frames();
        check_prediction_and_rollback();
        check_synchronization_and_rendering();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
