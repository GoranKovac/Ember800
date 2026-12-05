/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* ember800-tray: a tray icon for the Ember800 service.
 *
 * Shows whether the service runs and the Fireface is connected, opens the
 * mixer page on click, and has a small menu (open, restart the service,
 * quit). Speaks the StatusNotifierItem protocol (KDE, Waybar on Hyprland
 * and others, GNOME with the AppIndicator extension) and its menu protocol
 * com.canonical.dbusmenu, over sd-bus (see sdbus.h).
 *
 * The state comes from GET http://127.0.0.1:PORT/status of ember800d every
 * two seconds: the service always answers on 127.0.0.1 (net_listen). The
 * port, mode and token are read from the service's own files in
 * ~/.config/ember800, so the tray follows "ember800-setup --lan" and
 * "--local" by itself. */
#include "sdbus.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define ITEM_PATH   "/StatusNotifierItem"
#define MENU_PATH   "/MenuBar"
#define SNI_IFACE   "org.kde.StatusNotifierItem"
#define MENU_IFACE  "com.canonical.dbusmenu"
#define WATCHER     "org.kde.StatusNotifierWatcher"
#define ONE_NAME    "io.github.Ilya_audio.Ember800.Tray"   /* one tray per user */
#define POLL_MS     2000

/* ---------- state ---------- */

enum { ST_OFF, ST_WARN, ST_OK };

static int state = -1;              /* -1: not polled yet */
static char status_text[200];       /* tooltip and the first menu line */
static unsigned menu_rev = 1;
static char item_name[64];
static int port = 8800;
static bool lan;
static char token[80];
static char icon_dir[1024];
static volatile sig_atomic_t quit;

static const char *icon_name(void)
{
    return state == ST_OK ? "ember800-tray-ok" : state == ST_WARN ? "ember800-tray-warn" : "ember800-tray-off";
}

/* ---------- the service's files ---------- */

static void config_dir(char *out, size_t len)
{
    const char *x = getenv("XDG_CONFIG_HOME");
    if (x && *x) snprintf(out, len, "%s/ember800", x);
    else snprintf(out, len, "%s/.config/ember800", getenv("HOME") ? getenv("HOME") : ".");
}

/* Port and mode from "-l ADDR:PORT" as ember800d reads it ([v6]:port,
 * host:port or host). Off loopback the service wants the token. */
static void parse_listen(const char *addr)
{
    char h[128] = "";
    const char *colon = strrchr(addr, ':');
    if (addr[0] == '[') {
        const char *end = strchr(addr, ']');
        if (!end) return;
        snprintf(h, sizeof h, "%.*s", (int)(end - addr - 1), addr + 1);
        if (end[1] == ':') port = atoi(end + 2);
    } else if (colon) {
        snprintf(h, sizeof h, "%.*s", (int)(colon - addr), addr);
        port = atoi(colon + 1);
    } else {
        snprintf(h, sizeof h, "%s", addr);
    }
    if (port <= 0 || port > 65535) port = 8800;
    lan = !(!strncmp(h, "127.", 4) || !strcmp(h, "localhost") || !strcmp(h, "::1"));
}

/* Port and mode from ember800d.env ("EMBER800D_ARGS=-l ADDR:PORT"), the
 * token from the token file (needed only in network mode). */
static void read_config(int port_override)
{
    char dir[900], path[1024], line[512];
    config_dir(dir, sizeof dir);
    lan = false;
    port = 8800;
    snprintf(path, sizeof path, "%s/ember800d.env", dir);
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *l = strstr(line, "-l");
            if (!l) continue;
            l += 2;
            while (*l == ' ') l++;
            l[strcspn(l, " \t\r\n\"'")] = 0;
            parse_listen(l);
        }
        fclose(f);
    }
    if (port_override) port = port_override;
    token[0] = 0;
    if (lan) {
        snprintf(path, sizeof path, "%s/token", dir);
        f = fopen(path, "r");
        if (f) {
            if (fgets(token, sizeof token, f)) token[strcspn(token, "\r\n \t")] = 0;
            fclose(f);
        }
    }
}

/* ---------- polling the service ---------- */

