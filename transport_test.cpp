#include "transport.hpp"
#include "simulation.hpp"
#include "replication.hpp"
#include "lobby.hpp"
#include "authentication.hpp"
#include "pacing.hpp"
#include "packet_workers.hpp"
#include "dashboard.hpp"
#include <apexnet/serialization.hpp>

#include <iostream>
#include <stdexcept>
#include <sstream>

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
    check(receiver.receive(packets[6]).at(0).payload == Bytes{5}, "unordered message blocked");
    check(receiver.receive(packets[5]).at(0).payload == Bytes{4}, "late unordered message lost");
    check(receiver.receive(packets[6]).empty(), "duplicate unordered message delivered");
    const auto acks = drain(receiver, now);
    check(acks.size() == 2 && acks[0].ack == 3 && acks[0].ack_bits == 0b101,
          "wrong selective ACK mask");
    for (const auto& ack : acks)
        sender.receive(ack);

    check(sender.queue(3, {7}), "second sequenced enqueue");
    const auto fresh = drain(sender, now);
    check(fresh.size() == 1 && receiver.receive(fresh[0]).at(0).payload == Bytes{7},
          "independent channel stalled");
    check(receiver.receive(packets[4]).empty(), "stale sequenced message delivered");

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
    const Control offer{ControlKind::offer, 0xfedcba9876543210ULL, 0, 1,
                        transport_version, 35, 255, 60, 9};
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

    Control welcome{ControlKind::welcome, 77, 101};
    welcome.player_id = 42;
    welcome.recovery_key = 0x9876543210fedcbaULL;
    const auto restored = decode_control(encode(welcome));
    check(restored && restored->session == 101 && restored->player_id == 42 &&
          restored->recovery_key == welcome.recovery_key, "recovery credentials failed to round trip");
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

void check_replication() {
    EntityStore store;
    const auto marker = store.spawn(2, 1, 400000, 300000).value();
    check(!store.set(marker, 2, 1, -42) && !store.destroy(marker, 2) &&
          !store.transfer(marker, 2, 3), "non-owner mutation succeeded");
    check(store.set(marker, 1, 1, -42) && store.transfer(marker, 1, 2) &&
          !store.set(marker, 1, 1, 7), "ownership transfer did not change authority");
    check(in_interest(*store.find(marker), {2, 0, 0}, 240000) &&
          !in_interest(*store.find(marker), {3, 0, 0}, 240000) &&
          in_interest(*store.find(marker), {3, 400000, 300000}, 240000), "incorrect interest filtering");

    const Entity self{1, 1, 1, 400000, 300000, {}};
    WorldPublisher publisher;
    WorldSubscriber client;
    WorldFrame frame{1, 1, 50, {{1, self}, {marker, *store.find(marker)}}};
    const auto full = publisher.publish(frame, 40);
    check(full.at(1) == 0 && client.receive(full, 1) &&
          client.latest()->entities.at(marker).variables.at(1) == -42, "full late-join state failed");
    publisher.acknowledge(read(client.receipt(), 1, 4));

    frame.tick = 2;
    frame.entities.at(marker).variables[1] = 7;
    const auto missed = publisher.publish(frame, 40);
    frame.tick = 3;
    frame.entities.at(1).x += 6000;
    const auto delta = publisher.publish(frame, 40);
    check(missed.at(1) == 1 && delta.at(1) == 1 && delta.size() < encode_world(frame).size() &&
          client.receive(delta, 1) && client.latest()->entities.at(marker).variables.at(1) == 7 &&
          client.latest()->entities.at(1).x == 406000, "lost delta prevented reconstruction");

    WorldSubscriber recovered;
    check(!recovered.receive(delta, 1) && recovered.receipt() == Bytes{0},
          "missing baseline was not detected");
    publisher.acknowledge(std::nullopt);
    frame.tick = 4;
    check(recovered.receive(publisher.publish(frame, 40), 1), "requested full state was not applied");

    publisher.acknowledge(4);
    frame.tick = 5;
    frame.entities.erase(marker);
    const auto removal = publisher.publish(frame, 40);
    check(recovered.receive(removal, 1) && !recovered.latest()->entities.count(marker),
          "removed or out-of-interest entity survived");
    publisher.acknowledge(5);
    frame.tick = 6;
    frame.entities.emplace(marker, *store.find(marker));
    check(recovered.receive(publisher.publish(frame, 40), 1) &&
          recovered.latest()->entities.at(marker).owner == 2, "re-entering entity was not recreated");
    auto truncated = encode_world(frame);
    truncated.pop_back();
    check(!decode_world(truncated, nullptr), "truncated world state was accepted");
    store.disconnect(1);
    check(store.find(marker) && store.destroy(marker, 2), "transferred entity was lost or could not be destroyed");
}

