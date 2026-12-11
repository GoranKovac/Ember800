/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* Minimal HTTP + WebSocket server for ff800d: one thread, poll(),
 * no dependencies. Serves one page and one WebSocket endpoint.
 *
 * HTTP: GET only, one request per connection (Connection: close).
 * WebSocket (RFC 6455): text frames up to 1 MiB, ping/pong, close;
 * fragmented messages are not supported (browsers don't fragment
 * small messages). */
#ifndef FF800_NET_H
#define FF800_NET_H

#include <stdbool.h>
#include <stddef.h>

struct net_client;

struct net_request {
    const char *path;      /* without the query, e.g. "/" or "/ws" */
    const char *query;     /* after '?', or "" */
    const char *host;      /* Host header, or "" */
    const char *origin;    /* Origin header, or "" */
    bool websocket;        /* Upgrade: websocket with a key */
    bool post;             /* POST instead of GET; the body is not read */
};

struct net_callbacks {
    /* Plain HTTP request. Reply with net_http_reply(). */
    void (*http)(struct net_client *c, const struct net_request *r, void *user);
    /* WebSocket upgrade: return true to accept. */
    bool (*ws_accept)(struct net_client *c, const struct net_request *r, void *user);
    void (*ws_open)(struct net_client *c, void *user);
    void (*ws_message)(struct net_client *c, const char *text, size_t len, void *user);
    void (*ws_close)(struct net_client *c, void *user);
};

/* addr "127.0.0.1:8800", "0.0.0.0:8800", "[::]:8800" or ":8800" (all). */
int  net_listen(const char *addr, const struct net_callbacks *cb, void *user);
/* Run one poll round, waiting at most timeout_ms. */
void net_poll(int timeout_ms);
void net_shutdown(void);

/* True if the listening address is loopback only. */
bool net_listen_is_loopback(void);
/* Listening on one particular address, the service also takes
 * 127.0.0.1:same port: 1 = yes, 0 = not needed, -errno = that failed. */
int net_listen_local(void);

void net_http_reply(struct net_client *c, int status, const char *content_type,
                    const void *body, size_t len);

/* Send a text message to one client / to all WebSocket clients (except
 * `skip`, may be NULL). Clients whose send queue is already long are
 * skipped when `droppable` (meters): a slow phone must not pile up. */
void net_ws_send(struct net_client *c, const char *text, size_t len);
void net_ws_broadcast(const char *text, size_t len, struct net_client *skip, bool droppable);
int  net_ws_count(void);
/* Close a WebSocket from our side (no ws_close callback follows). */
void net_ws_close(struct net_client *c);

/* Remote address of a client, for logging. */
const char *net_client_addr(struct net_client *c);

#endif