/* GET /status into buf; returns the body or NULL when the service doesn't answer */
static char *http_status(char *buf, size_t len)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;
    struct timeval tv = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return NULL; }

    char req[256];
    int n = snprintf(req, sizeof req, "GET /status%s%s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n",
                     token[0] ? "?token=" : "", token, port);
    if (write(fd, req, (size_t)n) != n) { close(fd); return NULL; }
    size_t got = 0;
    ssize_t r;
    while (got + 1 < len && (r = read(fd, buf + got, len - 1 - got)) > 0) got += (size_t)r;
    close(fd);
    buf[got] = 0;
    if (strncmp(buf, "HTTP/1.1 200", 12) != 0) return NULL;
    char *body = strstr(buf, "\r\n\r\n");
    return body ? body + 4 : NULL;
}

static long json_num(const char *j, const char *key)
{
    char k[40];
    snprintf(k, sizeof k, "\"%s\":", key);
    const char *p = strstr(j, k);
    return p ? strtol(p + strlen(k), NULL, 10) : -1;
}

static void json_str(const char *j, const char *key, char *out, size_t len)
{
    char k[40];
    snprintf(k, sizeof k, "\"%s\":\"", key);
    out[0] = 0;
    const char *p = strstr(j, k);
    if (!p) return;
    p += strlen(k);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < len) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = 0;
}

static void fmt_rate(long hz, char *out, size_t len)
{
    if (hz % 1000) snprintf(out, len, "%.1f kHz", hz / 1000.0);
    else snprintf(out, len, "%ld kHz", hz / 1000);
}

/* Polls once; returns true when the state or its text changed */
static bool poll_service(int port_override)
{
    char buf[2048], text[200];
    int st;
    read_config(port_override);
    const char *j = http_status(buf, sizeof buf);
    if (!j) {
        st = ST_OFF;
        snprintf(text, sizeof text, "Service not running");
    } else if (strstr(j, "\"connected\":true")) {
        char rate[24] = "";
        long hz = json_num(j, "clock_rate");
        if (hz <= 0) hz = json_num(j, "rate");
        if (hz > 0) fmt_rate(hz, rate, sizeof rate);
        st = ST_OK;
        snprintf(text, sizeof text, "Fireface connected%s%s%s", rate[0] ? " · " : "", rate,
                 json_num(j, "master") == 1 ? " · master" : json_num(j, "master") == 0 ? " · autosync" : "");
    } else {
        char err[160];
        json_str(j, "error", err, sizeof err);
        st = ST_WARN;
        snprintf(text, sizeof text, "%s", err[0] ? err : "Fireface not available");
    }
    bool changed = st != state || strcmp(text, status_text) != 0;
    state = st;
    snprintf(status_text, sizeof status_text, "%s", text);
    return changed;
}

/* ---------- actions ---------- */

static void spawn(char *const argv[])
{
    pid_t p = fork();
    if (p != 0) return;
    setsid();
    int null = open("/dev/null", O_RDWR);
    if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); }
    execvp(argv[0], argv);
    _exit(127);
}

static void open_page(void)
{
    char url[256];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/%s%s", port, token[0] ? "?token=" : "", token);
    char *argv[] = { "xdg-open", url, NULL };
    spawn(argv);
}

static void restart_service(void)
{
    char *argv[] = { "systemctl", "--user", "restart", "ember800d", NULL };
    spawn(argv);
}

/* ---------- menu (com.canonical.dbusmenu) ---------- */

enum { M_STATUS = 1, M_SEP1, M_OPEN, M_RESTART, M_SEP2, M_QUIT, M_LAST = M_QUIT };

static int prop_s(sd_bus_message *m, const char *key, const char *v)
{
    int r;
    if ((r = sd_bus_message_open_container(m, 'e', "sv")) < 0 ||
        (r = sd_bus_message_append(m, "s", key)) < 0 ||
        (r = sd_bus_message_open_container(m, 'v', "s")) < 0 ||
        (r = sd_bus_message_append(m, "s", v)) < 0 ||
        (r = sd_bus_message_close_container(m)) < 0)
        return r;
    return sd_bus_message_close_container(m);
}

