#!/bin/bash
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio
# Ember800 Setup — web mixer for the RME Fireface 800: installer, uninstaller
# and mode switch in one file.
#
# The .run file is this script followed by a tar.gz with the programs
# (tools/mkrun.sh appends it and fills in the version and checksum).
# Installed, the same script without the archive becomes
# ~/opt/Ember800/ember800-setup: it removes the program and switches the mode.
#
#   ./Ember800-...run                 install (asks: this machine only or network)
#   ./Ember800-...run --local         install, page reachable from this machine only
#   ./Ember800-...run --lan           install, page open to the network (with a token)
#   ember800-setup --local | --lan    switch the mode of the installed service
#   ember800-setup --uninstall        remove (settings stay; --delete-settings removes them)
#   --quiet                        no questions (installs --local unless --lan)
#   --version, --help
#
# Goes to ~/opt/Ember800 and ~/.config/systemd/user, no root needed: the
# service is a systemd user service, started at boot without a login
# (linger). The script says when something needs sudo (audio group).

set -euo pipefail

VERSION="@VERSION@"
PAYLOAD_SHA256="@SHA256@"

PREFIX="$HOME/opt/Ember800"
DATA="${XDG_DATA_HOME:-$HOME/.local/share}"
APPS="$DATA/applications"
ICONS="$DATA/icons/hicolor"
BIN="$HOME/.local/bin"
CONF="${XDG_CONFIG_HOME:-$HOME/.config}/ember800"
UNITS="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
UNIT="$UNITS/ember800d.service"
ENVFILE="$CONF/ember800d.env"
DESKTOP="$APPS/ember800.desktop"
ICON="$ICONS/scalable/apps/ember800.svg"
PORT=8800

SELF="$(readlink -f "${BASH_SOURCE[0]}")"
QUIET=0

say()  { [ "$QUIET" = 1 ] || printf '%s\n' "$*"; }
warn() { printf '\n!! %s\n' "$*" >&2; }
die()  { printf 'ember800-setup: %s\n' "$*" >&2; exit 1; }

installed()    { [ -x "$PREFIX/ember800d" ]; }
have_systemd() { command -v systemctl >/dev/null && systemctl --user show-environment >/dev/null 2>&1; }
lan_mode()     { grep -q '0\.0\.0\.0' "$ENVFILE" 2>/dev/null; }

# ---------- the archive inside this file ----------

# Line number where the archive starts (the line after the marker)
payload_line() {
    local n
    n="$(grep -an -m1 '^__EMBER800_PAYLOAD_BELOW__$' "$SELF" | cut -d: -f1)" || true
    [ -n "$n" ] && echo $((n + 1))
}

# This file without the archive: the installed ember800-setup
write_setup_copy() {
    local n
    n="$(payload_line)"
    # n is the first archive line; the marker is n-1: keep what is above it
    if [ -n "$n" ]; then head -n $((n - 2)) "$SELF" > "$1"; else cp "$SELF" "$1"; fi
    chmod 755 "$1"
}

extract_payload() {
    local n dir="$1"
    n="$(payload_line)"
    [ -n "$n" ] || die "this is the installed copy without programs: download the .run file to install"
    command -v sha256sum >/dev/null || die "sha256sum is missing (coreutils)"
    local sum
    sum="$(tail -n +"$n" "$SELF" | sha256sum | cut -d' ' -f1)"
    [ "$sum" = "$PAYLOAD_SHA256" ] || die "the file is damaged or incomplete (checksum mismatch): download it again"
    tail -n +"$n" "$SELF" | tar -xz -C "$dir"
}

# ---------- pieces ----------

refresh_desktop() {
    command -v update-desktop-database >/dev/null && update-desktop-database -q "$APPS" 2>/dev/null || true
    command -v gtk-update-icon-cache >/dev/null && gtk-update-icon-cache -q -f -t "$ICONS" 2>/dev/null || true
}

write_env() {
    mkdir -p "$CONF"
    if [ "$1" = lan ]; then
        printf 'EMBER800D_ARGS=-l 0.0.0.0:%s\n' "$PORT" > "$ENVFILE"
    else
        printf 'EMBER800D_ARGS=-l 127.0.0.1:%s\n' "$PORT" > "$ENVFILE"
    fi
}

