#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the static aarch64 BusyBox that the diagnostic initramfs runs as PID 1.
#
# No distribution ships one cross-built and static, so the source version, its
# checksum and the configuration are pinned here; the result is installed into
# artifacts/busybox/busybox.
#
# Environment:
#   BUSYBOX=        output path (default: <repo>/artifacts/busybox/busybox)
#   CROSS_COMPILE=  cross prefix (default: aarch64-linux-gnu-)
#   JOBS=n          parallel make jobs (default: nproc)
#   FORCE=1         rebuild even if the binary already exists
#   BUSYBOX_TARBALL= use this tarball instead of downloading it
#
# Usage: sh build-busybox.sh [--check]
#   --check  only verify the existing binary, build nothing
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${BUSYBOX:-$root/artifacts/busybox/busybox}
cache=$(dirname -- "$out")
version=1.37.0
url=https://busybox.net/downloads/busybox-$version.tar.bz2
sha256=3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4
cross=${CROSS_COMPILE:-aarch64-linux-gnu-}
jobs=${JOBS:-$(nproc)}

die() { echo "build-busybox: $*" >&2; exit 1; }

# Applets the initramfs and the on-device scripts call. A pinned configuration
# that loses one fails the build here instead of at boot.
required="sh mount mkdir cat sleep blockdev getty uname dmesg ls ps stty reboot
poweroff sync head hexdump readlink basename grep tail chroot switch_root umount
cp tr env ln date hwclock dd sed mv rm cut awk kill pidof ifconfig wget cpio gzip
chmod mknod wc rmdir"

verify() {
	f=$1
	[ -f "$f" ] || die "$f is missing"
	readelf -h "$f" | grep -q 'AArch64' || die "$f is not an AArch64 ELF"
	file "$f" | grep -q 'statically linked' || die "$f is not statically linked"
	if command -v qemu-aarch64-static >/dev/null 2>&1; then
		list=$(qemu-aarch64-static "$f" --list 2>/dev/null) || \
			die "cannot run $f under qemu-aarch64-static"
		for a in $required; do
			echo "$list" | grep -qx "$a" || die "applet missing: $a"
		done
	else
		echo "build-busybox: qemu-aarch64-static not found, applet check skipped" >&2
	fi
}

case "${1:-}" in
--check)
	verify "$out"
	echo "build-busybox: $out ok ($(stat -c %s "$out") bytes)"
	exit 0
	;;
"") ;;
*) die "unknown argument: $1 (usage: sh build-busybox.sh [--check])" ;;
esac

if [ -x "$out" ] && [ "${FORCE:-0}" != 1 ]; then
	echo "build-busybox: $out exists (FORCE=1 to rebuild)"
	verify "$out"
	exit 0
fi

command -v "${cross}gcc" >/dev/null 2>&1 || \
	die "${cross}gcc not found; install the aarch64 cross toolchain or set CROSS_COMPILE"

mkdir -p "$cache"
tarball=$cache/busybox-$version.tar.bz2
if [ -n "${BUSYBOX_TARBALL:-}" ]; then
	tarball=$BUSYBOX_TARBALL
elif [ ! -f "$tarball" ]; then
	echo "build-busybox: fetching $url"
	curl -fsSL -o "$tarball.part" "$url" || die "download failed"
	mv "$tarball.part" "$tarball"
fi
echo "$sha256  $tarball" | sha256sum -c - >/dev/null || \
	die "$tarball does not match the pinned checksum"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM
tar xjf "$tarball" -C "$tmp" || die "cannot unpack $tarball"
cd "$tmp/busybox-$version"
make ARCH=arm64 CROSS_COMPILE="$cross" defconfig >/dev/null
# The host defconfig needs three overrides for a cross build: a static binary
# (the initramfs has no libc), no x86 SHA1/SHA256 acceleration (arm64 has no
# such code), and no tc (needs kernel UAPI headers distributions removed).
sed -i -e 's/^# CONFIG_STATIC is not set/CONFIG_STATIC=y/' \
	-e 's/^CONFIG_SHA1_HWACCEL=y/# CONFIG_SHA1_HWACCEL is not set/' \
	-e 's/^CONFIG_SHA256_HWACCEL=y/# CONFIG_SHA256_HWACCEL is not set/' \
	-e 's/^CONFIG_TC=y/# CONFIG_TC is not set/' .config
make ARCH=arm64 CROSS_COMPILE="$cross" -j"$jobs" || die "busybox build failed"
verify ./busybox

mkdir -p "$(dirname -- "$out")"
[ ! -f "$out" ] || cp -p "$out" "$out.prev"
cp ./busybox "$out"
chmod 0755 "$out"
echo "build-busybox: installed $out ($(stat -c %s "$out") bytes)"
