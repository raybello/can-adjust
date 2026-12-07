#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WS_MAX_CONN 4

typedef struct ws_server ws_server_t;

typedef struct {
    void *ctx;
    /* returns per-connection user pointer (NULL rejects) */
    void *(*on_open)(void *ctx, void *conn_handle);
    void (*on_message)(void *ctx, void *user, const uint8_t *d, size_t n);
    void (*on_close)(void *ctx, void *user);
} ws_callbacks_t;

ws_server_t *ws_server_start(uint16_t port, const char *path, const ws_callbacks_t *cb);
void ws_server_poll(ws_server_t *s, int timeout_ms);
int ws_send(ws_server_t *s, void *conn_handle, const uint8_t *d, size_t n);
void ws_server_stop(ws_server_t *s);
