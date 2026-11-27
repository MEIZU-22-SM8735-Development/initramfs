# M2582 initramfs

The initramfs for mainline Linux on the **Meizu 22** (M2582, Qualcomm SM8735
"tuna"). It is RAM-only userland: no files are ever read from or written to
the phone's partitions except the persistent root it hands over to, and the
device nodes and mounts it needs to hand over at all.

PID 1 is a statically linked BusyBox plus the scripts in `initramfs/`. On boot
it mounts the pseudo filesystems, composes the USB gadget (CDC ACM console plus
CDC NCM network), finds the Linux root filesystem by GPT partition name,
installs the device-side helpers, and `switch_root`s into the distribution. If
there is no usable root it drops into a rescue shell that has a real `mke2fs`
and a small GPT editor (`gpt-tool`).

Nothing here is device-specific magic: it is the same set of scripts the board
runs, published so the image can be rebuilt from sources instead of a
hand-made directory tree.

## Contents

| Path | What it is |
|---|---|
| `initramfs/init` | PID 1: mounts, root discovery, gadget, A/B bookkeeping, `switch_root`, rescue shell |
| `initramfs/usb-login` | interactive shell banner for the USB console |
| `initramfs/diagnose` | hardware summary plus kernel log, for the rescue console |
| `initramfs/m2582-usb-gadget` | composes the configfs USB gadget (ACM, NCM/ECM/RNDIS, mass storage) |
| `initramfs/m2582-session` | udev/seatd/weston session hook, installed into the distro root |
| `initramfs/m2582-session.initd`, `initramfs/m2582-usb-net.initd` | OpenRC wrappers for the two hooks above |
| `device/m2582-adsp` | starts/stops the ADSP remoteproc and waits for the charger service |
| `device/m2582-bootok` | marks the boot successful through qbootctl, resetting the A/B retry counter |
| `device/m2582-reboot` | reboots into a chosen bootloader mode |
| `device/m2582-reboot.c` | the static helper behind it: the raw `reboot(2)` syscall with a mode string |
| `build-busybox.sh` | builds the static aarch64 BusyBox that becomes PID 1 |
| `build-qbootctl.sh` | builds qbootctl, the bootctrl HAL port, statically |
| `build-mke2fs.sh` | builds a static single-binary `mke2fs` for the rescue shell |
| `gpt.c` | `gpt-tool`: list/rename/delete GPT partitions, writing only the GPT itself |
| `build-gpt-tool.sh` | builds `gpt.c` into a static aarch64 `gpt-tool` |
| `build-initramfs.py` | packs everything into a newc cpio (and `.gz`) with the kernel's `gen_init_cpio` |
| `build/`, `artifacts/` | created by the build scripts; not tracked |

## Host dependencies

Tested on Arch Linux x86_64. Any distribution with these works:

* `aarch64-linux-gnu-gcc` and binutils (cross toolchain, with kernel UAPI
  headers such as `<linux/bsg.h>` and `<scsi/scsi_bsg_ufs.h>`)
* `qemu-aarch64-static` -- used to execute the cross-built binaries at build
  time as a check; without it those checks are skipped, not failed
* `python3` (3.7 or newer), `make`, `git`, `curl`, `xz`, `bzip2`
* `readelf` / `file` from binutils
* a kernel build tree that has run `make` at least once, because
  `usr/gen_init_cpio` is built from it (`$KERNEL_DIR/out-meizu/usr/gen_init_cpio`)

The repository itself may live on a `noexec` mount: call the scripts through
their interpreter (`sh build-busybox.sh`, `python3 build-initramfs.py`), which
works everywhere.

## Build order

```sh
sh build-busybox.sh      # -> artifacts/busybox/busybox
sh build-qbootctl.sh     # -> artifacts/qbootctl/qbootctl
sh build-mke2fs.sh       # -> artifacts/mke2fs/mke2fs
sh build-gpt-tool.sh     # -> artifacts/gpt-tool/gpt-tool
python3 build-initramfs.py   # -> artifacts/initramfs/initramfs.cpio(.gz)
```

The first four are independent of each other and each skips the build when its
output already exists (`FORCE=1` rebuilds). Each also accepts `--check`, which
only verifies the existing binary. `build-initramfs.py` consumes all four plus
the firmware.

`build-mke2fs.sh` is the slow one (it configures and builds e2fsprogs), a
couple of minutes; the others take well under a minute.

## `gpt-tool` -- editing the partition table

`gpt.c` is the one C source in this repository, and it builds a static
`/sbin/gpt-tool` (about 580 KB, the static libc dominates). It is in the image
because the rescue shell has to be able to move the disk between layouts --
the stock phone has the factory GPT, this one has `sda24`/`linux` plus
`sda25`/`userdata` -- and BusyBox fdisk can only rewrite the whole table.

