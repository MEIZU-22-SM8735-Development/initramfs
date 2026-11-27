#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build mke2fs from e2fsprogs as a static aarch64 single binary.
#
# The initramfs rescue shell has to be able to create a filesystem, and it
# cannot use the one it is about to replace. BusyBox only ships mkfs.ext2,
# without lazy inode-table initialisation and without a way to name ext4, so a
# real mke2fs is embedded. It is linked statically: the image has no libc and
# no shared-library closure.
#
# Upstream: https://mirrors.edge.kernel.org/pub/linux/kernel/people/tytso/e2fsprogs/
# Version:  1.47.2 (sha256 pinned below)
# License:  GPL-2.0 / LGPL-2.1 (e2fsprogs)
#
# Only the pieces mke2fs needs are built: no fsck, no debugfs, no resize2fs,
# no e2image, no fuse2fs and no NLS.
#
# Environment:
#   MKE2FS=        output path (default: <repo>/artifacts/mke2fs/mke2fs)
#   CROSS_COMPILE= cross prefix (default: aarch64-linux-gnu-)
#   JOBS=n         parallel make jobs (default: nproc)
#   FORCE=1        rebuild even if the binary already exists
#   E2FSPROGS_TARBALL= use this tarball instead of downloading it
#
# Usage: sh build-mke2fs.sh [--check]
#   --check  only verify the existing binary, build nothing
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
dest=${MKE2FS:-$root/artifacts/mke2fs/mke2fs}
cache=$root/artifacts/mke2fs
build=$root/build/mke2fs
version=1.47.2
url=https://mirrors.edge.kernel.org/pub/linux/kernel/people/tytso/e2fsprogs/v$version/e2fsprogs-$version.tar.xz
sha256=08242e64ca0e8194d9c1caad49762b19209a06318199b63ce74ae4ef2d74e63c
cross=${CROSS_COMPILE:-aarch64-linux-gnu-}
jobs=${JOBS:-$(nproc)}

die() { echo "build-mke2fs: $*" >&2; exit 1; }

verify() {
	f=$1
	[ -f "$f" ] || die "$f is missing"
	readelf -h "$f" | grep -q 'AArch64' || die "$f is not an AArch64 ELF"
	file "$f" | grep -q 'statically linked' || die "$f is not statically linked"
	if ! command -v qemu-aarch64-static >/dev/null 2>&1; then
		echo "build-mke2fs: qemu-aarch64-static not found, run check skipped" >&2
		return 0
	fi
	msg=$(qemu-aarch64-static "$f" -V 2>&1) || \
		die "$f does not run under qemu-aarch64-static"
	echo "$msg" | grep -q "mke2fs $version" || \
		die "$f does not report version $version: ${msg:-no output}"
	echo "build-mke2fs: $f runs ($(echo "$msg" | head -1))"
}

case "${1:-}" in
--check)
	verify "$dest"
	echo "build-mke2fs: $dest ok ($(stat -c %s "$dest") bytes)"
	exit 0
	;;
"") ;;
*) die "unknown argument: $1 (usage: sh build-mke2fs.sh [--check])" ;;
esac

if [ -f "$dest" ] && [ "${FORCE:-0}" != 1 ]; then
	echo "build-mke2fs: $dest exists (FORCE=1 to rebuild)"
	verify "$dest"
	exit 0
fi

command -v "${cross}gcc" >/dev/null 2>&1 || \
	die "${cross}gcc not found; install the aarch64 cross toolchain or set CROSS_COMPILE"

mkdir -p "$cache" "$build"
tarball=$cache/e2fsprogs-$version.tar.xz
if [ -n "${E2FSPROGS_TARBALL:-}" ]; then
	tarball=$E2FSPROGS_TARBALL
elif [ ! -f "$tarball" ]; then
	echo "build-mke2fs: fetching $url"
	curl -fsSL -o "$tarball.part" "$url" || die "download failed"
	mv "$tarball.part" "$tarball"
fi
echo "$sha256  $tarball" | sha256sum -c - >/dev/null || \
	die "$tarball does not match the pinned checksum"

# A fresh source and object tree: configure writes generated headers that a
# partially cleaned tree would keep stale.
rm -rf "$build/src" "$build/obj"
mkdir -p "$build/src" "$build/obj"
tar xJf "$tarball" -C "$build/src" --strip-components=1 || \
	die "cannot unpack $tarball"

echo "build-mke2fs: configuring for aarch64 (static)"
(
	cd "$build/obj"
	"$build/src/configure" --host=aarch64-linux-gnu \
		--disable-nls --disable-elf-shlibs --disable-fsck \
		--disable-e2initrd-helper --disable-debugfs --disable-imager \
		--disable-resizer --disable-defrag --disable-fuse2fs \
		CFLAGS='-O2 -static' LDFLAGS='-static' >configure.log 2>&1 || {
		tail -20 configure.log >&2
		die "configure failed"
	}
)

echo "build-mke2fs: building the ext2fs libraries"
make -C "$build/obj" -j"$jobs" libs >"$build/libs.log" 2>&1 || {
	tail -20 "$build/libs.log" >&2
	die "library build failed"
}

# misc/mke2fs is the only program linked; the rest of the e2fsprogs programs
# stay unbuilt.
echo "build-mke2fs: linking mke2fs"
make -C "$build/obj/misc" mke2fs >"$build/mke2fs.log" 2>&1 || {
	tail -20 "$build/mke2fs.log" >&2
	die "mke2fs build failed"
}
[ -f "$build/obj/misc/mke2fs" ] || die "$build/obj/misc/mke2fs was not produced"
if command -v "${cross}strip" >/dev/null 2>&1; then
	"${cross}strip" "$build/obj/misc/mke2fs" || die "strip failed"
fi
verify "$build/obj/misc/mke2fs"
mkdir -p "$(dirname -- "$dest")"
cp "$build/obj/misc/mke2fs" "$dest"
chmod 0755 "$dest"
echo "build-mke2fs: installed $dest ($(stat -c %s "$dest") bytes)"
