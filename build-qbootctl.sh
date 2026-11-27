#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build qbootctl -- the AOSP bootctrl HAL ported to Linux by the
# DebianOnMobile project -- as a static aarch64 binary.
#
# The initramfs ships qbootctl so that m2582-bootok can keep the bootloader's
# per-slot retry counter reset. Without it the counter runs to zero after a
# handful of reboots, the bootloader marks the slot unbootable and the board
# stops in fastboot. Keeping the binary in the initramfs also means a userdata
# wipe cannot take the fix with it.
#
# Upstream: https://salsa.debian.org/DebianOnMobile-team/qbootctl
# License:  Apache-2.0 (see the upstream LICENSE file)
# Release:  upstream/0.2.2, commit 8c6bc77586cea5033440757ef968c34fff4e1333
#
# The upstream tree builds with meson, but the whole program is five C files
# with no external library dependency beyond libc, so it is compiled directly:
# no meson, ninja or pkg-config is required on the build host.
#
# Environment:
#   QBOOTCTL=      output path (default: <repo>/artifacts/qbootctl/qbootctl)
#   CROSS_COMPILE= cross prefix (default: aarch64-linux-gnu-)
#   FORCE=1        rebuild even if the binary already exists
#   QBOOTCTL_REPO= use this checkout instead of cloning upstream
#
# Usage: sh build-qbootctl.sh [--check]
#   --check  only verify the existing binary, build nothing
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
dest=${QBOOTCTL:-$root/artifacts/qbootctl/qbootctl}
build=$root/build/qbootctl
repo_url=https://salsa.debian.org/DebianOnMobile-team/qbootctl.git
tag=upstream/0.2.2
commit=8c6bc77586cea5033440757ef968c34fff4e1333
cross=${CROSS_COMPILE:-aarch64-linux-gnu-}

die() { echo "build-qbootctl: $*" >&2; exit 1; }

verify() {
	f=$1
	[ -f "$f" ] || die "$f is missing"
	readelf -h "$f" | grep -q 'AArch64' || die "$f is not an AArch64 ELF"
	file "$f" | grep -q 'statically linked' || die "$f is not statically linked"
	if ! command -v qemu-aarch64-static >/dev/null 2>&1; then
		echo "build-qbootctl: qemu-aarch64-static not found, run check skipped" >&2
		return 0
	fi
	# qbootctl refuses to run unless euid is 0, so run it in a user namespace
	# that maps our uid to root. There is no UFS A/B device on a build host, so
	# the expected result is "No slots found, is this an A/B device?" -- the
	# point of the check is that the binary executes at all.
	run=''
	if [ "$(id -u)" != 0 ] && command -v unshare >/dev/null 2>&1 && \
	   unshare -r true >/dev/null 2>&1; then
		run='unshare -r'
	fi
	msg=$($run qemu-aarch64-static "$f" 2>&1) || true
	case "$msg" in
	*"No slots found"*|*"must be run as root"*) ;;
	*) die "$f does not execute under qemu-aarch64-static: ${msg:-no output}" ;;
	esac
	echo "build-qbootctl: $f runs (qemu: $(printf '%s' "$msg" | head -1))"
}

case "${1:-}" in
--check)
	verify "$dest"
	echo "build-qbootctl: $dest ok ($(stat -c %s "$dest") bytes)"
	exit 0
	;;
"") ;;
*) die "unknown argument: $1 (usage: sh build-qbootctl.sh [--check])" ;;
esac

if [ -f "$dest" ] && [ "${FORCE:-0}" != 1 ]; then
	echo "build-qbootctl: $dest exists (FORCE=1 to rebuild)"
	verify "$dest"
	exit 0
fi

command -v "${cross}gcc" >/dev/null 2>&1 || \
	die "${cross}gcc not found; install the aarch64 cross toolchain or set CROSS_COMPILE"

if [ -n "${QBOOTCTL_REPO:-}" ]; then
	src=$(CDPATH= cd -- "$QBOOTCTL_REPO" && pwd) || die "QBOOTCTL_REPO=$QBOOTCTL_REPO is not a directory"
	echo "build-qbootctl: using existing checkout $src"
else
	command -v git >/dev/null 2>&1 || die "git not found; install git"
	# The checkout is reused only when it is exactly the pinned commit, so a
	# stale or hand-modified tree can never end up in the image.
	if [ -d "$build/.git" ] && \
	   [ "$(git -C "$build" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then
		echo "build-qbootctl: reusing $build at $commit"
	else
		mkdir -p "$(dirname -- "$build")"
		rm -rf "$build"
		echo "build-qbootctl: fetching $repo_url ($tag)"
		# Localised messages and the tag-object advice would be noise; keep the
		# output for the failure case only.
		if ! LC_ALL=C git -c advice.detachedHead=false clone --branch "$tag" \
				--depth 1 "$repo_url" "$build" 2>"$build.clone.log"; then
			cat "$build.clone.log" >&2
			rm -f "$build.clone.log"
			die "git clone failed; no network access?"
		fi
		rm -f "$build.clone.log"
	fi
	src=$build
	headers=$(git -C "$src" rev-parse HEAD 2>/dev/null) || \
		die "$src is not a git checkout; cannot verify the pinned commit"
	[ "$headers" = "$commit" ] || \
		die "$src is at $headers, expected $commit (upstream tag $tag)"
fi

[ -f "$src/qbootctl.c" ] || die "$src does not look like qbootctl"
[ -f "$src/LICENSE" ] || die "$src has no LICENSE file"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM
mkdir -p "$(dirname -- "$dest")"
# -static so the binary works in the initramfs, which has no libc; -I$src
# because the sources include their headers by bare name.
echo "build-qbootctl: compiling for aarch64 (static)"
$cross"gcc" -static -O2 -Wall -I"$src" -o "$tmp/qbootctl" \
	"$src/qbootctl.c" "$src/bootctrl_impl.c" "$src/gpt-utils.c" \
	"$src/ufs-bsg.c" "$src/crc32.c" || die "compilation failed"
if command -v "${cross}strip" >/dev/null 2>&1; then
	"${cross}strip" "$tmp/qbootctl" || die "strip failed"
fi
verify "$tmp/qbootctl"
cp "$tmp/qbootctl" "$dest"
chmod 0755 "$dest"
echo "build-qbootctl: installed $dest ($(stat -c %s "$dest") bytes)"
