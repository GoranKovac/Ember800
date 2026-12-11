/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* ember800ctl — command-line control for the RME Fireface 800. */
#include "ff800.h"

#include <math.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static const char *usage_text =
"usage: ember800ctl [-d /dev/fwN] <command> [args]\n"
"\n"
"read-only:\n"
"  status                         sync / clock status\n"
"  flash                          settings stored in device flash\n"
"  flash-check                    does the flash match the saved state?\n"
"  show                           saved state (config + mixer routes)\n"
"\n"
"state:\n"
"  init [flash|default]           create state from flash (default) or FFADO defaults,\n"
"                                 send everything to the device and save it\n"
"  apply                          send saved state to the device\n"
"  save-flash --yes               store state in device flash (loaded at power-up)\n"
"\n"
"settings:\n"
"  phantom <7|8|9|10> on|off\n"
"  input-level lo|+4|-10\n"
"  output-level hi|+4|-10\n"
"  plug <1|7|8> front|rear|both\n"
"  drive|filter|limiter on|off    instrument options of input 1\n"
"  clock master|autosync\n"
"  sync-ref adat1|adat2|spdif|wclk|tco\n"
"  rate <Hz>                      sample rate of the clock (32000..192000); breaks\n"
"                                 a running ALSA stream at another rate\n"
"  spdif-in coax|optical\n"
"  spdif-out coax|optical\n"
"  spdif-emphasis|spdif-pro|spdif-nonaudio on|off\n"
"\n"
"mixer (channels: 1..28 or names like AN1, PH.L, SPDIF.R, A1.3, A2.8):\n"
"  mix in|play <src> <dst> <dB|off>\n"
"  out <ch> <dB|off>               output fader\n"
"  mute in|play <src> <dst> on|off\n"
"  mute out <ch> on|off\n"
"  invert in|play <src> <dst> on|off\n"
"  loopback <ch> on|off            record output <ch> instead of input <ch>\n"
"\n"
"control room (through the running ember800d, for hotkeys):\n"
"  cr                             show talkback, dim, mono, ext, speaker-b\n"
"  cr <action> [on|off|toggle]    talkback, dim, mono, ext, speaker-b, recall;\n"
"                                 default toggle\n";

static struct ff800 dev;
static struct ff800_monitor mon;
static const char *dev_path;

static void die(const char *msg, int err)
{
    if (err)
        fprintf(stderr, "ember800ctl: %s: %s\n", msg, ff800_strerror(err));
    else
        fprintf(stderr, "ember800ctl: %s\n", msg);
    ff800_close(&dev);
    exit(1);
}

static void usage(void)
{
    fputs(usage_text, stderr);
    exit(2);
}

static void open_dev(void)
{
    int r = ff800_open(&dev, dev_path);
    if (r < 0)
        die(dev_path ? dev_path : "Fireface 800 not found", r);
    dev.mon = &mon;
}

static void load_state(void)
{
    int r = ff800_state_load(ff800_state_path(), &dev.cfg, &dev.mix, &mon);
    if (r < 0)
        die("no saved state; run 'ember800ctl init' first", 0);
}

static void save_state(void)
{
    int r = ff800_state_save(ff800_state_path(), &dev.cfg, &dev.mix, &mon);
    if (r < 0)
        die(ff800_state_path(), r);
}

static void check(int r, const char *what)
{
    if (r < 0)
        die(what, r);
}

/* --- argument parsing ---------------------------------------------------- */

static int pick(const char *arg, const char *const *names, int n)
{
    for (int i = 0; i < n; i++)
        if (!strcasecmp(arg, names[i]))
            return i;
    fprintf(stderr, "ember800ctl: invalid value '%s' (expected:", arg);
    for (int i = 0; i < n; i++)
        fprintf(stderr, " %s", names[i]);
    fprintf(stderr, ")\n");
    exit(2);
}

static bool parse_onoff(const char *arg)
{
    static const char *const v[] = { "off", "on" };
    return pick(arg, v, 2) == 1;
}

