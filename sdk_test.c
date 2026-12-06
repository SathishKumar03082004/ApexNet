#include <apexnet/apexnet.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static void delay(void) { Sleep(10); }
#else
#include <time.h>
static void delay(void) {
    const struct timespec wait = {0, 10000000};
    nanosleep(&wait, NULL);
}
#endif

int main(int argc, char** argv) {
    if (apexnet_abi_version() != 1 || !apexnet_wire_version() ||
        apexnet_client_create(NULL, 45000, "player", NULL) != NULL ||
        !*apexnet_last_error())
        return 1;
    apexnet_server_config config;
    apexnet_server_config_init(&config);
    apexnet_server* server = apexnet_server_create(&config);
    const int server_api = server && apexnet_server_state(server) == APEXNET_SERVER_IDLE &&
        apexnet_server_register_packet(server, 1, 32);
    apexnet_server_destroy(server);
    if (!server_api)
        return 1;
    if (argc != 3)
        return 0;
    const char* account = getenv("APEXNET_USER");
    apexnet_client* client = apexnet_client_create(argv[1], (uint16_t)atoi(argv[2]),
        account && *account ? account : "player", getenv("APEXNET_KEY"));
    if (!client) {
        fprintf(stderr, "%s\n", apexnet_last_error());
        return 1;
    }
    int moved = 0, listed = 0;
    uint32_t request = 0;
    for (int i = 0; i < 400 && !(moved && listed); ++i) {
        const int state = apexnet_client_pump(client);
        if (state == APEXNET_FAILED)
            break;
        if (state == APEXNET_CONNECTED) {
            apexnet_client_set_input(client, APEXNET_RIGHT);
            if (!request) {
                const uint8_t command[] = "rooms";
                request = apexnet_client_rpc(client, 100, 0, command, sizeof(command) - 1);
            }
            apexnet_entity entities[16];
            size_t count = apexnet_client_entities(client, entities, 16);
            for (size_t j = 0; j < count && j < 16; ++j)
                if (entities[j].id == apexnet_client_player_id(client) && entities[j].x_milli > 430000)
                    moved = 1;
            uint8_t message[2048] = {0}, channel = 0;
            size_t length = 0;
            const int received = apexnet_client_receive(client, &channel, message, sizeof(message) - 1, &length);
            if (received == 1 && channel == 6 && length > 10 && strstr((const char*)message + 10, "Public rooms"))
                listed = 1;
        }
        delay();
    }
    apexnet_stats stats;
    const int exchanged = apexnet_client_stats(client, &stats) && stats.sent_bytes && stats.received_bytes;
    apexnet_client_disconnect(client);
    int closed = 0;
    for (int i = 0; i < 60; ++i) {
        if (apexnet_client_pump(client) == APEXNET_CLOSED) {
            closed = 1;
            break;
        }
        delay();
    }
    apexnet_client_destroy(client);
    if (!(moved && listed && exchanged && closed)) {
        fprintf(stderr, "SDK session failed (movement=%d lobby=%d traffic=%d closed=%d): %s\n",
                moved, listed, exchanged, closed, apexnet_last_error());
        return 1;
    }
    puts("SDK authenticated, moved the player, received a lobby RPC response and disconnected.");
    return 0;
}