static int prop_b(sd_bus_message *m, const char *key, int v)
{
    int r;
    if ((r = sd_bus_message_open_container(m, 'e', "sv")) < 0 ||
        (r = sd_bus_message_append(m, "s", key)) < 0 ||
        (r = sd_bus_message_open_container(m, 'v', "b")) < 0 ||
        (r = sd_bus_message_append(m, "b", v)) < 0 ||
        (r = sd_bus_message_close_container(m)) < 0)
        return r;
    return sd_bus_message_close_container(m);
}

/* the a{sv} of one menu item */
static int item_props(sd_bus_message *m, int id)
{
    int r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r < 0) return r;
    switch (id) {
    case 0:         r = prop_s(m, "children-display", "submenu"); break;
    case M_STATUS:  if ((r = prop_s(m, "label", status_text)) >= 0) r = prop_b(m, "enabled", 0); break;
    case M_SEP1:
    case M_SEP2:    r = prop_s(m, "type", "separator"); break;
    case M_OPEN:    r = prop_s(m, "label", "Open mixer"); break;
    case M_RESTART: r = prop_s(m, "label", "Restart service"); break;
    case M_QUIT:    r = prop_s(m, "label", "Quit tray icon"); break;
    }
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

/* (ia{sv}av): an item and, for the root, its children */
static int item_layout(sd_bus_message *m, int id)
{
    int r;
    if ((r = sd_bus_message_open_container(m, 'r', "ia{sv}av")) < 0 ||
        (r = sd_bus_message_append(m, "i", id)) < 0 ||
        (r = item_props(m, id)) < 0 ||
        (r = sd_bus_message_open_container(m, 'a', "v")) < 0)
        return r;
    if (id == 0)
        for (int c = 1; c <= M_LAST; c++) {
            if ((r = sd_bus_message_open_container(m, 'v', "(ia{sv}av)")) < 0 ||
                (r = item_layout(m, c)) < 0 ||
                (r = sd_bus_message_close_container(m)) < 0)
                return r;
        }
    if ((r = sd_bus_message_close_container(m)) < 0) return r;
    return sd_bus_message_close_container(m);
}

static void menu_clicked(int id)
{
    if (id == M_OPEN) open_page();
    else if (id == M_RESTART) restart_service();
    else if (id == M_QUIT) quit = 1;
}

/* ---------- D-Bus properties and introspection ---------- */

static int append_variant_s(sd_bus_message *m, const char *v)
{
    int r;
    if ((r = sd_bus_message_open_container(m, 'v', "s")) < 0 || (r = sd_bus_message_append(m, "s", v)) < 0) return r;
    return sd_bus_message_close_container(m);
}

/* One property value as a variant; returns 0 when the name is unknown */
static int item_prop(sd_bus_message *m, const char *name)
{
    int r = 1;
    if (!strcmp(name, "Category"))               r = append_variant_s(m, "Hardware");
    else if (!strcmp(name, "Id"))                r = append_variant_s(m, "ember800");
    else if (!strcmp(name, "Title"))             r = append_variant_s(m, "Ember800");
    else if (!strcmp(name, "Status"))            r = append_variant_s(m, "Active");   /* the dot shows the state: NeedsAttention blinks in KDE */
    else if (!strcmp(name, "IconName"))          r = append_variant_s(m, icon_name());
    else if (!strcmp(name, "AttentionIconName")) r = append_variant_s(m, "ember800-tray-warn");
    else if (!strcmp(name, "OverlayIconName"))   r = append_variant_s(m, "");
    else if (!strcmp(name, "IconThemePath"))     r = append_variant_s(m, icon_dir);
    else if (!strcmp(name, "Menu")) {
        if ((r = sd_bus_message_open_container(m, 'v', "o")) >= 0 && (r = sd_bus_message_append(m, "o", MENU_PATH)) >= 0)
            r = sd_bus_message_close_container(m);
    } else if (!strcmp(name, "ItemIsMenu")) {
        if ((r = sd_bus_message_open_container(m, 'v', "b")) >= 0 && (r = sd_bus_message_append(m, "b", 0)) >= 0)
            r = sd_bus_message_close_container(m);
    } else if (!strcmp(name, "WindowId")) {
        if ((r = sd_bus_message_open_container(m, 'v', "i")) >= 0 && (r = sd_bus_message_append(m, "i", 0)) >= 0)
            r = sd_bus_message_close_container(m);
    } else if (!strcmp(name, "ToolTip")) {
        if ((r = sd_bus_message_open_container(m, 'v', "(sa(iiay)ss)")) >= 0 &&
            (r = sd_bus_message_open_container(m, 'r', "sa(iiay)ss")) >= 0 &&
            (r = sd_bus_message_append(m, "s", icon_name())) >= 0 &&
            (r = sd_bus_message_open_container(m, 'a', "(iiay)")) >= 0 &&
            (r = sd_bus_message_close_container(m)) >= 0 &&
            (r = sd_bus_message_append(m, "ss", "Ember800", status_text)) >= 0 &&
            (r = sd_bus_message_close_container(m)) >= 0)
            r = sd_bus_message_close_container(m);
    } else return 0;
    return r < 0 ? r : 1;
}

