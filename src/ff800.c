/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
#include "ff800.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* --- addresses (FFADO fireface_def.h) ------------------------------------ */
#define RME_VENDOR              0x000a35
#define FF800_UNIT_VERSION      0x000001

#define FF800_CONF_REG          0xfc88f014ULL      /* CR0..CR2, 3 quadlets */
#define FF800_REVISION_REG      0x200000100ULL
#define FF_STATUS_REG0          0x801c0000ULL
#define FF_MIXER_RAM            0x80080000ULL
#define FF_OUTPUT_REC_MASK      0x801c0080ULL      /* 28 quadlets, 1 = loopback */
#define FF800_MIXER_ROW         0x80               /* bytes per source row */
#define FF800_MIXER_OUTPUT_OFS  0x1f80

#define FLASH_SETTINGS_ADDR     0x3000f0000ULL
#define FLASH_MIXER_SHADOW_ADDR 0x3000e0000ULL
#define FLASH_MIXER_SHADOW_SIZE 0x2000
#define FLASH_MIXER_VOLUME_ADDR 0x3000e2000ULL
#define FLASH_MIXER_ARRAY_SIZE  0x800              /* bytes */
#define FLASH_SECTOR_SIZE       256                /* bytes */
#define FLASH_ERASE_SETTINGS    0x3fffffff0ULL
#define FLASH_ERASE_VOLUME      0x3fffffff4ULL
#define FLASH_ROW               32                 /* u16 elements per mixer row */
#define FLASH_0DB_VOL           0x323
#define FLASH_INVALID           0xffffffffu
#define FLASH_BUSY_RETRIES      25
#define SR1_FLASH_READY         0x40000000u

/* --- CR bits (FF800 subset) ---------------------------------------------- */
#define CR0_PHANTOM7            0x00000001
#define CR0_PHANTOM8            0x00000080
#define CR0_PHANTOM9            0x00000002
#define CR0_PHANTOM10           0x00000100
#define CR0_FILTER_LED          0x00000004
#define CR0_DRIVE_LED           0x00000200
#define CR0_ILED_LOGAIN         0x00000008
#define CR0_ILED_4DBU           0x00000010
#define CR0_ILED_M10DBV         0x00000020
#define CR0_OLED_HIGAIN         0x00000400
#define CR0_OLED_4DBU           0x00000800
#define CR0_OLED_M10DBV         0x00001000

#define CR1_ILEVEL_LOGAIN       0x00000000
#define CR1_ILEVEL_4DBU         0x00000002
#define CR1_ILEVEL_M10DBV       0x00000003
#define CR1_OLEVEL_M10DBV       0x00000008
#define CR1_OLEVEL_HIGAIN       0x00000010
#define CR1_OLEVEL_4DBU         0x00000018
#define CR1_IN1_REAR            0x00000004
#define CR1_IN7_FRONT           0x00000020
#define CR1_IN7_REAR            0x00000040
#define CR1_IN8_FRONT           0x00000080
#define CR1_IN8_REAR            0x00000100
#define CR1_DRIVE_OFF           0x00000200
#define CR1_IN1_FRONT_FILTER    0x00000400
#define CR1_IN1_FRONT           0x00000800

#define CR2_CLOCK_MASTER        0x00000001
#define CR2_FREQ_BITS           0x0000001e         /* always set */
#define CR2_SPDIF_OUT_PRO       0x00000020
#define CR2_SPDIF_OUT_EMP       0x00000040
#define CR2_SPDIF_OUT_NONAUDIO  0x00000080
#define CR2_SPDIF_OUT_OPTICAL   0x00000100
#define CR2_SPDIF_IN_OPTICAL    0x00000200
#define CR2_SYNC_ADAT1          0x00000000
#define CR2_SYNC_ADAT2          0x00000400
#define CR2_SYNC_SPDIF          0x00000c00
#define CR2_SYNC_WCLK           0x00001000
#define CR2_SYNC_TCO            0x00001400
#define CR2_WCLK_1X             0x00002000
#define CR2_DISABLE_LIMITER     0x00010000
#define CR2_DROP_AND_STOP       0x80000000

/* --- flash settings layout (FF_device_flash_settings_t), quadlet index --- */
enum {
    FL_SPDIF_IN_MODE = 4, FL_SPDIF_OUT_EMP = 5, FL_SPDIF_OUT_PRO = 6,
    FL_CLOCK_MODE = 7, FL_SPDIF_OUT_NONAUDIO = 8, FL_SYNC_REF = 9,
    FL_SPDIF_OUT_MODE = 10, FL_TMS = 22, FL_LIMIT_BW = 26, FL_STOP_ON_DROPOUT = 28,
    FL_INPUT_LEVEL = 29, FL_OUTPUT_LEVEL = 30, FL_MIC_PLUG0 = 31, FL_MIC_PLUG1 = 32,
    FL_PHANTOM0 = 33, FL_INSTR_PLUG = 37, FL_FILTER = 38, FL_FUZZ = 39,
    FL_SAMPLE_RATE = 43, FL_WCLK_SINGLE = 46, FL_P12DB_AN0 = 49,
};
#define FL_SPDIF_COAX     1   /* spdif_input_mode */
#define FL_SPDIF_OPTICAL  1   /* spdif_output_mode */

/* ------------------------------------------------------------------------- */

