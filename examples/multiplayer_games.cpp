#include <apexnet/apexnet.h>
#include <apexnet/serialization.hpp>
#include "../console_input.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {

using namespace std::chrono_literals;
using apexnet::serialization::Bytes;
constexpr std::uint16_t move_packet = 200, state_packet = 201;
enum Game : std::uint8_t { rush, grid };

struct Scoreboard {
    std::uint32_t revision = 0, winner = 0;
    std::array<std::uint32_t, 8> ids{};
    std::array<std::uint8_t, 8> scores{};
    std::array<std::uint8_t, 9> board{};
    Game game = rush;
    std::uint8_t turn = 0;
    bool finished = false;
};

template<class Archive> void apexnet_fields(Archive& fields, Scoreboard& state) {
    fields(state.revision, state.winner, state.ids, state.scores, state.board,
           state.game, state.turn, state.finished);
}

const char* name(Game game) { return game == rush ? "Counter Rush" : "Grid Duel"; }
unsigned slots(Game game) { return game == rush ? 8 : 2; }

void reset(Scoreboard& state) {
    state.board = {};
    state.scores = {};
    state.finished = false;
    state.turn = 0;
    state.winner = 0;
}

bool play(Scoreboard& state, std::uint32_t id, std::uint8_t command) {
    const auto player = std::find(state.ids.begin(), state.ids.begin() + slots(state.game), id);
    if (!id || player == state.ids.begin() + slots(state.game))
        return false;
    const auto slot = static_cast<unsigned>(player - state.ids.begin());
    if (command == 255 && state.finished) {
        reset(state);
        return true;
    }
    if (state.finished)
        return false;
    if (state.game == rush) {
        if (command != 0 || std::count_if(state.ids.begin(), state.ids.end(),
                                         [](auto value) { return value != 0; }) < 2)
            return false;
        if (++state.scores[slot] == 10) {
            state.winner = id;
            state.finished = true;
        }
        return true;
    }
    if (!state.ids[0] || !state.ids[1] || slot != state.turn ||
        command >= state.board.size() || state.board[command] != 0)
        return false;
    const auto mark = static_cast<std::uint8_t>(slot + 1);
    state.board[command] = mark;
    constexpr unsigned lines[8][3] = {
        {0,1,2}, {3,4,5}, {6,7,8}, {0,3,6}, {1,4,7}, {2,5,8}, {0,4,8}, {2,4,6}
    };
    for (const auto& line : lines)
        if (state.board[line[0]] == mark && state.board[line[1]] == mark && state.board[line[2]] == mark) {
            state.winner = id;
            state.finished = true;
        }
    if (std::none_of(state.board.begin(), state.board.end(), [](auto cell) { return cell == 0; }))
        state.finished = true;
    state.turn ^= 1;
    return true;
}

void verify_rules() {
    Scoreboard board;
    board.game = grid;
    board.ids[0] = 1;
    board.ids[1] = 2;
    if (play(board, 2, 0) || !play(board, 1, 0) || play(board, 2, 0) ||
        !play(board, 2, 3) || !play(board, 1, 1) || !play(board, 2, 4) ||
        !play(board, 1, 2) || !board.finished || board.winner != 1 ||
        !play(board, 2, 255) || board.finished || board.board[0])
        throw std::runtime_error("Grid Duel rules check failed");
    Scoreboard counter;
    counter.ids[0] = 1;
    if (play(counter, 1, 0))
        throw std::runtime_error("Counter Rush started with one player");
    counter.ids[1] = 2;
    for (int taps = 0; taps < 10; ++taps)
        if (!play(counter, 1, 0))
            throw std::runtime_error("Counter Rush discarded a valid tap");
    if (!counter.finished || counter.winner != 1 || play(counter, 2, 0))
        throw std::runtime_error("Counter Rush rules check failed");
}

struct Host {
    apexnet_server* server;
    Scoreboard state;
};

void broadcast(Host& host) {
    auto& state = host.state;
    ++state.revision;
    const auto payload = apexnet::serialization::encode(state);
    if (!payload)
        return;
    for (const auto peer : state.ids)
        if (peer)
            apexnet_server_send_packet(host.server, peer, state_packet, payload->data(), payload->size());
}

