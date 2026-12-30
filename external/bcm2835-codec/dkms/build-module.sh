#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
[ "$#" -ge 2 ] || { printf 'Usage: %s KERNEL_BUILD KERNEL_RELEASE [MAKE_ARG ...]\n' "$0" >&2; exit 2; }

headers=$(realpath -e -- "$1")
release=$2
shift 2
if [ -z "$release" ] || [ "$(cat "$headers/include/config/kernel.release")" != "$release" ]; then
    printf 'bcm2835-codec-dkms: %s is not prepared for %s\n' "$headers" "$release" >&2
    exit 1
fi

cd -- "$(dirname -- "$0")"
module=bcm2835-codec-external.ko

reuse_prebuilt() {
    [ -s prebuilt/module ] && [ -s prebuilt/kernel-abi ] && [ -s prebuilt/vermagic ] || return 1
    abi=$(./kernel-abi.sh "$headers" 2>/dev/null) && [ "$abi" = "$(cat prebuilt/kernel-abi)" ] || return 1
    (cd prebuilt && sha256sum --status -c module.sha256) || return 1
    cp -- prebuilt/module "$module" || return 1
    vermagic=$(modinfo -F vermagic "./$module" 2>/dev/null) &&
        [ "$vermagic" = "$(cat prebuilt/vermagic)" ] &&
        [ "$(modinfo -F name "./$module" 2>/dev/null)" = bcm2835_codec_external ] || return 1
    case "$vermagic" in "$release "*) return 0 ;; esac
    return 1
}

rm -f -- "$module"
if reuse_prebuilt; then
    printf 'bcm2835-codec-dkms: Using the packaged module for %s\n' "$release"
    exit 0
fi
rm -f -- "$module"
printf 'bcm2835-codec-dkms: Building the module from source for %s\n' "$release"
exec make -C "$headers" ARCH=arm64 M="$(pwd -P)" "$@" modules