int ff800_open(struct ff800 *d, const char *path)
{
    memset(d, 0, sizeof(*d));
    d->fw.fd = -1;
    if (path)
        snprintf(d->path, sizeof(d->path), "%s", path);
    else if (fw_find(RME_VENDOR, FF800_UNIT_VERSION, d->path, sizeof(d->path)) != 0)
        return -ENODEV;
    ff800_config_default(&d->cfg);
    ff800_mixer_default(&d->mix);
    return fw_open(&d->fw, d->path);
}

void ff800_close(struct ff800 *d)
{
    fw_close(&d->fw);
}

int ff800_read_revision(struct ff800 *d, uint32_t *rev)
{
    return fw_read(&d->fw, FF800_REVISION_REG, rev, 1);
}

#define FF800_METER_ADDR   0x80100000ULL
#define FF800_METER_QUADS  252        /* 8*(28+56) + 4*(28*3) bytes */
#define FF800_METER_LAST   168        /* quadlet index of the region we use */

int ff800_read_meters(struct ff800 *d, struct ff800_meters *m)
{
    uint32_t q[FF800_METER_QUADS];
    int r = fw_read(&d->fw, FF800_METER_ADDR, q, FF800_METER_QUADS);
    if (r < 0)
        return r;
    /* Low byte carries an overload ratio when saturated; mask it off. */
    for (int i = 0; i < FF800_NCH; i++) {
        m->input[i]    = q[FF800_METER_LAST + i] & FF800_METER_MAX;
        m->playback[i] = q[FF800_METER_LAST + FF800_NCH + i] & FF800_METER_MAX;
        m->output[i]   = q[FF800_METER_LAST + 2 * FF800_NCH + i] & FF800_METER_MAX;
    }
    return 0;
}

static int sync_state(uint32_t v, uint32_t lock, uint32_t sync)
{
    return (v & sync) ? 2 : (v & lock) ? 1 : 0;
}

static unsigned decode_rate(unsigned code)
{
    static const unsigned rates[16] = {
        0, 32000, 44100, 48000, 64000, 88200, 96000, 128000, 176400, 192000 };
    return code < 16 ? rates[code] : 0;
}

const unsigned ff800_rates[9] = { 32000, 44100, 48000, 64000, 88200, 96000, 128000, 176400, 192000 };

/* SR1 bits 1..4: the rate the clock is set to (as snd-fireface reads it) */
static unsigned clock_rate_of(uint32_t sr1)
{
    static const uint32_t code[9] = { 0x02, 0x00, 0x06, 0x0a, 0x08, 0x0e, 0x12, 0x10, 0x16 };
    for (int i = 0; i < 9; i++)
        if ((sr1 & 0x1e) == code[i])
            return ff800_rates[i];
    return 0;
}

/* Writing the rate: the STF register at the start of the command window
 * (snd-fireface writes it before streaming; FFADO uses its stream-init
 * block at 0x2_0000_001c instead). */
#define FF800_STF_REG           0xfc88f000ULL

int ff800_set_rate(struct ff800 *d, unsigned rate)
{
    int i;
    for (i = 0; i < 9 && ff800_rates[i] != rate; i++) ;
    if (i == 9)
        return -EINVAL;
    uint32_t q = rate;
    int r = fw_write(&d->fw, FF800_STF_REG, &q, 1);
    if (r == 0)
        d->cfg.sample_rate = rate;
    return r;
}

int ff800_read_status(struct ff800 *d, struct ff800_status *st)
{
    uint32_t s[2];
    int r = fw_read(&d->fw, FF_STATUS_REG0, s, 2);
    if (r < 0)
        return r;

    memset(st, 0, sizeof(*st));
    st->raw[0] = s[0];
    st->raw[1] = s[1];
    st->rate = (s[0] & 0x3ff) * 250;
    st->master = s[1] & 0x1;
    st->clock_rate = clock_rate_of(s[1]);
    switch (s[0] & 0x01c00000) {
    case 0x00000000: st->autosync_src = FF800_SYNC_ADAT1; break;
    case 0x00400000: st->autosync_src = FF800_SYNC_ADAT2; break;
    case 0x00c00000: st->autosync_src = FF800_SYNC_SPDIF; break;
    case 0x01000000: st->autosync_src = FF800_SYNC_WCLK;  break;
    case 0x01400000: st->autosync_src = FF800_SYNC_TCO;   break;
    default:         st->autosync_src = -1;
    }
    /* Frequency fields: 1=32k 2=44.1k 3=48k 4=64k 5=88.2k 6=96k 7=128k 8=176.4k 9=192k */
    st->autosync_rate = decode_rate((s[0] >> 25) & 0xf);
    st->spdif_rate = decode_rate((s[0] >> 14) & 0xf);
    st->adat1 = sync_state(s[0], 0x00000400, 0x00001000);
    st->adat2 = sync_state(s[0], 0x00000800, 0x00002000);
    st->spdif = sync_state(s[0], 0x00100000, 0x00040000);
    st->wclk  = sync_state(s[0], 0x40000000, 0x20000000);
    st->tco   = sync_state(s[1], 0x00800000, 0x00400000);
    return 0;
}

/* --- configuration registers --------------------------------------------- */

void ff800_config_default(struct ff800_config *c)
{
    /* FFADO's fallback when the flash is unusable */
    memset(c, 0, sizeof(*c));
    c->input_level = FF800_IN_LOGAIN;
    c->output_level = FF800_OUT_HIGAIN;
    c->plug[0] = c->plug[1] = c->plug[2] = FF800_PLUG_FRONT;
    c->instr_limiter = true;
    c->clock_mode = FF800_CLOCK_MASTER;
    c->sync_ref = FF800_SYNC_WCLK;
    c->word_clock_single_speed = true;
    c->sample_rate = 44100;
}