static int menu_prop(sd_bus_message *m, const char *name)
{
    int r = 1;
    if (!strcmp(name, "Version")) {
        if ((r = sd_bus_message_open_container(m, 'v', "u")) >= 0 && (r = sd_bus_message_append(m, "u", 3u)) >= 0)
            r = sd_bus_message_close_container(m);
    } else if (!strcmp(name, "TextDirection")) r = append_variant_s(m, "ltr");
    else if (!strcmp(name, "Status"))          r = append_variant_s(m, "normal");
    else if (!strcmp(name, "IconThemePath")) {
        if ((r = sd_bus_message_open_container(m, 'v', "as")) >= 0 &&
            (r = sd_bus_message_append(m, "as", 1, icon_dir)) >= 0)
            r = sd_bus_message_close_container(m);
    } else return 0;
    return r < 0 ? r : 1;
}

static const char *const item_props_all[] = {
    "Category", "Id", "Title", "Status", "WindowId", "IconName", "IconThemePath", "OverlayIconName",
    "AttentionIconName", "ToolTip", "ItemIsMenu", "Menu", NULL };
static const char *const menu_props_all[] = { "Version", "TextDirection", "Status", "IconThemePath", NULL };

static const char item_xml[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node><interface name=\"" SNI_IFACE "\">"
    "<property name=\"Category\" type=\"s\" access=\"read\"/><property name=\"Id\" type=\"s\" access=\"read\"/>"
    "<property name=\"Title\" type=\"s\" access=\"read\"/><property name=\"Status\" type=\"s\" access=\"read\"/>"
    "<property name=\"WindowId\" type=\"i\" access=\"read\"/><property name=\"IconName\" type=\"s\" access=\"read\"/>"
    "<property name=\"IconThemePath\" type=\"s\" access=\"read\"/><property name=\"OverlayIconName\" type=\"s\" access=\"read\"/>"
    "<property name=\"AttentionIconName\" type=\"s\" access=\"read\"/>"
    "<property name=\"ToolTip\" type=\"(sa(iiay)ss)\" access=\"read\"/>"
    "<property name=\"ItemIsMenu\" type=\"b\" access=\"read\"/><property name=\"Menu\" type=\"o\" access=\"read\"/>"
    "<method name=\"Activate\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/></method>"
    "<method name=\"SecondaryActivate\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/></method>"
    "<method name=\"ContextMenu\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/></method>"
    "<method name=\"Scroll\"><arg type=\"i\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/></method>"
    "<signal name=\"NewIcon\"/><signal name=\"NewToolTip\"/><signal name=\"NewTitle\"/>"
    "<signal name=\"NewStatus\"><arg type=\"s\"/></signal>"
    "</interface></node>\n";

static const char menu_xml[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node><interface name=\"" MENU_IFACE "\">"
    "<property name=\"Version\" type=\"u\" access=\"read\"/><property name=\"TextDirection\" type=\"s\" access=\"read\"/>"
    "<property name=\"Status\" type=\"s\" access=\"read\"/><property name=\"IconThemePath\" type=\"as\" access=\"read\"/>"
    "<method name=\"GetLayout\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/>"
    "<arg type=\"as\" direction=\"in\"/><arg type=\"u\" direction=\"out\"/><arg type=\"(ia{sv}av)\" direction=\"out\"/></method>"
    "<method name=\"GetGroupProperties\"><arg type=\"ai\" direction=\"in\"/><arg type=\"as\" direction=\"in\"/>"
    "<arg type=\"a(ia{sv})\" direction=\"out\"/></method>"
    "<method name=\"GetProperty\"><arg type=\"i\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"v\" direction=\"out\"/></method>"
    "<method name=\"Event\"><arg type=\"i\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"v\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/></method>"
    "<method name=\"EventGroup\"><arg type=\"a(isvu)\" direction=\"in\"/><arg type=\"ai\" direction=\"out\"/></method>"
    "<method name=\"AboutToShow\"><arg type=\"i\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>"
    "<method name=\"AboutToShowGroup\"><arg type=\"ai\" direction=\"in\"/><arg type=\"ai\" direction=\"out\"/>"
    "<arg type=\"ai\" direction=\"out\"/></method>"
    "<signal name=\"LayoutUpdated\"><arg type=\"u\"/><arg type=\"i\"/></signal>"
    "<signal name=\"ItemsPropertiesUpdated\"><arg type=\"a(ia{sv})\"/><arg type=\"a(ias)\"/></signal>"
    "</interface></node>\n";

/* Properties.Get / GetAll / Introspect, shared by both objects */
static int std_interfaces(sd_bus_message *m, const char *iface, int (*prop)(sd_bus_message *, const char *),
                          const char *const *all, const char *xml)
{
    sd_bus_message *reply = NULL;
    const char *ifc, *name;
    int r;

    if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Introspectable", "Introspect"))
        return sd_bus_reply_method_return(m, "s", xml);

    if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get")) {
        if ((r = sd_bus_message_read(m, "ss", &ifc, &name)) < 0) return r;
        if (strcmp(ifc, iface) != 0)
            return sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.UnknownInterface", "no %s", ifc);
        if ((r = sd_bus_message_new_method_return(m, &reply)) < 0) return r;
        r = prop(reply, name);
        if (r == 0) {
            sd_bus_message_unref(reply);
            return sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.UnknownProperty", "no %s", name);
        }
        if (r > 0) r = sd_bus_send(NULL, reply, NULL);
        sd_bus_message_unref(reply);
        return r < 0 ? r : 1;
    }

    if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "GetAll")) {
        if ((r = sd_bus_message_read(m, "s", &ifc)) < 0) return r;
        if ((r = sd_bus_message_new_method_return(m, &reply)) < 0) return r;
        r = sd_bus_message_open_container(reply, 'a', "{sv}");
        if (strcmp(ifc, iface) == 0)
            for (int i = 0; all[i] && r >= 0; i++) {
                if ((r = sd_bus_message_open_container(reply, 'e', "sv")) < 0 ||
                    (r = sd_bus_message_append(reply, "s", all[i])) < 0 ||
                    (r = prop(reply, all[i])) < 0)
                    break;
                r = sd_bus_message_close_container(reply);
            }
        if (r >= 0) r = sd_bus_message_close_container(reply);
        if (r >= 0) r = sd_bus_send(NULL, reply, NULL);
        sd_bus_message_unref(reply);
        return r < 0 ? r : 1;
    }

    if (sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Set"))
        return sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.PropertyReadOnly", "read-only");
    return 0;
}

