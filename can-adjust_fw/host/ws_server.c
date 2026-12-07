/*
 * Minimal RFC 6455 WebSocket server (POSIX sockets, poll-driven, single thread).
 * Binary messages only; each message is one protocol record. Used by the host
 * simulator; the device uses esp_http_server's WebSocket support instead.
 */
#include "ws_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ca/common.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha1.h"

#define TAG "ws"
#define RXCAP (256 * 1024)

typedef struct {
    int fd;
    bool upgraded;
    uint8_t *rx;
    size_t rx_len;
    uint8_t *msg;
    size_t msg_len;
    void *user;
} conn_t;

struct ws_server {
    int lfd;
    conn_t c[WS_MAX_CONN];
    ws_callbacks_t cb;
    char path[32];
};

static void set_nb(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }

ws_server_t *ws_server_start(uint16_t port, const char *path, const ws_callbacks_t *cb) {
    ws_server_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->cb = *cb;
    snprintf(s->path, sizeof s->path, "%s", path);
    for (int i = 0; i < WS_MAX_CONN; i++) s->c[i].fd = -1;
    s->lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s->lfd, (struct sockaddr *)&a, sizeof a) || listen(s->lfd, 4)) {
        CA_LOGE(TAG, "cannot listen on port %u: %s", port, strerror(errno));
        close(s->lfd);
        free(s);
        return NULL;
    }
    set_nb(s->lfd);
    CA_LOGI(TAG, "listening on ws://0.0.0.0:%u%s", port, s->path);
    return s;
}

static void conn_close(ws_server_t *s, conn_t *c) {
    if (c->fd < 0) return;
    if (c->upgraded && s->cb.on_close) s->cb.on_close(s->cb.ctx, c->user);
    close(c->fd);
    free(c->rx);
    free(c->msg);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

static int write_all(int fd, const uint8_t *d, size_t n) {
    while (n) {
#ifdef MSG_NOSIGNAL
        ssize_t w = send(fd, d, n, MSG_NOSIGNAL);
#else
        ssize_t w = send(fd, d, n, 0);
#endif
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd p = {fd, POLLOUT, 0};
                if (poll(&p, 1, 200) <= 0) return -1;
                continue;
            }
            return -1;
        }
        d += w;
        n -= (size_t)w;
    }
    return 0;
}

static int send_frame(int fd, uint8_t opcode, const uint8_t *d, size_t n) {
    uint8_t h[10];
    size_t hl;
    h[0] = (uint8_t)(0x80 | opcode);
    if (n < 126) {
        h[1] = (uint8_t)n;
        hl = 2;
    } else if (n < 65536) {
        h[1] = 126;
        h[2] = (uint8_t)(n >> 8);
        h[3] = (uint8_t)n;
        hl = 4;
    } else {
        h[1] = 127;
        for (int i = 0; i < 8; i++) h[2 + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i));
        hl = 10;
    }
    if (write_all(fd, h, hl)) return -1;
    return write_all(fd, d, n);
}

int ws_send(ws_server_t *s, void *conn_handle, const uint8_t *d, size_t n) {
    (void)s;
    conn_t *c = conn_handle;
    if (!c || c->fd < 0) return -1;
    return send_frame(c->fd, 0x2, d, n);
}

