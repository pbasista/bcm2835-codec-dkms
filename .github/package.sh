#!/usr/bin/env bash
# Run inside the disposable ARM64 build container only.
set -euo pipefail
module_dir=/source/external/bcm2835-codec
[[ $(uname -m) == aarch64 && -d /out && -f $module_dir/PKGBUILD ]]
pacman-key --init
pacman-key --populate archlinuxarm
printf '%s\n' 'Server = https://de3.mirror.archlinuxarm.org/aarch64/$repo' \
    'Server = https://mirrors.dotsrc.org/archlinuxarm/aarch64/$repo' > /etc/pacman.d/mirrorlist
# Docker may not expose Landlock. Keep package signatures and the alpm download user.
pacman -Syu --disable-sandbox-filesystem --noconfirm --needed base-devel git dkms linux-aarch64 linux-aarch64-headers

useradd --create-home builder
cd /home/builder
cp -R "$module_dir/." .
cp /source/README.md .
chown -R builder:builder .
# Arch Linux ARM defaults to xz. Keep the release format independent of that default.
printf '%s\n' 'PKGEXT=.pkg.tar.zst' 'SRCEXT=.src.tar.gz' >> /etc/makepkg.conf
runuser -u builder -- makepkg --cleanbuild --clean --check --noconfirm
runuser -u builder -- sh tests/fast-path.sh ./*.pkg.tar.zst /usr/src/linux-aarch64
runuser -u builder -- sh tests/dkms-build.sh ./*.pkg.tar.zst /usr/src/linux-aarch64
# Unlike a download-based PKGBUILD, this package consumes the checkout
# directly. Include the patches and original MMAL inputs, not just PKGBUILD.
package=(./*.pkg.tar.zst)
name=$(pacman -Qp "${package[0]}" | tr ' ' '-')
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" \
    --transform="s,^,$name/," -czf "$name.src.tar.gz" \
    COPYING SOURCES README.md PKGBUILD stage.sh boot dkms driver patches tests vendor

# Test the package transaction too: makepkg alone cannot verify dependency resolution.
pacman -U --noconfirm ./*.pkg.tar.zst
kernel=$(< /usr/src/linux-aarch64/include/config/kernel.release)
module=$(modinfo -k "$kernel" -F filename bcm2835_codec_external)
[[ $module == */updates/dkms/bcm2835-codec-external.ko* ]]
[[ $(modinfo -F vermagic "$module") == "$kernel "* ]]
dkms status -k "$kernel"
cp -- ./*.pkg.tar.zst ./*.src.tar.gz /out/
cd /out
sha256sum -- *.pkg.tar.zst *.src.tar.gz > SHA256SUMS