/* ---------- object handlers ---------- */

static int on_item(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
    (void)userdata; (void)err;
    int r = std_interfaces(m, SNI_IFACE, item_prop, item_props_all, item_xml);
    if (r != 0) return r;
    if (sd_bus_message_is_method_call(m, SNI_IFACE, "Activate") ||
        sd_bus_message_is_method_call(m, SNI_IFACE, "SecondaryActivate")) {
        open_page();
        return sd_bus_reply_method_return(m, "");
    }
    if (sd_bus_message_is_method_call(m, SNI_IFACE, "ContextMenu") ||
        sd_bus_message_is_method_call(m, SNI_IFACE, "Scroll"))
        return sd_bus_reply_method_return(m, "");
    return 0;
}

static int on_menu(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
    (void)userdata; (void)err;
    sd_bus_message *reply = NULL;
    int r = std_interfaces(m, MENU_IFACE, menu_prop, menu_props_all, menu_xml);
    if (r != 0) return r;

    if (sd_bus_message_is_method_call(m, MENU_IFACE, "GetLayout")) {
        int parent, depth;
        if ((r = sd_bus_message_read(m, "ii", &parent, &depth)) < 0) return r;
        if (parent < 0 || parent > M_LAST)
            return sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.InvalidArgs", "no item %d", parent);
        if ((r = sd_bus_message_new_method_return(m, &reply)) < 0) return r;
        if ((r = sd_bus_message_append(reply, "u", menu_rev)) >= 0 && (r = item_layout(reply, parent)) >= 0)
            r = sd_bus_send(NULL, reply, NULL);
        sd_bus_message_unref(reply);
        return r < 0 ? r : 1;
    }
    if (sd_bus_message_is_method_call(m, MENU_IFACE, "GetGroupProperties")) {
        int ids[M_LAST + 1], n = 0, id;
        if ((r = sd_bus_message_enter_container(m, 'a', "i")) < 0) return r;
        while ((r = sd_bus_message_read(m, "i", &id)) > 0)
            if (id >= 0 && id <= M_LAST && n <= M_LAST) ids[n++] = id;
        if (r < 0 || (r = sd_bus_message_exit_container(m)) < 0) return r;
        if (n == 0)
            for (id = 0; id <= M_LAST; id++) ids[n++] = id;
        if ((r = sd_bus_message_new_method_return(m, &reply)) < 0) return r;
        r = sd_bus_message_open_container(reply, 'a', "(ia{sv})");
        for (int i = 0; i < n && r >= 0; i++) {
            if ((r = sd_bus_message_open_container(reply, 'r', "ia{sv}")) < 0 ||
                (r = sd_bus_message_append(reply, "i", ids[i])) < 0 ||
                (r = item_props(reply, ids[i])) < 0)
                break;
            r = sd_bus_message_close_container(reply);
        }
        if (r >= 0) r = sd_bus_message_close_container(reply);
        if (r >= 0) r = sd_bus_send(NULL, reply, NULL);
        sd_bus_message_unref(reply);
        return r < 0 ? r : 1;
    }
    if (sd_bus_message_is_method_call(m, MENU_IFACE, "GetProperty")) {
        int id;
        const char *name;
        if ((r = sd_bus_message_read(m, "is", &id, &name)) < 0) return r;
        if (id == M_STATUS && !strcmp(name, "label")) return sd_bus_reply_method_return(m, "v", "s", status_text);
        return sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.InvalidArgs", "no property %s", name);
    }
    if (sd_bus_message_is_method_call(m, MENU_IFACE, "Event")) {
        int id;
        const char *ev;
        if ((r = sd_bus_message_read(m, "is", &id, &ev)) < 0) return r;
        if (!strcmp(ev, "clicked")) menu_clicked(id);
        return sd_bus_reply_method_return(m, "");
    }
    if (sd_bus_message_is_method_call(m, MENU_IFACE, "EventGroup")) {
        int id;
        const char *ev;
        if ((r = sd_bus_message_enter_container(m, 'a', "(isvu)")) < 0) return r;
        while ((r = sd_bus_message_enter_container(m, 'r', "isvu")) > 0) {
            if ((r = sd_bus_message_read(m, "is", &id, &ev)) < 0 || (r = sd_bus_message_skip(m, "vu")) < 0 ||
                (r = sd_bus_message_exit_container(m)) < 0)
                return r;
            if (!strcmp(ev, "clicked")) menu_clicked(id);
        }
        if (r < 0 || (r = sd_bus_message_exit_container(m)) < 0) return r;
        return sd_bus_reply_method_return(m, "ai", 0);
    }
    if (sd_bus_message_is_method_call(m, MENU_IFACE, "AboutToShow"))
        return sd_bus_reply_method_return(m, "b", 0);
    if (sd_bus_message_is_method_call(m, MENU_IFACE, "AboutToShowGroup"))
        return sd_bus_reply_method_return(m, "aiai", 0, 0);
    return 0;
}

