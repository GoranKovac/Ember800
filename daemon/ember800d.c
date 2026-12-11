/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* ember800d — Fireface 800 control service with a web interface.
 *
 *     ember800d [-l ADDR:PORT] [-t TOKEN] [-d /dev/fwN] [-w WEBDIR]
 *
 * Owns the device: applies the saved state at start and again whenever
 * the unit comes back (power cycle, cable), keeps the state file, and
 * serves a TotalMix-style mixer page plus a WebSocket for live control
 * and level meters.
 *
 * Listens on 127.0.0.1:8800 by default. On any other address a token is
 * required (-t, or one generated into ~/.config/ember800/token) and must be
 * in the page URL: http://host:8800/?token=... */

#include "ff800.h"
#include "json.h"
#include "net.h"

#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sys/un.h>

/* Generated from web/ by tools/bin2c (meson) */
extern const unsigned char ff800_web_index[];
extern const unsigned long ff800_web_index_len;
extern const unsigned char ff800_web_icon[];
extern const unsigned long ff800_web_icon_len;

#define METER_MS      50
#define STATUS_MS     1000
#define RECONNECT_MS  1000
#define SAVE_DELAY_MS 1000

static struct ff800 dev;           /* cfg/mix are the truth, connected or not */
static struct ff800_monitor mon;   /* Control Room assignments (software only) */
static bool connected;
static bool need_flash_init;       /* no state file: take the unit's flash */
static const char *dev_path;
static char last_error[160];
static char token[80];
/* One client controls the hardware at a time; others are told who has it. */
static struct net_client *controller;
static const char *web_dir;
static volatile sig_atomic_t quit;

