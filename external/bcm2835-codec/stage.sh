#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Generate a complete external module source tree; no kernel tree is needed.
set -eu
[ "$#" -eq 1 ] || { printf 'Usage: %s NEW_OUTPUT_DIR\n' "$0" >&2; exit 2; }

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
mkdir -- "$1"
out=$(CDPATH= cd -- "$1" && pwd -P)
trap 'rm -rf -- "$out"' EXIT
trap 'exit 1' HUP INT TERM
stage=$(mktemp -d "$out/.codec-stage.XXXXXX")
export GIT_CEILING_DIRECTORIES=$out
patches=$here/patches
mmal=drivers/platform/raspberrypi/vchiq-mmal
vcsm=drivers/platform/raspberrypi/vc-sm-cma
codec=drivers/staging/vc04_services/bcm2835-codec

mkdir -p "$stage/$mmal"
cp -- "$here/vendor/stock-mmal/"*.c "$here/vendor/stock-mmal/"*.h "$stage/$mmal/"
git -C "$stage" apply --whitespace=nowarn "$patches/mmal-transport.patch" \
    "$patches/shared-memory-protocol.patch" "$patches/codec-port.patch"
mv -- "$stage/$mmal" "$stage/mmal"
mv -- "$stage/$codec" "$stage/codec"
git -C "$stage" apply --whitespace=nowarn "$patches/stock-adapter.patch" \
    "$patches/mmal-lifetime.patch" "$patches/codec-teardown.patch"

mkdir -p "$out/mmal" "$out/codec"
for file in "$stage/mmal/"*.c "$stage/mmal/"*.h "$stage/codec/"*.c; do
    rel=${file#"$stage/"}
    sed -e 's/vchiq_mmal_/rb_mmal_/g' -e 's/mmal_vchi_buffer_/rb_mmal_buffer_/g' \
        -e '/^EXPORT_SYMBOL_GPL(/d' -e '/^MODULE_\(DESCRIPTION\|AUTHOR\|LICENSE\)(/d' \
        "$file" > "$out/$rel"
done
mv -- "$stage/$vcsm/vc_sm_defs.h" "$out/"
cp -- "$here/driver/"* "$here/dkms/"* "$here/COPYING" "$here/SOURCES" "$out/"
chmod 755 "$out/build-module.sh" "$out/kernel-abi.sh"
rm -rf -- "$stage"
trap - EXIT HUP INT TERM