/* ---------- the watcher (the panel that shows tray icons) ---------- */

static bool registered_once, warned_no_host;

static void register_item(sd_bus *bus)
{
    sd_bus_error e = { 0 };
    int r = sd_bus_call_method(bus, WATCHER, "/StatusNotifierWatcher", WATCHER,
                               "RegisterStatusNotifierItem", &e, NULL, "s", item_name);
    if (r >= 0) {
        if (!registered_once || warned_no_host) fprintf(stderr, "ember800-tray: icon registered with the tray\n");
        registered_once = true;
        warned_no_host = false;
    } else if (!warned_no_host) {
        fprintf(stderr, "ember800-tray: no tray on this desktop yet (%s); waiting for one\n"
                        "  GNOME needs the AppIndicator extension; Hyprland a bar with a tray (Waybar)\n",
                e.message ? e.message : strerror(-r));
        warned_no_host = true;
    }
    sd_bus_error_free(&e);
}

/* The panel restarted (or appeared): register again */
static int on_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
    (void)err;
    const char *name, *old_owner, *new_owner;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0) return 0;
    if (!strcmp(name, WATCHER) && new_owner[0]) register_item(userdata);
    return 0;
}

/* ---------- main ---------- */

static void on_signal(int s) { (void)s; quit = 1; }

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void usage(void)
{
    fputs("usage: ember800-tray [-p PORT]\n"
          "Tray icon for the Ember800 service: state, click to open the mixer, menu.\n"
          "  -p  service port (default: from ~/.config/ember800/ember800d.env, else 8800)\n", stderr);
}