static int parse_channel(const char *arg, bool output_names)
{
    char *end;
    long n = strtol(arg, &end, 10);
    if (*end == 0 && n >= 1 && n <= FF800_NCH)
        return (int)n - 1;
    for (int i = 0; i < FF800_NCH; i++) {
        const char *name = output_names ? ff800_output_name(i) : ff800_input_name(i);
        if (!strcasecmp(arg, name))
            return i;
    }
    fprintf(stderr, "ember800ctl: invalid channel '%s'\n", arg);
    exit(2);
}

static int32_t parse_gain(const char *arg)
{
    if (!strcasecmp(arg, "off") || !strcasecmp(arg, "-inf"))
        return 0;
    char *end;
    double db = strtod(arg, &end);
    if (*end != 0 || db > 6.0206) {
        fprintf(stderr, "ember800ctl: invalid gain '%s' (dB, max +6, or 'off')\n", arg);
        exit(2);
    }
    return ff800_db_to_gain(db);
}

static int parse_kind(const char *arg, bool allow_out)
{
    static const char *const v[] = { "in", "play", "out" };
    int k = pick(arg, v, allow_out ? 3 : 2);
    return k == 0 ? FF800_MIX_INPUT : k == 1 ? FF800_MIX_PLAYBACK : FF800_MIX_OUTPUT;
}

/* --- printing ------------------------------------------------------------ */

static const char *const in_level_names[]  = { "lo-gain", "-10dBV", "+4dBu" };
static const char *const out_level_names[] = { "-10dBV", "+4dBu", "hi-gain" };
static const char *const plug_names[]      = { "?", "rear", "front", "front+rear" };
static const char *const sync_names[]      = { "ADAT1", "ADAT2", "SPDIF", "WordClock", "TCO" };
static const char *const lock_names[]      = { "-", "lock", "sync" };

static const char *db_str(int32_t gain, char *buf, size_t len)
{
    double db = ff800_gain_to_db(gain);
    if (isinf(db))
        snprintf(buf, len, "-inf");
    else
        snprintf(buf, len, "%+.1f", db);
    return buf;
}

static const char *at(const char *const *names, int n, int i)
{
    return i >= 0 && i < n ? names[i] : "?";
}

static void print_config(const struct ff800_config *c)
{
    printf("phantom        7:%s 8:%s 9:%s 10:%s\n",
           c->phantom[0] ? "ON" : "off", c->phantom[1] ? "ON" : "off",
           c->phantom[2] ? "ON" : "off", c->phantom[3] ? "ON" : "off");
    printf("input level    %s\n", at(in_level_names, 3, c->input_level));
    printf("output level   %s\n", at(out_level_names, 3, c->output_level));
    printf("jacks          in1:%s in7:%s in8:%s\n", at(plug_names, 4, c->plug[0]),
           at(plug_names, 4, c->plug[1]), at(plug_names, 4, c->plug[2]));
    printf("instrument     drive:%s filter:%s limiter:%s\n",
           c->instr_drive ? "on" : "off", c->instr_filter ? "on" : "off",
           c->instr_limiter ? "on" : "off");
    printf("clock          %s, sync ref %s\n",
           c->clock_mode == FF800_CLOCK_MASTER ? "master" : "autosync",
           at(sync_names, 5, c->sync_ref));
    printf("spdif          in:%s out:%s%s%s%s\n",
           c->spdif_in_optical ? "optical" : "coax",
           c->spdif_out_optical ? "optical" : "coax",
           c->spdif_out_emphasis ? " emphasis" : "", c->spdif_out_pro ? " pro" : "",
           c->spdif_out_nonaudio ? " non-audio" : "");
    printf("word clock     %s\n", c->word_clock_single_speed ? "single speed" : "follows rate");
}