# Without a login, /dev/fw* is reachable only through the audio group
# (udev gives a logged-in user an ACL, nobody else).
check_device_access() {
    if ! id -nG | tr ' ' '\n' | grep -qx audio; then
        warn "You are not in the audio group. While you are logged in the service can
   reach the Fireface, but after a reboot without a login it cannot. Fix:
       sudo usermod -aG audio $USER     (then log in again)"
    fi
}

# Start the user's services at boot, without a login
enable_linger() {
    command -v loginctl >/dev/null || return 0
    [ "$(loginctl show-user "$USER" -p Linger --value 2>/dev/null)" = yes ] && return 0
    if loginctl enable-linger "$USER" 2>/dev/null; then
        say "Enabled starting at boot without a login (loginctl enable-linger)."
    else
        warn "Could not enable starting at boot without a login. Run:
       sudo loginctl enable-linger $USER
   Without it ember800d runs only while you are logged in."
    fi
}

show_address() {
    sleep 1
    if ! systemctl --user -q is-active ember800d; then
        warn "ember800d did not start: journalctl --user -u ember800d"
        return
    fi
    if lan_mode; then
        local token="" ip found=0
        [ -f "$CONF/token" ] && token="$(head -n1 "$CONF/token")"
        say "The page (from the network):"
        for ip in $(hostname -I 2>/dev/null || true); do
            case "$ip" in *:*) continue ;; esac
            say "    http://$ip:$PORT/?token=$token"; found=1
        done
        [ $found = 1 ] || say "    http://<this machine>:$PORT/?token=$token"
        say "If another device can't open it, check the firewall (port $PORT/tcp)."
    else
        say "The page: http://127.0.0.1:$PORT/   (this machine only; network: ember800-setup --lan)"
    fi
}

# The project was called FF800 before 0.1.0: take its settings and
# mixer state over and remove the old service and files.
migrate_old() {
    local old="${XDG_CONFIG_HOME:-$HOME/.config}/ff800"
    if [ -f "$UNITS/ff800d.service" ]; then
        systemctl --user disable --now ff800d 2>/dev/null || true
        rm -f "$UNITS/ff800d.service"
        systemctl --user daemon-reload 2>/dev/null || true
    fi
    if [ -d "$old" ] && [ ! -e "$CONF" ]; then
        mv "$old" "$CONF"
        rm -f "$CONF/ff800d.env"
        say "Settings moved from $old to $CONF."
    fi
    rm -rf "$HOME/opt/FF800"
    local f
    for f in "$BIN/ff800ctl" "$BIN/ff800-setup"; do [ -L "$f" ] && rm -f "$f"; done
    rm -f "$APPS/ff800-web.desktop" "$APPS/ff800-mixer.desktop" \
          "$ICONS/scalable/apps/ff800.svg" "$ICONS/scalable/apps/ff800-mixer.svg"
}

# ---------- actions ----------

do_install() {
    local mode="$1"
    have_systemd || die "no systemd user session (systemctl --user): ember800d can still be run by hand"
    TMP="$(mktemp -d)"
    trap 'rm -rf "$TMP"' EXIT
    extract_payload "$TMP"
    local src="$TMP/Ember800"

    # a running service holds the device and the binary: stop it first
    systemctl --user stop ember800d 2>/dev/null || true
    migrate_old
    mkdir -p "$PREFIX" "$BIN" "$UNITS"
    install -m 755 "$src/ember800d" "$src/ember800ctl" "$PREFIX/"
    install -m 644 "$src/README.txt" "$src/VERSION" "$src/LICENSE" "$PREFIX/"
    write_setup_copy "$PREFIX/ember800-setup"
    ln -sfn "$PREFIX/ember800ctl" "$BIN/ember800ctl"
    ln -sfn "$PREFIX/ember800-setup" "$BIN/ember800-setup"
    sed "s|@BINDIR@|$PREFIX|g" "$src/ember800d.service" > "$UNIT"
    write_env "$mode"

    # A menu entry that opens the page, where there is a desktop
    if [ -n "${XDG_CURRENT_DESKTOP:-}" ] && command -v xdg-open >/dev/null; then
        mkdir -p "$APPS" "$(dirname "$ICON")"
        install -m 644 "$src/ember800.svg" "$ICON"
        cat > "$DESKTOP" <<EOF
[Desktop Entry]
Type=Application
Name=Ember800
Comment=Web mixer for the RME Fireface 800
Exec=xdg-open http://127.0.0.1:$PORT/
Icon=ember800
Terminal=false
Categories=AudioVideo;Audio;Mixer;
EOF
        refresh_desktop
    fi

    systemctl --user daemon-reload
    systemctl --user enable ember800d >/dev/null 2>&1
    systemctl --user restart ember800d
    enable_linger
    check_device_access
    say ""
    say "Ember800 $VERSION installed: service ember800d, starts at boot."
    show_address
    say "Log: journalctl --user -u ember800d    Remove / switch mode: ember800-setup --help"
}

