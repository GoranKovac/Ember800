/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* RME Fireface 800 control core.
 *
 * Register addresses, bit layouts and the flash format were learned from
 * libffado 2.5.0 (src/rme/) and the Linux snd-fireface driver, see
 * docs/FF800_REGISTERS.md; the code is an independent implementation.
 * Streaming is left to the kernel snd-fireface driver; this library only
 * handles the settings and the matrix mixer.
 *
 * The device's configuration and mixer registers are write-only, so the
 * authoritative state lives in struct ff800 (and in the state file).
 */
#ifndef FF800_H
#define FF800_H

#include <stdbool.h>
#include <stdint.h>

#include "fw.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FF800_NCH          28        /* channels per direction */
#define FF800_GAIN_0DB     0x8000
#define FF800_GAIN_MAX     0x10000   /* +6 dB */

/* Values follow the device flash encoding (see FFADO fireface_def.h). */
enum ff800_input_level  { FF800_IN_LOGAIN = 0, FF800_IN_M10DBV = 1, FF800_IN_P4DBU = 2 };
enum ff800_output_level { FF800_OUT_M10DBV = 0, FF800_OUT_P4DBU = 1, FF800_OUT_HIGAIN = 2 };
/* Front/rear jack selection is a bitmask. */
enum ff800_plug         { FF800_PLUG_REAR = 1, FF800_PLUG_FRONT = 2, FF800_PLUG_BOTH = 3 };
enum ff800_clock_mode   { FF800_CLOCK_MASTER = 0, FF800_CLOCK_AUTOSYNC = 1 };
enum ff800_sync_ref     { FF800_SYNC_ADAT1 = 0, FF800_SYNC_ADAT2 = 1, FF800_SYNC_SPDIF = 2,
                          FF800_SYNC_WCLK = 3, FF800_SYNC_TCO = 4 };

/* Inputs with selectable jacks, index into ff800_config.plug[] */
enum { FF800_PLUG_IN1 = 0, FF800_PLUG_IN7 = 1, FF800_PLUG_IN8 = 2 };

struct ff800_config {
    bool phantom[4];               /* inputs 7, 8, 9, 10 */
    int  input_level;              /* enum ff800_input_level */
    int  output_level;             /* enum ff800_output_level */
    int  plug[3];                  /* enum ff800_plug for inputs 1, 7, 8 */
    bool instr_drive;              /* input 1 instrument options */
    bool instr_filter;             /* "speaker emulation" */
    bool instr_limiter;
    int  clock_mode;               /* enum ff800_clock_mode */
    int  sync_ref;                 /* enum ff800_sync_ref */
    bool spdif_in_optical;
    bool spdif_out_optical;
    bool spdif_out_emphasis;
    bool spdif_out_pro;
    bool spdif_out_nonaudio;
    bool word_clock_single_speed;
    /* Not sent to the config registers; kept so that a flash save
     * preserves them. */
    uint32_t limit_bandwidth;
    uint32_t tms;
    uint32_t stop_on_dropout;
    uint32_t sample_rate;
};

enum ff800_mix_kind { FF800_MIX_INPUT = 0, FF800_MIX_PLAYBACK = 1, FF800_MIX_OUTPUT = 2 };

#define FF800_MF_MUTE    0x01
#define FF800_MF_INVERT  0x02      /* inputs/playback only */
/* Outputs only: the unit sends this output's signal to the computer as
 * record data in place of the hardware input of the same channel (TotalMix
 * "Loopback"). The input still reaches the mixer. */
#define FF800_MF_LOOPBACK 0x04

struct ff800_mixer {
    int32_t input[FF800_NCH][FF800_NCH];       /* [dst][src], 0..FF800_GAIN_MAX */
    int32_t playback[FF800_NCH][FF800_NCH];    /* [dst][src] */
    int32_t output[FF800_NCH];
    uint8_t input_flags[FF800_NCH][FF800_NCH];
    uint8_t playback_flags[FF800_NCH][FF800_NCH];
    uint8_t output_flags[FF800_NCH];
};

