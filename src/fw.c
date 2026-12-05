/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
#include "fw.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/firewire-cdev.h>
#include <linux/firewire-constants.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MAX_BLOCK_QUADS 64      /* 256-byte blocks, as FFADO does for the FF800 */
#define TIMEOUT_MS      1000
#define MAX_RETRIES     3

/* Errors above the errno range carry an IEEE 1394 rcode. */
#define ERR_RCODE_BASE  10000

static int read_hex_file(const char *path, uint32_t *out)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    unsigned int v;
    int ok = fscanf(f, "%x", &v) == 1;
    fclose(f);
    if (!ok)
        return -1;
    *out = v;
    return 0;
}

int fw_find(uint32_t vendor, uint32_t unit_version, char *path, size_t len)
{
    glob_t g;
    int found = -1;

    if (glob("/sys/bus/firewire/devices/fw*.*", 0, NULL, &g) != 0)
        return -1;
    for (size_t i = 0; i < g.gl_pathc && found < 0; i++) {
        const char *unit = g.gl_pathv[i];
        const char *base = strrchr(unit, '/') + 1;
        char node[32], p[512];
        uint32_t v, u;

        snprintf(node, sizeof(node), "%.*s", (int)strcspn(base, "."), base);
        snprintf(p, sizeof(p), "/sys/bus/firewire/devices/%s/vendor", node);
        if (read_hex_file(p, &v) != 0)
            continue;
        snprintf(p, sizeof(p), "%s/version", unit);
        if (read_hex_file(p, &u) != 0)
            continue;
        if (v == vendor && u == unit_version) {
            snprintf(path, len, "/dev/%s", node);
            found = 0;
        }
    }
    globfree(&g);
    return found;
}

static int refresh_generation(fw_node *n)
{
    struct fw_cdev_event_bus_reset reset;
    struct fw_cdev_get_info info;

    memset(&reset, 0, sizeof(reset));
    memset(&info, 0, sizeof(info));
    info.version = 4;
    info.bus_reset = (uintptr_t)&reset;
    if (ioctl(n->fd, FW_CDEV_IOC_GET_INFO, &info) < 0)
        return -errno;
    n->generation = reset.generation;
    n->node_id = reset.node_id;
    return 0;
}

int fw_open(fw_node *n, const char *path)
{
    memset(n, 0, sizeof(*n));
    n->fd = open(path, O_RDWR | O_CLOEXEC);
    if (n->fd < 0)
        return -errno;
    int r = refresh_generation(n);
    if (r < 0) {
        close(n->fd);
        n->fd = -1;
    }
    return r;
}

void fw_close(fw_node *n)
{
    if (n->fd >= 0)
        close(n->fd);
    n->fd = -1;
}

/* One request/response. buf holds the payload for writes and receives the
 * response for reads. Returns 0, -errno, or -(ERR_RCODE_BASE + rcode). */
static int transaction(fw_node *n, int tcode, uint64_t addr, uint8_t *buf, size_t len)
{
    struct fw_cdev_send_request req;
    union {
        struct fw_cdev_event_common common;
        struct fw_cdev_event_bus_reset reset;
        struct fw_cdev_event_response resp;
        uint8_t raw[4096];
    } ev;

    memset(&req, 0, sizeof(req));
    req.tcode = tcode;
    req.length = len;
    req.offset = addr;
    req.closure = ++n->closure;
    req.data = (uintptr_t)buf;
    req.generation = n->generation;
    if (ioctl(n->fd, FW_CDEV_IOC_SEND_REQUEST, &req) < 0)
        return -errno;

    for (;;) {
        struct pollfd pfd = { .fd = n->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, TIMEOUT_MS);
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr < 0)
            return -errno;
        if (pr == 0)
            return -ETIMEDOUT;
        ssize_t r = read(n->fd, &ev, sizeof(ev));
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return -errno;
        if (ev.common.type == FW_CDEV_EVENT_BUS_RESET) {
            n->generation = ev.reset.generation;
            continue;
        }
        if (ev.common.type != FW_CDEV_EVENT_RESPONSE || ev.resp.closure != n->closure)
            continue;
        if (ev.resp.rcode != RCODE_COMPLETE)
            return -(ERR_RCODE_BASE + (int)ev.resp.rcode);
        if (tcode == TCODE_READ_QUADLET_REQUEST || tcode == TCODE_READ_BLOCK_REQUEST) {
            if (ev.resp.length < len)
                return -EIO;
            memcpy(buf, ev.resp.data, len);
        }
        return 0;
    }
}

static int request(fw_node *n, int tcode, uint64_t addr, uint8_t *buf, size_t len)
{
    int r = 0;
    for (int attempt = 0; attempt < MAX_RETRIES; attempt++) {
        r = transaction(n, tcode, addr, buf, len);
        if (r != -(ERR_RCODE_BASE + RCODE_GENERATION) &&
            r != -(ERR_RCODE_BASE + RCODE_BUSY))
            return r;
        refresh_generation(n);
    }
    return r;
}

int fw_read(fw_node *n, uint64_t addr, uint32_t *quads, size_t count)
{
    while (count > 0) {
        size_t c = count > MAX_BLOCK_QUADS ? MAX_BLOCK_QUADS : count;
        int tcode = c == 1 ? TCODE_READ_QUADLET_REQUEST : TCODE_READ_BLOCK_REQUEST;
        int r = request(n, tcode, addr, (uint8_t *)quads, 4 * c);
        if (r < 0)
            return r;
        for (size_t i = 0; i < c; i++)
            quads[i] = le32toh(quads[i]);
        quads += c;
        addr += 4 * c;
        count -= c;
    }
    return 0;
}

int fw_write(fw_node *n, uint64_t addr, const uint32_t *quads, size_t count)
{
    uint32_t buf[MAX_BLOCK_QUADS];

    while (count > 0) {
        size_t c = count > MAX_BLOCK_QUADS ? MAX_BLOCK_QUADS : count;
        int tcode = c == 1 ? TCODE_WRITE_QUADLET_REQUEST : TCODE_WRITE_BLOCK_REQUEST;
        for (size_t i = 0; i < c; i++)
            buf[i] = htole32(quads[i]);
        int r = request(n, tcode, addr, (uint8_t *)buf, 4 * c);
        if (r < 0)
            return r;
        quads += c;
        addr += 4 * c;
        count -= c;
    }
    return 0;
}

const char *fw_strerror(int err)
{
    static char buf[64];
    if (err <= -ERR_RCODE_BASE) {
        switch (-err - ERR_RCODE_BASE) {
        case RCODE_CONFLICT_ERROR: return "rcode: conflict";
        case RCODE_DATA_ERROR:     return "rcode: data error";
        case RCODE_TYPE_ERROR:     return "rcode: type error";
        case RCODE_ADDRESS_ERROR:  return "rcode: address error";
        case RCODE_SEND_ERROR:     return "rcode: send error";
        case RCODE_CANCELLED:      return "rcode: cancelled";
        case RCODE_BUSY:           return "rcode: busy";
        case RCODE_GENERATION:     return "rcode: bus generation changed";
        case RCODE_NO_ACK:         return "rcode: no ack";
        }
        snprintf(buf, sizeof(buf), "rcode 0x%x", -err - ERR_RCODE_BASE);
        return buf;
    }
    return strerror(-err);
}
