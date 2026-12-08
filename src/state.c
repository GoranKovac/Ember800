/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* Plain-text state file:
 *
 *   # comment
 *   <key> <values...>
 *   cr_main, cr_main_b, cr_phones1..4 <first output of the pair, -1 none>
 *   cr_cue_to <role>
 *   input    <dst> <src> <gain> <flags>
 *   playback <dst> <src> <gain> <flags>
 *   output   <ch> <gain> <flags>
 *
 * Unknown keys are ignored; missing keys keep their defaults.
 */
#include "ff800.h"

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

const char *ff800_state_path(void)
{
    static char path[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        snprintf(path, sizeof(path), "%s/ember800/state", xdg);
    else
        snprintf(path, sizeof(path), "%s/.config/ember800/state",
                 getenv("HOME") ? getenv("HOME") : ".");
    return path;
}

static int mkdir_parents(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = 0;
        if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
            return -errno;
        *p = '/';
    }
    return 0;
}

struct field {
    const char *key;
    enum { F_BOOL, F_INT, F_U32 } type;
    size_t off;
};

#define FB(k, m) { k, F_BOOL, offsetof(struct ff800_config, m) }
#define FI(k, m) { k, F_INT,  offsetof(struct ff800_config, m) }
#define FU(k, m) { k, F_U32,  offsetof(struct ff800_config, m) }

static const struct field fields[] = {
    FB("phantom7", phantom[0]), FB("phantom8", phantom[1]),
    FB("phantom9", phantom[2]), FB("phantom10", phantom[3]),
    FI("input_level", input_level), FI("output_level", output_level),
    FI("plug_in1", plug[0]), FI("plug_in7", plug[1]), FI("plug_in8", plug[2]),
    FB("instr_drive", instr_drive), FB("instr_filter", instr_filter),
    FB("instr_limiter", instr_limiter),
    FI("clock_mode", clock_mode), FI("sync_ref", sync_ref),
    FB("spdif_in_optical", spdif_in_optical), FB("spdif_out_optical", spdif_out_optical),
    FB("spdif_out_emphasis", spdif_out_emphasis), FB("spdif_out_pro", spdif_out_pro),
    FB("spdif_out_nonaudio", spdif_out_nonaudio),
    FB("word_clock_single_speed", word_clock_single_speed),
    FU("limit_bandwidth", limit_bandwidth), FU("tms", tms),
    FU("stop_on_dropout", stop_on_dropout), FU("sample_rate", sample_rate),
};
#define NFIELDS (sizeof(fields) / sizeof(fields[0]))

static const char *const cr_keys[FF800_CR_NROLES] = {
    "cr_main", "cr_main_b", "cr_phones1", "cr_phones2", "cr_phones3", "cr_phones4",
};

void ff800_monitor_default(struct ff800_monitor *mon)
{
    for (int i = 0; i < FF800_CR_NROLES; i++)
        mon->out[i] = -1;
    mon->cue_to = FF800_CR_MAIN;
    mon->speaker_b = false;
    mon->cue = -1;
    mon->cue_n = 1;
    for (int i = 0; i < FF800_NCH; i++)
        mon->tb_out[i] = false;
    mon->tb_input = -1;
    mon->tb_dim = 20;
    mon->talkback = false;
    mon->dim = false;
    mon->dim_db = 20;
    mon->recall = ff800_db_to_gain(-20.0);
    mon->mono = false;
    mon->ext_in = -1;
    mon->ext_gain = FF800_GAIN_0DB;
    mon->ext = false;
}

int ff800_monitor_ext(struct ff800_monitor *mon, bool on)
{
    if (on && (mon->out[FF800_CR_MAIN] < 0 || mon->ext_in < 0))
        return -EINVAL;
    mon->ext = on;
    return 0;
}

int ff800_monitor_ext_in(struct ff800_monitor *mon, int ch)
{
    if (ch != -1 && (ch < 0 || ch >= FF800_NCH - 1 || ch % 2))
        return -EINVAL;
    mon->ext_in = ch;
    if (ch < 0)
        mon->ext = false;
    return 0;
}