void ff800_build_cr(const struct ff800_config *c, uint32_t cr[3])
{
    uint32_t d0 = 0, d1 = 0, d2 = 0;

    if (c->phantom[0]) d0 |= CR0_PHANTOM7;
    if (c->phantom[1]) d0 |= CR0_PHANTOM8;
    if (c->phantom[2]) d0 |= CR0_PHANTOM9;
    if (c->phantom[3]) d0 |= CR0_PHANTOM10;

    switch (c->input_level) {
    case FF800_IN_LOGAIN: d1 |= CR1_ILEVEL_LOGAIN; d0 |= CR0_ILED_LOGAIN; break;
    case FF800_IN_P4DBU:  d1 |= CR1_ILEVEL_4DBU;   d0 |= CR0_ILED_4DBU;   break;
    case FF800_IN_M10DBV: d1 |= CR1_ILEVEL_M10DBV; d0 |= CR0_ILED_M10DBV; break;
    }
    switch (c->output_level) {
    case FF800_OUT_HIGAIN: d1 |= CR1_OLEVEL_HIGAIN; d0 |= CR0_OLED_HIGAIN; break;
    case FF800_OUT_P4DBU:  d1 |= CR1_OLEVEL_4DBU;   d0 |= CR0_OLED_4DBU;   break;
    case FF800_OUT_M10DBV: d1 |= CR1_OLEVEL_M10DBV; d0 |= CR0_OLED_M10DBV; break;
    }

    if (c->plug[FF800_PLUG_IN7] & FF800_PLUG_FRONT) d1 |= CR1_IN7_FRONT;
    if (c->plug[FF800_PLUG_IN7] & FF800_PLUG_REAR)  d1 |= CR1_IN7_REAR;
    if (c->plug[FF800_PLUG_IN8] & FF800_PLUG_FRONT) d1 |= CR1_IN8_FRONT;
    if (c->plug[FF800_PLUG_IN8] & FF800_PLUG_REAR)  d1 |= CR1_IN8_REAR;

    if (c->instr_filter) d0 |= CR0_FILTER_LED;
    if (c->plug[FF800_PLUG_IN1] & FF800_PLUG_REAR)
        d1 |= CR1_IN1_REAR;
    /* Input 1 "front" uses a different bit depending on the filter setting */
    if (c->plug[FF800_PLUG_IN1] & FF800_PLUG_FRONT)
        d1 |= c->instr_filter ? CR1_IN1_FRONT_FILTER : CR1_IN1_FRONT;

    if (c->instr_drive) d0 |= CR0_DRIVE_LED;
    else                d1 |= CR1_DRIVE_OFF;

    if (c->spdif_out_emphasis) d2 |= CR2_SPDIF_OUT_EMP;
    if (c->spdif_out_pro)      d2 |= CR2_SPDIF_OUT_PRO;
    if (c->spdif_out_nonaudio) d2 |= CR2_SPDIF_OUT_NONAUDIO;
    if (c->spdif_out_optical)  d2 |= CR2_SPDIF_OUT_OPTICAL;
    if (c->spdif_in_optical)   d2 |= CR2_SPDIF_IN_OPTICAL;
    if (c->clock_mode == FF800_CLOCK_MASTER) d2 |= CR2_CLOCK_MASTER;
    if (c->word_clock_single_speed) d2 |= CR2_WCLK_1X;

    switch (c->sync_ref) {
    case FF800_SYNC_ADAT1: d2 |= CR2_SYNC_ADAT1; break;
    case FF800_SYNC_ADAT2: d2 |= CR2_SYNC_ADAT2; break;
    case FF800_SYNC_SPDIF: d2 |= CR2_SYNC_SPDIF; break;
    case FF800_SYNC_WCLK:  d2 |= CR2_SYNC_WCLK;  break;
    case FF800_SYNC_TCO:   d2 |= CR2_SYNC_TCO;   break;
    }

    d2 |= CR2_FREQ_BITS | CR2_DROP_AND_STOP;

    /* The limiter can only be disabled when input 1 uses the front jack only */
    if (!c->instr_limiter && c->plug[FF800_PLUG_IN1] == FF800_PLUG_FRONT)
        d2 |= CR2_DISABLE_LIMITER;

    cr[0] = d0;
    cr[1] = d1;
    cr[2] = d2;
}

int ff800_apply_config(struct ff800 *d)
{
    uint32_t cr[3];
    ff800_build_cr(&d->cfg, cr);
    return fw_write(&d->fw, FF800_CONF_REG, cr, 3);
}

/* --- matrix mixer -------------------------------------------------------- */

void ff800_mixer_default(struct ff800_mixer *m)
{
    /* FFADO default: no input monitoring, playback N -> output N at 0 dB */
    memset(m, 0, sizeof(*m));
    for (int i = 0; i < FF800_NCH; i++) {
        m->playback[i][i] = FF800_GAIN_0DB;
        m->output[i] = FF800_GAIN_0DB;
    }
}

static uint64_t mixer_addr(int kind, int src, int dst)
{
    if (kind == FF800_MIX_OUTPUT)
        return FF_MIXER_RAM + FF800_MIXER_OUTPUT_OFS + 4 * src;
    return FF_MIXER_RAM + dst * 2 * FF800_MIXER_ROW
         + (kind == FF800_MIX_PLAYBACK ? FF800_MIXER_ROW : 0) + 4 * src;
}

