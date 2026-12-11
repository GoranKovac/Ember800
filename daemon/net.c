/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS   64
#define MAX_HEADER    8192
#define MAX_MESSAGE   (1u << 20)
#define MAX_QUEUE     (4u << 20)     /* drop a client that can't keep up */
#define DROP_QUEUE    (64u << 10)    /* skip droppable messages above this */
#define MAX_PER_ADDR  8              /* connections from one address */
#define HTTP_TIMEOUT  5.0            /* s to send a request (and to flush a reply) */
#define PING_EVERY    10.0           /* s of silence before we ping */
#define DEAD_AFTER    25.0           /* s of silence: the peer is gone */

enum { ST_HTTP, ST_WS, ST_CLOSING };

struct buf { char *p; size_t len, cap; };

struct net_client {
    int fd;
    int state;
    struct buf in, out;
    char addr[64];
    double since;        /* accepted (HTTP), or became CLOSING */
    double last_rx;      /* WebSocket: last data from the peer */
    bool pinged;
};

static int g_listen = -1;
static int g_local = -1;         /* extra 127.0.0.1 listener, see net_listen */
static int g_local_state;        /* 0 not needed, 1 listening, -errno failed */
static bool g_loopback;
static struct net_client *g_clients[MAX_CLIENTS];
static const struct net_callbacks *g_cb;
static void *g_user;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---------- buffers ---------- */

static int buf_add(struct buf *b, const void *data, size_t n)
{
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n) cap *= 2;
        char *p = realloc(b->p, cap);
        if (!p) return -1;
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->len, data, n);
    b->len += n;
    return 0;
}

static void buf_drop(struct buf *b, size_t n)
{
    if (n >= b->len) { b->len = 0; return; }
    memmove(b->p, b->p + n, b->len - n);
    b->len -= n;
}

/* ---------- SHA-1 and base64 (for the WebSocket handshake) ---------- */

static uint32_t rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }

static void sha1(const uint8_t *msg, size_t len, uint8_t out[20])
{
    uint32_t h[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };
    size_t total = ((len + 8) / 64 + 1) * 64;
    uint8_t *m = calloc(1, total);
    if (!m) { memset(out, 0, 20); return; }
    memcpy(m, msg, len);
    m[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) m[total - 1 - i] = (uint8_t)(bits >> (8 * i));

    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)m[off + 4 * i] << 24 | (uint32_t)m[off + 4 * i + 1] << 16 |
                   (uint32_t)m[off + 4 * i + 2] << 8 | m[off + 4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | (~b & d);           k = 0x5a827999; }
            else if (i < 40) { f = b ^ c ^ d;                    k = 0x6ed9eba1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d);  k = 0x8f1bbcdc; }
            else             { f = b ^ c ^ d;                    k = 0xca62c1d6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    free(m);
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 4; j++) out[4 * i + j] = (uint8_t)(h[i] >> (24 - 8 * j));
}

static void base64(const uint8_t *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}

/* ---------- listening ---------- */

int net_listen(const char *addr, const struct net_callbacks *cb, void *user)
{
    char host[128] = "", port[16] = "8800";
    const char *colon = strrchr(addr, ':');
    if (addr[0] == '[') {                       /* [v6]:port */
        const char *end = strchr(addr, ']');
        if (!end) return -EINVAL;
        snprintf(host, sizeof host, "%.*s", (int)(end - addr - 1), addr + 1);
        if (end[1] == ':') snprintf(port, sizeof port, "%s", end + 2);
    } else if (colon) {
        snprintf(host, sizeof host, "%.*s", (int)(colon - addr), addr);
        snprintf(port, sizeof port, "%s", colon + 1);
    } else {
        snprintf(host, sizeof host, "%s", addr);
    }

    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE };
    struct addrinfo *res = NULL;
    int r = getaddrinfo(host[0] ? host : NULL, port, &hints, &res);
    if (r != 0) return -EADDRNOTAVAIL;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) continue;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (ai->ai_family == AF_INET6) {
            int zero = 0;     /* [::] also takes IPv4 */
            setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
        }
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 16) == 0) {
            bool any, v4lo = false;
            if (ai->ai_family == AF_INET) {
                in_addr_t a = ntohl(((struct sockaddr_in *)ai->ai_addr)->sin_addr.s_addr);
                g_loopback = v4lo = (a >> 24) == 127;
                any = a == INADDR_ANY;
            } else {
                const struct in6_addr *a = &((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr;
                g_loopback = IN6_IS_ADDR_LOOPBACK(a);
                any = IN6_IS_ADDR_UNSPECIFIED(a);   /* [::] takes IPv4 too */
            }
            /* On one particular address (a LAN card, [::1]) also take
             * 127.0.0.1:port, so this machine — the tray, a local browser —
             * always finds the service at the same place. */
            if (!v4lo && !any) {
                struct sockaddr_in lo = { .sin_family = AF_INET,
                                          .sin_port = ((struct sockaddr_in *)ai->ai_addr)->sin_port };
                if (ai->ai_family == AF_INET6) lo.sin_port = ((struct sockaddr_in6 *)ai->ai_addr)->sin6_port;
                lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                if (lfd >= 0) setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
                if (lfd >= 0 && bind(lfd, (struct sockaddr *)&lo, sizeof lo) == 0 && listen(lfd, 16) == 0) {
                    g_local = lfd;
                    g_local_state = 1;
                } else {
                    g_local_state = -errno;
                    if (lfd >= 0) close(lfd);
                }
            }
            break;
        }
        close(fd);
        fd = -1;
    }
    r = fd < 0 ? -errno : 0;
    freeaddrinfo(res);
    if (fd < 0) return r ? r : -EADDRINUSE;
    g_listen = fd;
    g_cb = cb;
    g_user = user;
    return 0;
}