void server_event(const apexnet_event* event, void* context) {
    auto& host = *static_cast<Host*>(context);
    auto& state = host.state;
    const auto end = state.ids.begin() + slots(state.game);
    switch (event->type) {
    case APEXNET_EVENT_STARTED:
        std::cout << name(state.game) << " listening on UDP " << apexnet_server_port(host.server) << std::endl;
        break;
    case APEXNET_EVENT_CONNECTED:
    case APEXNET_EVENT_RECONNECTED: {
        if (std::find(state.ids.begin(), end, event->peer) != end) {
            broadcast(host);
            break;
        }
        const auto slot = std::find(state.ids.begin(), end, 0);
        if (slot != end) {
            *slot = event->peer;
            if (state.game == grid)
                reset(state);
            broadcast(host);
            std::cout << "Joined player " << event->peer << std::endl;
        }
        break;
    }
    case APEXNET_EVENT_DISCONNECTED: {
        const auto slot = std::find(state.ids.begin(), end, event->peer);
        if (slot != end) {
            *slot = 0;
            state.scores[slot - state.ids.begin()] = 0;
            if (state.game == grid)
                reset(state);
            broadcast(host);
        }
        break;
    }
    case APEXNET_EVENT_PACKET:
        if (event->packet_type == move_packet && event->size == 1 &&
            play(state, event->peer, event->data[0])) {
            if (state.finished)
                std::cout << name(state.game) << " result " << state.winner << std::endl;
            broadcast(host);
        }
        break;
    case APEXNET_EVENT_ERROR:
        if (event->size)
            std::cerr.write(reinterpret_cast<const char*>(event->data), event->size) << '\n';
        break;
    default: break;
    }
}

int run_host(Game game, const char* address, std::uint16_t port) {
    apexnet_server_config config{};
    apexnet_server_config_init(&config);
    config.bind_address = address;
    config.port = port;
    config.capacity = static_cast<std::uint16_t>(slots(game));
    const std::unique_ptr<apexnet_server, decltype(&apexnet_server_destroy)>
        server(apexnet_server_create(&config), apexnet_server_destroy);
    if (!server)
        throw std::runtime_error(apexnet_last_error());
    Host host{server.get(), {}};
    host.state.game = game;
    apexnet_server_set_callback(server.get(), server_event, &host);
    if (!apexnet_server_register_packet(server.get(), move_packet, 1) ||
        !apexnet_server_register_packet(server.get(), state_packet, 128) ||
        !apexnet_server_start(server.get()))
        throw std::runtime_error("Could not start sample game server");
    while (apexnet_server_state(server.get()) >= APEXNET_SERVER_STARTING &&
           apexnet_server_state(server.get()) <= APEXNET_SERVER_RUNNING) {
        apexnet_server_poll(server.get(), 0);
        std::this_thread::sleep_for(5ms);
    }
    apexnet_server_poll(server.get(), 0);
    return apexnet_server_state(server.get()) == APEXNET_SERVER_FAILED ? 1 : 0;
}

struct View {
    Scoreboard state;
    bool received = false;
    bool completed_round = false;
};

void client_event(const apexnet_event* event, void* context) {
    auto& view = *static_cast<View*>(context);
    if (event->type == APEXNET_EVENT_CONNECTED || event->type == APEXNET_EVENT_RECONNECTED) {
        view.received = false;
        std::cout << "Player " << event->peer << " joined" << std::endl;
    }
    if (event->type != APEXNET_EVENT_PACKET || event->packet_type != state_packet || !event->size)
        return;
    const auto state = apexnet::serialization::decode<Scoreboard>({event->data, event->data + event->size});
    if (!state ||
        (state->game != rush && state->game != grid) || state->turn > 1 ||
        std::any_of(state->board.begin(), state->board.end(), [](auto cell) { return cell > 2; }))
        return;
    view.completed_round |= state->finished;
    if (view.received && state->revision <= view.state.revision)
        return;
    view.state = *state;
    view.received = true;
    std::cout << name(state->game) << " | ";
    if (state->game == rush) {
        for (unsigned i = 0; i < state->ids.size(); ++i)
            if (state->ids[i])
                std::cout << state->ids[i] << "=" << static_cast<unsigned>(state->scores[i]) << " ";
    } else {
        for (unsigned i = 0; i < state->board.size(); ++i)
            std::cout << (state->board[i] ? ".XO"[state->board[i]] : static_cast<char>('1' + i))
                      << (i % 3 == 2 ? " " : "");
        std::cout << "| turn " << state->ids[state->turn] << " ";
    }
    if (state->finished) {
        if (state->winner)
            std::cout << "| winner " << state->winner;
        else
            std::cout << "| draw";
    }
    std::cout << std::endl;
}