static void print_routes(const struct ff800_mixer *m)
{
    char b[16];
    printf("\n%-8s %-6s  sources\n", "output", "fader");
    for (int dst = 0; dst < FF800_NCH; dst++) {
        printf("%-8s %6s%s ", ff800_output_name(dst), db_str(m->output[dst], b, sizeof(b)),
               m->output_flags[dst] & FF800_MF_MUTE ? "M" : " ");
        if (m->output_flags[dst] & FF800_MF_LOOPBACK)
            printf(" [loopback]");
        int any = 0;
        for (int src = 0; src < FF800_NCH; src++) {
            uint8_t f = m->input_flags[dst][src];
            if (m->input[dst][src] || f) {
                printf(" in:%s %s%s%s", ff800_input_name(src),
                       db_str(m->input[dst][src], b, sizeof(b)),
                       f & FF800_MF_MUTE ? "M" : "", f & FF800_MF_INVERT ? "Ø" : "");
                any = 1;
            }
        }
        for (int src = 0; src < FF800_NCH; src++) {
            uint8_t f = m->playback_flags[dst][src];
            if (m->playback[dst][src] || f) {
                printf(" play:%s %s%s%s", ff800_output_name(src),
                       db_str(m->playback[dst][src], b, sizeof(b)),
                       f & FF800_MF_MUTE ? "M" : "", f & FF800_MF_INVERT ? "Ø" : "");
                any = 1;
            }
        }
        printf("%s\n", any ? "" : " -");
    }
}

/* --- commands ------------------------------------------------------------ */

static void cmd_status(void)
{
    struct ff800_status st;
    uint32_t rev;
    open_dev();
    check(ff800_read_revision(&dev, &rev), "read revision");
    check(ff800_read_status(&dev, &st), "read status");
    printf("device         %s (firmware 0x%x)\n", dev.path, rev);
    /* SR0 measures in 250 Hz steps (44.1k reads 44.0k): prefer the exact values */
    unsigned rate = st.master ? (st.clock_rate ? st.clock_rate : st.rate)
                              : (st.autosync_rate ? st.autosync_rate : st.rate);
    printf("sample rate    %u Hz\n", rate);
    if (st.clock_rate)
        printf("clock set to   %u Hz\n", st.clock_rate);
    printf("clock          %s\n", st.master ? "master" : "autosync");
    printf("autosync src   %s", st.autosync_src < 0 ? "none" : sync_names[st.autosync_src]);
    if (st.autosync_rate)
        printf(" (%u Hz)", st.autosync_rate);
    printf("\ninputs         ADAT1:%s ADAT2:%s SPDIF:%s WCLK:%s TCO:%s\n",
           lock_names[st.adat1], lock_names[st.adat2], lock_names[st.spdif],
           lock_names[st.wclk], lock_names[st.tco]);
    if (st.spdif_rate)
        printf("spdif rate     %u Hz\n", st.spdif_rate);
}

/* Read only: is the flash what a save of the current state would write? */
static void cmd_flash_check(void)
{
    open_dev();
    load_state();
    int rc = ff800_flash_check_config(&dev, &dev.cfg);
    int rm = ff800_flash_check_mixer(&dev, &dev.mix);
    if (rc < 0 && rc != FF800_E_VERIFY) die("read flash settings", rc);
    if (rm < 0 && rm != FF800_E_VERIFY) die("read flash mixer", rm);
    printf("settings       %s\n", rc == 0 ? "flash matches the state" : "flash differs from the state");
    printf("mixer          %s\n", rm == 0 ? "flash matches the state" : "flash differs from the state");
    if (rc || rm) exit(3);
}

static void cmd_flash(void)
{
    struct ff800_config c;
    static struct ff800_mixer m;
    open_dev();
    check(ff800_flash_read_config(&dev, &c), "read flash settings");
    check(ff800_flash_read_mixer(&dev, &m), "read flash mixer");
    print_config(&c);
    printf("sample rate    %u\n", c.sample_rate);
    print_routes(&m);
}

