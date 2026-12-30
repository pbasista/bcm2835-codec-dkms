#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
[ "$#" -eq 2 ] || { printf 'Usage: %s PACKAGE KERNEL_BUILD\n' "$0" >&2; exit 2; }
[ "$(id -u)" -ne 0 ] || { printf '%s\n' 'Run this build-only test as an ordinary user.' >&2; exit 2; }
package=$(realpath -e -- "$1")
headers=$(realpath -e -- "$2")
release=$(cat "$headers/include/config/kernel.release")
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM

module=bcm2835-codec-external
version=1.0
mkdir "$work/dkms" "$work/modules"
tar -xf "$package" -C "$work"
source=$work/usr/src/$module-$version
expected=$(cat "$source/prebuilt/vermagic")
rm -rf -- "$source/prebuilt"

# DKMS must build from just the installed source, with separate state and
# modules directories, no prebuilt payload and no install or module loading.
export try_sign_modules=false
dkms build "$module/$version" -k "$release" -a aarch64 \
    --dkmstree "$work/dkms" --sourcetree "$work/usr/src" --installtree "$work/modules" \
    --kernelsourcedir "$headers"
ko=$work/dkms/$module/$version/$release/aarch64/module/$module.ko
[ "$(modinfo -F name "$ko")" = bcm2835_codec_external ]
case "$expected" in
    "$release "*) [ "$(modinfo -F vermagic "$ko")" = "$expected" ] ;;
    *) case "$(modinfo -F vermagic "$ko")" in "$release "*) ;; *) exit 1 ;; esac ;;
esac
printf 'Isolated DKMS compiled %s for %s without the package payload.\n' "$module" "$release"