struct ff800_status {
    unsigned rate;                 /* current sample rate, Hz (SR0) */
    unsigned clock_rate;           /* rate the clock is set to (SR1), 0 = unknown */
    bool     master;
    int      autosync_src;         /* enum ff800_sync_ref, or -1 = none */
    unsigned autosync_rate;
    unsigned spdif_rate;
    /* 0 = no signal, 1 = locked, 2 = synced */
    int adat1, adat2, spdif, wclk, tco;
    uint32_t raw[2];
};

struct ff800_monitor;

struct ff800 {
    fw_node fw;
    char path[64];
    struct ff800_config cfg;
    struct ff800_mixer mix;
    const struct ff800_monitor *mon;   /* Control Room applied on top of mix; NULL: none */
};

/* --- device -------------------------------------------------------------- */
/* path may be NULL to autodetect. All int functions: 0 or negative error;
 * use fw_strerror() for a message. */
int  ff800_open(struct ff800 *d, const char *path);
void ff800_close(struct ff800 *d);

int ff800_read_status(struct ff800 *d, struct ff800_status *st);

/* Sample rate of the unit's clock (32000..192000, the rates in
 * ff800_rates). The audio driver sets it too when it starts streaming:
 * changing it under a running ALSA stream breaks that stream. Also
 * stored in cfg.sample_rate, so a flash save keeps it. */
extern const unsigned ff800_rates[9];
int ff800_set_rate(struct ff800 *d, unsigned rate);
int ff800_read_revision(struct ff800 *d, uint32_t *rev);

/* Peak levels since the previous read (the unit resets them on read).
 * Linear, 0 .. FF800_METER_MAX (0 dBFS). Layout as documented in
 * Takashi Sakamoto's FireWire audio work (Fireface "former" protocol):
 * last of three regions. */
#define FF800_METER_MAX 0x7fffff00u
struct ff800_meters {
    uint32_t input[FF800_NCH];     /* hardware inputs */
    uint32_t playback[FF800_NCH];  /* stream from the computer */
    uint32_t output[FF800_NCH];    /* hardware outputs */
};
int ff800_read_meters(struct ff800 *d, struct ff800_meters *m);

/* Push d->cfg / d->mix to the hardware. */
int ff800_apply_config(struct ff800 *d);
int ff800_apply_mixer(struct ff800 *d);

/* Change one mixer element in d->mix and in hardware. For
 * FF800_MIX_OUTPUT, src is the output channel and dst is ignored. */
int ff800_set_gain(struct ff800 *d, int kind, int src, int dst, int32_t gain);
int ff800_set_flags(struct ff800 *d, int kind, int src, int dst, uint8_t flags);
int ff800_apply_output(struct ff800 *d, int ch);   /* rewrite everything feeding output ch */

/* --- defaults / encoding ------------------------------------------------- */
void ff800_config_default(struct ff800_config *c);
void ff800_mixer_default(struct ff800_mixer *m);
void ff800_build_cr(const struct ff800_config *c, uint32_t cr[3]);

double  ff800_gain_to_db(int32_t gain);    /* -INFINITY for 0 */
int32_t ff800_db_to_gain(double db);       /* clamps to 0..FF800_GAIN_MAX */

const char *ff800_input_name(int ch);      /* "AN1", ..., "A2.8" */
const char *ff800_output_name(int ch);     /* "AN1", ..., "PH.L", ... */

/* --- device flash -------------------------------------------------------- */
int ff800_flash_read_config(struct ff800 *d, struct ff800_config *c);
int ff800_flash_read_mixer(struct ff800 *d, struct ff800_mixer *m);
int ff800_flash_read_raw_settings(struct ff800 *d, uint32_t *buf /* 59 quads */);
#define FF800_FLASH_SETTINGS_QUADS 59
/* Writing: the unit loads these at power-up. Verified on hardware
 * (2026-12-05: write, read back, restore). Mute/invert/loopback are not
 * stored.
 * Each write reads the flash back: FF800_E_VERIFY if it differs. */
int ff800_flash_write_config(struct ff800 *d, const struct ff800_config *c);
int ff800_flash_write_mixer(struct ff800 *d, const struct ff800_mixer *m);
/* Read only: does the flash hold what a save of c / m would write?
 * 0 = yes, FF800_E_VERIFY = no. */