/* Value actually sent to the hardware, taking mute/invert into account */
static int32_t hw_value(int32_t gain, uint8_t flags)
{
    if (flags & FF800_MF_MUTE)
        gain = 0;
    if (flags & FF800_MF_INVERT) {
        /* 0 -> -1 avoids a loud transient in the hardware (FFADO note) */
        if (gain == 0)
            gain = 1;
        gain = -gain;
    }
    return gain;
}

static int valid_elem(int kind, int src, int dst)
{
    if (src < 0 || src >= FF800_NCH)
        return 0;
    if (kind == FF800_MIX_OUTPUT)
        return 1;
    return (kind == FF800_MIX_INPUT || kind == FF800_MIX_PLAYBACK) &&
           dst >= 0 && dst < FF800_NCH;
}

static void elem_ptrs(struct ff800_mixer *m, int kind, int src, int dst,
                      int32_t **gain, uint8_t **flags)
{
    switch (kind) {
    case FF800_MIX_INPUT:
        *gain = &m->input[dst][src];
        *flags = &m->input_flags[dst][src];
        break;
    case FF800_MIX_PLAYBACK:
        *gain = &m->playback[dst][src];
        *flags = &m->playback_flags[dst][src];
        break;
    default:
        *gain = &m->output[src];
        *flags = &m->output_flags[src];
    }
}

static bool in_pair(int ch, int first) { return first >= 0 && (ch == first || ch == first + 1); }

static bool has_b(const struct ff800_monitor *mon)
{
    return mon && mon->out[FF800_CR_MAIN] >= 0 && mon->out[FF800_CR_MAIN_B] >= 0;
}

static int cue_target(const struct ff800_monitor *mon)
{
    return mon && mon->cue >= 0 ? mon->out[mon->cue_to] : -1;
}

static bool is_cued(const struct ff800_monitor *mon, int ch)
{
    return mon && mon->cue >= 0 && ch >= mon->cue && ch < mon->cue + mon->cue_n;
}

static int32_t send_value(struct ff800 *d, int kind, int src, int ch, bool cue)
{
    int32_t *g;
    uint8_t *f;
    const struct ff800_monitor *mon = d->mon;
    if (has_b(mon) && mon->speaker_b && in_pair(ch, mon->out[FF800_CR_MAIN_B]))
        ch = mon->out[FF800_CR_MAIN] + (ch - mon->out[FF800_CR_MAIN_B]);   /* Main B plays the Main submix */
    const int t = cue ? cue_target(mon) : -1;
    if (in_pair(ch, t)) {                                                  /* the cued output, after its fader */
        const int c = mon->cue + (mon->cue_n == 2 ? ch - t : 0);
        const int32_t fader = d->mix.output_flags[c] & FF800_MF_MUTE ? 0 : d->mix.output[c];
        const int64_t v = (int64_t)send_value(d, kind, src, c, false) * fader / FF800_GAIN_0DB;
        return (int32_t)(v > FF800_GAIN_MAX ? FF800_GAIN_MAX : v < -FF800_GAIN_MAX ? -FF800_GAIN_MAX : v);
    }
    if (mon && mon->ext && in_pair(ch, mon->out[FF800_CR_MAIN]))            /* Ext. In replaces the Main mix */
        return kind == FF800_MIX_INPUT && src == mon->ext_in + (ch - mon->out[FF800_CR_MAIN]) ? mon->ext_gain : 0;
    elem_ptrs(&d->mix, kind, src, ch, &g, &f);
    return hw_value(*g, *f);
}

static int write_elem(struct ff800 *d, int kind, int src, int dst)
{
    const struct ff800_monitor *mon = d->mon;
    if (kind != FF800_MIX_OUTPUT) {
        int32_t v = send_value(d, kind, src, dst, true);
        const int m = mon && mon->mono ? ff800_monitor_main(mon) : -1;
        if (in_pair(dst, m))
            v = (send_value(d, kind, src, m, true) + send_value(d, kind, src, m + 1, true)) / 2;
        if (mon && mon->tb_input >= 0) {
            const bool talking = mon->talkback && mon->tb_out[dst];
            if (kind == FF800_MIX_INPUT && src == mon->tb_input)       /* the mic: only on TB outputs while talking */
                v = talking ? hw_value(d->mix.input[dst][src], d->mix.input_flags[dst][src]) : 0;
            else if (talking)
                v = mon->tb_dim >= 99 ? 0 : (int32_t)lround(v * pow(10.0, -mon->tb_dim / 20.0));
        }
        return fw_write1(&d->fw, mixer_addr(kind, src, dst), (uint32_t)v);
    }
    int32_t *g;
    uint8_t *f;
    elem_ptrs(&d->mix, kind, src, dst, &g, &f);
    const bool silent = has_b(mon) && in_pair(src, mon->out[mon->speaker_b ? FF800_CR_MAIN : FF800_CR_MAIN_B]);
    int32_t v = silent ? 0 : hw_value(*g, *f);
    if (mon && mon->dim && in_pair(src, ff800_monitor_main(mon)))
        v = mon->dim_db >= 99 ? 0 : (int32_t)lround(v * pow(10.0, -mon->dim_db / 20.0));
    return fw_write1(&d->fw, mixer_addr(kind, src, dst), (uint32_t)v);
}

static int write_sends(struct ff800 *d, int ch)
{
    int r = 0;
    for (int src = 0; src < FF800_NCH && r == 0; src++)
        if ((r = write_elem(d, FF800_MIX_INPUT, src, ch)) == 0)
            r = write_elem(d, FF800_MIX_PLAYBACK, src, ch);
    return r;
}

