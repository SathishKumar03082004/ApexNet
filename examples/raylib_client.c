#include <apexnet/apexnet.h>
#include <raylib.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    const char* host = getenv("APEXNET_SERVER");
    const char* account = getenv("APEXNET_USER");
    apexnet_client* client = apexnet_client_create(host && *host ? host : "127.0.0.1", 45000,
        account && *account ? account : "player", getenv("APEXNET_KEY"));
    if (!client) {
        fprintf(stderr, "%s\n", apexnet_last_error());
        return 1;
    }
    InitWindow(800, 600, "ApexNet Raylib");
    SetTargetFPS(60);
    int status = APEXNET_CONNECTING;
    while (!WindowShouldClose()) {
        unsigned direction = 0;
        if (IsKeyDown(KEY_A) != IsKeyDown(KEY_D))
            direction |= IsKeyDown(KEY_A) ? APEXNET_LEFT : APEXNET_RIGHT;
        if (IsKeyDown(KEY_W) != IsKeyDown(KEY_S))
            direction |= IsKeyDown(KEY_W) ? APEXNET_UP : APEXNET_DOWN;
        apexnet_client_set_input(client, (uint8_t)direction);
        status = apexnet_client_pump(client);
        if (status == APEXNET_FAILED) {
            fprintf(stderr, "%s\n", apexnet_last_error());
            break;
        }
        apexnet_entity entities[300];
        const size_t count = apexnet_client_entities(client, entities, 300);
        BeginDrawing();
        ClearBackground((Color){16, 25, 36, 255});
        DrawText(status == APEXNET_CONNECTED ? "Connected  |  WASD moves" : "Connecting",
                 20, 20, 20, RAYWHITE);
        for (size_t i = 0; i < count && i < 300; ++i) {
            const apexnet_entity e = entities[i];
            const Color color = e.id == apexnet_client_player_id(client) ? GREEN
                : e.type == 1 ? SKYBLUE : GOLD;
            DrawCircleV((Vector2){e.x_milli / 1000.0f, e.y_milli / 1000.0f}, 8.0f, color);
        }
        EndDrawing();
    }
    apexnet_client_destroy(client);
    CloseWindow();
    return status == APEXNET_FAILED ? 1 : 0;
}