static void handshake(ws_server_t *s, conn_t *c) {
    c->rx[c->rx_len] = 0;
    char *end = strstr((char *)c->rx, "\r\n\r\n");
    if (!end) return;
    char *key = strcasestr((char *)c->rx, "Sec-WebSocket-Key:");
    char path[64] = {0};
    sscanf((char *)c->rx, "GET %63s", path);
    if (!key || strncmp(path, s->path, strlen(s->path))) {
        const char *r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
        write_all(c->fd, (const uint8_t *)r, strlen(r));
        conn_close(s, c);
        return;
    }
    key += strlen("Sec-WebSocket-Key:");
    while (*key == ' ') key++;
    char k[128] = {0};
    size_t kl = strcspn(key, "\r\n");
    if (kl > 60) kl = 60;
    memcpy(k, key, kl);
    strcat(k, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    uint8_t sha[20];
    mbedtls_sha1((const uint8_t *)k, strlen(k), sha);
    uint8_t b64[64];
    size_t olen = 0;
    mbedtls_base64_encode(b64, sizeof b64, &olen, sha, 20);
    char resp[256];
    int n = snprintf(resp, sizeof resp,
                     "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %.*s\r\n\r\n",
                     (int)olen, b64);
    write_all(c->fd, (const uint8_t *)resp, (size_t)n);
    size_t consumed = (size_t)(end + 4 - (char *)c->rx);
    memmove(c->rx, c->rx + consumed, c->rx_len - consumed);
    c->rx_len -= consumed;
    c->upgraded = true;
    if (s->cb.on_open) c->user = s->cb.on_open(s->cb.ctx, c);
    if (!c->user) conn_close(s, c);
}

static void parse_frames(ws_server_t *s, conn_t *c) {
    for (;;) {
        if (c->rx_len < 2) return;
        uint8_t *p = c->rx;
        bool fin = p[0] & 0x80;
        uint8_t op = p[0] & 0x0F;
        bool masked = p[1] & 0x80;
        uint64_t len = p[1] & 0x7F;
        size_t h = 2;
        if (len == 126) {
            if (c->rx_len < 4) return;
            len = ((uint64_t)p[2] << 8) | p[3];
            h = 4;
        } else if (len == 127) {
            if (c->rx_len < 10) return;
            len = 0;
            for (int i = 0; i < 8; i++) len = (len << 8) | p[2 + i];
            h = 10;
        }
        if (!masked || len > RXCAP - 16) {
            conn_close(s, c);
            return;
        }
        if (c->rx_len < h + 4 + len) return;
        uint8_t *mask = p + h, *data = p + h + 4;
        for (uint64_t i = 0; i < len; i++) data[i] ^= mask[i & 3];
        if (op == 0x8) {
            send_frame(c->fd, 0x8, NULL, 0);
            conn_close(s, c);
            return;
        } else if (op == 0x9) {
            send_frame(c->fd, 0xA, data, (size_t)len);
        } else if (op == 0x1 || op == 0x2 || op == 0x0) {
            if (c->msg_len + len > RXCAP) {
                conn_close(s, c);
                return;
            }
            memcpy(c->msg + c->msg_len, data, (size_t)len);
            c->msg_len += (size_t)len;
            if (fin) {
                if (s->cb.on_message) s->cb.on_message(s->cb.ctx, c->user, c->msg, c->msg_len);
                if (c->fd < 0) return;
                c->msg_len = 0;
            }
        }
        size_t used = h + 4 + (size_t)len;
        memmove(c->rx, c->rx + used, c->rx_len - used);
        c->rx_len -= used;
    }
}

void ws_server_poll(ws_server_t *s, int timeout_ms) {
    struct pollfd p[WS_MAX_CONN + 1];
    int map[WS_MAX_CONN + 1], n = 0;
    p[n].fd = s->lfd;
    p[n].events = POLLIN;
    map[n++] = -1;
    for (int i = 0; i < WS_MAX_CONN; i++) {
        if (s->c[i].fd < 0) continue;
        p[n].fd = s->c[i].fd;
        p[n].events = POLLIN;
        map[n++] = i;
    }
    if (poll(p, (nfds_t)n, timeout_ms) <= 0) return;
    for (int k = 0; k < n; k++) {
        if (!p[k].revents) continue;
        if (map[k] < 0) {
            int fd = accept(s->lfd, NULL, NULL);
            if (fd < 0) continue;
            int slot = -1;
            for (int i = 0; i < WS_MAX_CONN; i++)
                if (s->c[i].fd < 0) slot = i;
            if (slot < 0) {
                close(fd);
                continue;
            }
            set_nb(fd);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
            conn_t *c = &s->c[slot];
            memset(c, 0, sizeof *c);
            c->fd = fd;
            c->rx = malloc(RXCAP + 1);
            c->msg = malloc(RXCAP);
            continue;
        }
        conn_t *c = &s->c[map[k]];
        if (c->fd < 0) continue;
        ssize_t r = recv(c->fd, c->rx + c->rx_len, RXCAP - c->rx_len, 0);
        if (r <= 0) {
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            conn_close(s, c);
            continue;
        }
        c->rx_len += (size_t)r;
        if (!c->upgraded) handshake(s, c);
        if (c->fd >= 0 && c->upgraded) parse_frames(s, c);
    }
}

void ws_server_stop(ws_server_t *s) {
    if (!s) return;
    for (int i = 0; i < WS_MAX_CONN; i++) conn_close(s, &s->c[i]);
    close(s->lfd);
    free(s);
}