int run_player(Game game, const char* address, std::uint16_t port, std::string_view script) {
    const auto* account = std::getenv("APEXNET_USER");
    const std::unique_ptr<apexnet_client, decltype(&apexnet_client_destroy)> client(
        apexnet_client_create(address, port, account && *account ? account : "player",
                              std::getenv("APEXNET_KEY")), apexnet_client_destroy);
    if (!client)
        throw std::runtime_error(apexnet_last_error());
    View view;
    apexnet_client_set_callback(client.get(), client_event, &view);
    if (!apexnet_client_register_packet(client.get(), move_packet, 1) ||
        !apexnet_client_register_packet(client.get(), state_packet, 128))
        throw std::runtime_error("Could not register sample packets");
    apexnet::ConsoleInput input(script.empty());
    std::cout << (game == rush ? "Space taps" : "1-9 plays a cell") << ", R restarts a finished match, Q quits." << std::endl;
    const auto deadline = std::chrono::steady_clock::now() + 12s;
    auto next = std::chrono::steady_clock::now();
    std::size_t action = 0;
    std::optional<std::uint32_t> submitted;
    bool success = false;
    for (;;) {
        if (apexnet_client_pump(client.get()) == APEXNET_FAILED)
            throw std::runtime_error(apexnet_last_error());
        if (view.received && view.state.game != game)
            throw std::runtime_error("The server is running a different sample game");
        if (!script.empty()) {
            if (view.completed_round) {
                success = true;
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline)
                break;
        }
        int key = input.next();
        if (key == 'q') {
            success = true;
            break;
        }
        const auto& state = view.state;
        if (!script.empty() && action < script.size() && view.received && submitted != state.revision &&
            std::chrono::steady_clock::now() >= next && state.ids[0] && state.ids[1] &&
            (game == rush || state.ids[state.turn] == apexnet_client_player_id(client.get())))
            key = game == rush ? ' ' : script[action];
        if (view.received && ((game == rush && key == ' ') || (game == grid && key >= '1' && key <= '9') || key == 'r')) {
            const auto command = static_cast<std::uint8_t>(key == 'r' ? 255 : game == rush ? 0 : key - '1');
            if (apexnet_client_send_packet(client.get(), move_packet, &command, 1)) {
                ++action;
                submitted = state.revision;
                next = std::chrono::steady_clock::now() + 120ms;
            }
        }
        std::this_thread::sleep_for(5ms);
    }
    apexnet_client_disconnect(client.get());
    while (apexnet_client_pump(client.get()) == APEXNET_CLOSING)
        std::this_thread::sleep_for(5ms);
    return success ? 0 : 1;
}
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "self-test") {
            verify_rules();
            return 0;
        }
        if (argc < 3)
            throw std::runtime_error("Usage: apexnet_games server|client rush|grid [ip] [port] [script]");
        const std::string_view mode(argv[1]), kind(argv[2]);
        if ((mode != "server" && mode != "client") || (kind != "rush" && kind != "grid"))
            throw std::runtime_error("Expected server or client and rush or grid");
        const char* address = argc > 3 ? argv[3] : "127.0.0.1";
        const auto port = argc > 4 ? std::stoul(argv[4]) : 45000u;
        if (!port || port > 65535)
            throw std::runtime_error("Invalid port");
        const Game game = kind == "rush" ? rush : grid;
        return mode == "server" ? run_host(game, address, static_cast<std::uint16_t>(port))
            : run_player(game, address, static_cast<std::uint16_t>(port), argc > 5 ? argv[5] : "");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
