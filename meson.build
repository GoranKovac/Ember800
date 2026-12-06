# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio
project(
    'ember800',
    'c',
    version: '1.1.1',
    meson_version: '>= 1.1.0',
    default_options: [
        'warning_level=2',
        'c_std=c11',
        'buildtype=debugoptimized',
    ],
)

add_project_arguments('-D_GNU_SOURCE', language: 'c')

# ---------- core: device control ----------
core_lib = static_library(
    'ff800',
    files('src/fw.c', 'src/ff800.c', 'src/state.c'),
    c_args: ['-Wpedantic'],
)
core_dep = declare_dependency(
    link_with: core_lib,
    include_directories: include_directories('src'),
    dependencies: meson.get_compiler('c').find_library('m'),
)

executable('ember800ctl', files('src/ember800ctl.c'),
           dependencies: core_dep, install: true)

# ---------- web service ----------
bin2c = executable('bin2c', files('tools/bin2c.c'), native: true)
web_c = custom_target('web_page',
    input: files('web/index.html', 'data/ember800.svg'),
    output: 'web_page.c',
    command: [bin2c, '@OUTPUT@', 'ff800_web_index', '@INPUT0@', 'ff800_web_icon', '@INPUT1@'])
executable('ember800d',
           files('daemon/ember800d.c', 'daemon/net.c', 'daemon/json.c'), web_c,
           dependencies: core_dep, install: true)


# ---------- tray icon ----------
# Links straight to libsystemd.so.0 (sd-bus), declared in tray/sdbus.h:
# no systemd development package is needed to build it.
executable('ember800-tray', files('tray/ember800-tray.c'),
           link_args: ['-l:libsystemd.so.0'], install: true)