int ff800_monitor_ext_gain(struct ff800_monitor *mon, int32_t gain)
{
    if (gain < 0 || gain > FF800_GAIN_MAX)
        return -EINVAL;
    mon->ext_gain = gain;
    return 0;
}

int ff800_monitor_mono(struct ff800_monitor *mon, bool on)
{
    if (on && mon->out[FF800_CR_MAIN] < 0)
        return -EINVAL;
    mon->mono = on;
    return 0;
}

int ff800_monitor_main(const struct ff800_monitor *mon)
{
    const int b = mon->out[FF800_CR_MAIN_B];
    return mon->speaker_b && b >= 0 && mon->out[FF800_CR_MAIN] >= 0 ? b : mon->out[FF800_CR_MAIN];
}

int ff800_monitor_dim(struct ff800_monitor *mon, bool on)
{
    if (on && mon->out[FF800_CR_MAIN] < 0)
        return -EINVAL;
    mon->dim = on;
    return 0;
}

int ff800_monitor_dim_db(struct ff800_monitor *mon, int db)
{
    if (db < 0 || db > 99)
        return -EINVAL;
    mon->dim_db = db;
    return 0;
}

int ff800_monitor_recall(struct ff800_monitor *mon, int32_t gain)
{
    if (gain < 0 || gain > FF800_GAIN_MAX)
        return -EINVAL;
    mon->recall = gain;
    return 0;
}

static bool cue_on_target(const struct ff800_monitor *mon, int out, int n)
{
    const int t = mon->out[mon->cue_to];
    return t < 0 || (out <= t + 1 && out + n - 1 >= t);
}

int ff800_monitor_assign(struct ff800_monitor *mon, int role, int out)
{
    if (role < 0 || role >= FF800_CR_NROLES)
        return -EINVAL;
    if (out != -1 && (out < 0 || out >= FF800_NCH - 1 || out % 2))
        return -EINVAL;
    for (int i = 0; i < FF800_CR_NROLES; i++)
        if (out != -1 && i != role && mon->out[i] == out)
            return -EINVAL;
    if (out >= 0 && out != mon->out[role] && role >= FF800_CR_PHONES1)
        mon->tb_out[out] = mon->tb_out[out + 1] = true;
    mon->out[role] = out;
    if (mon->out[FF800_CR_MAIN] < 0 || mon->out[FF800_CR_MAIN_B] < 0)
        mon->speaker_b = false;
    if (mon->out[FF800_CR_MAIN] < 0)
        mon->dim = mon->mono = mon->ext = false;
    if (mon->out[mon->cue_to] < 0 && mon->cue_to != FF800_CR_MAIN) {
        mon->cue_to = FF800_CR_MAIN;
        mon->cue = -1;
    }
    if (mon->cue >= 0 && cue_on_target(mon, mon->cue, mon->cue_n))
        mon->cue = -1;
    return 0;
}

int ff800_monitor_talkback(struct ff800_monitor *mon, bool on)
{
    if (on && mon->tb_input < 0)
        return -EINVAL;
    mon->talkback = on;
    return 0;
}

int ff800_monitor_tb_input(struct ff800_monitor *mon, int ch)
{
    if (ch < -1 || ch >= FF800_NCH)
        return -EINVAL;
    mon->tb_input = ch;
    if (ch < 0)
        mon->talkback = false;
    return 0;
}

int ff800_monitor_tb_dim(struct ff800_monitor *mon, int db)
{
    if (db < 0 || db > 99)
        return -EINVAL;
    mon->tb_dim = db;
    return 0;
}

int ff800_monitor_cue(struct ff800_monitor *mon, int out, int n)
{
    if (out == -1) {
        mon->cue = -1;
        return 0;
    }
    if ((n != 1 && n != 2) || out < 0 || out + n > FF800_NCH || (n == 2 && out % 2) ||
        cue_on_target(mon, out, n))
        return -EINVAL;
    mon->cue = out;
    mon->cue_n = n;
    return 0;
}