void check_game_messages() {
    RpcRouter router;
    check(router.add(9, [](std::uint32_t caller, const Rpc& request) {
        return Rpc{request.method, request.request, caller, request.arguments};
    }), "RPC handler registration failed");
    const auto request = decode_rpc(encode_rpc({9, 51, 0, {4, 5}}));
    check(request.has_value(), "RPC codec rejected a valid request");
    const auto reply = decode_rpc(encode_rpc(router.invoke(7, *request)));
    check(reply && reply->entity == 7 && reply->request == 51 && reply->arguments == Bytes({4, 5}),
          "RPC dispatch did not preserve correlation or arguments");
    check(!decode_rpc(encode_rpc({0, 1, 0, {}})) &&
          !decode_event(encode_event({4, 1, Bytes(application_payload_limit + 1)})),
          "invalid game payload accepted");
    const auto event = decode_event(encode_event({4, 7, {42}}));
    check(event && event->type == 4 && event->sender == 7 && event->payload == Bytes{42},
          "event codec lost application data");
}

void check_lobby() {
    Lobby lobby(16);
    const auto private_room = lobby.create(10, "Private", 987, false).value();
    check(!lobby.join(11, private_room, 0, false) &&
          lobby.join(11, private_room, 987, true) && !lobby.playing(11),
          "private room or spectator admission failed");
    check(lobby.join(12, private_room, 987, false) && lobby.member(12)->team == Team::blue,
          "automatic team placement failed");
    check(!lobby.set_team(12, 10, Team::red) && !lobby.set_team(10, 11, Team::blue) &&
          lobby.set_team(10, 12, Team::red), "team authority did not follow host and role");
    lobby.set_online(10, false);
    check(lobby.room(12)->host == 12 && !lobby.playing(10), "host migration failed");
    lobby.set_online(10, true);
    check(lobby.room(10)->host == 12 && lobby.playing(10) && lobby.member(10)->team == Team::red,
          "recovery did not preserve room state or incorrectly replaced host");
    const auto match = lobby.match(20, true, 12).value();
    check(lobby.match(21, true, 13) == match && lobby.room(21)->direct &&
          !lobby.together(21, 10) && lobby.match(22, false) != match,
          "matchmaking did not separate private rooms or connection modes");
    lobby.leave(20);
    check(lobby.room(21)->host == 21, "graceful leave did not migrate host");
    lobby.leave(21);
    check(lobby.rooms().count(match) == 0, "empty room was retained");
}

