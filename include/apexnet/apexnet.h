#ifndef APEXNET_C_API_H
#define APEXNET_C_API_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) && defined(APEXNET_SHARED)
# if defined(APEXNET_EXPORTS)
#  define APEXNET_API __declspec(dllexport)
# else
#  define APEXNET_API __declspec(dllimport)
# endif
#elif defined(__GNUC__) || defined(__clang__)
# define APEXNET_API __attribute__((visibility("default")))
#else
# define APEXNET_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct apexnet_client apexnet_client;
typedef struct apexnet_server apexnet_server;

enum apexnet_status {
    APEXNET_CONNECTING = 0,
    APEXNET_CONNECTED = 1,
    APEXNET_RECONNECTING = 2,
    APEXNET_CLOSING = 3,
    APEXNET_CLOSED = 4,
    APEXNET_FAILED = -1
};

enum apexnet_direction {
    APEXNET_LEFT = 1, APEXNET_RIGHT = 2, APEXNET_UP = 4, APEXNET_DOWN = 8
};

typedef struct apexnet_entity {
    uint32_t id, owner, x_milli, y_milli;
    uint16_t type, reserved;
} apexnet_entity;

typedef struct apexnet_stats {
    uint64_t sent_bytes, received_bytes, acknowledged_batches, lost_batches;
    double rtt_ms, jitter_ms, send_target_bytes_per_second;
} apexnet_stats;

enum apexnet_event_type {
    APEXNET_EVENT_STARTED = 1, APEXNET_EVENT_CONNECTED, APEXNET_EVENT_RECONNECTED,
    APEXNET_EVENT_DISCONNECTED, APEXNET_EVENT_SNAPSHOT, APEXNET_EVENT_MESSAGE,
    APEXNET_EVENT_PACKET, APEXNET_EVENT_ERROR, APEXNET_EVENT_STOPPED,
    APEXNET_EVENT_TELEMETRY, APEXNET_EVENT_TRACE, APEXNET_EVENT_LOG
};

typedef struct apexnet_event {
    int type;
    uint32_t peer, tick;
    uint16_t packet_type;
    uint8_t channel;
    const uint8_t* data;
    size_t size;
} apexnet_event;

/* The event and data are valid only for the duration of the callback. */
typedef void (*apexnet_event_callback)(const apexnet_event* event, void* userdata);

enum apexnet_server_status {
    APEXNET_SERVER_FAILED = -1, APEXNET_SERVER_IDLE = 0, APEXNET_SERVER_STARTING,
    APEXNET_SERVER_RUNNING, APEXNET_SERVER_STOPPED
};
typedef struct apexnet_server_config {
    const char* bind_address;
    const char* account;
    const char* key_hex;
    uint16_t port, tick_rate, capacity, bandwidth_kib, packet_threads;
    uint32_t idle_timeout_ms, recovery_window_ms;
} apexnet_server_config;

enum apexnet_observation {
    APEXNET_OBSERVE_TELEMETRY = 1, APEXNET_OBSERVE_PACKETS = 2
};
enum apexnet_admin_action {
    APEXNET_ADMIN_KICK = 1, APEXNET_ADMIN_RED, APEXNET_ADMIN_BLUE,
    APEXNET_ADMIN_SPECTATE, APEXNET_ADMIN_PLAY
};

APEXNET_API uint32_t apexnet_abi_version(void);
APEXNET_API uint32_t apexnet_wire_version(void);
/* Error text belongs to the library and is local to the calling thread. */
APEXNET_API const char* apexnet_last_error(void);

/* Each client belongs to one application thread. Pump it from that thread. */
APEXNET_API apexnet_client* apexnet_client_create(const char* address, uint16_t port,
                                                  const char* account, const char* key_hex);
APEXNET_API void apexnet_client_destroy(apexnet_client* client);
APEXNET_API int apexnet_client_pump(apexnet_client* client);
APEXNET_API void apexnet_client_disconnect(apexnet_client* client);
APEXNET_API int apexnet_client_set_input(apexnet_client* client, uint8_t direction);
APEXNET_API uint32_t apexnet_client_player_id(const apexnet_client* client);
APEXNET_API uint32_t apexnet_client_snapshot_tick(const apexnet_client* client);

/* Returns the number of available entities. Writes up to capacity to out. */
APEXNET_API size_t apexnet_client_entities(const apexnet_client* client, apexnet_entity* out,
                                           size_t capacity);
APEXNET_API int apexnet_client_variable(const apexnet_client* client, uint32_t entity,
                                        uint8_t key, int32_t* value);
APEXNET_API int apexnet_client_stats(const apexnet_client* client, apexnet_stats* out);
/* Sends a reliable game RPC. Returns its request ID or zero on failure. */
APEXNET_API uint32_t apexnet_client_rpc(apexnet_client* client, uint16_t method, uint32_t entity,
                                       const uint8_t* arguments, size_t length);
/* Polls raw application messages on channels 1, 2, 4, 5, 6, and 7.
   1 consumes a message, 0 means none, -1 reports the required buffer size. */
APEXNET_API int apexnet_client_receive(apexnet_client* client, uint8_t* channel,
                                       uint8_t* data, size_t capacity, size_t* length);

/* Client callbacks run inside pump(). Register packet IDs on both endpoints. */
APEXNET_API void apexnet_client_set_callback(apexnet_client* client,
                                             apexnet_event_callback callback, void* userdata);
APEXNET_API int apexnet_client_register_packet(apexnet_client* client, uint16_t packet_type,
                                               size_t max_payload);
APEXNET_API int apexnet_client_send_packet(apexnet_client* client, uint16_t packet_type,
                                          const uint8_t* data, size_t length);

/* Server configuration is copied; port zero asks the OS for a port. */
APEXNET_API void apexnet_server_config_init(apexnet_server_config* config);
APEXNET_API apexnet_server* apexnet_server_create(const apexnet_server_config* config);
APEXNET_API void apexnet_server_destroy(apexnet_server* server);
APEXNET_API int apexnet_server_start(apexnet_server* server);
APEXNET_API void apexnet_server_stop(apexnet_server* server);
APEXNET_API int apexnet_server_state(const apexnet_server* server);
APEXNET_API uint16_t apexnet_server_port(const apexnet_server* server);
APEXNET_API void apexnet_server_set_callback(apexnet_server* server,
                                             apexnet_event_callback callback, void* userdata);
/* Dispatches up to limit background events on the calling thread; zero drains one batch. */
APEXNET_API size_t apexnet_server_poll(apexnet_server* server, size_t limit);
APEXNET_API int apexnet_server_register_packet(apexnet_server* server, uint16_t packet_type,
                                               size_t max_payload);
APEXNET_API int apexnet_server_send_packet(apexnet_server* server, uint32_t peer,
                                           uint16_t packet_type, const uint8_t* data, size_t length);
APEXNET_API void apexnet_server_observe(apexnet_server* server, unsigned flags);
APEXNET_API int apexnet_server_set_simulation(apexnet_server* server, unsigned latency_ms,
                                              unsigned jitter_ms, unsigned loss_percent);
APEXNET_API int apexnet_server_admin(apexnet_server* server, uint32_t peer, int action);

#ifdef __cplusplus
}
#endif
#endif