bool net_listen_is_loopback(void) { return g_loopback; }
int net_listen_local(void) { return g_local_state; }

/* ---------- clients ---------- */

static void client_free(int i)
{
    struct net_client *c = g_clients[i];
    if (!c) return;
    if (c->state == ST_WS && g_cb->ws_close) g_cb->ws_close(c, g_user);
    close(c->fd);
    free(c->in.p);
    free(c->out.p);
    free(c);
    g_clients[i] = NULL;
}

static void accept_clients(int lfd)
{
    for (;;) {
        struct sockaddr_storage sa;
        socklen_t sl = sizeof sa;
        int fd = accept4(lfd, (struct sockaddr *)&sa, &sl, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        int slot = -1;
        for (int i = 0; i < MAX_CLIENTS; i++) if (!g_clients[i]) { slot = i; break; }
        struct net_client *c = slot >= 0 ? calloc(1, sizeof *c) : NULL;
        if (!c) { close(fd); continue; }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        c->fd = fd;
        c->state = ST_HTTP;
        if (getnameinfo((struct sockaddr *)&sa, sl, c->addr, sizeof c->addr, NULL, 0, NI_NUMERICHOST) != 0)
            snprintf(c->addr, sizeof c->addr, "?");
        /* one address may not take all the slots */
        int same = 0;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (g_clients[i] && strcmp(g_clients[i]->addr, c->addr) == 0) same++;
        if (same >= MAX_PER_ADDR) { close(fd); free(c); continue; }
        c->since = now_s();
        g_clients[slot] = c;
    }
}

const char *net_client_addr(struct net_client *c) { return c->addr; }

static void queue(struct net_client *c, const void *data, size_t n)
{
    if (c->out.len + n > MAX_QUEUE || buf_add(&c->out, data, n) < 0)
        c->state = ST_CLOSING, c->out.len = 0;   /* hopeless: drop it */
}

void net_http_reply(struct net_client *c, int status, const char *type, const void *body, size_t len)
{
    const char *text = status == 200 ? "OK" : status == 403 ? "Forbidden" : status == 404 ? "Not Found"
                     : status == 405 ? "Method Not Allowed" : status == 409 ? "Conflict" : "Bad Request";
    char head[512];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                     "Referrer-Policy: no-referrer\r\nConnection: close\r\n\r\n",
                     status, text, type, len);
    queue(c, head, (size_t)n);
    if (len) queue(c, body, len);
    c->state = ST_CLOSING;
    c->since = now_s();
}

static void ws_frame(struct net_client *c, int opcode, const void *data, size_t len)
{
    uint8_t h[10];
    size_t hn;
    h[0] = (uint8_t)(0x80 | opcode);
    if (len < 126) { h[1] = (uint8_t)len; hn = 2; }
    else if (len < 65536) { h[1] = 126; h[2] = (uint8_t)(len >> 8); h[3] = (uint8_t)len; hn = 4; }
    else { h[1] = 127; for (int i = 0; i < 8; i++) h[2 + i] = (uint8_t)((uint64_t)len >> (56 - 8 * i)); hn = 10; }
    queue(c, h, hn);
    if (len) queue(c, data, len);
}

void net_ws_close(struct net_client *c)
{
    if (c->state != ST_WS) return;
    static const uint8_t normal[2] = { 0x03, 0xe8 };   /* 1000 */
    ws_frame(c, 8, normal, 2);
    c->state = ST_CLOSING;     /* no ws_close callback: the owner closed it */
    c->since = now_s();
}

void net_ws_send(struct net_client *c, const char *text, size_t len)
{
    if (c->state == ST_WS) ws_frame(c, 1, text, len);
}