do_mode() {
    installed || die "Ember800 is not installed"
    write_env "$1"
    systemctl --user restart ember800d
    say "Mode: $([ "$1" = lan ] && echo 'network (with a token)' || echo 'this machine only')."
    show_address
}

do_uninstall() {
    local purge="$1"
    if [ -f "$UNIT" ] && have_systemd; then
        systemctl --user disable --now ember800d 2>/dev/null || true
    fi
    rm -f "$UNIT"
    have_systemd && systemctl --user daemon-reload 2>/dev/null || true
    rm -f "$DESKTOP" "$ICON"
    [ -L "$BIN/ember800ctl" ] && rm -f "$BIN/ember800ctl"
    [ -L "$BIN/ember800-setup" ] && rm -f "$BIN/ember800-setup"
    rm -rf "$PREFIX"
    refresh_desktop
    if [ "$purge" = 1 ]; then
        rm -rf "$CONF"
        say "Ember800 removed, settings too."
    else
        rm -f "$ENVFILE"
        say "Ember800 removed. Settings stay in $CONF (--delete-settings removes them)."
    fi
}

ask() {
    local a
    read -r -p "$1 " a || a=""
    printf '%s' "$a"
}

menu() {
    if [ -n "$(payload_line)" ]; then          # the .run file
        if installed; then say "Ember800 $(cat "$PREFIX/VERSION" 2>/dev/null || echo '') is installed; this installs $VERSION over it."; fi
        say "Who may open the mixer page?"
        say "  1) this machine only"
        say "  2) the network (phone, a machine without a screen) — with a token"
        case "$(ask "Number (Enter: 1):")" in
            2) do_install lan ;;
            ""|1) do_install local ;;
            *) say "Nothing changed." ;;
        esac
    else                                         # installed ember800-setup
        installed || die "Ember800 is not installed"
        if lan_mode; then say "Installed, the page is open to the network."; else say "Installed, the page is for this machine only."; fi
        say "  1) this machine only"
        say "  2) open to the network (with a token)"
        say "  3) uninstall"
        case "$(ask "Number (Enter: nothing):")" in
            1) do_mode local ;;
            2) do_mode lan ;;
            3) do_uninstall 0 ;;
            *) say "Nothing changed." ;;
        esac
    fi
}

usage() { sed -n '4,/^$/p' "$SELF" | sed 's/^# \{0,1\}//'; }

MODE="" ACTION="" PURGE=0
for a in "$@"; do
    case "$a" in
        --local) MODE=local ;;
        --lan) MODE=lan ;;
        --uninstall) ACTION=uninstall ;;
        --delete-settings) ACTION=uninstall; PURGE=1 ;;
        --quiet) QUIET=1 ;;
        --version) echo "Ember800 $VERSION"; exit 0 ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown option $a (see --help)" ;;
    esac
done

if [ "$ACTION" = uninstall ]; then
    do_uninstall "$PURGE"
elif [ -n "$(payload_line)" ]; then              # the .run file installs
    if [ -n "$MODE" ] || [ "$QUIET" = 1 ]; then do_install "${MODE:-local}"; else menu; fi
else                                             # installed copy
    if [ -n "$MODE" ]; then do_mode "$MODE"; elif [ "$QUIET" = 1 ]; then usage; else menu; fi
fi
exit 0
