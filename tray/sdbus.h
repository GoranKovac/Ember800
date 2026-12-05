/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* The few sd-bus calls the tray uses, declared here so that building needs
 * no systemd development headers: the program links straight to
 * libsystemd.so.0, which every systemd system has (sd-bus is a stable
 * interface of it since systemd 221). Only plain functions are used, no
 * vtables, so no library structure layouts are repeated here except
 * sd_bus_error, which is part of the public ABI. */
#ifndef EMBER800_SDBUS_H
#define EMBER800_SDBUS_H

#include <stdint.h>

typedef struct sd_bus sd_bus;
typedef struct sd_bus_message sd_bus_message;
typedef struct sd_bus_slot sd_bus_slot;

typedef struct {
    const char *name;
    const char *message;
    int _need_free;
} sd_bus_error;

typedef int (*sd_bus_message_handler_t)(sd_bus_message *m, void *userdata, sd_bus_error *ret_error);

int sd_bus_open_user(sd_bus **ret);
sd_bus *sd_bus_flush_close_unref(sd_bus *bus);
int sd_bus_request_name(sd_bus *bus, const char *name, uint64_t flags);
int sd_bus_add_object(sd_bus *bus, sd_bus_slot **slot, const char *path,
                      sd_bus_message_handler_t callback, void *userdata);
int sd_bus_match_signal(sd_bus *bus, sd_bus_slot **ret, const char *sender, const char *path,
                        const char *interface, const char *member,
                        sd_bus_message_handler_t callback, void *userdata);
int sd_bus_process(sd_bus *bus, sd_bus_message **ret);
int sd_bus_wait(sd_bus *bus, uint64_t timeout_usec);
int sd_bus_call_method(sd_bus *bus, const char *destination, const char *path,
                       const char *interface, const char *member, sd_bus_error *ret_error,
                       sd_bus_message **reply, const char *types, ...);
int sd_bus_emit_signal(sd_bus *bus, const char *path, const char *interface,
                       const char *member, const char *types, ...);
int sd_bus_send(sd_bus *bus, sd_bus_message *m, uint64_t *cookie);

int sd_bus_message_new_method_return(sd_bus_message *call, sd_bus_message **m);
int sd_bus_reply_method_return(sd_bus_message *call, const char *types, ...);
int sd_bus_reply_method_errorf(sd_bus_message *call, const char *name, const char *format, ...);
int sd_bus_message_is_method_call(sd_bus_message *m, const char *interface, const char *member);
const char *sd_bus_message_get_path(sd_bus_message *m);
int sd_bus_message_append(sd_bus_message *m, const char *types, ...);
int sd_bus_message_open_container(sd_bus_message *m, char type, const char *contents);
int sd_bus_message_close_container(sd_bus_message *m);
int sd_bus_message_read(sd_bus_message *m, const char *types, ...);
int sd_bus_message_enter_container(sd_bus_message *m, char type, const char *contents);
int sd_bus_message_exit_container(sd_bus_message *m);
int sd_bus_message_skip(sd_bus_message *m, const char *types);
sd_bus_message *sd_bus_message_unref(sd_bus_message *m);
void sd_bus_error_free(sd_bus_error *e);

#endif
