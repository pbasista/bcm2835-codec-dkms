#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
export LC_ALL=C
[ "$#" -eq 1 ] || { printf 'Usage: %s KERNEL_BUILD\n' "$0" >&2; exit 2; }
cd -- "$1"

# The ELF build ID identifies the linked kernel without hashing all of vmlinux.
notes=$(readelf -n vmlinux)
build_id=$(printf '%s\n' "$notes" | sed -n 's/^[[:space:]]*Build ID: //p')
case "$build_id" in
    ''|*[!0-9a-f]*) printf '%s\n' 'Cannot identify the kernel ELF build ID' >&2; exit 1 ;;
esac
printf 'vmlinux build-id %s\n' "$build_id"
sha256sum .config Module.symvers include/config/kernel.release include/config/auto.conf \
    include/generated/autoconf.h include/generated/utsrelease.h