int main(int argc, char **argv)
{
    int opt, port_override = 0;
    while ((opt = getopt(argc, argv, "p:h")) != -1) {
        if (opt == 'p') port_override = atoi(optarg);
        else { usage(); return opt == 'h' ? 0 : 2; }
    }

    /* the icons: installed into the user's hicolor theme by the installer */
    const char *data = getenv("XDG_DATA_HOME");
    if (data && *data) snprintf(icon_dir, sizeof icon_dir, "%s/icons", data);
    else snprintf(icon_dir, sizeof icon_dir, "%s/.local/share/icons", getenv("HOME") ? getenv("HOME") : ".");

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGCHLD, SIG_IGN);           /* children (xdg-open, systemctl) reap themselves */
    signal(SIGPIPE, SIG_IGN);

    sd_bus *bus = NULL;
    int r = sd_bus_open_user(&bus);
    if (r < 0) { fprintf(stderr, "ember800-tray: no session bus: %s\n", strerror(-r)); return 1; }
    r = sd_bus_request_name(bus, ONE_NAME, 0);
    if (r == -EEXIST) { fprintf(stderr, "ember800-tray: already running\n"); return 0; }
    if (r < 0) { fprintf(stderr, "ember800-tray: %s: %s\n", ONE_NAME, strerror(-r)); return 1; }
    snprintf(item_name, sizeof item_name, "org.kde.StatusNotifierItem-%d-1", (int)getpid());
    if ((r = sd_bus_request_name(bus, item_name, 0)) < 0 ||
        (r = sd_bus_add_object(bus, NULL, ITEM_PATH, on_item, NULL)) < 0 ||
        (r = sd_bus_add_object(bus, NULL, MENU_PATH, on_menu, NULL)) < 0 ||
        (r = sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                 "org.freedesktop.DBus", "NameOwnerChanged", on_owner_changed, bus)) < 0) {
        fprintf(stderr, "ember800-tray: D-Bus setup failed: %s\n", strerror(-r));
        return 1;
    }

    poll_service(port_override);
    register_item(bus);
    long long next = now_ms() + POLL_MS;

    while (!quit) {
        while ((r = sd_bus_process(bus, NULL)) > 0 && !quit) ;
        if (r < 0) { fprintf(stderr, "ember800-tray: D-Bus: %s\n", strerror(-r)); break; }
        long long t = now_ms();
        if (t >= next) {
            int was = state;
            if (poll_service(port_override)) {
                if (state != was) sd_bus_emit_signal(bus, ITEM_PATH, SNI_IFACE, "NewIcon", "");
                sd_bus_emit_signal(bus, ITEM_PATH, SNI_IFACE, "NewToolTip", "");
                sd_bus_emit_signal(bus, MENU_PATH, MENU_IFACE, "LayoutUpdated", "ui", ++menu_rev, 0);
            }
            next = t + POLL_MS;
            continue;
        }
        sd_bus_wait(bus, (uint64_t)(next - t) * 1000);
    }
    sd_bus_flush_close_unref(bus);
    return 0;
}