```sh
gpt-tool list <disk>                  # index, start/end LBA, size, type GUID, name
gpt-tool rename <disk> <num> <name>   # at most 36 UTF-16 code units, "" clears it
gpt-tool delete <disk> <num>          # clears the entry
```

`<disk>` may be a block device or a disk image, so all three commands can be
tested on the build host under `qemu-aarch64-static`:

```
$ gpt-tool list /tmp/gpt-test.img
  #    start LBA      end LBA       size  type GUID                             name
  1         2048        40959   19.0 MiB  0FC63DAF-8483-4772-8E79-3D69D8477DE4  "linux"
  2        40960       122879   40.0 MiB  0FC63DAF-8483-4772-8E79-3D69D8477DE4  "userdata"
```

Before it writes anything it checks the `EFI PART` signature, the header
CRC32, the entry-array CRC32 and the backup header, and it refuses a disk that
does not match (non-GPT, corrupt checksums, out-of-range index). Both copies of
the entry array and both headers are then rewritten with fresh CRC32s and
`fsync`ed; the protective MBR (LBA 0) and the partitions' contents are never
touched.

The GPT sector size is the device's **logical block size**, not a constant: the
UFS disk on this board reports 4096 (logically and physically), and the
partition LBAs are numbered in those 4096-byte units, so a 512-byte assumption
puts LBA 1 at the wrong offset and the table looks absent. For a block device
`gpt-tool` asks the kernel with `BLKSSZGET` and falls back to 512 only if that
ioctl fails; for a disk image the default is 512, overridden with
`GPT_SECTOR_SIZE`:

```sh
GPT_SECTOR_SIZE=4096 gpt-tool list /tmp/gpt4k.img
```

`gpt-tool list` reports the sector size on stderr whenever it is not 512,
because a wrong sector size is exactly the failure that otherwise just looks
like "no GPT here".

## Environment variables

All are optional. A relative value is resolved against the current directory;
the defaults are relative to this repository.

| Variable | Default | Meaning |
|---|---|---|
| `BUSYBOX` | `artifacts/busybox/busybox` | static aarch64 BusyBox (`build-busybox.sh`) |
| `QBOOTCTL` | `artifacts/qbootctl/qbootctl` | static aarch64 qbootctl (`build-qbootctl.sh`) |
| `MKE2FS` | `artifacts/mke2fs/mke2fs` | static aarch64 mke2fs (`build-mke2fs.sh`) |
| `GPT_TOOL` | `artifacts/gpt-tool/gpt-tool` | static aarch64 GPT editor (`build-gpt-tool.sh`) |
| `FIRMWARE` | `firmware` | checkout of the firmware repository (see below) |
| `KERNEL_DIR` | `../linux` | kernel tree, used only to find `gen_init_cpio` |
| `GEN_INIT_CPIO` | unset | exact path to `gen_init_cpio`; overrides `KERNEL_DIR` |
| `OUT` | `artifacts/initramfs` | output directory (or pass `--out DIR`) |
| `EMBED_ADSP_FW` | `0` | `1` embeds the ~20 MB ADSP firmware as well |
| `CROSS_COMPILE` | `aarch64-linux-gnu-` | cross prefix for the shell scripts |
| `JOBS` | `nproc` | parallel make jobs |
| `FORCE` | `0` | `1` rebuilds even if the output exists |

`build-busybox.sh` also accepts `BUSYBOX_TARBALL=`, `build-mke2fs.sh`
`E2FSPROGS_TARBALL=` (use a local tarball instead of downloading) and
`build-qbootctl.sh` `QBOOTCTL_REPO=` (use an existing qbootctl checkout; its
`HEAD` must still be the pinned commit). `build-gpt-tool.sh` needs nothing but
the cross compiler.

## Staging the firmware