static int write_linked(struct ff800 *d, int kind, int src, int dst)
{
    int r = write_elem(d, kind, src, dst);
    const struct ff800_monitor *mon = d->mon;
    if (r < 0 || !mon)
        return r;
    const int t = cue_target(mon);
    const int b = has_b(mon) && mon->speaker_b ? mon->out[FF800_CR_MAIN_B] : -1;
    if (kind == FF800_MIX_OUTPUT) {
        if (!is_cued(mon, src))
            return r;
        for (int k = 0; k < 2 && r == 0; k++)                 /* the cue level follows its fader */
            r = write_sends(d, t + k);
        for (int k = 0; k < 2 && r == 0 && b >= 0 && t == mon->out[FF800_CR_MAIN]; k++)
            r = write_sends(d, b + k);
        return r;
    }
    const int firsts[3] = { mon->out[FF800_CR_MAIN], b, t };
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 2 && firsts[i] >= 0 && r == 0; k++)
            if (firsts[i] + k != dst)
                r = write_elem(d, kind, src, firsts[i] + k);
    return r;
}

int ff800_apply_output(struct ff800 *d, int ch)
{
    int r;
    if (ch < 0 || ch >= FF800_NCH)
        return -EINVAL;
    if ((r = write_sends(d, ch)) < 0)
        return r;
    return write_elem(d, FF800_MIX_OUTPUT, ch, 0);
}

/* Loopback switches: one quadlet per output channel, always written as a
 * whole block (as FFADO does). */
static int write_loopback(struct ff800 *d)
{
    uint32_t q[FF800_NCH];
    for (int ch = 0; ch < FF800_NCH; ch++)
        q[ch] = (d->mix.output_flags[ch] & FF800_MF_LOOPBACK) != 0;
    return fw_write(&d->fw, FF_OUTPUT_REC_MASK, q, FF800_NCH);
}

int ff800_set_gain(struct ff800 *d, int kind, int src, int dst, int32_t gain)
{
    int32_t *g;
    uint8_t *f;
    if (!valid_elem(kind, src, dst))
        return -EINVAL;
    if (gain < 0) gain = 0;
    if (gain > FF800_GAIN_MAX) gain = FF800_GAIN_MAX;
    elem_ptrs(&d->mix, kind, src, dst, &g, &f);
    *g = gain;
    return write_linked(d, kind, src, dst);
}

int ff800_set_flags(struct ff800 *d, int kind, int src, int dst, uint8_t flags)
{
    int32_t *g;
    uint8_t *f;
    if (!valid_elem(kind, src, dst))
        return -EINVAL;
    if (kind == FF800_MIX_OUTPUT)
        flags &= FF800_MF_MUTE | FF800_MF_LOOPBACK;
    else
        flags &= FF800_MF_MUTE | FF800_MF_INVERT;
    elem_ptrs(&d->mix, kind, src, dst, &g, &f);
    uint8_t changed = *f ^ flags;
    *f = flags;
    int r = 0;
    if (changed & FF800_MF_LOOPBACK)
        r = write_loopback(d);
    if (r == 0 && changed != FF800_MF_LOOPBACK)
        r = write_linked(d, kind, src, dst);
    return r;
}

int ff800_apply_mixer(struct ff800 *d)
{
    int r;
    if ((r = write_loopback(d)) < 0)
        return r;
    for (int dst = 0; dst < FF800_NCH; dst++)
        for (int src = 0; src < FF800_NCH; src++) {
            if ((r = write_elem(d, FF800_MIX_INPUT, src, dst)) < 0)
                return r;
            if ((r = write_elem(d, FF800_MIX_PLAYBACK, src, dst)) < 0)
                return r;
        }
    for (int ch = 0; ch < FF800_NCH; ch++)
        if ((r = write_elem(d, FF800_MIX_OUTPUT, ch, 0)) < 0)
            return r;
    return 0;
}

double ff800_gain_to_db(int32_t gain)
{
    if (gain < 0)
        gain = -gain;
    if (gain == 0)
        return -INFINITY;
    return 20.0 * log10(gain / 32768.0);
}

int32_t ff800_db_to_gain(double db)
{
    if (isinf(db) && db < 0)
        return 0;
    double g = 32768.0 * pow(10.0, db / 20.0);
    if (g > FF800_GAIN_MAX)
        return FF800_GAIN_MAX;
    if (g < 1.0)
        return 0;
    return (int32_t)lround(g);
}

static const char *const in_names[FF800_NCH] = {
    "AN1", "AN2", "AN3", "AN4", "AN5", "AN6", "AN7", "AN8", "AN9", "AN10",
    "SPDIF.L", "SPDIF.R",
    "A1.1", "A1.2", "A1.3", "A1.4", "A1.5", "A1.6", "A1.7", "A1.8",
    "A2.1", "A2.2", "A2.3", "A2.4", "A2.5", "A2.6", "A2.7", "A2.8" };
static const char *const out_names[FF800_NCH] = {
    "AN1", "AN2", "AN3", "AN4", "AN5", "AN6", "AN7", "AN8", "PH.L", "PH.R",
    "SPDIF.L", "SPDIF.R",
    "A1.1", "A1.2", "A1.3", "A1.4", "A1.5", "A1.6", "A1.7", "A1.8",
    "A2.1", "A2.2", "A2.3", "A2.4", "A2.5", "A2.6", "A2.7", "A2.8" };

const char *ff800_input_name(int ch)
{
    return ch >= 0 && ch < FF800_NCH ? in_names[ch] : "?";
}

const char *ff800_output_name(int ch)
{
    return ch >= 0 && ch < FF800_NCH ? out_names[ch] : "?";
}