static void cmd_init(const char *src)
{
    open_dev();
    if (!src || !strcmp(src, "flash")) {
        check(ff800_flash_read_config(&dev, &dev.cfg), "read flash settings");
        check(ff800_flash_read_mixer(&dev, &dev.mix), "read flash mixer");
    } else if (!strcmp(src, "default")) {
        ff800_config_default(&dev.cfg);
        ff800_mixer_default(&dev.mix);
    } else {
        usage();
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    check(ff800_apply_config(&dev), "write config");
    check(ff800_apply_mixer(&dev), "write mixer");
    clock_gettime(CLOCK_MONOTONIC, &t1);
    save_state();
    printf("state initialised from %s, sent to device in %.0f ms, saved to %s\n",
           src ? src : "flash",
           (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6,
           ff800_state_path());
}

static void cmd_apply(void)
{
    open_dev();
    load_state();
    check(ff800_apply_config(&dev), "write config");
    check(ff800_apply_mixer(&dev), "write mixer");
}

static void cmd_save_flash(int argc, char **argv)
{
    if (argc < 1 || strcmp(argv[0], "--yes")) {
        fprintf(stderr, "this overwrites the settings and mixer stored in the device flash;\n"
                        "run 'ember800ctl save-flash --yes' to confirm\n");
        exit(2);
    }
    open_dev();
    load_state();
    check(ff800_flash_write_config(&dev, &dev.cfg), "write flash settings");
    check(ff800_flash_write_mixer(&dev, &dev.mix), "write flash mixer");
    printf("flash updated\n");
}

/* Settings commands: modify cfg, push CR registers, save state. */
static int cmd_setting(const char *cmd, int argc, char **argv)
{
    struct ff800_config *c = &dev.cfg;
    static const char *const in_lv[]  = { "lo", "-10", "+4" };
    static const char *const out_lv[] = { "-10", "+4", "hi" };
    static const char *const plugs[]  = { "rear", "front", "both" };
    static const char *const clocks[] = { "master", "autosync" };
    static const char *const syncs[]  = { "adat1", "adat2", "spdif", "wclk", "tco" };
    static const char *const spdif[]  = { "coax", "optical" };
    static const char *const known[]  = {
        "phantom", "input-level", "output-level", "plug", "drive", "filter", "limiter",
        "clock", "sync-ref", "spdif-in", "spdif-out", "spdif-emphasis", "spdif-pro",
        "spdif-nonaudio" };
    int is_setting = 0;
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (!strcmp(cmd, known[i]))
            is_setting = 1;
    if (!is_setting)
        return 0;

    int need = (!strcmp(cmd, "phantom") || !strcmp(cmd, "plug")) ? 2 : 1;
    if (argc < need)
        usage();

    open_dev();
    load_state();

    if (!strcmp(cmd, "phantom")) {
        int ch = atoi(argv[0]);
        if (ch < 7 || ch > 10)
            die("phantom power is available on inputs 7..10", 0);
        c->phantom[ch - 7] = parse_onoff(argv[1]);
    } else if (!strcmp(cmd, "input-level")) {
        c->input_level = pick(argv[0], in_lv, 3);
    } else if (!strcmp(cmd, "output-level")) {
        c->output_level = pick(argv[0], out_lv, 3);
    } else if (!strcmp(cmd, "plug")) {
        int in = atoi(argv[0]);
        int idx = in == 1 ? FF800_PLUG_IN1 : in == 7 ? FF800_PLUG_IN7 : in == 8 ? FF800_PLUG_IN8 : -1;
        if (idx < 0)
            die("jack selection is available on inputs 1, 7, 8", 0);
        c->plug[idx] = pick(argv[1], plugs, 3) + 1;
    } else if (!strcmp(cmd, "drive")) {
        c->instr_drive = parse_onoff(argv[0]);
    } else if (!strcmp(cmd, "filter")) {
        c->instr_filter = parse_onoff(argv[0]);
    } else if (!strcmp(cmd, "limiter")) {
        c->instr_limiter = parse_onoff(argv[0]);
    } else if (!strcmp(cmd, "clock")) {
        c->clock_mode = pick(argv[0], clocks, 2);
    } else if (!strcmp(cmd, "sync-ref")) {
        c->sync_ref = pick(argv[0], syncs, 5);
    } else if (!strcmp(cmd, "spdif-in")) {
        c->spdif_in_optical = pick(argv[0], spdif, 2);
    } else if (!strcmp(cmd, "spdif-out")) {
        c->spdif_out_optical = pick(argv[0], spdif, 2);
    } else if (!strcmp(cmd, "spdif-emphasis")) {
        c->spdif_out_emphasis = parse_onoff(argv[0]);
    } else if (!strcmp(cmd, "spdif-pro")) {
        c->spdif_out_pro = parse_onoff(argv[0]);
    } else if (!strcmp(cmd, "spdif-nonaudio")) {
        c->spdif_out_nonaudio = parse_onoff(argv[0]);
    }

    check(ff800_apply_config(&dev), "write config");
    save_state();
    return 1;
}

static void cmd_mix(int argc, char **argv)
{
    if (argc < 4)
        usage();
    int kind = parse_kind(argv[0], false);
    int src = parse_channel(argv[1], kind == FF800_MIX_PLAYBACK);
    int dst = parse_channel(argv[2], true);
    int32_t g = parse_gain(argv[3]);
    open_dev();
    load_state();
    check(ff800_set_gain(&dev, kind, src, dst, g), "write mixer");
    save_state();
}

static void cmd_out(int argc, char **argv)
{
    if (argc < 2)
        usage();
    int ch = parse_channel(argv[0], true);
    int32_t g = parse_gain(argv[1]);
    open_dev();
    load_state();
    check(ff800_set_gain(&dev, FF800_MIX_OUTPUT, ch, 0, g), "write mixer");
    save_state();
}

static void cmd_rate(int argc, char **argv)
{
    if (argc < 1)
        usage();
    open_dev();
    load_state();
    int r = ff800_set_rate(&dev, (unsigned)atoi(argv[0]));
    if (r == -EINVAL) {
        fprintf(stderr, "ember800ctl: rate must be one of 32000 44100 48000 64000 88200 96000 128000 176400 192000\n");
        exit(2);
    }
    check(r, "set sample rate");
    save_state();
}

static void cmd_flag(uint8_t flag, int argc, char **argv)
{
    int kind, src, dst = 0;
    bool on;
    if (argc < 1)
        usage();
    kind = parse_kind(argv[0], flag != FF800_MF_INVERT);
    if (kind == FF800_MIX_OUTPUT) {
        if (argc < 3)
            usage();
        src = parse_channel(argv[1], true);
        on = parse_onoff(argv[2]);
    } else {
        if (argc < 4)
            usage();
        src = parse_channel(argv[1], kind == FF800_MIX_PLAYBACK);
        dst = parse_channel(argv[2], true);
        on = parse_onoff(argv[3]);
    }
    open_dev();
    load_state();
    uint8_t f = kind == FF800_MIX_INPUT ? dev.mix.input_flags[dst][src]
              : kind == FF800_MIX_PLAYBACK ? dev.mix.playback_flags[dst][src]
              : dev.mix.output_flags[src];
    f = on ? (f | flag) : (f & ~flag);
    check(ff800_set_flags(&dev, kind, src, dst, f), "write mixer");
    save_state();
}

static void service_addr(int *port, char *token, size_t tlen)
{
    char dir[900], path[1024], line[512];
    const char *x = getenv("XDG_CONFIG_HOME");
    if (x && *x) snprintf(dir, sizeof dir, "%s/ember800", x);
    else snprintf(dir, sizeof dir, "%s/.config/ember800", getenv("HOME") ? getenv("HOME") : ".");
    *port = 8800;
    token[0] = 0;
    snprintf(path, sizeof path, "%s/ember800d.env", dir);
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *l = strstr(line, "-l");
            if (!l) continue;
            l += 2;
            while (*l == ' ') l++;
            l[strcspn(l, " \t\r\n\"'")] = 0;
            const char *c = l[0] == '[' ? strstr(l, "]:") : strrchr(l, ':');
            if (c) *port = atoi(c + (l[0] == '[' ? 2 : 1));
        }
        fclose(f);
    }
    if (*port <= 0 || *port > 65535) *port = 8800;
    snprintf(path, sizeof path, "%s/token", dir);
    if ((f = fopen(path, "r"))) {
        if (fgets(token, (int)tlen, f)) token[strcspn(token, "\r\n \t")] = 0;
        fclose(f);
    }
}