static long long t_status, t_meter, t_reconnect, t_save;

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("ember800d: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ======================================================================
   State <-> JSON
   ====================================================================== */

struct field { const char *name; size_t off; int min, max; bool is_bool; };
#define FB(n)        { #n, offsetof(struct ff800_config, n), 0, 1, true }
#define FI(n, a, b)  { #n, offsetof(struct ff800_config, n), a, b, false }
static const struct field cfg_fields[] = {
    FI(input_level, 0, 2), FI(output_level, 0, 2), FI(clock_mode, 0, 1), FI(sync_ref, 0, 4),
    FB(instr_drive), FB(instr_filter), FB(instr_limiter),
    FB(spdif_in_optical), FB(spdif_out_optical), FB(spdif_out_emphasis),
    FB(spdif_out_pro), FB(spdif_out_nonaudio), FB(word_clock_single_speed),
};
#define NFIELDS (sizeof cfg_fields / sizeof cfg_fields[0])

static void put_cfg(struct sbuf *b)
{
    const struct ff800_config *c = &dev.cfg;
    sb_addf(b, "{\"phantom\":[%d,%d,%d,%d],\"plug\":[%d,%d,%d]",
            c->phantom[0], c->phantom[1], c->phantom[2], c->phantom[3], c->plug[0], c->plug[1], c->plug[2]);
    for (size_t i = 0; i < NFIELDS; i++) {
        const char *p = (const char *)c + cfg_fields[i].off;
        sb_addf(b, ",\"%s\":%d", cfg_fields[i].name, cfg_fields[i].is_bool ? (int)*(const bool *)p : *(const int *)p);
    }
    sb_add(b, "}");
}

static void put_matrix_i32(struct sbuf *b, const int32_t m[FF800_NCH][FF800_NCH])
{
    sb_add(b, "[");
    for (int d = 0; d < FF800_NCH; d++) {
        sb_add(b, d ? ",[" : "[");
        for (int s = 0; s < FF800_NCH; s++) sb_addf(b, s ? ",%d" : "%d", (int)m[d][s]);
        sb_add(b, "]");
    }
    sb_add(b, "]");
}

static void put_matrix_u8(struct sbuf *b, const uint8_t m[FF800_NCH][FF800_NCH])
{
    sb_add(b, "[");
    for (int d = 0; d < FF800_NCH; d++) {
        sb_add(b, d ? ",[" : "[");
        for (int s = 0; s < FF800_NCH; s++) sb_addf(b, s ? ",%d" : "%d", m[d][s]);
        sb_add(b, "]");
    }
    sb_add(b, "]");
}

static void put_status(struct sbuf *b)
{
    sb_add(b, "{\"t\":\"status\",\"connected\":");
    sb_add(b, connected ? "true" : "false");
    sb_add(b, ",\"error\":");
    sb_str(b, last_error);
    struct ff800_status st;
    if (connected && ff800_read_status(&dev, &st) == 0)
        sb_addf(b, ",\"rate\":%u,\"clock_rate\":%u,\"master\":%d,\"autosync_src\":%d,\"autosync_rate\":%u,"
                   "\"spdif_rate\":%u,\"sync\":{\"wclk\":%d,\"adat1\":%d,\"adat2\":%d,\"spdif\":%d,\"tco\":%d}",
                st.rate, st.clock_rate, st.master, st.autosync_src, st.autosync_rate, st.spdif_rate,
                st.wclk, st.adat1, st.adat2, st.spdif, st.tco);
    sb_add(b, "}");
}

static void put_mon(struct sbuf *b)
{
    sb_add(b, "{\"out\":[");
    for (int i = 0; i < FF800_CR_NROLES; i++) sb_addf(b, i ? ",%d" : "%d", mon.out[i]);
    sb_addf(b, "],\"cue_to\":%d,\"speaker_b\":%s,\"cue\":%d,\"cue_n\":%d,\"tb_out\":[",
            mon.cue_to, mon.speaker_b ? "true" : "false", mon.cue, mon.cue_n);
    for (int i = 0; i < FF800_NCH; i++) sb_addf(b, i ? ",%d" : "%d", mon.tb_out[i]);
    sb_addf(b, "],\"tb_input\":%d,\"tb_dim\":%d,\"talkback\":%s,\"dim\":%s,\"dim_db\":%d,\"recall\":%d,\"mono\":%s,"
               "\"ext\":%s,\"ext_in\":%d,\"ext_gain\":%d}",
            mon.tb_input, mon.tb_dim, mon.talkback ? "true" : "false", mon.dim ? "true" : "false",
            mon.dim_db, mon.recall, mon.mono ? "true" : "false", mon.ext ? "true" : "false", mon.ext_in, mon.ext_gain);
}

static void put_state(struct sbuf *b)
{
    const struct ff800_mixer *m = &dev.mix;
    sb_add(b, "{\"t\":\"state\",\"cfg\":");
    put_cfg(b);
    sb_add(b, ",\"mon\":");
    put_mon(b);
    sb_add(b, ",\"mix\":{\"input\":");
    put_matrix_i32(b, m->input);
    sb_add(b, ",\"playback\":");
    put_matrix_i32(b, m->playback);
    sb_add(b, ",\"input_flags\":");
    put_matrix_u8(b, m->input_flags);
    sb_add(b, ",\"playback_flags\":");
    put_matrix_u8(b, m->playback_flags);
    sb_add(b, ",\"output\":[");
    for (int i = 0; i < FF800_NCH; i++) sb_addf(b, i ? ",%d" : "%d", (int)m->output[i]);
    sb_add(b, "],\"output_flags\":[");
    for (int i = 0; i < FF800_NCH; i++) sb_addf(b, i ? ",%d" : "%d", m->output_flags[i]);
    sb_add(b, "]}}");
}

static void send_buf(struct net_client *to, struct sbuf *b)
{
    if (b->failed || !b->p) return;
    if (to) net_ws_send(to, b->p, b->len);
    else    net_ws_broadcast(b->p, b->len, NULL, false);
}

static void broadcast_state(void)
{
    struct sbuf b = { 0 };
    put_state(&b);
    send_buf(NULL, &b);
    sb_free(&b);
}

static void broadcast_status(void)
{
    struct sbuf b = { 0 };
    put_status(&b);
    send_buf(NULL, &b);
    sb_free(&b);
}

static void send_msg(struct net_client *to, const char *text)
{
    struct sbuf b = { 0 };
    sb_add(&b, "{\"t\":\"msg\",\"text\":");
    sb_str(&b, text);
    sb_add(&b, "}");
    send_buf(to, &b);
    sb_free(&b);
}

/* ======================================================================
   Device
   ====================================================================== */

static void schedule_save(void) { t_save = now_ms() + SAVE_DELAY_MS; }

static void save_now(void)
{
    t_save = 0;
    if (ff800_state_save(ff800_state_path(), &dev.cfg, &dev.mix, &mon) < 0)
        logf_("saving %s failed", ff800_state_path());
}

static void device_lost(int r)
{
    if (!connected) return;
    snprintf(last_error, sizeof last_error, "device lost: %s", fw_strerror(r));
    logf_("%s", last_error);
    ff800_close(&dev);
    connected = false;
    t_reconnect = now_ms() + RECONNECT_MS;
    broadcast_status();
}

/* Device op result: on failure treat the device as gone; it is reopened
 * and the whole state re-applied. */
static bool dev_ok(int r)
{
    if (r < 0) { device_lost(r); return false; }
    return true;
}

static int open_err;         /* last ff800_open result, for the hint below */

/* systemd readiness (Type=notify) without libsystemd: one datagram to
 * $NOTIFY_SOCKET. Sent once the first attempt to reach the unit is over
 * - state applied or no Fireface - so PipeWire, ordered after us, never
 * opens the card while we are still writing to it. */
static void notify_ready(void)
{
    const char *p = getenv("NOTIFY_SOCKET");
    if (!p || (p[0] != '/' && p[0] != '@')) return;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    size_t n = strlen(p);
    if (n >= sizeof a.sun_path) return;
    memcpy(a.sun_path, p, n);
    if (a.sun_path[0] == '@') a.sun_path[0] = 0;         /* abstract socket */
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    static const char msg[] = "READY=1";
    sendto(fd, msg, sizeof msg - 1, MSG_NOSIGNAL, (struct sockaddr *)&a,
           (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n));
    close(fd);
}

static void try_connect(void)
{
    /* ff800_open resets cfg/mix to defaults: keep ours */
    static struct ff800_config cfg;
    static struct ff800_mixer mix;
    cfg = dev.cfg;
    mix = dev.mix;
    int r = ff800_open(&dev, dev_path);
    dev.cfg = cfg;
    dev.mix = mix;
    dev.mon = &mon;
    open_err = r;
    if (r < 0) {
        ff800_close(&dev);
        snprintf(last_error, sizeof last_error, "Fireface 800 not available: %s", fw_strerror(r));
        return;
    }
    if (need_flash_init) {
        if ((r = ff800_flash_read_config(&dev, &dev.cfg)) < 0 || (r = ff800_flash_read_mixer(&dev, &dev.mix)) < 0) {
            snprintf(last_error, sizeof last_error, "reading device flash failed: %s", fw_strerror(r));
            ff800_close(&dev);
            return;
        }
        need_flash_init = false;
        schedule_save();
        logf_("first run: settings and mixer taken from the device flash");
    }
    if ((r = ff800_apply_config(&dev)) < 0 || (r = ff800_apply_mixer(&dev)) < 0) {
        snprintf(last_error, sizeof last_error, "writing to the device failed: %s", fw_strerror(r));
        ff800_close(&dev);
        return;
    }
    connected = true;
    last_error[0] = 0;
    logf_("connected to %s, state applied", dev.path);
    broadcast_state();
    broadcast_status();
}

/* Mixer element change, connected or not */
static void set_gain(int kind, int s, int d, int32_t v)
{
    if (connected) { dev_ok(ff800_set_gain(&dev, kind, s, d, v)); return; }
    if (kind == FF800_MIX_OUTPUT) dev.mix.output[s] = v;
    else if (kind == FF800_MIX_INPUT) dev.mix.input[d][s] = v;
    else dev.mix.playback[d][s] = v;
}

static void set_flags(int kind, int s, int d, uint8_t f)
{
    if (connected) { dev_ok(ff800_set_flags(&dev, kind, s, d, f)); return; }
    if (kind == FF800_MIX_OUTPUT) dev.mix.output_flags[s] = f;
    else if (kind == FF800_MIX_INPUT) dev.mix.input_flags[d][s] = f;
    else dev.mix.playback_flags[d][s] = f;
}

/* ======================================================================
   Messages from the page
   ====================================================================== */

/* [[kind, src, dst, value], ...] -> apply, echo to the other clients */
static void msg_elems(struct net_client *from, const struct json *j, int list, bool gains, const char *raw)
{
    if (list < 0) return;
    for (int k = 0;; k++) {
        const int e = json_item(j, list, k);
        if (e < 0) break;
        const long kind = json_int(j, json_item(j, e, 0), -1);
        const long s = json_int(j, json_item(j, e, 1), -1);
        const long d = json_int(j, json_item(j, e, 2), 0);
        const long v = json_int(j, json_item(j, e, 3), -1);
        if (kind < 0 || kind > 2 || s < 0 || s >= FF800_NCH || d < 0 || d >= FF800_NCH) continue;
        if (gains) {
            if (v < 0 || v > FF800_GAIN_MAX) continue;
            set_gain((int)kind, (int)s, (int)d, (int32_t)v);
        } else {
            if (v < 0 || v > (FF800_MF_MUTE | FF800_MF_INVERT | FF800_MF_LOOPBACK)) continue;
            set_flags((int)kind, (int)s, (int)d, (uint8_t)v);
        }
    }
    schedule_save();
    net_ws_broadcast(raw, strlen(raw), from, false);
}

static void msg_cfg(const struct json *j, int obj)
{
    if (obj < 0) return;
    struct ff800_config *c = &dev.cfg;
    for (size_t i = 0; i < NFIELDS; i++) {
        const int v = json_get(j, obj, cfg_fields[i].name);
        if (v < 0) continue;
        long x = json_int(j, v, cfg_fields[i].min);
        if (x < cfg_fields[i].min || x > cfg_fields[i].max) continue;
        char *p = (char *)c + cfg_fields[i].off;
        if (cfg_fields[i].is_bool) *(bool *)p = x != 0;
        else *(int *)p = (int)x;
    }
    int a = json_get(j, obj, "phantom");
    for (int i = 0; i < 4 && a >= 0; i++) {
        const int v = json_item(j, a, i);
        if (v >= 0) c->phantom[i] = json_bool(j, v, c->phantom[i]);
    }
    a = json_get(j, obj, "plug");
    for (int i = 0; i < 3 && a >= 0; i++) {
        const long v = json_int(j, json_item(j, a, i), 0);
        if (v >= 1 && v <= 3) c->plug[i] = (int)v;
    }
    if (connected) dev_ok(ff800_apply_config(&dev));
    schedule_save();

    struct sbuf b = { 0 };
    sb_add(&b, "{\"t\":\"cfg\",\"cfg\":");
    put_cfg(&b);
    sb_add(&b, "}");
    send_buf(NULL, &b);
    sb_free(&b);
}

static void msg_assign(const struct json *j)
{
    const int role = json_get(j, 0, "role"), out = json_get(j, 0, "out"), cue = json_get(j, 0, "cue_to");
    const int spk_b = json_get(j, 0, "speaker_b"), cue_out = json_get(j, 0, "cue");
    const struct ff800_monitor old = mon;
    if (role >= 0 && out >= 0)
        ff800_monitor_assign(&mon, (int)json_int(j, role, -1), (int)json_int(j, out, -2));
    if (cue >= 0)
        ff800_monitor_cue_to(&mon, (int)json_int(j, cue, -1));
    if (spk_b >= 0)
        ff800_monitor_speaker_b(&mon, json_bool(j, spk_b, false));
    if (cue_out >= 0)
        ff800_monitor_cue(&mon, (int)json_int(j, cue_out, -2), (int)json_int(j, json_get(j, 0, "cue_n"), 2));
    const int tb_in = json_get(j, 0, "tb_input"), tb_dim = json_get(j, 0, "tb_dim");
    const int tb_out = json_get(j, 0, "tb_out"), talk = json_get(j, 0, "talkback");
    if (tb_in >= 0)
        ff800_monitor_tb_input(&mon, (int)json_int(j, tb_in, -2));
    if (tb_dim >= 0)
        ff800_monitor_tb_dim(&mon, (int)json_int(j, tb_dim, -1));
    if (tb_out >= 0) {
        const long ch = json_int(j, tb_out, -1), n = json_int(j, json_get(j, 0, "tb_n"), 1);
        const bool on = json_bool(j, json_get(j, 0, "tb_on"), false);
        for (long k = 0; k < n && k < 2; k++)
            if (ch >= 0 && ch + k < FF800_NCH) mon.tb_out[ch + k] = on;
    }
    if (talk >= 0)
        ff800_monitor_talkback(&mon, json_bool(j, talk, false));
    const int dim = json_get(j, 0, "dim"), dim_db = json_get(j, 0, "dim_db");
    const int rec = json_get(j, 0, "recall"), rec_set = json_get(j, 0, "recall_gain");
    if (dim_db >= 0)
        ff800_monitor_dim_db(&mon, (int)json_int(j, dim_db, -1));
    if (dim >= 0)
        ff800_monitor_dim(&mon, json_bool(j, dim, false));
    const int mono = json_get(j, 0, "mono");
    if (mono >= 0)
        ff800_monitor_mono(&mon, json_bool(j, mono, false));
    const int ext = json_get(j, 0, "ext"), ext_in = json_get(j, 0, "ext_in"), ext_gain = json_get(j, 0, "ext_gain");
    if (ext_in >= 0)
        ff800_monitor_ext_in(&mon, (int)json_int(j, ext_in, -2));
    if (ext_gain >= 0)
        ff800_monitor_ext_gain(&mon, (int32_t)json_int(j, ext_gain, -1));
    if (ext >= 0)
        ff800_monitor_ext(&mon, json_bool(j, ext, false));
    if (rec_set >= 0)
        ff800_monitor_recall(&mon, (int32_t)json_int(j, rec_set, -1));
    const int main_pair = ff800_monitor_main(&mon);
    const bool recalled = rec >= 0 && json_bool(j, rec, false) && main_pair >= 0;
    if (recalled) {                                       /* moves the Main fader, Dim off */
        mon.dim = false;
        for (int k = 0; k < 2; k++)
            set_gain(FF800_MIX_OUTPUT, main_pair + k, 0, mon.recall);
    }
    schedule_save();

    const int pairs[6] = { old.out[FF800_CR_MAIN], old.out[FF800_CR_MAIN_B], old.out[old.cue_to],
                           mon.out[FF800_CR_MAIN], mon.out[FF800_CR_MAIN_B], mon.out[mon.cue_to] };
    bool done[FF800_NCH] = { false };
    for (int i = 0; i < 6 && connected; i++)
        for (int k = 0; k < 2 && pairs[i] >= 0; k++)
            if (!done[pairs[i] + k]) {
                done[pairs[i] + k] = true;
                if (!dev_ok(ff800_apply_output(&dev, pairs[i] + k))) break;
            }
    const bool tb_changed = old.talkback != mon.talkback || old.tb_input != mon.tb_input ||
                            old.tb_dim != mon.tb_dim || memcmp(old.tb_out, mon.tb_out, sizeof mon.tb_out);
    for (int ch = 0; ch < FF800_NCH && connected && tb_changed; ch++)
        if (!done[ch] && (old.tb_input != mon.tb_input || old.tb_out[ch] || mon.tb_out[ch]) &&
            !dev_ok(ff800_apply_output(&dev, ch)))
            break;

    if (recalled) { broadcast_state(); return; }
    struct sbuf b = { 0 };
    sb_add(&b, "{\"t\":\"mon\",\"mon\":");
    put_mon(&b);
    sb_add(&b, "}");
    send_buf(NULL, &b);        /* everyone, the sender too: a refused change snaps back */
    sb_free(&b);
}

static void msg_flash(struct net_client *from, const struct json *j, int op)
{
    if (!connected) { send_msg(from, "Device not connected"); return; }
    int r;
    const char *done;
    if (json_eq(j, op, "save")) {             /* everything, as TotalMix stores it */
        if ((r = ff800_flash_write_config(&dev, &dev.cfg)) == 0)
            r = ff800_flash_write_mixer(&dev, &dev.mix);
        done = "Saved to the device (settings and mixer)";
    } else if (json_eq(j, op, "load")) {
        struct ff800_config c = dev.cfg;
        static struct ff800_mixer m;
        m = dev.mix;
        if ((r = ff800_flash_read_config(&dev, &c)) == 0 && (r = ff800_flash_read_mixer(&dev, &m)) == 0) {
            dev.cfg = c; dev.mix = m;
            if ((r = ff800_apply_config(&dev)) == 0) r = ff800_apply_mixer(&dev);
        }
        done = "Restored from the device (settings and mixer)";
    } else if (json_eq(j, op, "load_control")) {
        struct ff800_config c = dev.cfg;
        if ((r = ff800_flash_read_config(&dev, &c)) == 0) { dev.cfg = c; r = ff800_apply_config(&dev); }
        done = "Settings loaded from flash";
    } else if (json_eq(j, op, "load_mixer")) {
        struct ff800_mixer m = dev.mix;
        if ((r = ff800_flash_read_mixer(&dev, &m)) == 0) { dev.mix = m; r = ff800_apply_mixer(&dev); }
        done = "Mixer loaded from flash";
    } else if (json_eq(j, op, "save_control")) {
        r = ff800_flash_write_config(&dev, &dev.cfg);
        done = "Settings saved to flash";
    } else if (json_eq(j, op, "save_mixer")) {
        r = ff800_flash_write_mixer(&dev, &dev.mix);
        done = "Mixer saved to flash";
    } else {
        return;
    }
    if (r < 0) {
        char text[160];
        snprintf(text, sizeof text, "Flash: %s%s", ff800_strerror(r),
                 r == FF800_E_VERIFY ? " — not saved correctly, try again" : "");
        logf_("%s", text);
        send_msg(from, text);
        if (r != FF800_E_VERIFY) dev_ok(r);   /* a bad read-back is not a lost device */
        return;
    }
    logf_("%s", done);
    send_msg(from, done);
    schedule_save();
    broadcast_state();
}

static void msg_rate(struct net_client *from, long hz)
{
    if (!connected) { send_msg(from, "Device not connected"); return; }
    int r = ff800_set_rate(&dev, (unsigned)hz);
    char text[160];
    if (r == -EINVAL) { send_msg(from, "Unsupported sample rate"); return; }
    if (r < 0) {
        snprintf(text, sizeof text, "Sample rate: %s", fw_strerror(r));
        send_msg(from, text);
        dev_ok(r);
        return;
    }
    snprintf(text, sizeof text, "Sample rate set to %ld Hz", hz);
    logf_("%s", text);
    send_msg(from, text);
    schedule_save();
    broadcast_status();
}

static void on_message(struct net_client *c, const char *text, size_t len, void *user)
{
    if (c != controller) return;
    (void)user;
    static struct json_tok toks[8192];
    struct json j;
    if (!json_parse(&j, text, len, toks, (int)(sizeof toks / sizeof toks[0])) || j.t[0].type != JSON_OBJECT) return;
    const int t = json_get(&j, 0, "t");
    if (json_eq(&j, t, "gains"))       msg_elems(c, &j, json_get(&j, 0, "l"), true, text);
    else if (json_eq(&j, t, "flags"))  msg_elems(c, &j, json_get(&j, 0, "l"), false, text);
    else if (json_eq(&j, t, "cfg"))    msg_cfg(&j, json_get(&j, 0, "cfg"));
    else if (json_eq(&j, t, "flash"))  msg_flash(c, &j, json_get(&j, 0, "op"));
    else if (json_eq(&j, t, "assign")) msg_assign(&j);
    else if (json_eq(&j, t, "rate"))   msg_rate(c, json_int(&j, json_get(&j, 0, "hz"), 0));
}

/* ======================================================================
   HTTP
   ====================================================================== */

static bool token_ok(const char *query)
{
    if (!token[0]) return true;
    /* find token=... in the query */
    for (const char *p = query; p && *p;) {
        if (strncmp(p, "token=", 6) == 0) {
            const char *v = p + 6;
            const size_t n = strcspn(v, "&");
            if (n != strlen(token)) return false;
            unsigned diff = 0;
            for (size_t i = 0; i < n; i++) diff |= (unsigned)(v[i] ^ token[i]);
            return diff == 0;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

/* A page from another site must not drive the mixer through the user's
 * browser: the WebSocket Origin has to be this very host. */
static bool origin_ok(const struct net_request *r)
{
    if (!r->origin[0]) return true;           /* not a browser */
    const char *o = strstr(r->origin, "://");
    o = o ? o + 3 : r->origin;
    return strcmp(o, r->host) == 0;
}

/* Loopback only (no token): the browser must be talking to this machine
 * by a loopback name. Otherwise a site whose DNS name is switched to
 * 127.0.0.1 (DNS rebinding) is "same origin" with us and passes origin_ok. */
static bool host_ok(const struct net_request *r)
{
    if (!net_listen_is_loopback()) return true;   /* the token guards it */
    const char *h = r->host;
    size_t n;
    if (h[0] == '[') { const char *e = strchr(h, ']'); n = e ? (size_t)(e + 1 - h) : strlen(h); }
    else n = strcspn(h, ":");
    static const char *const ok[] = { "127.0.0.1", "localhost", "[::1]" };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
        if (n == strlen(ok[i]) && strncasecmp(h, ok[i], n) == 0 && (h[n] == 0 || h[n] == ':'))
            return true;
    return false;
}

static void put_control(struct sbuf *b)
{
    sb_addf(b, "{\"talkback\":%s,\"dim\":%s,\"mono\":%s,\"ext\":%s,\"speaker-b\":%s}\n",
            mon.talkback ? "true" : "false", mon.dim ? "true" : "false", mon.mono ? "true" : "false",
            mon.ext ? "true" : "false", mon.speaker_b ? "true" : "false");
}

static void http_control(struct net_client *c, const struct net_request *r)
{
    static const struct { const char *name, *key; } acts[] = {
        { "talkback", "talkback" }, { "dim", "dim" }, { "mono", "mono" }, { "ext", "ext" },
        { "speaker-b", "speaker_b" }, { "recall", "recall" },
    };
    const char *p = r->path + 8;               /* after "/control" */
    if (*p && *p != '/') { net_http_reply(c, 404, "text/plain", "not found\n", 10); return; }
    if (*p == '/') p++;
    if (*p && !r->post) {
        static const char msg[] = "use POST to change; GET /control reads\n";
        net_http_reply(c, 405, "text/plain", msg, sizeof msg - 1);
        return;
    }
    if (*p) {
        const size_t n = strcspn(p, "/");
        const char *op = p[n] == '/' ? p + n + 1 : "toggle";
        int a = -1;
        for (int i = 0; i < (int)(sizeof acts / sizeof acts[0]); i++)
            if (strlen(acts[i].name) == n && !strncmp(p, acts[i].name, n)) a = i;
        if (a < 0) {
            static const char msg[] = "unknown action: talkback, dim, mono, ext, speaker-b, recall\n";
            net_http_reply(c, 404, "text/plain", msg, sizeof msg - 1);
            return;
        }
        const bool cur[] = { mon.talkback, mon.dim, mon.mono, mon.ext, mon.speaker_b, false };
        bool want;
        if (!strcmp(op, "on")) want = true;
        else if (!strcmp(op, "off")) want = false;
        else if (!strcmp(op, "toggle")) want = !cur[a];
        else { net_http_reply(c, 400, "text/plain", "on, off or toggle\n", 18); return; }
        if (!strcmp(acts[a].name, "recall")) want = true;
        char text[96];
        snprintf(text, sizeof text, "{\"t\":\"assign\",\"%s\":%s}", acts[a].key, want ? "true" : "false");
        struct json_tok toks[8];
        struct json j;
        if (json_parse(&j, text, strlen(text), toks, 8)) msg_assign(&j);
        const bool now[] = { mon.talkback, mon.dim, mon.mono, mon.ext, mon.speaker_b, true };
        if (now[a] != want) {
            static const char msg[] = "refused: not set up (assign Main / Main B, or choose the input in the Control Room panel)\n";
            net_http_reply(c, 409, "text/plain", msg, sizeof msg - 1);
            return;
        }
    }
    struct sbuf b = { 0 };
    put_control(&b);
    if (b.failed || !b.p) net_http_reply(c, 500, "text/plain", "error\n", 6);
    else net_http_reply(c, 200, "application/json", b.p, b.len);
    sb_free(&b);
}

static void on_http(struct net_client *c, const struct net_request *r, void *user)
{
    (void)user;
    if (!host_ok(r)) {
        static const char msg[] = "Forbidden: open http://127.0.0.1:PORT/\n";
        net_http_reply(c, 403, "text/plain; charset=utf-8", msg, sizeof msg - 1);
        return;
    }
    if (strcmp(r->path, "/icon.svg") == 0) {
        net_http_reply(c, 200, "image/svg+xml", ff800_web_icon, ff800_web_icon_len);
        return;
    }
    if (strcmp(r->path, "/status") == 0) {      /* for the tray icon: no control slot taken */
        if (!token_ok(r->query)) {
            net_http_reply(c, 403, "text/plain", "forbidden\n", 10);
            return;
        }
        struct sbuf b = { 0 };
        put_status(&b);
        if (b.failed || !b.p) net_http_reply(c, 500, "text/plain", "error\n", 6);
        else net_http_reply(c, 200, "application/json", b.p, b.len);
        sb_free(&b);
        return;
    }
    if (!strncmp(r->path, "/control", 8)) {   /* hotkeys: curl, ember800ctl cr */
        if (!token_ok(r->query) || !origin_ok(r)) {
            net_http_reply(c, 403, "text/plain", "forbidden\n", 10);
            return;
        }
        http_control(c, r);
        return;
    }
    if (r->post) {
        net_http_reply(c, 405, "text/plain", "method not allowed\n", 19);
        return;
    }
    if (strcmp(r->path, "/") != 0 && strcmp(r->path, "/index.html") != 0) {
        net_http_reply(c, 404, "text/plain", "not found\n", 10);
        return;
    }
    if (!token_ok(r->query)) {
        static const char msg[] = "Forbidden: open the address with ?token=... (ember800d prints it at start)\n";
        net_http_reply(c, 403, "text/plain; charset=utf-8", msg, sizeof msg - 1);
        return;
    }
    if (web_dir) {                            /* development: page from disk */
        char path[1024];
        snprintf(path, sizeof path, "%s/index.html", web_dir);
        FILE *f = fopen(path, "rb");
        if (f) {
            static char page[1 << 20];
            size_t n = fread(page, 1, sizeof page, f);
            fclose(f);
            net_http_reply(c, 200, "text/html; charset=utf-8", page, n);
            return;
        }
    }
    net_http_reply(c, 200, "text/html; charset=utf-8", ff800_web_index, ff800_web_index_len);
}

static bool on_ws_accept(struct net_client *c, const struct net_request *r, void *user)
{
    (void)user;
    if (strcmp(r->path, "/ws") != 0 || !token_ok(r->query) || !origin_ok(r) || !host_ok(r)) {
        logf_("refused WebSocket from %s (host \"%s\", origin \"%s\")", net_client_addr(c), r->host, r->origin);
        return false;
    }
    return true;
}

static void on_ws_open(struct net_client *c, void *user)
{
    (void)user;
    if (controller && controller != c) {
        char text[160];
        snprintf(text, sizeof text, "{\"t\":\"busy\",\"by\":\"%s\"}", net_client_addr(controller));
        net_ws_send(c, text, strlen(text));
        net_ws_close(c);
        logf_("client %s refused: %s has control", net_client_addr(c), net_client_addr(controller));
        return;
    }
    controller = c;
    logf_("client %s connected", net_client_addr(c));
    struct sbuf b = { 0 };
    put_state(&b);
    send_buf(c, &b);
    sb_free(&b);
    b = (struct sbuf){ 0 };
    put_status(&b);
    send_buf(c, &b);
    sb_free(&b);
}

static void on_ws_close(struct net_client *c, void *user)
{
    (void)user;
    if (c != controller) return;
    controller = NULL;
    logf_("client %s left", net_client_addr(c));
}

/* ======================================================================
   Meters
   ====================================================================== */

static void put_levels(struct sbuf *b, const uint32_t *v)
{
    sb_add(b, "[");
    for (int i = 0; i < FF800_NCH; i++) {
        /* tenths of dBFS, -1200 = silence */
        const int db10 = v[i] == 0 ? -1200
                       : (int)lround(fmax(-120.0, 20.0 * log10((double)v[i] / FF800_METER_MAX)) * 10.0);
        sb_addf(b, i ? ",%d" : "%d", db10);
    }
    sb_add(b, "]");
}

static void poll_meters(void)
{
    struct ff800_meters m;
    if (!dev_ok(ff800_read_meters(&dev, &m))) return;
    struct sbuf b = { 0 };
    sb_add(&b, "{\"t\":\"m\",\"i\":");
    put_levels(&b, m.input);
    sb_add(&b, ",\"p\":");
    put_levels(&b, m.playback);
    sb_add(&b, ",\"o\":");
    put_levels(&b, m.output);
    sb_add(&b, "}");
    if (!b.failed && b.p) net_ws_broadcast(b.p, b.len, NULL, true);
    sb_free(&b);
}

/* ======================================================================
   main
   ====================================================================== */

static void on_signal(int sig) { (void)sig; quit = 1; }

/* ~/.config/ember800/token: reuse, or create once */
static void load_or_make_token(void)
{
    char path[1024];
    snprintf(path, sizeof path, "%s", ff800_state_path());
    char *slash = strrchr(path, '/');
    if (!slash) return;
    snprintf(slash + 1, sizeof path - (size_t)(slash + 1 - path), "token");
    FILE *f = fopen(path, "r");
    if (f) {
        if (fgets(token, sizeof token, f)) token[strcspn(token, "\r\n \t")] = 0;
        fclose(f);
        if (strlen(token) >= 8) return;
    }
    unsigned char rnd[16];
    if (getrandom(rnd, sizeof rnd, 0) != (ssize_t)sizeof rnd) { logf_("no random source for a token"); exit(1); }
    for (int i = 0; i < 16; i++) snprintf(token + 2 * i, 3, "%02x", rnd[i]);
    *slash = 0;
    mkdir(path, 0700);
    *slash = '/';
    f = fopen(path, "w");
    if (f) { fchmod(fileno(f), 0600); fprintf(f, "%s\n", token); fclose(f); }
    logf_("new access token saved to %s", path);
}

static void usage(void)
{
    fputs("usage: ember800d [-l ADDR:PORT] [-t TOKEN] [-d /dev/fwN] [-w WEBDIR]\n"
          "  -l  listen address (default 127.0.0.1:8800; e.g. 0.0.0.0:8800 for the LAN)\n"
          "  -t  access token; off loopback one is generated into ~/.config/ember800/token\n"
          "  -d  device node (default: find the Fireface 800)\n"
          "  -w  serve index.html from this directory (development)\n", stderr);
}

int main(int argc, char **argv)
{
    const char *listen_addr = "127.0.0.1:8800";
    int opt;
    while ((opt = getopt(argc, argv, "l:t:d:w:h")) != -1) {
        switch (opt) {
        case 'l': listen_addr = optarg; break;
        case 't': snprintf(token, sizeof token, "%s", optarg); break;
        case 'd': dev_path = optarg; break;
        case 'w': web_dir = optarg; break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }

    if (ff800_lock() < 0) {
        logf_("another controller (ember800d) is running");
        return 1;
    }

    static const struct net_callbacks cb = {
        .http = on_http, .ws_accept = on_ws_accept, .ws_open = on_ws_open,
        .ws_message = on_message, .ws_close = on_ws_close,
    };
    int r = net_listen(listen_addr, &cb, NULL);
    if (r < 0) {
        logf_("cannot listen on %s: %s", listen_addr, strerror(-r));
        return 1;
    }
    if (!net_listen_is_loopback() && !token[0]) load_or_make_token();
    if (token[0]) logf_("listening on %s — open http://<this host>:%s/?token=%s", listen_addr,
                        strrchr(listen_addr, ':') ? strrchr(listen_addr, ':') + 1 : "8800", token);
    else          logf_("listening on http://%s/", listen_addr);
    if (net_listen_local() > 0)
        logf_("and on 127.0.0.1 (same port) for this machine");
    else if (net_listen_local() < 0)
        logf_("could not also listen on 127.0.0.1: %s (the tray icon won't see the service)",
              strerror(-net_listen_local()));

    /* Saved state is authoritative; first run takes the unit's flash */
    ff800_config_default(&dev.cfg);
    ff800_mixer_default(&dev.mix);
    dev.fw.fd = -1;
    ff800_monitor_default(&mon);
    if (ff800_state_load(ff800_state_path(), &dev.cfg, &dev.mix, &mon) < 0) need_flash_init = true;

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    try_connect();
    if (!connected) { logf_("%s; waiting for it", last_error); t_reconnect = now_ms() + RECONNECT_MS; }
    if (!connected && open_err == -EACCES)
        logf_("no access to /dev/fw*: is this user in the audio group (log out and in after adding)?\n"
              "  If it is, switch the Fireface off and on: the device node is recreated with the right permissions");
    notify_ready();

    while (!quit) {
        const long long now = now_ms();
        long long next = now + 1000;
        if (connected && net_ws_count() > 0) next = t_meter > now ? (t_meter < next ? t_meter : next) : now;
        if (t_save && t_save < next) next = t_save;
        net_poll((int)(next > now ? next - now : 0));

        const long long t = now_ms();
        if (!connected && t >= t_reconnect) {
            try_connect();
            if (!connected) t_reconnect = t + RECONNECT_MS;
        }
        if (connected && net_ws_count() > 0 && t >= t_meter) {
            t_meter = t + METER_MS;
            poll_meters();
        }
        if (t >= t_status) {
            t_status = t + STATUS_MS;
            if (connected) {
                /* also notices a unit that went away */
                struct ff800_status st;
                if (dev_ok(ff800_read_status(&dev, &st)) && net_ws_count() > 0) broadcast_status();
            }
        }
        if (t_save && t >= t_save) save_now();
    }

    if (t_save) save_now();
    net_shutdown();
    if (connected) ff800_close(&dev);
    logf_("stopped");
    return 0;
}
