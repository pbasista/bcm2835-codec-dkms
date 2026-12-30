# BCM2835 VideoCore codec DKMS driver

On the Raspberry Pi 3 (BCM2837), Arch Linux ARM's stock 64-bit kernel (`linux-aarch64`) can talk to the VideoCore firmware over VCHIQ but does not expose its H.264 decoder through V4L2. This fork lets V4L2 applications decode H.264 in hardware without replacing the kernel or changing boot settings or clocks.

It adapts the Raspberry Pi kernel's codec driver, MMAL transport, and shared-memory support to work with the stock VCHIQ driver. DKMS installs the result as `bcm2835-codec-external` and rebuilds it when needed for a new kernel. The systemd loader skips unsupported boards and kernels and refuses to load alongside a native codec or shared-memory service.

## Install

Use a matching `linux-aarch64` and `linux-aarch64-headers` pair. If you have just upgraded the kernel, reboot before enabling the decoder. Download `bcm2835-codec-dkms-1.0-1-aarch64.pkg.tar.zst` and `SHA256SUMS` from [the release](https://github.com/pbasista/bcm2835-codec-dkms/releases/tag/v1.0-1), then run:

```sh
pkg=bcm2835-codec-dkms-1.0-1-aarch64.pkg.tar.zst
awk -v pkg="$pkg" '$2 == pkg' SHA256SUMS | sha256sum --check - &&
  sudo pacman -U "./$pkg" &&
  sudo systemctl enable --now bcm2835-codec.service
```

The Arch DKMS hooks install the `bcm2835-codec-external` module and refresh the module index. On the exact kernel used to build the package, DKMS reuses the compiled module rather than recompiling it. Matching headers are still required: the fast path checks the kernel release, build ID, configuration, symbol versions and module vermagic, and DKMS needs the headers on both paths. After a kernel upgrade, DKMS builds from the packaged source against the new headers. If the kernel API changes and the build fails, check for an updated decoder package.

The loader runs after system initialization and module loading without holding up `multi-user.target`. Client units can set `After=bcm2835-codec.service` to wait for the loader when both are started. Add `Wants=bcm2835-codec.service` if starting the client should also start the loader.

To diagnose a load failure, check `dkms status` and `journalctl -b -u bcm2835-codec.service`. To stop loading the external driver on future boots, disable the service with `sudo systemctl disable --now bcm2835-codec.service` and reboot when convenient. Disabling the service does not unload a module that applications may still be using.

## Build

This fork is based on [Raspberry Pi Linux `rpi-6.18.y`](https://github.com/raspberrypi/linux/tree/81aa0c6139463dd22ed1c9b1c7a70016fc2412b1). You only need the [external module](external/bcm2835-codec), not a kernel build. The release `*.src.tar.gz` contains just that directory and this guide. To work from Git without downloading the full kernel tree:

```sh
git clone --filter=blob:none --sparse --single-branch -b main https://github.com/pbasista/bcm2835-codec-dkms.git
cd bcm2835-codec-dkms
git sparse-checkout set external/bcm2835-codec
cd external/bcm2835-codec
```

On a native aarch64 Arch Linux ARM build host, install `base-devel`, `git`, `dkms`, `linux-aarch64` and the matching `linux-aarch64-headers`. Run the following in the directory containing `PKGBUILD` as an ordinary user:

```sh
makepkg --cleanbuild --clean --noconfirm PKGEXT=.pkg.tar.zst
```

The build uses the installed stock kernel and headers, which need not be the booted kernel. Keep the kernel and compiler packages and `SOURCE_DATE_EPOCH` the same when rebuilding a release. The compiled module belongs to the package, not the source repository. Neither the package build nor the checks below load a module or install anything on the build host:

```sh
package=./bcm2835-codec-dkms-1.0-1-aarch64.pkg.tar.zst
sh tests/fast-path.sh "$package" /usr/src/linux-aarch64
sh tests/dkms-build.sh "$package" /usr/src/linux-aarch64
```

To generate the standalone DKMS source tree with no kernel headers or build artifacts, run `sh stage.sh /tmp/bcm2835-codec-external-1.0` with a destination that does not yet exist.

## License

The driver and packaging are distributed under **GPL-2.0-only**. See [COPYING](external/bcm2835-codec/COPYING) and [SOURCES](external/bcm2835-codec/SOURCES) for the license text and upstream revisions. Original copyright and SPDX notices remain in the sources and patches.
