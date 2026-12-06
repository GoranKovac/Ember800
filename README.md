# Ember800

Web mixer for the RME Fireface 800 on Linux: a TotalMix-style matrix mixer
with level meters and the device settings, served by a small service
(`ember800d`) and opened in a browser — on the same machine or from a phone
on the network. Audio keeps going through the kernel driver
`snd-fireface`; Ember800 only controls the unit over FireWire, without FFADO.

![Ember800: the mixer and the settings](docs/screenshot-1.2.0.png)

Plain C (C11), no dependencies beyond libc and libm. The web page is a
single HTML file built into the service.

## Install

Download `Ember800-<version>-linux-<arch>.run` from
[Releases](https://github.com/Ilya-audio/Ember800/releases) and run it — see
[data/README.txt](data/README.txt) (shipped next to the installer).

Nothing else to install: the `snd-fireface` driver is part of the Linux
kernel, and FFADO or any other FireWire control software is not needed
(better not to run another one alongside, they would overwrite each
other's settings).

## Build

    meson setup build && ninja -C build        # ember800d, ember800ctl
    tools/mkrun.sh                             # dist/Ember800-<version>-linux-<arch>.run for this machine
    tools/mkrun.sh --all                       # release: x86_64 and aarch64, built in Rocky Linux 9
                                               # containers (glibc 2.34), see tools/mkrun.sh --help

During development `build/ember800d -w web -l 127.0.0.1:8801` serves
`web/index.html` from disk (reload the page after editing). Only one
controller drives the unit at a time, so stop the installed service
first (`systemctl --user stop ember800d`) or test without the device
(`-d /dev/null`).

## Layout

    src/        device control: FireWire (fw.c), registers, mixer, flash (ff800.c),
                state file (state.c), command line tool (ember800ctl.c)
    daemon/     ember800d: HTTP + WebSocket server (net.c), JSON (json.c), service (ember800d.c)
    web/        the page (index.html)
    tray/       ember800-tray: tray icon (StatusNotifierItem + dbusmenu over sd-bus)
    data/       service unit, icons (tray/: tray state icons), user readme
    tools/      bin2c (embeds the page), setup.sh (installer), mkrun.sh (builds the .run)
    docs/       FF800_REGISTERS.md — register notes

## Credits

Register addresses and layouts come from the open work of the FFADO
project and of Takashi Sakamoto, who maintains the Linux FireWire stack
and the `snd-fireface` driver. No code was copied from them, and none of
their software is needed to run Ember800.

Loopback (the LB button on outputs) was found and contributed by Sexan
from the REAPER forum, who also asked for the tray icon and tested it.

Tested with a Fireface 800, firmware 0x24d.

## License

MIT — see [LICENSE](LICENSE).
Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio
