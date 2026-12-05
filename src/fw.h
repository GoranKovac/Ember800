/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* Asynchronous FireWire transactions via Linux firewire-cdev (/dev/fwN).
 * Quadlets are passed as host-order integers and sent little-endian,
 * which is what RME Fireface devices expect. */
#ifndef FW_H
#define FW_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int fd;
    uint32_t generation;
    uint32_t node_id;
    uint32_t closure;
} fw_node;

/* Find /dev/fwN of a node having a unit with the given vendor/unit version.
 * Returns 0 on success, -1 if not found. */
int fw_find(uint32_t vendor, uint32_t unit_version, char *path, size_t len);

/* All functions below return 0 on success or a negative errno-style code. */
int  fw_open(fw_node *n, const char *path);
void fw_close(fw_node *n);
int  fw_read(fw_node *n, uint64_t addr, uint32_t *quads, size_t count);
int  fw_write(fw_node *n, uint64_t addr, const uint32_t *quads, size_t count);

static inline int fw_write1(fw_node *n, uint64_t addr, uint32_t v)
{
    return fw_write(n, addr, &v, 1);
}

const char *fw_strerror(int err);

#ifdef __cplusplus
}
#endif

#endif