/* --- flash --------------------------------------------------------------- */

static int flash_wait(struct ff800 *d, unsigned delay_ms)
{
    struct timespec ts = { delay_ms / 1000, (long)(delay_ms % 1000) * 1000000L };
    for (int i = 0; i < FLASH_BUSY_RETRIES; i++) {
        uint32_t sr1;
        nanosleep(&ts, NULL);
        int r = fw_read(&d->fw, FF_STATUS_REG0 + 4, &sr1, 1);
        if (r < 0)
            return r;
        if (sr1 & SR1_FLASH_READY)
            return 0;
    }
    return -ETIMEDOUT;
}

static int flash_erase(struct ff800 *d, uint64_t reg)
{
    int r = fw_write1(&d->fw, reg, 0);
    if (r < 0)
        return r;
    if ((r = flash_wait(d, 500)) < 0)
        return r;
    struct timespec ts = { 0, 20000000L };    /* other drivers wait 20 ms more */
    nanosleep(&ts, NULL);
    return 0;
}

static int flash_write(struct ff800 *d, uint64_t addr, const uint32_t *q, size_t n)
{
    while (n > 0) {
        size_t c = n > FLASH_SECTOR_SIZE / 4 ? FLASH_SECTOR_SIZE / 4 : n;
        int r = fw_write(&d->fw, addr, q, c);
        if (r < 0)
            return r;
        if ((r = flash_wait(d, 5)) < 0)
            return r;
        q += c;
        addr += 4 * c;
        n -= c;
    }
    return 0;
}

/* Read flash back and compare with what should be there */
static int flash_compare(struct ff800 *d, uint64_t addr, const uint32_t *q, size_t n)
{
    uint32_t got[FLASH_SECTOR_SIZE / 4];
    while (n > 0) {
        size_t c = n > FLASH_SECTOR_SIZE / 4 ? FLASH_SECTOR_SIZE / 4 : n;
        int r = fw_read(&d->fw, addr, got, c);
        if (r < 0)
            return r;
        if (memcmp(got, q, 4 * c) != 0)
            return FF800_E_VERIFY;
        q += c;
        addr += 4 * c;
        n -= c;
    }
    return 0;
}

const char *ff800_strerror(int err)
{
    return err == FF800_E_VERIFY ? "data read back from flash differs" : fw_strerror(err);
}

int ff800_flash_read_raw_settings(struct ff800 *d, uint32_t *buf)
{
    return fw_read(&d->fw, FLASH_SETTINGS_ADDR, buf, FF800_FLASH_SETTINGS_QUADS);
}

static int plug_from_flash(uint32_t v)
{
    /* flash: 0=rear 1=front 2=both; +1 gives the bitmask */
    return v <= 2 ? (int)v + 1 : FF800_PLUG_FRONT;
}

int ff800_flash_read_config(struct ff800 *d, struct ff800_config *c)
{
    uint32_t f[FF800_FLASH_SETTINGS_QUADS];
    int r = ff800_flash_read_raw_settings(d, f);
    if (r < 0)
        return r;

    ff800_config_default(c);
    for (int i = 0; i < 4; i++)
        c->phantom[i] = f[FL_PHANTOM0 + i] == 1;
    if (f[FL_INPUT_LEVEL] <= FF800_IN_P4DBU)
        c->input_level = (int)f[FL_INPUT_LEVEL];
    if (f[FL_OUTPUT_LEVEL] <= FF800_OUT_HIGAIN)
        c->output_level = (int)f[FL_OUTPUT_LEVEL];
    c->plug[FF800_PLUG_IN1] = plug_from_flash(f[FL_INSTR_PLUG]);
    c->plug[FF800_PLUG_IN7] = plug_from_flash(f[FL_MIC_PLUG0]);
    c->plug[FF800_PLUG_IN8] = plug_from_flash(f[FL_MIC_PLUG1]);
    c->instr_drive = f[FL_FUZZ] == 1;
    c->instr_filter = f[FL_FILTER] == 1;
    c->instr_limiter = f[FL_P12DB_AN0] == 0;
    c->clock_mode = f[FL_CLOCK_MODE] == 1 ? FF800_CLOCK_AUTOSYNC : FF800_CLOCK_MASTER;
    /* An unset sync_ref behaves as ADAT1 in FFADO (no CR2 sync bits) */
    c->sync_ref = f[FL_SYNC_REF] <= FF800_SYNC_TCO ? (int)f[FL_SYNC_REF] : FF800_SYNC_ADAT1;
    c->spdif_in_optical = f[FL_SPDIF_IN_MODE] != FL_SPDIF_COAX;
    c->spdif_out_optical = f[FL_SPDIF_OUT_MODE] == FL_SPDIF_OPTICAL;
    c->spdif_out_emphasis = f[FL_SPDIF_OUT_EMP] == 1;
    c->spdif_out_pro = f[FL_SPDIF_OUT_PRO] == 1;
    c->spdif_out_nonaudio = f[FL_SPDIF_OUT_NONAUDIO] == 1;
    c->word_clock_single_speed = f[FL_WCLK_SINGLE] == 1;
    c->limit_bandwidth = f[FL_LIMIT_BW] <= 3 ? f[FL_LIMIT_BW] : 0;
    c->tms = f[FL_TMS];
    c->stop_on_dropout = f[FL_STOP_ON_DROPOUT];
    c->sample_rate = f[FL_SAMPLE_RATE];
    return 0;
}