void check_packet_security() {
    Secret fixture{};
    for (std::size_t i = 0; i < fixture.size(); ++i)
        fixture[i] = static_cast<std::uint8_t>(i);
    const Bytes expected{0x41, 0x53, 0x01, 0, 0, 0, 0, 0, 0, 0, 7,
        0xe1, 0x6f, 0x10, 0x1b, 0x56, 0x9d, 0x01, 0x99, 0x0d, 0x20, 0x67, 0x40,
        0x2c, 0x06, 0x5d, 0xbe, 0x8a, 0x7a, 0x58, 0xf8};
    AeadKey fixture_key(fixture);
    check(fixture_key.seal({1, 2, 3, 4}, 7) == expected &&
          fixture_key.open(expected) == Bytes({1, 2, 3, 4}),
          "AES-GCM provider did not match the shared wire fixture");
    Secret account{}, server{}, wrong{};
    account.fill(17);
    server.fill(29);
    wrong.fill(31);
    const Credentials keys{{"alice", account}};
    const auto query = make_query(123, "alice");
    const auto response = challenge(server, query, "endpoint A", 20);
    check(response && response->size() <= query.size(), "unsuitable challenge size");
    const auto context = use_challenge(*response, 123, "alice").value();
    Control hello{ControlKind::hello, 123};
    hello.recovery_key = 456;
    const auto proof = protect_hello(account, context, hello);
    const auto admitted = authenticate(server, keys, proof, "endpoint A", 21);
    check(admitted && admitted->ticket.user == "alice" && admitted->hello.recovery_key == 456,
          "valid credentials were not admitted");
    check(!authenticate(server, keys, proof, "endpoint B", 20) &&
          !authenticate(server, keys, proof, "endpoint A", 22) &&
          !authenticate(server, keys, protect_hello(wrong, context, hello), "endpoint A", 20),
          "wrong key, endpoint or expired challenge was admitted");

    auto client = session_crypto(account, context, false);
    auto host = session_crypto(account, context, true);
    const Bytes payload{23, 45, 67};
    const auto first = client.seal(payload);
    auto forged = first;
    forged.back() ^= 1;
    check(!host.open(forged) && !client.open(first), "forged or reflected packet passed integrity checks");
    check(host.open(first) == payload && !host.open(first), "valid packet or replay handling failed");
    const auto delayed = client.seal({1});
    const auto latest = client.seal({2});
    check(host.open(latest) == Bytes{2} && host.open(delayed) == Bytes{1} &&
          !host.open(delayed), "replay protection rejected legitimate reordering");
    auto forged_counter = client.seal(payload);
    forged_counter[3] ^= 0x80;
    check(!host.open(forged_counter) && host.open(client.seal(payload)) == payload,
          "unauthenticated counter advanced replay window");
    check(client.open(host.seal(payload)) == payload, "server-to-client encryption failed");
    const auto packed = protect_handshake_status(account, context, {ControlKind::full, 123});
    check(open_handshake_status(account, context, packed)->kind == ControlKind::full &&
          !open_handshake_status(wrong, context, packed), "handshake status was not authenticated");

    PacketBudget budget;
    check(budget.allow(1, 2, 2) && budget.allow(1, 2, 2) &&
          !budget.allow(1, 2, 2) && budget.allow(1.5, 2, 2), "packet budget failed");
    check(validate_input({1, {101, 2}, 100, 20, true}) &&
          !validate_input({1, {101, 3}, 100, 20, true}) &&
          !validate_input({1, {109, 2}, 100, 20, true}) &&
          !validate_input({1, {94, 2}, 100, 20, true}) &&
          !validate_input({1, {101, 2}, 100, 20, false}) &&
          !validate_input({1, {101, 2}, 100, 20, true},
                          [](const InputValidation&) { return false; }),
          "invalid input or anti-cheat hook result was accepted");
}

void check_pacing() {
    const Link::Clock::time_point now{};
    Link sender, receiver;
    PacketPacer outgoing(64), incoming(64);
    check(sender.queue(2, Bytes(2500, 0x42)) && sender.queue(0, {1}) &&
          sender.queue(6, {2}) && sender.queue(3, {3}), "pacing fixtures did not queue");
    std::vector<Bytes> packets;
    outgoing.flush(now, sender, 1, [&](const Bytes& bytes) { packets.push_back(bytes); });
    check(packets.size() == 2 && outgoing.sent_bytes() <= 2400, "initial byte budget failed");
    const auto first = decode_batch(packets.front(), 1);
    check(first && first->frames.size() == 3 && first->frames[0].channel == 6 &&
          first->frames[1].channel == 3 && first->frames[2].channel == 0,
          "batching or priority did not put small control frames ahead of bulk");
    auto truncated = packets.front();
    truncated.pop_back();
    check(!decode_batch(truncated, 1) && !decode_batch(packets.front(), 2),
          "malformed batch or wrong session accepted");

    auto received = incoming.receive(now + 10ms, packets.front(), 1).value();
    for (auto& frame : received)
        receiver.receive(std::move(frame));
    check(incoming.receive(now + 11ms, packets.front(), 1)->empty(), "outer duplicate delivered");
    incoming.flush(now + 15ms, receiver, 1, [&](const Bytes& bytes) {
        const auto feedback = decode_batch(bytes, 1);
        check(feedback && feedback->ack, "feedback missing");
        auto frames = outgoing.receive(now + 30ms, bytes, 1).value();
        for (auto& frame : frames)
            sender.receive(std::move(frame));
    });
    check(outgoing.rtt_ms() > 0, "RTT feedback ignored");
    const auto original_rate = outgoing.bytes_per_second();
    const auto original_frequency = outgoing.snapshot_hz(60, 600);
    // The second batch was omitted, producing a loss on the next pacing epoch.
    outgoing.flush(now + 500ms, sender, 1, [](const Bytes&) {});
    check(outgoing.bytes_per_second() < original_rate &&
          outgoing.snapshot_hz(60, 600) < original_frequency && outgoing.input_interval() > 20ms,
          "loss did not reduce pacing and snapshot frequency");

    Link paused;
    check(paused.queue(6, {4}), "cannot queue deferred RPC");
    paused.flush_paced(now, 1, [](const Bytes&, bool) { return false; });
    const auto resumed = drain(paused, now + 1ms);
    check(resumed.size() == 1 && resumed[0].packet == 0 && resumed[0].message == 0,
          "deferral consumed sequence or dropped message");
}