void net_ws_broadcast(const char *text, size_t len, struct net_client *skip, bool droppable)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct net_client *c = g_clients[i];
        if (!c || c == skip || c->state != ST_WS) continue;
        if (droppable && c->out.len > DROP_QUEUE) continue;
        ws_frame(c, 1, text, len);
    }
}

int net_ws_count(void)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) if (g_clients[i] && g_clients[i]->state == ST_WS) n++;
    return n;
}

/* ---------- HTTP request ---------- */

static char *header(char *head, const char *name)
{
    size_t nl = strlen(name);
    for (char *p = strstr(head, "\r\n"); p; p = strstr(p, "\r\n")) {
        p += 2;
        if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            return v;
        }
    }
    return NULL;
}

/* Copy a header value (up to CRLF) into dst. */
static void header_copy(char *head, const char *name, char *dst, size_t n)
{
    char *v = header(head, name);
    dst[0] = 0;
    if (!v) return;
    size_t len = strcspn(v, "\r\n");
    if (len >= n) len = n - 1;
    memcpy(dst, v, len);
    dst[len] = 0;
}

static bool contains_token(const char *list, const char *tok)
{
    size_t tl = strlen(tok);
    for (const char *p = list; *p;) {
        while (*p == ' ' || *p == ',') p++;
        size_t n = strcspn(p, ",");
        size_t m = n;
        while (m > 0 && p[m - 1] == ' ') m--;
        if (m == tl && strncasecmp(p, tok, tl) == 0) return true;
        p += n;
    }
    return false;
}

static void handle_request(struct net_client *c, char *head)
{
    char method[8] = "", target[1024] = "";
    if (sscanf(head, "%7s %1023s", method, target) != 2 || (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0)) {
        net_http_reply(c, 400, "text/plain", "bad request\n", 12);
        return;
    }
    char host[256], origin[256], upgrade[64], connection[128], key[64], version[8];
    header_copy(head, "Host", host, sizeof host);
    header_copy(head, "Origin", origin, sizeof origin);
    header_copy(head, "Upgrade", upgrade, sizeof upgrade);
    header_copy(head, "Connection", connection, sizeof connection);
    header_copy(head, "Sec-WebSocket-Key", key, sizeof key);
    header_copy(head, "Sec-WebSocket-Version", version, sizeof version);

    char *q = strchr(target, '?');
    if (q) *q++ = 0;
    struct net_request r = {
        .path = target, .query = q ? q : "", .host = host, .origin = origin,
        .post = strcmp(method, "POST") == 0,
        .websocket = strcasecmp(upgrade, "websocket") == 0 && contains_token(connection, "upgrade") && key[0],
    };

    if (!r.websocket) {
        g_cb->http(c, &r, g_user);
        return;
    }
    if (strcmp(version, "13") != 0 || !g_cb->ws_accept || !g_cb->ws_accept(c, &r, g_user)) {
        net_http_reply(c, 403, "text/plain", "forbidden\n", 10);
        return;
    }
    char cat[128];
    uint8_t digest[20];
    char accept[32];
    int n = snprintf(cat, sizeof cat, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    sha1((const uint8_t *)cat, (size_t)n, digest);
    base64(digest, 20, accept);
    char reply[256];
    n = snprintf(reply, sizeof reply,
                 "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    queue(c, reply, (size_t)n);
    c->state = ST_WS;
    c->last_rx = now_s();
    if (g_cb->ws_open) g_cb->ws_open(c, g_user);
}

/* ---------- WebSocket input ---------- */

/* Returns bytes consumed, 0 if incomplete, -1 to drop the client. */
static long ws_parse(struct net_client *c)
{
    uint8_t *p = (uint8_t *)c->in.p;
    size_t n = c->in.len;
    if (n < 2) return 0;
    const bool fin = p[0] & 0x80;
    const int op = p[0] & 0x0f;
    const bool masked = p[1] & 0x80;
    uint64_t len = p[1] & 0x7f;
    size_t pos = 2;
    if (!masked) return -1;                     /* clients must mask */
    if (len == 126) {
        if (n < 4) return 0;
        len = (uint64_t)p[2] << 8 | p[3];
        pos = 4;
    } else if (len == 127) {
        if (n < 10) return 0;
        len = 0;
        for (int i = 0; i < 8; i++) len = len << 8 | p[2 + i];
        pos = 10;
    }
    if (len > MAX_MESSAGE) return -1;
    if (n < pos + 4 + len) return 0;
    const uint8_t *mask = p + pos;
    uint8_t *data = p + pos + 4;
    for (uint64_t i = 0; i < len; i++) data[i] ^= mask[i & 3];

    if (!fin || op == 0) return -1;             /* fragmented: unsupported */
    switch (op) {
    case 1:                                     /* text */
        if (g_cb->ws_message) {
            /* NUL-terminate in place: the byte after the payload is ours
             * only if there is one; copy otherwise. */
            char *msg = malloc(len + 1);
            if (!msg) return -1;
            memcpy(msg, data, len);
            msg[len] = 0;
            g_cb->ws_message(c, msg, (size_t)len, g_user);
            free(msg);
        }
        break;
    case 8:                                     /* close */
        ws_frame(c, 8, data, len >= 2 ? 2 : 0);
        if (g_cb->ws_close) g_cb->ws_close(c, g_user);
        c->state = ST_CLOSING;
        c->since = now_s();
        break;
    case 9:                                     /* ping */
        ws_frame(c, 10, data, (size_t)len);
        break;
    default:                                    /* pong, binary: ignore */
        break;
    }
    return (long)(pos + 4 + len);
}

static void client_read(int i)
{
    struct net_client *c = g_clients[i];
    char tmp[16384];
    for (;;) {
        ssize_t r = read(c->fd, tmp, sizeof tmp);
        if (r == 0) { client_free(i); return; }
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            client_free(i);
            return;
        }
        if (c->state == ST_CLOSING) continue;   /* discard */
        c->last_rx = now_s(), c->pinged = false;
        if (buf_add(&c->in, tmp, (size_t)r) < 0) { client_free(i); return; }
        if (c->state == ST_HTTP && c->in.len > MAX_HEADER) { client_free(i); return; }
    }

    if (c->state == ST_HTTP) {
        if (buf_add(&c->in, "", 1) < 0) { client_free(i); return; }   /* NUL for strstr */
        c->in.len--;
        char *end = strstr(c->in.p, "\r\n\r\n");
        if (!end) return;
        size_t used = (size_t)(end + 4 - c->in.p);
        end[2] = 0;                             /* keep the last header's CRLF */
        handle_request(c, c->in.p);
        buf_drop(&c->in, used);
    }
    while (c->state == ST_WS && c->in.len) {
        long used = ws_parse(c);
        if (used < 0) { client_free(i); return; }
        if (used == 0) break;
        buf_drop(&c->in, (size_t)used);
    }
}

static void client_write(int i)
{
    struct net_client *c = g_clients[i];
    while (c->out.len) {
        ssize_t r = send(c->fd, c->out.p, c->out.len, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            if (errno == EINTR) continue;
            client_free(i);
            return;
        }
        buf_drop(&c->out, (size_t)r);
    }
    if (c->state == ST_CLOSING) client_free(i);
}

/* Drop connections that hang: a request that never comes, a reply nobody
 * reads, a WebSocket peer that went away without a word (phone asleep,
 * Wi-Fi gone: TCP alone may not notice for hours). */
static void housekeeping(void)
{
    const double t = now_s();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct net_client *c = g_clients[i];
        if (!c) continue;
        if (c->state != ST_WS) {
            if (t - c->since > HTTP_TIMEOUT) client_free(i);
            continue;
        }
        const double quiet = t - c->last_rx;
        if (quiet > DEAD_AFTER) client_free(i);
        else if (quiet > PING_EVERY && !c->pinged) { ws_frame(c, 9, NULL, 0); c->pinged = true; }
    }
}