/* The settings block as a save of c would write it */
static int config_image(struct ff800 *d, const struct ff800_config *c, uint32_t *f)
{
    /* Start from the current flash contents so that fields we don't model
     * (FFADO zeroes them) are preserved. */
    int r = ff800_flash_read_raw_settings(d, f);
    if (r < 0)
        return r;

    for (int i = 0; i < 4; i++)
        f[FL_PHANTOM0 + i] = c->phantom[i];
    f[FL_INPUT_LEVEL] = (uint32_t)c->input_level;
    f[FL_OUTPUT_LEVEL] = (uint32_t)c->output_level;
    f[FL_INSTR_PLUG] = (uint32_t)c->plug[FF800_PLUG_IN1] - 1;
    f[FL_MIC_PLUG0] = (uint32_t)c->plug[FF800_PLUG_IN7] - 1;
    f[FL_MIC_PLUG1] = (uint32_t)c->plug[FF800_PLUG_IN8] - 1;
    f[FL_FUZZ] = c->instr_drive;
    f[FL_FILTER] = c->instr_filter;
    f[FL_P12DB_AN0] = (!c->instr_limiter && c->plug[FF800_PLUG_IN1] == FF800_PLUG_FRONT);
    f[FL_CLOCK_MODE] = (uint32_t)c->clock_mode;
    f[FL_SYNC_REF] = (uint32_t)c->sync_ref;
    f[FL_SPDIF_IN_MODE] = c->spdif_in_optical ? 0 : FL_SPDIF_COAX;
    f[FL_SPDIF_OUT_MODE] = c->spdif_out_optical ? FL_SPDIF_OPTICAL : 0;
    f[FL_SPDIF_OUT_EMP] = c->spdif_out_emphasis;
    f[FL_SPDIF_OUT_PRO] = c->spdif_out_pro;
    f[FL_SPDIF_OUT_NONAUDIO] = c->spdif_out_nonaudio;
    f[FL_WCLK_SINGLE] = c->word_clock_single_speed;
    f[FL_LIMIT_BW] = c->limit_bandwidth;
    f[FL_TMS] = c->tms;
    f[FL_STOP_ON_DROPOUT] = c->stop_on_dropout;
    f[FL_SAMPLE_RATE] = c->sample_rate;

    return 0;
}

int ff800_flash_write_config(struct ff800 *d, const struct ff800_config *c)
{
    uint32_t f[FF800_FLASH_SETTINGS_QUADS];
    int r;
    if ((r = config_image(d, c, f)) < 0)
        return r;
    if ((r = flash_erase(d, FLASH_ERASE_SETTINGS)) < 0)
        return r;
    if ((r = flash_write(d, FLASH_SETTINGS_ADDR, f, FF800_FLASH_SETTINGS_QUADS)) < 0)
        return r;
    return flash_compare(d, FLASH_SETTINGS_ADDR, f, FF800_FLASH_SETTINGS_QUADS);
}

int ff800_flash_check_config(struct ff800 *d, const struct ff800_config *c)
{
    uint32_t f[FF800_FLASH_SETTINGS_QUADS];
    int r;
    if ((r = config_image(d, c, f)) < 0)
        return r;
    return flash_compare(d, FLASH_SETTINGS_ADDR, f, FF800_FLASH_SETTINGS_QUADS);
}

/* Flash stores the mixer as volume (0..1023, sum of a stereo pair) + pan. */
static int32_t flashvol2fader(unsigned v)
{
    if (v == FLASH_0DB_VOL)
        return FF800_GAIN_0DB;
    double f = 0x10000 * (exp(3.0 * v / 1023.0) - 1.0) / (exp(3.0) - 1.0);
    return f > FF800_GAIN_MAX ? FF800_GAIN_MAX : (int32_t)f;
}

static unsigned fader2flashvol(int32_t f)
{
    double v = (1023.0 / 3.0) * log(f * (exp(3.0) - 1.0) / 0x10000 + 1.0);
    return v > 1023.0 ? 1023u : (unsigned)v;
}

static void flash2faders(unsigned vol, unsigned pan, int32_t *f0, int32_t *f1)
{
    double v = flashvol2fader(vol);
    if (pan > 256)
        pan = 128;
    *f0 = (int32_t)(v * (1.0 - pan / 256.0));
    *f1 = (int32_t)(v * (pan / 256.0));
}

static void faders2flash(int32_t f0, int32_t f1, uint16_t *vol, uint16_t *pan)
{
    int32_t v = f0 + f1;
    if (v <= 0) {
        *vol = 0;
        *pan = 128;
        return;
    }
    *pan = (uint16_t)(256.0 * f1 / v);
    *vol = (uint16_t)fader2flashvol(v);
}

/* u16 arrays are stored little-endian, two per quadlet */
static void quads_to_u16(const uint32_t *q, uint16_t *u, size_t nq)
{
    for (size_t i = 0; i < nq; i++) {
        u[2 * i] = q[i] & 0xffff;
        u[2 * i + 1] = q[i] >> 16;
    }
}

static void u16_to_quads(const uint16_t *u, uint32_t *q, size_t nq)
{
    for (size_t i = 0; i < nq; i++)
        q[i] = u[2 * i] | ((uint32_t)u[2 * i + 1] << 16);
}

#define ARR_QUADS (FLASH_MIXER_ARRAY_SIZE / 4)
#define SEC_QUADS (FLASH_SECTOR_SIZE / 4)