void check_compact_snapshots_and_workers() {
    WorldFrame typical{1, 1, 100, {{1, {1, 1, 1, 400000, 300000, {}}}}};
    for (std::uint32_t id = 2; id <= 80; ++id)
        typical.entities.emplace(id, Entity{id, 1, id, 400000, 300000, {{1, 7}}});
    const auto compact = encode_world(typical);
    check(compact.size() < encode_world_fields(typical, nullptr, true).size() &&
          decode_world(compact, nullptr)->entities.size() == 80, "compact full snapshot failed");
    auto expanded = typical;
    expanded.entities.clear();
    for (std::uint32_t i = 0; i < entity_limit; ++i) {
        const auto id = 1 + i * 10000000u;
        Variables values;
        for (std::uint8_t key = 0; key < variable_limit; ++key)
            values.emplace(key, std::numeric_limits<std::int32_t>::min());
        expanded.entities.emplace(id, Entity{id, 65535, 0xffffffffu, 0xffffffffu, 0xffffffffu, values});
    }
    const auto full = encode_world(expanded);
    check(!full.empty() && full.size() <= message_limit && (full[1] & 2) &&
          decode_world(full, nullptr)->entities.at(1).variables.at(0) ==
              std::numeric_limits<std::int32_t>::min(), "maximum-size fixed-width fallback failed");
    auto changed = typical;
    changed.tick = 2;
    changed.entities.at(1).x = 0xffffffffu;
    changed.entities.at(2).y = 0;
    const auto delta = encode_world(changed, &typical);
    const auto patched = decode_world(delta, &typical);
    check(patched && patched->entities.at(1).x == 0xffffffffu && patched->entities.at(2).y == 0,
          "packed directional delta lost large or negative changes");

    PacketWorkers workers(4);
    std::array<std::size_t, 48> lengths{};
    workers.for_each(lengths.size(), [&](std::size_t index) {
        auto frame = typical;
        frame.tick += static_cast<std::uint32_t>(index);
        lengths[index] = encode_world(frame).size();
    });
    check(std::all_of(lengths.begin(), lengths.end(), [&](auto size) { return size == compact.size(); }),
          "parallel encode skipped work or produced inconsistent packets");
}