void net_poll(int timeout_ms)
{
    housekeeping();
    struct pollfd pfd[MAX_CLIENTS + 2];
    int idx[MAX_CLIENTS + 2];
    int n = 0;
    if (g_listen >= 0) { pfd[n] = (struct pollfd){ .fd = g_listen, .events = POLLIN }; idx[n++] = -1; }
    if (g_local >= 0)  { pfd[n] = (struct pollfd){ .fd = g_local, .events = POLLIN }; idx[n++] = -1; }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct net_client *c = g_clients[i];
        if (!c) continue;
        if (c->state == ST_CLOSING && c->out.len == 0) { client_free(i); continue; }
        short ev = POLLIN;
        if (c->out.len) ev |= POLLOUT;
        pfd[n] = (struct pollfd){ .fd = c->fd, .events = ev };
        idx[n++] = i;
    }
    int r = poll(pfd, (nfds_t)n, timeout_ms);
    if (r <= 0) return;
    for (int k = 0; k < n; k++) {
        if (!pfd[k].revents) continue;
        if (idx[k] < 0) { accept_clients(pfd[k].fd); continue; }
        const int i = idx[k];
        if (g_clients[i] && (pfd[k].revents & (POLLIN | POLLHUP | POLLERR))) client_read(i);
        if (g_clients[i] && (pfd[k].revents & POLLOUT)) client_write(i);
    }
    /* Flush what callbacks queued during this round */
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (g_clients[i] && g_clients[i]->out.len) client_write(i);
}

void net_shutdown(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++) client_free(i);
    if (g_listen >= 0) close(g_listen);
    if (g_local >= 0) close(g_local);
    g_listen = g_local = -1;
}