int ff800_flash_read_mixer(struct ff800 *d, struct ff800_mixer *m)
{
    uint32_t q[ARR_QUADS];
    uint16_t vol[2 * ARR_QUADS], pan[2 * ARR_QUADS], out[2 * SEC_QUADS];
    uint64_t addr = FLASH_MIXER_VOLUME_ADDR;
    int r;

    if ((r = fw_read(&d->fw, addr, q, ARR_QUADS)) < 0)
        return r;
    quads_to_u16(q, vol, ARR_QUADS);
    addr += FLASH_MIXER_ARRAY_SIZE;
    if ((r = fw_read(&d->fw, addr, q, ARR_QUADS)) < 0)
        return r;
    quads_to_u16(q, pan, ARR_QUADS);
    addr += FLASH_MIXER_ARRAY_SIZE;
    if ((r = fw_read(&d->fw, addr, q, SEC_QUADS)) < 0)
        return r;
    quads_to_u16(q, out, SEC_QUADS);

    memset(m, 0, sizeof(*m));
    for (int o = 0; o < FF800_NCH / 2; o++)
        for (int in = 0; in < FF800_NCH; in++) {
            int i = in + FLASH_ROW * (2 * o);
            int p = in + FLASH_ROW * (2 * o + 1);
            flash2faders(vol[i], pan[i], &m->input[2 * o][in], &m->input[2 * o + 1][in]);
            flash2faders(vol[p], pan[p], &m->playback[2 * o][in], &m->playback[2 * o + 1][in]);
        }
    for (int ch = 0; ch < FF800_NCH; ch++)
        m->output[ch] = flashvol2fader(out[ch]);
    return 0;
}

/* The mixer as a save of m would write it: shadow copy (mixer RAM layout),
 * then volume, pan and output arrays */
struct mixer_image {
    uint32_t shadow[FLASH_MIXER_SHADOW_SIZE / 4];
    uint32_t vol[ARR_QUADS], pan[ARR_QUADS], out[SEC_QUADS];
};

static void mixer_image(const struct ff800_mixer *m, struct mixer_image *img)
{
    uint32_t *shadow = img->shadow;
    uint16_t vol[2 * ARR_QUADS], pan[2 * ARR_QUADS], out[2 * SEC_QUADS];

    /* Shadow copy uses the same layout as the mixer RAM */
    memset(shadow, 0, sizeof(img->shadow));
    for (int o = 0; o < FF800_NCH; o++) {
        for (int in = 0; in < FF800_NCH; in++) {
            shadow[in + o * 0x40] = (uint32_t)m->input[o][in];
            shadow[in + o * 0x40 + 0x20] = (uint32_t)m->playback[o][in];
        }
        shadow[FF800_MIXER_OUTPUT_OFS / 4 + o] = (uint32_t)m->output[o];
    }

    memset(vol, 0, sizeof(vol));
    memset(pan, 0, sizeof(pan));
    memset(out, 0, sizeof(out));
    for (int o = 0; o < FF800_NCH / 2; o++)
        for (int in = 0; in < FF800_NCH; in++) {
            int i = in + FLASH_ROW * (2 * o);
            int p = in + FLASH_ROW * (2 * o + 1);
            faders2flash(m->input[2 * o][in], m->input[2 * o + 1][in], &vol[i], &pan[i]);
            faders2flash(m->playback[2 * o][in], m->playback[2 * o + 1][in], &vol[p], &pan[p]);
        }
    for (int ch = 0; ch < FF800_NCH; ch++)
        out[ch] = (uint16_t)fader2flashvol(m->output[ch]);

    u16_to_quads(vol, img->vol, ARR_QUADS);
    u16_to_quads(pan, img->pan, ARR_QUADS);
    u16_to_quads(out, img->out, SEC_QUADS);
}

static int mixer_compare(struct ff800 *d, const struct mixer_image *img)
{
    int r;
    uint64_t addr = FLASH_MIXER_VOLUME_ADDR;
    if ((r = flash_compare(d, FLASH_MIXER_SHADOW_ADDR, img->shadow, FLASH_MIXER_SHADOW_SIZE / 4)) < 0)
        return r;
    if ((r = flash_compare(d, addr, img->vol, ARR_QUADS)) < 0)
        return r;
    addr += FLASH_MIXER_ARRAY_SIZE;
    if ((r = flash_compare(d, addr, img->pan, ARR_QUADS)) < 0)
        return r;
    addr += FLASH_MIXER_ARRAY_SIZE;
    return flash_compare(d, addr, img->out, SEC_QUADS);
}

int ff800_flash_write_mixer(struct ff800 *d, const struct ff800_mixer *m)
{
    static struct mixer_image img;
    uint64_t addr = FLASH_MIXER_VOLUME_ADDR;
    int r;
    mixer_image(m, &img);
    if ((r = flash_erase(d, FLASH_ERASE_VOLUME)) < 0)
        return r;
    if ((r = flash_write(d, FLASH_MIXER_SHADOW_ADDR, img.shadow, FLASH_MIXER_SHADOW_SIZE / 4)) < 0)
        return r;
    if ((r = flash_write(d, addr, img.vol, ARR_QUADS)) < 0)
        return r;
    addr += FLASH_MIXER_ARRAY_SIZE;
    if ((r = flash_write(d, addr, img.pan, ARR_QUADS)) < 0)
        return r;
    addr += FLASH_MIXER_ARRAY_SIZE;
    if ((r = flash_write(d, addr, img.out, SEC_QUADS)) < 0)
        return r;
    return mixer_compare(d, &img);
}

int ff800_flash_check_mixer(struct ff800 *d, const struct ff800_mixer *m)
{
    static struct mixer_image img;
    mixer_image(m, &img);
    return mixer_compare(d, &img);
}
