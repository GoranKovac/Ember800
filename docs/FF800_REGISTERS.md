# RME Fireface 800 — control register notes

Notes gathered from libffado 2.5.0 (`src/rme/fireface_def.h`,
`fireface_hw.cpp`, `fireface_flash.cpp`, `rme_avdevice_settings.cpp`) and
the Linux `snd-fireface` driver, then checked on a real unit (firmware
0x24d). Only what a control application needs: streaming (done by
`snd-fireface`), the FF400 and the TCO are left out.

## Transport

- Device: the `/dev/fwN` node with `vendor = 0x000a35` and unit `fwN.0`
  with `version = 0x000001`.
- Asynchronous requests through firewire-cdev (`FW_CDEV_IOC_SEND_REQUEST`).
- **Data is little-endian** (unlike the usual big-endian on the bus): each
  quadlet is sent as a 32-bit little-endian value.
- The configuration and mixer registers are **write-only**: the current
  state cannot be read back (except status and flash), so the application
  keeps its own copy of the state.

## Addresses

| What | Address | Access |
|---|---|---|
| Configuration CR0..CR2 (3 quadlets, always written together) | `0xfc88f014` | W |
| Sample rate (STF, written by snd-fireface) | `0xfc88f000` | W |
| Status SR0, SR1 | `0x801c0000`, `0x801c0004` | R |
| Firmware revision | `0x200000100` | R |
| Matrix mixer (RAM) | `0x80080000` | W |
| Output loopback switches (28 quadlets) | `0x801c0080` | W |
| Flash: settings | `0x3000f0000` | R (W after erase) |
| Flash: mixer volume / pan / out | `0x3000e2000` / `0x3000e2800` / `0x3000e3000` | R |
| Flash: mixer shadow copy (0x2000 bytes) | `0x3000e0000` | W |
| Flash erase: settings / volume | `0x3fffffff0` / `0x3fffffff4` | W (write 0) |

## Channels (28)

Indices 0–27 are the same for inputs, playback and outputs:

| Index | Input | Output |
|---|---|---|
| 0–9 | Analog 1–10 | Analog 1–8 (0–7), Phones L/R (8–9) |
| 10–11 | SPDIF L/R | SPDIF L/R |
| 12–19 | ADAT1 1–8 | ADAT1 1–8 |
| 20–27 | ADAT2 1–8 | ADAT2 1–8 |

At 88.2/96 kHz ADAT has half the channels; at 176.4/192 kHz it has none.

## Matrix mixer

Value `v`: `0` = mute, `0x8000` = 0 dB, `0x10000` = +6 dB (maximum),
`dB = 20·log10(v/32768)`. Phase invert = negative value (when inverting,
write `-1` instead of `0`, otherwise the hardware clicks).

```
block = 0x80                        # bytes per row of sources
input(src→dst)    = 0x80080000 + dst*2*block + 4*src
playback(src→dst) = 0x80080000 + dst*2*block + block + 4*src
output_gain(ch)   = 0x80080000 + 0x1f80 + 4*ch
```

The hardware has no mute or solo: mute is done by writing 0.

FFADO defaults: input→* = 0, playback N→N = 0x8000, output = 0x8000.

## Loopback

TotalMix's per-output loopback (Fireface 800 manual, "Recording a
Subgroup (Loopback)"; Ctrl-click on an output label, which turns red): the
output's signal goes to the computer as record data in place of the
hardware input with the same index; that input still reaches the mixer.
FFADO names the register `RME_FF_OUTPUT_REC_MASK` (`0x801c0080`): 28
quadlets, one per output channel, `1` = loopback, `0` = normal, written as
one block. FFADO only ever writes all zeros at start-up; snd-fireface
doesn't touch it. Not stored in the flash, as far as is known: the
application re-sends it (ember800d writes the whole block whenever it
applies the mixer).

Checked on the unit (firmware 0x24d, 48 kHz): with only output 0's quadlet
set to 1, a −40 dBFS tone played to output 0 came back on capture channel
0 at the same level, while capture channels 1–3 stayed at the noise floor
(−112 dBFS); clearing it brought capture 0 back to the input.
Confirmed on a second unit (firmware 0x24d, 48 kHz): a −40 dBFS tone to
ADAT1 output 1 (channel 13) came back on capture channel 13 at −40.5 dBFS
with its loopback set, digital silence with it cleared; no other channel
changed.

## CR0..CR2 (FF800)

Written as one block of 3 quadlets at `0xfc88f014`.

**CR0**
| Bit | Meaning |
|---|---|
| `0x00000001` | Phantom, input 7 |
| `0x00000080` | Phantom, input 8 |
| `0x00000002` | Phantom, input 9 |
| `0x00000100` | Phantom, input 10 |
| `0x00000004` | Instrument input 1: Filter (speaker emulation), LED |
| `0x00000200` | Instrument input 1: Drive, LED |
| `0x08/0x10/0x20` | Input level LEDs: LoGain / +4dBu / −10dBV |
| `0x400/0x800/0x1000` | Output level LEDs: HiGain / +4dBu / −10dBV |

