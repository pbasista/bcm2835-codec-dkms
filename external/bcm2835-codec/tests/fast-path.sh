#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
[ "$#" -eq 2 ] || { printf 'Usage: %s PACKAGE KERNEL_BUILD\n' "$0" >&2; exit 2; }
package=$(realpath -e -- "$1")
headers=$(realpath -e -- "$2")
release=$(cat "$headers/include/config/kernel.release")
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM

mkdir "$work/bin" "$work/pkg" "$work/headers"
tar -xf "$package" -C "$work/pkg"
cd "$work/pkg/usr/src/bcm2835-codec-external-1.0"
module=bcm2835-codec-external.ko

# The compatible artifact must work with neither make nor a compiler on PATH.
for tool in cat cp dirname modinfo readelf realpath rm sed sha256sum; do
    ln -s "$(command -v "$tool")" "$work/bin/$tool"
done
PATH="$work/bin" ./build-module.sh "$headers" "$release"
cmp "$module" prebuilt/module

# A reused release string (even with identical vermagic) is insufficient.
# Give the selector the real fingerprint inputs, but no build system or compiler;
# rejected payloads must reach the make fallback and leave no module output.
changed=$work/headers
ln -s "$headers/vmlinux" "$changed/vmlinux"
for path in .config Module.symvers include/config/kernel.release include/config/auto.conf \
    include/generated/autoconf.h include/generated/utsrelease.h; do
    install -Dm644 "$headers/$path" "$changed/$path"
done
expect_fallback() {
    if PATH="$work/bin" ./build-module.sh "$1" "$release" > "$work/log" 2>&1; then
        printf '%s\n' 'Reused an incompatible packaged module' >&2
        exit 1
    fi
    grep -Fq 'Building the module from source' "$work/log"
    [ ! -e "$module" ]
}
for path in .config Module.symvers; do
    printf '\n' >> "$changed/$path"
    expect_fallback "$changed"
    cp -- "$headers/$path" "$changed/$path"
done
printf '\n' >> prebuilt/module
expect_fallback "$headers"
printf '%s\n' 'Exact kernel reused the package payload; mismatched headers and corrupt payload fell back.'
