#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build gpt-tool -- the small GPT editor in gpt.c -- as a static aarch64
# binary.
#
# The rescue initramfs has to be able to re-lay-out the disk: the phone runs a
# dual-system GPT (sda24 "linux", sda25 "userdata") and a stock phone has the
# factory layout. gpt-tool lists the table, renames one partition and clears
# one, and it writes nothing but the GPT entry array and the two headers.
# Keeping it in the initramfs means no partitioning tool has to be guessed at
# or installed first.
#
# License: GPL-2.0-only (gpt.c, in this repository)
#
# Environment:
#   GPT_TOOL=      output path (default: <repo>/artifacts/gpt-tool/gpt-tool)
#   CROSS_COMPILE= cross prefix (default: aarch64-linux-gnu-)
#   FORCE=1        rebuild even if the binary already exists
#
# Usage: sh build-gpt-tool.sh [--check]
#   --check  only verify the existing binary, build nothing
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
dest=${GPT_TOOL:-$root/artifacts/gpt-tool/gpt-tool}
cross=${CROSS_COMPILE:-aarch64-linux-gnu-}

die() { echo "build-gpt-tool: $*" >&2; exit 1; }

verify() {
	f=$1
	[ -f "$f" ] || die "$f is missing"
	readelf -h "$f" | grep -q 'AArch64' || die "$f is not an AArch64 ELF"
	file "$f" | grep -q 'statically linked' || die "$f is not statically linked"
	if ! command -v qemu-aarch64-static >/dev/null 2>&1; then
		echo "build-gpt-tool: qemu-aarch64-static not found, run check skipped" >&2
		return 0
	fi
	# With no arguments the binary must print the usage and exit 2.
	msg=$(qemu-aarch64-static "$f" 2>&1) && rc=0 || rc=$?
	[ "$rc" = 2 ] || die "$f: exits $rc without arguments, expected 2"
	case "$msg" in
	*"usage: gpt-tool"*) ;;
	*) die "$f: no usage text: ${msg:-no output}" ;;
	esac
	# A zeroed image carries no GPT header, so list has to refuse it. This
	# proves the binary really runs, reads a disk and validates it.
	img=$(mktemp) || die "mktemp failed"
	head -c 1048576 /dev/zero > "$img"
	msg=$(qemu-aarch64-static "$f" list "$img" 2>&1) && rc=0 || rc=$?
	[ "$rc" = 1 ] || { rm -f "$img"; die "$f: accepts a non-GPT image (exit $rc)"; }
	case "$msg" in
	*"not 'EFI PART'"*) ;;
	*) rm -f "$img"; die "$f: wrong non-GPT message: ${msg:-no output}" ;;
	esac
	# GPT_SECTOR_SIZE selects the sector size of an image (512 by default);
	# the UFS disk on the board uses 4096-byte sectors.
	msg4k=$(GPT_SECTOR_SIZE=4096 qemu-aarch64-static "$f" list "$img" 2>&1) && rc=0 || rc=$?
	rm -f "$img"
	[ "$rc" = 1 ] || die "$f: accepts a non-GPT image with GPT_SECTOR_SIZE=4096 (exit $rc)"
	case "$msg4k" in
	*"not 'EFI PART'"*) ;;
	*) die "$f: wrong GPT_SECTOR_SIZE message: ${msg4k:-no output}" ;;
	esac
	echo "build-gpt-tool: $f runs (qemu: $(printf '%s' "$msg" | head -1); 4096-byte sector path ok)"
}

case "${1:-}" in
--check)
	verify "$dest"
	echo "build-gpt-tool: $dest ok ($(stat -c %s "$dest") bytes)"
	exit 0
	;;
"") ;;
*) die "unknown argument: $1 (usage: sh build-gpt-tool.sh [--check])" ;;
esac

if [ -f "$dest" ] && [ "${FORCE:-0}" != 1 ]; then
	echo "build-gpt-tool: $dest exists (FORCE=1 to rebuild)"
	verify "$dest"
	exit 0
fi

command -v "${cross}gcc" >/dev/null 2>&1 || \
	die "${cross}gcc not found; install the aarch64 cross toolchain or set CROSS_COMPILE"

[ -f "$root/gpt.c" ] || die "$root/gpt.c is missing"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM
mkdir -p "$(dirname -- "$dest")"
# -static so the binary works in the initramfs, which has no libc.
echo "build-gpt-tool: compiling for aarch64 (static)"
$cross"gcc" -static -O2 -Wall -Wextra -o "$tmp/gpt-tool" "$root/gpt.c" || \
	die "compilation failed"
if command -v "${cross}strip" >/dev/null 2>&1; then
	"${cross}strip" "$tmp/gpt-tool" || die "strip failed"
fi
verify "$tmp/gpt-tool"
cp "$tmp/gpt-tool" "$dest"
chmod 0755 "$dest"
echo "build-gpt-tool: installed $dest ($(stat -c %s "$dest") bytes)"