The kernel's firmware loader resolves `/lib/firmware` against the initramfs, so
the blobs the drivers ask for before the persistent root exists are embedded in
the image. They come from a checkout of the separate firmware repository --
they are **not** part of this repository, and they are not redistributable by
this project (see the firmware repository's `NOTICE.md`).

```sh
git clone https://github.com/MEIZU-22-SM8735-Development/firmware
python3 build-initramfs.py --check      # reports every asset and what is missing
```

Either clone it to `./firmware` (the default), or point `FIRMWARE=` at an
existing checkout. Nothing is written into it; the expected layout is:

| Firmware path | Embedded as | Needed for |
|---|---|---|
| `gpu-fw/gen80000_{sqe.fw,aqe.fw,zap.mbn}`, `gpu-fw/gen80600_gmu.bin` | `/lib/firmware/qcom/` | Adreno 825, requested during DRM probe |
| `video-fw/vpu30_2v.mbn` (plus any other file in that directory) | `/lib/firmware/qcom/vpu/` | Iris3/VPU33 video codec -- **the only fatal one** |
| `wifi-fw/{amss20.bin,phy_ucode20.elf,board-2.bin,bdwlan_m2582.elf,regdb.bin}` | `/lib/firmware/ath12k/WCN7850/hw2.0/{amss.bin,m3.bin,board-2.bin,board.bin,regdb.bin}` | ath12k WCN7850 |
| `bt-fw/*` | `/lib/firmware/qca/` | QCA Bluetooth rampatch/NVM |
| `touch-fw/firmware.img` | `/lib/firmware/synaptics/firmware.img` | Synaptics TCM touch |
| `adsp-fw/*` | `/lib/firmware/qcom/tuna/` | ADSP, only with `EMBED_ADSP_FW=1` (it is 20 MB, normally pushed to the root filesystem instead) |

Everything except the video firmware is optional: a missing one produces a
warning line and an image that boots without that subsystem. Missing video
firmware aborts the build, because the resulting board boots fine without
`/dev/video` and that is easy to miss.

## Packing and checking

```sh
python3 build-initramfs.py --check    # table of assets, sizes; exit 1 if one is missing
python3 build-initramfs.py            # pack
```

Output, all in `artifacts/initramfs/`:

| File | Meaning |
|---|---|
| `initramfs.cpio` | the newc archive (`gen_init_cpio -t 0`, so rebuilds are byte-identical) |
| `initramfs.cpio.gz` | the same, gzipped -- this is what the boot image embeds |
| `manifest.txt` | the `gen_init_cpio` input, for debugging |
| `build.json` | hashes, entry count, embedded assets |

The packer syntax-checks every shell script before packing it, and refuses a
BusyBox, qbootctl, mke2fs or gpt-tool that is not a static AArch64 executable.
Both tools land in `/sbin`. A kernel build consumes the archive by pointing
`CONFIG_INITRAMFS_SOURCE` at `initramfs.cpio.gz`.

## Runtime knobs in the kernel command line

| Argument | Effect |
|---|---|
| `m2582.rootfs=none` | skip the persistent root and stay in the rescue shell on `usb0` (192.168.42.1/24) |
| `m2582.wake_adsp` | arm the ADSP->APSS wake IRQ path before handover |

The rescue shell has `mke2fs`, `gpt-tool`, `ifconfig`, `wget`, `cpio` and
`gzip`, so a root filesystem can be created and unpacked -- and the partition
table re-laid-out -- from the USB console without a separate installer. Note
that the PATH contains only the applets the packer links; an applet that exists
in BusyBox but is not linked has to be called as `busybox <applet>`.

## What the image does, in order

1. Mounts `proc`, `sysfs`, `devtmpfs`, `devpts`, `tmpfs`, `debugfs`, `pstore`,
   and `configfs`.
2. Finds the root filesystem by GPT partition name (`PARTNAME=linux`), falls
   back to `/dev/sda24`, and mounts it as ext4 -- unless `m2582.rootfs=none`.
3. Marks the boot successful in `misc` and installs `qbootctl`, `m2582-bootok`,
   the session hook and its inittab lines into that root (all idempotent).
4. Composes the USB gadget and mirrors the kernel log to the USB console.
5. Copies the embedded GPU and video firmware into the root, starts the ADSP,
   and `switch_root`s into the distribution.
6. Without a usable root: brings up `usb0`, prints a summary, and gives a root
   shell with the rescue tools.

## Verification done here

```sh
sh -n build-busybox.sh build-qbootctl.sh build-mke2fs.sh build-gpt-tool.sh
python3 -m py_compile build-initramfs.py
sh build-qbootctl.sh --check
sh build-mke2fs.sh --check
sh build-gpt-tool.sh --check
python3 build-initramfs.py --check
```

The cross-built binaries are executed under `qemu-aarch64-static` at build
time: BusyBox through `--list` (which also proves that the applets the
initramfs links exist), `mke2fs -V`, qbootctl through a user namespace so its
root check passes -- on a host with no UFS A/B device it reports `No slots
found, is this an A/B device?`, which is the expected result -- and gpt-tool by
checking that it prints its usage and refuses a file that carries no GPT. The
tool itself is exercised on a parted image with 512-byte sectors and on a
synthetic image with 4096-byte sectors (headers and CRCs built by a separate
Python helper): `list`, `rename` and `delete` must produce fresh, independently
verifiable CRCs in both header copies and change nothing but the two headers
and the two entry-array sectors that hold the edited entry.

## Licences

| Part | Licence |
|---|---|
| Scripts in this repository, `build-initramfs.py` | GPL-2.0-only |
| BusyBox (built from pinned source) | GPL-2.0-only |
| qbootctl (built from pinned upstream commit) | Apache-2.0 |
| e2fsprogs `mke2fs` (built from pinned source) | GPL-2.0 / LGPL-2.1 |
| `gpt.c` / `gpt-tool` | GPL-2.0-only |
| Firmware blobs | vendor-owned, not redistributed here |