int ff800_monitor_speaker_b(struct ff800_monitor *mon, bool on)
{
    if (on && (mon->out[FF800_CR_MAIN] < 0 || mon->out[FF800_CR_MAIN_B] < 0))
        return -EINVAL;
    mon->speaker_b = on;
    return 0;
}

int ff800_monitor_cue_to(struct ff800_monitor *mon, int role)
{
    if (role != FF800_CR_MAIN && (role < FF800_CR_PHONES1 || role > FF800_CR_PHONES4 || mon->out[role] < 0))
        return -EINVAL;
    mon->cue_to = role;
    if (mon->cue >= 0 && cue_on_target(mon, mon->cue, mon->cue_n))
        mon->cue = -1;
    return 0;
}

int ff800_state_save(const char *path, const struct ff800_config *c, const struct ff800_mixer *m,
                     const struct ff800_monitor *mon)
{
    char tmp[PATH_MAX];
    int r = mkdir_parents(path);
    if (r < 0)
        return r;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return -errno;

    fprintf(f, "# RME Fireface 800 state (ember800ctl)\n");
    for (size_t i = 0; i < NFIELDS; i++) {
        const char *p = (const char *)c + fields[i].off;
        switch (fields[i].type) {
        case F_BOOL: fprintf(f, "%s %d\n", fields[i].key, *(const bool *)p); break;
        case F_INT:  fprintf(f, "%s %d\n", fields[i].key, *(const int *)p); break;
        case F_U32:  fprintf(f, "%s %u\n", fields[i].key, *(const uint32_t *)p); break;
        }
    }
    for (int i = 0; i < FF800_CR_NROLES; i++)
        fprintf(f, "%s %d\n", cr_keys[i], mon->out[i]);
    fprintf(f, "cr_cue_to %d\n", mon->cue_to);
    fprintf(f, "cr_speaker_b %d\n", mon->speaker_b);
    long tb = 0;
    for (int i = 0; i < FF800_NCH; i++)
        tb |= (long)mon->tb_out[i] << i;
    fprintf(f, "cr_tb_outputs %ld\n", tb);
    fprintf(f, "cr_tb_input %d\n", mon->tb_input);
    fprintf(f, "cr_tb_dim %d\n", mon->tb_dim);
    fprintf(f, "cr_dim %d\n", mon->dim);
    fprintf(f, "cr_dim_db %d\n", mon->dim_db);
    fprintf(f, "cr_recall %d\n", mon->recall);
    fprintf(f, "cr_mono %d\n", mon->mono);
    fprintf(f, "cr_ext_in %d\n", mon->ext_in);
    fprintf(f, "cr_ext_gain %d\n", mon->ext_gain);
    fprintf(f, "cr_ext %d\n", mon->ext);
    for (int dst = 0; dst < FF800_NCH; dst++)
        for (int src = 0; src < FF800_NCH; src++)
            fprintf(f, "input %d %d %d %u\n", dst, src,
                    m->input[dst][src], m->input_flags[dst][src]);
    for (int dst = 0; dst < FF800_NCH; dst++)
        for (int src = 0; src < FF800_NCH; src++)
            fprintf(f, "playback %d %d %d %u\n", dst, src,
                    m->playback[dst][src], m->playback_flags[dst][src]);
    for (int ch = 0; ch < FF800_NCH; ch++)
        fprintf(f, "output %d %d %u\n", ch, m->output[ch], m->output_flags[ch]);

    if (fclose(f) != 0) {
        r = -errno;
        remove(tmp);
        return r;
    }
    return rename(tmp, path) < 0 ? -errno : 0;
}