**CR1**
| Bit | Meaning |
|---|---|
| bits 0–1 | Input level: `0`=LoGain, `2`=+4dBu, `3`=−10dBV |
| bits 3–4 | Output level: `0x08`=−10dBV, `0x10`=HiGain, `0x18`=+4dBu |
| `0x00000800` | Input 1 front (without filter) |
| `0x00000400` | Input 1 front (with filter) |
| `0x00000004` | Input 1 rear |
| `0x00000020` / `0x00000040` | Input 7 front / rear |
| `0x00000080` / `0x00000100` | Input 8 front / rear |
| `0x00000200` | Drive **off** (CPLD; inverted logic compared to CR0) |

**CR2**
| Bit | Meaning |
|---|---|
| `0x00000001` | Clock master (0 = autosync) |
| `0x0000001e` | FREQ0/1, DSPEED, QSSPEED — always 1 |
| `0x00000020` / `0x40` / `0x80` | SPDIF out: Professional / Emphasis / Non-audio |
| `0x00000100` | SPDIF out on optical (ADAT2) |
| `0x00000200` | SPDIF in from optical (ADAT2), 0 = coaxial |
| bits 10–12 | Sync ref: `0`=ADAT1, `0x400`=ADAT2, `0xC00`=SPDIF, `0x1000`=Word clock, `0x1400`=TCO |
| `0x00002000` | Word clock single speed |
| `0x00010000` | Limiter off (only when input 1 is front) |
| `0x80000000` | Drop-and-stop — always 1 |

Front and rear at once: both bits set (value 2 in the flash).

## Sample rate

Written to STF (`0xfc88f000`) as the rate in Hz, as `snd-fireface` does
(FFADO writes its stream-init register instead). Read back from SR1
bits 1–4, using the ALSA table:

| Rate | Code | Rate | Code | Rate | Code |
|---|---|---|---|---|---|
| 32 kHz | `0x02` | 64 kHz | `0x0a` | 128 kHz | `0x12` |
| 44.1 kHz | `0x00` | 88.2 kHz | `0x08` | 176.4 kHz | `0x10` |
| 48 kHz | `0x06` | 96 kHz | `0x0e` | 192 kHz | `0x16` |

## Status

**SR0**
- bits 0–9: measured rate / 250
- `0x400`/`0x1000`: ADAT1 lock/sync, `0x800`/`0x2000`: ADAT2 lock/sync
- `0x100000`/`0x40000`: SPDIF lock/sync, `0x40000000`/`0x20000000`: Word clock lock/sync
- bits 14–17: SPDIF rate; bits 25–28: autosync rate
- bits 22–24: active autosync source (`0x01c00000` = none)

**SR1**
- `0x1`: clock master (internal clock)
- bits 1–4: rate code (see Sample rate)
- `0x800000`/`0x400000`: TCO lock/sync
- `0x40000000`: flash not busy (wait for it after erase or write)

## Flash: settings

The `FF_device_flash_settings_t` structure, 59 quadlets (field offsets:
the `FL_*` constants in `src/ff800.c`). The unit applies it at power-up. Values:
- `input_level`: 0=LoGain, 1=−10dBV, 2=+4dBu
- `output_level`: 0=−10dBV, 1=+4dBu, 2=HiGain
- `*_plug_select`: 0=rear, 1=front, 2=front+rear
- `p12db_an[0]`: 1 = limiter off
- `clock_mode`: 0=master, 1=autosync; `sync_ref`: 0=ADAT1, 1=ADAT2, 2=SPDIF, 3=Word clock

Writing the flash: erase (`0x3fffffff0` ← 0), wait for SR1 bit 30, write
in blocks of 64 quadlets, waiting for SR1 bit 30 after each block. Read
the data back afterwards to verify it.

## Flash: mixer

Stored in a "stereo" format: volume (0..1023, 0 dB = `0x323`) plus pan
(0..256) per output pair. A row is 32 u16 elements. For output pair
`out` (0..13): inputs are row `2*out`, playback is row `2*out+1`; the
output gains are 28 u16 in the out block.

```
flashvol2fader(f) = 0x10000 * (exp(3*f/1023) - 1) / (e^3 - 1)   # f == 0x323 → 0x8000
fader_left  = v * (1 - pan/256)
fader_right = v * (pan/256)
```

## Working alongside snd-fireface

The ALSA driver only handles streaming and the sample rate (STF, DDS),
plus the fetching-mode mask at `0x801c0000`. It does not touch CR0–CR2
or the mixer, so a control application runs in parallel with it
(confirmed in practice). The rate bits in CR2 are fixed (always 1), so
writing the CRs does not disturb the rate set by ALSA.