void check_network_diagnostics() {
    LinkMeasurements link;
    link.sent(100);
    link.received(75);
    link.ack(40);
    link.ack(80);
    link.lost();
    check(link.tx_packets == 1 && link.rx_bytes == 75 && link.latest_rtt_ms == 80 &&
          link.smoothed_rtt_ms == 45 && link.jitter_ms == 5 &&
          link.loss_percent() > 33 && link.loss_percent() < 34, "incorrect network measurements");
    SpeedMeter meter;
    meter.sample(2, 500, 100);
    const auto rates = meter.sample(4, 700, 400);
    check(rates.upload == 100 && rates.download == 150, "incorrect throughput rates");

    const auto suffix = std::to_string(Link::Clock::now().time_since_epoch().count());
    struct Files {
        std::string capture, traffic, dashboard;
        ~Files() {
            std::error_code error;
            std::filesystem::remove(capture, error);
            std::filesystem::remove(traffic, error);
            std::filesystem::remove(dashboard, error);
        }
    } paths{"capture-" + suffix, "traffic-" + suffix, "dashboard-" + suffix};
    const Snapshot snapshot{42, 1, {{1, 42000, 10000}}, 55};
    const Bytes datagram{'A', 'C', 1, 9, 0, 0};
    {
        TrafficCapture writer(paths.capture, paths.traffic);
        writer.record(TrafficKind::dropped, "[127.0.0.1]:45000", datagram);
        writer.record(TrafficKind::snapshot, {}, encode(snapshot));
    }
    {
        CaptureReader reader(paths.capture);
        const auto raw = reader.next();
        const auto frame = reader.next();
        check(raw && raw->kind == TrafficKind::dropped && raw->payload == datagram &&
              raw->endpoint == "[127.0.0.1]:45000" && frame && frame->time_us >= raw->time_us &&
              frame->kind == TrafficKind::snapshot && !reader.next(), "capture round trip failed");
        std::ostringstream output;
        show_record(output, *frame);
        check(output.str().find("tick 42 | 1 (42.000, 10.000)") != std::string::npos,
              "snapshot replay lost frame data");
    }
    std::ifstream traffic(paths.traffic);
    std::string line;
    std::getline(traffic, line);
    std::getline(traffic, line);
    check(line.find(",drop,[127.0.0.1]:45000,6,") != std::string::npos, "CSV traffic logging failed");
    traffic.close();
    ServerDashboard stats;
    stats.active = 1;
    stats.clients.push_back({1, 2, "<local>", "Player", link, rates, 8192, 20});
    write_dashboard(paths.dashboard, stats);
    stats.tick = 42;
    write_dashboard(paths.dashboard, stats);
    std::ifstream page(paths.dashboard);
    const std::string html((std::istreambuf_iterator<char>(page)), {});
    check(html.find("Tick 42") != std::string::npos &&
          html.find("&lt;local&gt;") != std::string::npos, "dashboard refresh or escaping failed");
}

struct SerializedFixture {
    std::int64_t minimum = 0;
    bool ready = false;
    std::array<std::uint16_t, 2> values{};
    std::optional<std::string> note;
    std::vector<bool> flags;
};

template<class Archive> void apexnet_fields(Archive& fields, SerializedFixture& fixture) {
    fields(fixture.minimum, fixture.ready, fixture.values, fixture.note, fixture.flags);
}

void check_public_serialization() {
    using namespace apexnet::serialization;
    const SerializedFixture input{std::numeric_limits<std::int64_t>::min(), true, {0, 65535},
                                   std::string("a\0b", 3), {true, false, true}};
    const auto bytes = encode(input);
    check(bytes && bytes->front() == 0x80, "serializer did not encode big-endian signed data");
    const auto decoded = decode<SerializedFixture>(*bytes);
    check(decoded && decoded->minimum == input.minimum && decoded->ready && decoded->values == input.values &&
          decoded->note == input.note && decoded->flags == input.flags, "public serialization round trip failed");
    auto malformed = *bytes;
    malformed[8] = 2;
    check(!decode<SerializedFixture>(malformed), "noncanonical boolean accepted");
    malformed = *bytes;
    malformed.push_back(0);
    check(!decode<SerializedFixture>(malformed), "trailing serialization bytes accepted");
    malformed = *bytes;
    malformed.pop_back();
    check(!decode<SerializedFixture>(malformed), "truncated serialization frame accepted");
    check(!encode(std::vector<std::uint8_t>(max_elements + 1)), "oversized collection accepted");
}

int main() {
    try {
        check_modes_and_retries();
        check_window_and_limits();
        check_unreliable_fragments();
        check_control_frames();
        check_prediction_and_rollback();
        check_synchronization_and_rendering();
        check_replication();
        check_game_messages();
        check_lobby();
        check_packet_security();
        check_pacing();
        check_compact_snapshots_and_workers();
        check_network_diagnostics();
        check_public_serialization();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