/* Control Room through the running ember800d (POST /control/<action>[/on|off|toggle], GET /control):
 *   ember800ctl cr                   current state
 *   ember800ctl cr dim               toggle Dim
 *   ember800ctl cr mono on
 *   ember800ctl cr mono off
 *   ember800ctl cr speaker-b         Main <-> Main B
 *   ember800ctl cr recall            Main fader to the recall level, Dim off
 *   ember800ctl cr talkback          needs a talkback input (Control Room panel)
 *   ember800ctl cr ext               needs an external input pair (Control Room panel)
 *   curl -X POST 127.0.0.1:8800/control/dim/toggle
 * Hyprland hotkey (hyprland.lua; hyprland.conf: bind = SUPER, D, exec, ~/opt/Ember800/ember800ctl cr dim):
 *   hl.bind(mainMod .. " + D", hl.dsp.exec_cmd(os.getenv("HOME") .. "/opt/Ember800/ember800ctl cr dim"))
 */
static int cmd_cr(int argc, char **argv)
{
    int port;
    char token[128], req[512], buf[2048];
    service_addr(&port, token, sizeof token);
    char path[128] = "/control";
    if (argc > 0)
        snprintf(path, sizeof path, "/control/%s/%s", argv[0], argc > 1 ? argv[1] : "toggle");
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        fprintf(stderr, "ember800ctl: ember800d is not running (port %d)\n", port);
        return 1;
    }
    int n = snprintf(req, sizeof req, "%s %s%s%s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                     argc > 0 ? "POST" : "GET", path, token[0] ? "?token=" : "", token, port);
    if (write(fd, req, (size_t)n) != n) { close(fd); return 1; }
    size_t got = 0;
    ssize_t r;
    while (got + 1 < sizeof buf && (r = read(fd, buf + got, sizeof buf - 1 - got)) > 0) got += (size_t)r;
    close(fd);
    buf[got] = 0;
    const char *body = strstr(buf, "\r\n\r\n");
    body = body ? body + 4 : "";
    const bool ok = !strncmp(buf, "HTTP/1.1 200", 12);
    fputs(body, ok ? stdout : stderr);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    int i = 1;
    dev.fw.fd = -1;
    ff800_monitor_default(&mon);
    if (i + 1 < argc && !strcmp(argv[i], "-d")) {
        dev_path = argv[i + 1];
        i += 2;
    }
    if (i >= argc)
        usage();
    const char *cmd = argv[i++];
    int rest = argc - i;
    char **args = argv + i;

    if (!strcmp(cmd, "cr"))
        return cmd_cr(rest, args);

    /* Anything that writes to the unit: not while ember800d drives it (the two
     * would overwrite each other, and ember800d its state file over ours) */
    if (strcmp(cmd, "status") && strcmp(cmd, "flash") && strcmp(cmd, "flash-check") && strcmp(cmd, "show") && ff800_lock() < 0) {
        fprintf(stderr, "ember800ctl: ember800d is controlling the Fireface: use the web page,\n"
                        "or stop it first: systemctl --user stop ember800d\n");
        return 1;
    }

    if (!strcmp(cmd, "status"))
        cmd_status();
    else if (!strcmp(cmd, "flash"))
        cmd_flash();
    else if (!strcmp(cmd, "flash-check"))
        cmd_flash_check();
    else if (!strcmp(cmd, "show")) {
        load_state();
        print_config(&dev.cfg);
        print_routes(&dev.mix);
    } else if (!strcmp(cmd, "init"))
        cmd_init(rest > 0 ? args[0] : NULL);
    else if (!strcmp(cmd, "apply"))
        cmd_apply();
    else if (!strcmp(cmd, "save-flash"))
        cmd_save_flash(rest, args);
    else if (!strcmp(cmd, "mix"))
        cmd_mix(rest, args);
    else if (!strcmp(cmd, "out"))
        cmd_out(rest, args);
    else if (!strcmp(cmd, "rate"))
        cmd_rate(rest, args);
    else if (!strcmp(cmd, "mute"))
        cmd_flag(FF800_MF_MUTE, rest, args);
    else if (!strcmp(cmd, "invert"))
        cmd_flag(FF800_MF_INVERT, rest, args);
    else if (!strcmp(cmd, "loopback")) {
        /* cmd_flag wants "out <ch> on|off" */
        char *a[3] = { "out", rest > 0 ? args[0] : NULL, rest > 1 ? args[1] : NULL };
        cmd_flag(FF800_MF_LOOPBACK, rest >= 2 ? 3 : 0, a);
    }
    else if (!cmd_setting(cmd, rest, args))
        usage();

    ff800_close(&dev);
    return 0;
}