int ff800_flash_check_config(struct ff800 *d, const struct ff800_config *c);
int ff800_flash_check_mixer(struct ff800 *d, const struct ff800_mixer *m);
#define FF800_E_VERIFY (-100000)
/* fw_strerror, plus FF800_E_VERIFY */
const char *ff800_strerror(int err);

enum ff800_cr_role {
    FF800_CR_MAIN, FF800_CR_MAIN_B,
    FF800_CR_PHONES1, FF800_CR_PHONES2, FF800_CR_PHONES3, FF800_CR_PHONES4,
    FF800_CR_NROLES
};

struct ff800_monitor {
    int out[FF800_CR_NROLES];
    int cue_to;                    /* FF800_CR_MAIN or FF800_CR_PHONES1..4 */
    bool speaker_b;                /* Main mix on Main B, Main silent */
    int cue, cue_n;                /* output (cue_n channels) played on cue_to; -1 none; not saved */
    bool tb_out[FF800_NCH];        /* outputs that receive Talkback; on when assigned as Phones */
    int tb_input;                  /* talkback mic input channel, -1 none */
    int tb_dim;                    /* dB the rest is lowered by while talking; >= 99: silent */
    bool talkback;                 /* the button; not saved */
    bool dim;                      /* Main lowered by dim_db */
    int dim_db;                    /* >= 99: silent */
    int32_t recall;                /* Main fader level set by Recall */
    bool mono;                     /* Main plays (L+R)/2 on both sides */
    int ext_in;                    /* first input of the External Input pair, -1 none */
    int32_t ext_gain;
    bool ext;                      /* Main plays ext_in instead of its mix */
};

void ff800_monitor_default(struct ff800_monitor *mon);
/* -EINVAL for a bad role, a bad pair or a pair another role has */
int  ff800_monitor_assign(struct ff800_monitor *mon, int role, int out);
int  ff800_monitor_cue_to(struct ff800_monitor *mon, int role);
int  ff800_monitor_speaker_b(struct ff800_monitor *mon, bool on);   /* -EINVAL without Main and Main B */
int  ff800_monitor_cue(struct ff800_monitor *mon, int out, int n);  /* -1: off; -EINVAL on the cue target */
int  ff800_monitor_talkback(struct ff800_monitor *mon, bool on);    /* -EINVAL without a talkback input */
int  ff800_monitor_tb_input(struct ff800_monitor *mon, int ch);     /* -1: none */
int  ff800_monitor_tb_dim(struct ff800_monitor *mon, int db);       /* 0..99 */
int  ff800_monitor_main(const struct ff800_monitor *mon);           /* the Main pair playing: Main or Main B; -1 none */
int  ff800_monitor_dim(struct ff800_monitor *mon, bool on);         /* -EINVAL without Main */
int  ff800_monitor_dim_db(struct ff800_monitor *mon, int db);       /* 0..99 */
int  ff800_monitor_recall(struct ff800_monitor *mon, int32_t gain);
int  ff800_monitor_mono(struct ff800_monitor *mon, bool on);        /* -EINVAL without Main */
int  ff800_monitor_ext(struct ff800_monitor *mon, bool on);         /* -EINVAL without Main or ext_in */
int  ff800_monitor_ext_in(struct ff800_monitor *mon, int ch);       /* first of a pair; -1: none */
int  ff800_monitor_ext_gain(struct ff800_monitor *mon, int32_t gain);

/* --- state file ---------------------------------------------------------- */
/* Default path: $XDG_CONFIG_HOME/ember800/state (or ~/.config/ember800/state). */
const char *ff800_state_path(void);
int ff800_state_load(const char *path, struct ff800_config *c, struct ff800_mixer *m,
                     struct ff800_monitor *mon);
int ff800_state_save(const char *path, const struct ff800_config *c, const struct ff800_mixer *m,
                     const struct ff800_monitor *mon);

/* One controller at a time: every ember800d takes this lock
 * ($XDG_RUNTIME_DIR/ember800.lock). Returns an fd to keep open, or -1 if
 * another process holds it. */
int ff800_lock(void);

#ifdef __cplusplus
}
#endif

#endif