int ff800_state_load(const char *path, struct ff800_config *c, struct ff800_mixer *m,
                     struct ff800_monitor *mon)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -errno;

    ff800_config_default(c);
    ff800_mixer_default(m);
    ff800_monitor_default(mon);
    int cr[FF800_CR_NROLES], cue = FF800_CR_MAIN, spk_b = 0, tb_in = -1, tb_dim = 20, dim = 0, dim_db = 20, mono = 0, ext_in = -1, ext = 0;
    long recall = -1, ext_gain = -1;
    long tb = -1;
    for (int i = 0; i < FF800_CR_NROLES; i++)
        cr[i] = -1;

    char line[256], key[64];
    while (fgets(line, sizeof(line), f)) {
        int a, b, g;
        unsigned fl;
        long v;
        if (line[0] == '#' || sscanf(line, "%63s", key) != 1)
            continue;
        if (!strcmp(key, "input") || !strcmp(key, "playback")) {
            if (sscanf(line, "%*s %d %d %d %u", &a, &b, &g, &fl) != 4 ||
                a < 0 || a >= FF800_NCH || b < 0 || b >= FF800_NCH)
                continue;
            if (key[0] == 'i') {
                m->input[a][b] = g;
                m->input_flags[a][b] = (uint8_t)fl;
            } else {
                m->playback[a][b] = g;
                m->playback_flags[a][b] = (uint8_t)fl;
            }
        } else if (!strcmp(key, "output")) {
            if (sscanf(line, "%*s %d %d %u", &a, &g, &fl) != 3 || a < 0 || a >= FF800_NCH)
                continue;
            m->output[a] = g;
            m->output_flags[a] = (uint8_t)fl;
        } else if (sscanf(line, "%*s %ld", &v) == 1) {
            if (!strcmp(key, "cr_cue_to"))
                cue = (int)v;
            if (!strcmp(key, "cr_speaker_b"))
                spk_b = v != 0;
            if (!strcmp(key, "cr_tb_outputs"))
                tb = v;
            if (!strcmp(key, "cr_tb_input"))
                tb_in = (int)v;
            if (!strcmp(key, "cr_tb_dim"))
                tb_dim = (int)v;
            if (!strcmp(key, "cr_dim"))
                dim = v != 0;
            if (!strcmp(key, "cr_dim_db"))
                dim_db = (int)v;
            if (!strcmp(key, "cr_recall"))
                recall = v;
            if (!strcmp(key, "cr_mono"))
                mono = v != 0;
            if (!strcmp(key, "cr_ext_in"))
                ext_in = (int)v;
            if (!strcmp(key, "cr_ext_gain"))
                ext_gain = v;
            if (!strcmp(key, "cr_ext"))
                ext = v != 0;
            for (int i = 0; i < FF800_CR_NROLES; i++)
                if (!strcmp(key, cr_keys[i]))
                    cr[i] = (int)v;
            for (size_t i = 0; i < NFIELDS; i++) {
                if (strcmp(key, fields[i].key))
                    continue;
                char *p = (char *)c + fields[i].off;
                switch (fields[i].type) {
                case F_BOOL: *(bool *)p = v != 0; break;
                case F_INT:  *(int *)p = (int)v; break;
                case F_U32:  *(uint32_t *)p = (uint32_t)v; break;
                }
            }
        }
    }
    fclose(f);
    for (int i = 0; i < FF800_CR_NROLES; i++)
        ff800_monitor_assign(mon, i, cr[i]);
    ff800_monitor_cue_to(mon, cue);
    ff800_monitor_speaker_b(mon, spk_b);
    if (tb >= 0)
        for (int i = 0; i < FF800_NCH; i++)
            mon->tb_out[i] = (tb >> i) & 1;
    ff800_monitor_tb_input(mon, tb_in);
    ff800_monitor_tb_dim(mon, tb_dim);
    ff800_monitor_dim_db(mon, dim_db);
    ff800_monitor_dim(mon, dim);
    ff800_monitor_mono(mon, mono);
    ff800_monitor_ext_in(mon, ext_in);
    ff800_monitor_ext(mon, ext);
    if (ext_gain >= 0)
        ff800_monitor_ext_gain(mon, (int32_t)ext_gain);
    if (recall >= 0)
        ff800_monitor_recall(mon, (int32_t)recall);
    return 0;
}

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

int ff800_lock(void)
{
    char path[512];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && *rt) snprintf(path, sizeof path, "%s/ember800.lock", rt);
    else           snprintf(path, sizeof path, "/tmp/ember800-%u.lock", (unsigned)getuid());
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) { close(fd); return -1; }
    return fd;
}
