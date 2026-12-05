#!/bin/bash
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio
# Build the single-file installer: dist/Ember800-<version>-linux-<arch>.run
#
#   tools/mkrun.sh                 build here (runs on this glibc and newer)
#   tools/mkrun.sh --linux         x86_64 in a Rocky Linux 9 container (glibc 2.34:
#                                  RHEL/Rocky 9, Debian 12, Ubuntu 22.04 and newer)
#   tools/mkrun.sh --linux-arm64   aarch64, cross-compiled in a Rocky Linux 9 container
#   tools/mkrun.sh --all           both container builds: the release
#
# The containers are the LockPost build images (~/lockpost-buildenv, or
# $LP_BUILDENV); they must already be built there. They are only used,
# never changed. Compiling happens inside, packing here: ember800d,
# ember800ctl, the service unit, the icon, readme and license go into a
# tar.gz appended to tools/setup.sh with the version and checksum filled in.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

die() { echo "mkrun: $*" >&2; exit 1; }

VERSION="$(sed -n "s/^ *version: *'\([^']*\)'.*/\1/p" meson.build | head -n1)"
[ -n "$VERSION" ] || die "no version in meson.build"

# newest local image whose tag is <prefix>-<hash>
find_image() {
    local engine="$1" prefix="$2" img
    img="$("$engine" images --format '{{.CreatedAt}}|{{.Repository}}:{{.Tag}}' \
           | grep "|localhost/lockpost-build:$prefix-[0-9a-f]*$" | sort -r | head -n1 | cut -d'|' -f2)" || true
    [ -n "$img" ] || die "no lockpost-build:$prefix-* image: build it once with LockPost's ./build.sh (see ${LP_BUILDENV:-~/lockpost-buildenv}/README.md)"
    echo "$img"
}

# compile in a container: $1 target (linux | linux-arm64), sets BUILD and ARCH
compile_in_container() {
    local engine script img
    if command -v podman >/dev/null; then engine=podman
    elif command -v docker >/dev/null; then engine=docker
    else die "podman or docker is needed for container builds"; fi
    case "$1" in
        linux)
            ARCH=x86_64; BUILD="build-linux-$ARCH"
            img="$(find_image "$engine" linux-rocky9)"
            script=". /opt/rh/gcc-toolset-13/enable
                    [ -d $BUILD ] || meson setup $BUILD --buildtype=release
                    ninja -C $BUILD && strip $BUILD/ember800d $BUILD/ember800ctl $BUILD/ember800-tray" ;;
        linux-arm64)
            ARCH=aarch64; BUILD="build-linux-$ARCH"
            img="$(find_image "$engine" linux-arm64-rocky9)"
            script="[ -d $BUILD ] || meson setup $BUILD --buildtype=release --cross-file=/opt/aarch64-linux.ini
                    ninja -C $BUILD && llvm-strip $BUILD/ember800d $BUILD/ember800ctl $BUILD/ember800-tray" ;;
    esac
    local args=(run --rm -v "$ROOT:/src:z" -w /src)
    if [ "$engine" = podman ]; then args+=(--userns=keep-id); else args+=(--user "$(id -u):$(id -g)"); fi
    echo "== $ARCH in $img"
    "$engine" "${args[@]}" "$img" bash -euc "$script" >/dev/null
}

compile_here() {
    ARCH="$(uname -m)"; BUILD=build-release
    [ -d $BUILD ] || meson setup $BUILD --buildtype=release >/dev/null
    ninja -C $BUILD >/dev/null
    strip $BUILD/ember800d $BUILD/ember800ctl $BUILD/ember800-tray
}

# the newest glibc symbol version the binaries need
glibc_needed() {
    readelf -V --wide "$@" 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -n1
}

pack() {
    local name="Ember800-$VERSION-linux-$ARCH" stage sum out
    stage="$(mktemp -d)"
    mkdir -p "$stage/Ember800/tray/16"
    install -m 755 "$BUILD/ember800d" "$BUILD/ember800ctl" "$BUILD/ember800-tray" "$stage/Ember800/"
    install -m 644 data/tray/*.svg "$stage/Ember800/tray/"
    install -m 644 data/tray/16/*.svg "$stage/Ember800/tray/16/"
    install -m 644 data/ember800d.service LICENSE "$stage/Ember800/"
    sed "s/x86_64/$ARCH/g" data/README.txt > "$stage/Ember800/README.txt"
    echo "$VERSION" > "$stage/Ember800/VERSION"
    tar -C "$stage" --owner=0 --group=0 --numeric-owner -czf "$stage/payload.tar.gz" Ember800
    sum="$(sha256sum "$stage/payload.tar.gz" | cut -d' ' -f1)"

    mkdir -p dist
    out="dist/$name.run"
    {
        sed -e "s/@VERSION@/$VERSION/" -e "s/@SHA256@/$sum/" tools/setup.sh
        echo "__EMBER800_PAYLOAD_BELOW__"
        cat "$stage/payload.tar.gz"
    } > "$out"
    chmod 755 "$out"
    install -m 644 "$stage/Ember800/README.txt" "dist/$name-README.txt"
    echo "$out ($(du -h "$out" | cut -f1), needs $(glibc_needed "$BUILD/ember800d" "$BUILD/ember800ctl" "$BUILD/ember800-tray"))"
    rm -rf "$stage"
}

case "${1:-}" in
    "")            compile_here; pack ;;
    --linux)       compile_in_container linux; pack ;;
    --linux-arm64) compile_in_container linux-arm64; pack ;;
    --all)         compile_in_container linux; pack
                   compile_in_container linux-arm64; pack ;;
    -h|--help)     sed -n '4,/^$/p' "$0" | sed 's/^# \{0,1\}//' ;;
    *)             die "unknown option $1 (see --help)" ;;
esac
