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

#ifdef __cplusplus
}
#endif
#endif
