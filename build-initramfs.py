#!/usr/bin/env python3
"""Pack the M2582 diagnostic initramfs as a newc cpio archive.

PID 1 is a statically linked BusyBox plus the scripts in initramfs/; device/
holds the device-side helpers that /init installs into the persistent root.
Firmware is embedded from a checkout of the firmware repository, qbootctl,
mke2fs and gpt-tool come from build-qbootctl.sh, build-mke2fs.sh and
build-gpt-tool.sh, and the archive itself is produced by the kernel tree's
gen_init_cpio.

Assets are taken from these environment variables; a relative value is
resolved against the current directory, the default against this repository:

  BUSYBOX    artifacts/busybox/busybox    static aarch64 BusyBox (build-busybox.sh)
  QBOOTCTL   artifacts/qbootctl/qbootctl  static aarch64 qbootctl (build-qbootctl.sh)
  MKE2FS     artifacts/mke2fs/mke2fs      static aarch64 mke2fs  (build-mke2fs.sh)
  GPT_TOOL   artifacts/gpt-tool/gpt-tool  static aarch64 GPT editor (build-gpt-tool.sh)
  FIRMWARE   firmware                     firmware repository checkout
  KERNEL_DIR ../linux                     kernel tree, used only to find gen_init_cpio
  GEN_INIT_CPIO                           path to gen_init_cpio, overrides KERNEL_DIR
  OUT        artifacts/initramfs          output directory (also --out DIR)
  EMBED_ADSP_FW 0                         set to 1 to embed the ~20 MB ADSP firmware

The firmware repository is expected to have the layout of
https://github.com/MEIZU-22-SM8735-Development/firmware:
gpu-fw/, video-fw/, wifi-fw/, bt-fw/, touch-fw/ and (optional) adsp-fw/.
Nothing is written into it.
"""
import argparse
import gzip
import hashlib
import json
import os
import shutil
import struct
import subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parent
SRC = REPO / 'initramfs'
DEVICE = REPO / 'device'

# Firmware the initramfs has to carry, because the driver asks for it before or
# independently of the persistent root.
GPU_FW_FILES = ('gen80000_sqe.fw', 'gen80000_aqe.fw', 'gen80600_gmu.bin',
                'gen80000_zap.mbn')
# ath12k loads the PHY ucode through its M3 loader, hence the m3.bin name; the
# vendor names are what the factory image and the firmware repository use.
WIFI_FW_MAP = (('amss20.bin', 'amss.bin'),
               ('phy_ucode20.elf', 'm3.bin'),
               ('board-2.bin', 'board-2.bin'),
               ('bdwlan_m2582.elf', 'board.bin'),
               ('regdb.bin', 'regdb.bin'))
# Only the Iris video firmware is fatal: without it the board still boots, but
# /dev/video never appears, which is easy to miss.
VIDEO_FW_REQUIRED = 'vpu30_2v.mbn'
# Shell scripts that land on the board. The initramfs ones run as PID 1 or as
# its hooks; the device ones are installed into the persistent root.
INITRAMFS_SCRIPTS = ('init', 'usb-login', 'diagnose', 'm2582-usb-gadget',
                     'm2582-session', 'm2582-session.initd',
                     'm2582-usb-net.initd')
DEVICE_SCRIPTS = ('m2582-adsp', 'm2582-bootok', 'm2582-reboot')


def env_path(name, default):
    """Path from the environment, or a default relative to this repository."""
    value = os.environ.get(name)
    if not value:
        return REPO / default
    path = Path(value).expanduser()
    return path if path.is_absolute() else (Path.cwd() / path)


def find_gen_init_cpio():
    """Locate gen_init_cpio: $GEN_INIT_CPIO, or the usual kernel build trees."""
    override = os.environ.get('GEN_INIT_CPIO')
    if override:
        path = Path(override).expanduser()
        return (path if path.is_absolute() else (Path.cwd() / path)).resolve()
    for rel in ('out-meizu/usr/gen_init_cpio', 'out/usr/gen_init_cpio',
                'usr/gen_init_cpio'):
        candidate = KERNEL / rel
        if candidate.is_file():
            return candidate.resolve()
    return (KERNEL / 'out-meizu/usr/gen_init_cpio').resolve()


def manifest_path(path):
    """Absolute path for the gen_init_cpio manifest, or a clear error."""
    resolved = str(Path(path).resolve())
    if any(ch.isspace() for ch in resolved):
        raise SystemExit('build-initramfs: %r contains whitespace, which '
                         'gen_init_cpio cannot encode' % resolved)
    return resolved


def elf_head(path):
    with open(path, 'rb') as handle:
        return handle.read(20)


def check_static_aarch64(path, what):
    """Reject anything the board cannot execute: non-AArch64 or dynamically linked."""
    if not path.is_file():
        raise SystemExit('build-initramfs: %s not found at %s' % (what, path))
    head = elf_head(path)
    if head[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', head, 18)[0] != 183:
        raise SystemExit('build-initramfs: %s must be an ELF64 little-endian '
                         'AArch64 executable: %s' % (what, path))
    readelf = shutil.which('readelf')
    if not readelf:
        raise SystemExit('build-initramfs: readelf not found; install binutils')
    headers = subprocess.check_output([readelf, '-l', str(path)], text=True)
    if 'INTERP' in headers:
        raise SystemExit('build-initramfs: %s must be statically linked (no ELF '
                         'interpreter): %s' % (what, path))


parser = argparse.ArgumentParser(
    description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--check', action='store_true',
                    help='report every asset and exit without packing')
parser.add_argument('--out', type=Path, default=None,
                    help='output directory (default: $OUT or artifacts/initramfs)')
args = parser.parse_args()

BUSYBOX = env_path('BUSYBOX', 'artifacts/busybox/busybox')
QBOOTCTL = env_path('QBOOTCTL', 'artifacts/qbootctl/qbootctl')
MKE2FS = env_path('MKE2FS', 'artifacts/mke2fs/mke2fs')
GPT_TOOL = env_path('GPT_TOOL', 'artifacts/gpt-tool/gpt-tool')
FIRMWARE = env_path('FIRMWARE', 'firmware')
KERNEL = env_path('KERNEL_DIR', '../linux')
OUT = args.out.resolve() if args.out else env_path('OUT', 'artifacts/initramfs')
GEN_INIT_CPIO = find_gen_init_cpio()
EMBED_ADSP = os.environ.get('EMBED_ADSP_FW', '0') not in ('', '0')


def check_mode():
    """Report every asset with its status and size; exit 1 if one is missing."""
    print('build-initramfs: asset check')
    print('  repository   : %s' % REPO)
    print('  firmware     : %s' % FIRMWARE)
    print('  kernel dir   : %s' % KERNEL)
    print('  gen_init_cpio: %s' % GEN_INIT_CPIO)
    print('  output dir   : %s' % OUT)
    print('')
    print('%-44s %-8s %-10s %s' % ('asset', 'status', 'bytes', 'location'))
    missing = []

    def file_asset(label, path, required=True, hint=''):
        if path.is_file():
            print('%-44s %-8s %-10d %s' % (label, 'ok', path.stat().st_size, path))
            return True
        print('%-44s %-8s %-10s %s' % (label, 'MISSING', '-', hint or path))
        if required:
            missing.append(label)
        return False

    def dir_asset(label, path, required=False):
        count = len(list(path.glob('*'))) if path.is_dir() else 0
        if count:
            print('%-44s %-8s %-10s %d file(s) in %s'
                  % (label, 'ok', '-', count, path))
            return True
        print('%-44s %-8s %-10s %s' % (label, 'MISSING', '-', path))
        if required:
            missing.append(label)
        return False

    file_asset('busybox', BUSYBOX, hint='run: sh build-busybox.sh')
    file_asset('qbootctl', QBOOTCTL, hint='run: sh build-qbootctl.sh')
    file_asset('mke2fs', MKE2FS, hint='run: sh build-mke2fs.sh')
    file_asset('gpt-tool', GPT_TOOL, hint='run: sh build-gpt-tool.sh')
    file_asset('gen_init_cpio', GEN_INIT_CPIO,
               hint='run the kernel build (it builds this), or set GEN_INIT_CPIO')
    for name in INITRAMFS_SCRIPTS:
        file_asset('initramfs/' + name, SRC / name, hint='missing from this repository')
    for name in DEVICE_SCRIPTS:
        file_asset('device/' + name, DEVICE / name, hint='missing from this repository')

    for name in GPU_FW_FILES:
        file_asset('firmware/gpu-fw/' + name, FIRMWARE / 'gpu-fw' / name, required=False,
                   hint='optional; no GPU firmware in the image')
    file_asset('firmware/video-fw/' + VIDEO_FW_REQUIRED,
               FIRMWARE / 'video-fw' / VIDEO_FW_REQUIRED,
               hint='stage the firmware repository at %s' % FIRMWARE)
    file_asset('firmware/touch-fw/firmware.img',
               FIRMWARE / 'touch-fw' / 'firmware.img', required=False,
               hint='optional; no touch firmware in the image')
    for src_name, dst_name in WIFI_FW_MAP:
        file_asset('firmware/wifi-fw/' + src_name, FIRMWARE / 'wifi-fw' / src_name,
                   required=False,
                   hint='optional; ath12k/WCN7850/hw2.0/%s left out' % dst_name)
    dir_asset('firmware/bt-fw', FIRMWARE / 'bt-fw', required=False)
    dir_asset('firmware/adsp-fw', FIRMWARE / 'adsp-fw', required=EMBED_ADSP)

    if missing:
        print('')
        print('build-initramfs: required assets missing: %s' % ', '.join(missing))
        print('  stage the firmware repository at %s or set FIRMWARE=<path>:'
              % FIRMWARE)
        print('    git clone https://github.com/MEIZU-22-SM8735-Development/firmware <path>')
        print('  build the static tools (in this order):')
        print('    sh build-busybox.sh && sh build-qbootctl.sh && sh build-mke2fs.sh')
        print('    && sh build-gpt-tool.sh')
        raise SystemExit(1)
    print('')
    print('build-initramfs: all assets present')


if args.check:
    check_mode()
    raise SystemExit(0)

OUT.mkdir(parents=True, exist_ok=True)

# The BusyBox is the only thing that must be here before anything else: it is
# PID 1, so a missing or dynamic one produces an image that cannot boot.
check_static_aarch64(BUSYBOX, 'BusyBox')
busybox_sha256 = hashlib.sha256(BUSYBOX.read_bytes()).hexdigest()

# Syntax-check every shell script that lands on the board before packing the
# image: a shell error in /init is a boot that stops with no console, and the
# rescue shell has no compiler to fix it with.
for name in INITRAMFS_SCRIPTS:
    subprocess.run(['sh', '-n', str(SRC / name)], check=True)
for name in DEVICE_SCRIPTS:
    subprocess.run(['sh', '-n', str(DEVICE / name)], check=True)

entries = ['dir /%s %s 0 0' % (name, mode) for name, mode in (
    ('bin', '0755'), ('sbin', '0755'), ('dev', '0755'), ('dev/pts', '0755'),
    ('proc', '0755'), ('sys', '0755'), ('run', '0755'), ('tmp', '01777'),
    ('root', '0700'), ('etc', '0755'))]
entries += ['nod /dev/console 0600 0 0 c 5 1', 'nod /dev/null 0666 0 0 c 1 3',
            'file /bin/busybox %s 0755 0 0' % manifest_path(BUSYBOX)]
# The applet symlinks ARE the initramfs userland: BusyBox dispatches on
# argv[0], and anything not linked here simply does not exist on the board.
# A missing applet fails silently ("command not found" in a script whose
# stderr is redirected), so the list is kept next to the scripts that call
# them. mknod and chmod are used by /init itself while installing hooks and
# device nodes, wc by m2582-adsp, and rmdir by the gadget's --rebind path.
APPLETS = ('sh', 'mount', 'mkdir', 'cat', 'sleep', 'blockdev', 'getty',
           'uname', 'dmesg', 'ls', 'ps', 'stty', 'reboot', 'poweroff',
           'sync', 'head', 'hexdump', 'readlink', 'basename', 'grep',
           'tail', 'chroot', 'switch_root', 'umount', 'cp', 'tr', 'env',
           # configfs gadgets need a symlink from configs/c.1/ to the
           # function directory, or the UDC refuses to bind with -EBUSY.
           'ln',
           'date', 'hwclock', 'dd', 'sed',
           # /init rewrites the distro inittab with "cat > new && mv new old";
           # without mv the edit is lost while the hook still reports success.
           'mv', 'rm', 'cut', 'awk', 'kill', 'pidof', 'chmod', 'mknod', 'wc',
           'rmdir',
           # Rescue shell: ifconfig brings usb0 up (there is no ip applet),
           # wget fetches the rootfs archive, cpio and gzip unpack it (there
           # is no tar applet).
           'ifconfig', 'wget', 'cpio', 'gzip')
for applet in APPLETS:
    entries.append('slink /bin/%s busybox 0777 0 0' % applet)


def embed(src, dest, mode='0644'):
    entries.append('file %s %s %s 0 0' % (dest, manifest_path(src), mode))


def note(**kwargs):
    print(json.dumps(kwargs))


# GPU firmware is requested during DRM probe, before the persistent root is
# mounted, so a copy on that root is not reliably visible yet.
GPU_FW = FIRMWARE / 'gpu-fw'
# gen_init_cpio does not create parent directories: without these the files are
# in the archive but the loader only reports ENOENT for them.
for directory in ('/lib', '/lib/firmware', '/lib/firmware/qcom'):
    entries.append('dir %s 0755 0 0' % directory)
for name in GPU_FW_FILES:
    source = GPU_FW / name
    if source.is_file():
        embed(source, '/lib/firmware/qcom/' + name)
        note(embedded_firmware=name, bytes=source.stat().st_size)
    else:
        note(embedded_firmware=name, missing=True)

# Iris video firmware, the vendor's own PROD_IRIS3_2P image. Missing firmware
# gives a board that boots fine without /dev/video, so it is fatal here.
VIDEO_FW = FIRMWARE / 'video-fw'
if (VIDEO_FW / VIDEO_FW_REQUIRED).is_file():
    entries.append('dir /lib/firmware/qcom/vpu 0755 0 0')
    for fw in sorted(VIDEO_FW.iterdir()):
        if not fw.is_file():
            continue
        embed(fw, '/lib/firmware/qcom/vpu/' + fw.name)
        note(embedded_firmware='qcom/vpu/' + fw.name, bytes=fw.stat().st_size)
else:
    raise SystemExit('build-initramfs: %s is missing; stage the firmware '
                     'repository at %s or set FIRMWARE=<path>'
                     % (VIDEO_FW / VIDEO_FW_REQUIRED, FIRMWARE))

# Bluetooth firmware (under a megabyte); hci_qca looks for the names btqca
# builds: "qca/hmtbtfw%02x.tlv" and "qca/hmtnv%02x%s.bin".
BT_FW = FIRMWARE / 'bt-fw'
bt_files = sorted(f for f in BT_FW.iterdir() if f.is_file()) if BT_FW.is_dir() else []
if bt_files:
    entries.append('dir /lib/firmware/qca 0755 0 0')
    for fw in bt_files:
        embed(fw, '/lib/firmware/qca/' + fw.name)
    note(embedded_firmware='bt', files=len(bt_files),
         bytes=sum(f.stat().st_size for f in bt_files))
else:
    note(embedded_firmware='bt', missing='%s is empty' % BT_FW)

# Touch firmware (228 KB), requested by name from the synaptics_tcm driver.
TOUCH_FW = FIRMWARE / 'touch-fw' / 'firmware.img'
if TOUCH_FW.is_file():
    entries.append('dir /lib/firmware/synaptics 0755 0 0')
    embed(TOUCH_FW, '/lib/firmware/synaptics/firmware.img')
    note(embedded_firmware='synaptics/firmware.img', bytes=TOUCH_FW.stat().st_size)
else:
    note(embedded_firmware='synaptics/firmware.img', missing=str(TOUCH_FW))

# WCN7850: the factory AMSS/PHY pair plus Meizu board data.
WIFI_FW = FIRMWARE / 'wifi-fw'
wifi_present = [src for src, _ in WIFI_FW_MAP if (WIFI_FW / src).is_file()]
if wifi_present:
    for directory in ('/lib/firmware/ath12k', '/lib/firmware/ath12k/WCN7850',
                      '/lib/firmware/ath12k/WCN7850/hw2.0'):
        entries.append('dir %s 0755 0 0' % directory)
    for src_name, dst_name in WIFI_FW_MAP:
        fw = WIFI_FW / src_name
        if not fw.is_file():
            note(embedded_firmware='ath12k/WCN7850/hw2.0/' + dst_name,
                 missing=src_name)
            continue
        embed(fw, '/lib/firmware/ath12k/WCN7850/hw2.0/' + dst_name)
        note(embedded_firmware='ath12k/WCN7850/hw2.0/' + dst_name,
             source=src_name, bytes=fw.stat().st_size)
    note(embedded_firmware='ath12k-wcn7850', files=len(wifi_present),
         bytes=sum((WIFI_FW / src).stat().st_size for src in wifi_present))
else:
    note(embedded_firmware='ath12k-wcn7850', missing='%s is empty' % WIFI_FW)

# The ADSP's 20 MB are embedded only on request (EMBED_ADSP_FW=1): the firmware
# loader resolves /lib/firmware against the initramfs, while /init keeps a
# bind-mount fallback for a root that carries its own copy.
ADSP_FW = FIRMWARE / 'adsp-fw'
adsp_files = sorted(f for f in ADSP_FW.iterdir() if f.is_file()) \
    if ADSP_FW.is_dir() and EMBED_ADSP else []
if adsp_files:
    entries.append('dir /lib/firmware/qcom/tuna 0755 0 0')
    for fw in adsp_files:
        embed(fw, '/lib/firmware/qcom/tuna/' + fw.name)
    note(adsp_firmware=len(adsp_files),
         adsp_firmware_bytes=sum(f.stat().st_size for f in adsp_files))

# The initramfs scripts and the device scripts, at the paths /init and the
# distro expect them.
for name, dest in (('init', '/init'), ('usb-login', '/sbin/usb-login'),
                   ('diagnose', '/sbin/diagnose'),
                   # Gadget composition and its distro-side half; /init
                   # copies both into the persistent root.
                   ('m2582-usb-gadget', '/sbin/m2582-usb-gadget'),
                   ('m2582-usb-net.initd', '/sbin/m2582-usb-net'),
                   # Session hook (udev, seatd, weston); /init installs it,
                   # its OpenRC service and the runlevel symlink every boot.
                   ('m2582-session', '/sbin/m2582-session'),
                   ('m2582-session.initd', '/sbin/m2582-session.initd')):
    entries.append('file %s %s 0755 0 0' % (dest, manifest_path(SRC / name)))
for name, dest in (
        # Starts the ADSP from userspace; /init bind-mounts its firmware first.
        ('m2582-adsp', '/sbin/m2582-adsp'),
        # Resets the bootloader's A/B retry counter, which otherwise runs to
        # zero and drops the board into fastboot.
        ('m2582-bootok', '/sbin/m2582-bootok')):
    entries.append('file %s %s 0755 0 0' % (dest, manifest_path(DEVICE / name)))

assets = {}

# qbootctl writes the GPT attribute bits that mark a boot successful. It is
# kept in the image so the A/B fix survives a userdata wipe, which would
# otherwise take /usr/local/bin/qbootctl with it.
if QBOOTCTL.is_file():
    check_static_aarch64(QBOOTCTL, 'qbootctl')
    entries.append('file /sbin/qbootctl %s 0755 0 0' % manifest_path(QBOOTCTL))
    assets['qbootctl'] = QBOOTCTL.stat().st_size
    note(qbootctl=str(QBOOTCTL), bytes=QBOOTCTL.stat().st_size)
else:
    note(qbootctl='missing, the A/B slot fix will not run (sh build-qbootctl.sh)')

# Rescue tools: a static mke2fs and the GPT editor. BusyBox only ships
# mkfs.ext2, without lazy inode-table initialisation and without a way to name
# ext4.
if MKE2FS.is_file():
    check_static_aarch64(MKE2FS, 'mke2fs')
    entries.append('file /sbin/mke2fs %s 0755 0 0' % manifest_path(MKE2FS))
    assets['mke2fs'] = MKE2FS.stat().st_size
    note(rescue_mke2fs=str(MKE2FS), bytes=MKE2FS.stat().st_size)
else:
    note(rescue_mke2fs='missing; no mkfs in the rescue shell (sh build-mke2fs.sh)')

# gpt-tool: the rescue shell has to be able to move the disk between the stock
# layout and the dual-system one, and BusyBox fdisk can only rewrite the whole
# table. It writes nothing but the GPT entry array and the two headers.
if GPT_TOOL.is_file():
    check_static_aarch64(GPT_TOOL, 'gpt-tool')
    entries.append('file /sbin/gpt-tool %s 0755 0 0' % manifest_path(GPT_TOOL))
    assets['gpt-tool'] = GPT_TOOL.stat().st_size
    note(gpt_tool=str(GPT_TOOL), bytes=GPT_TOOL.stat().st_size)
else:
    note(gpt_tool='missing; the rescue shell cannot edit the GPT '
                  '(sh build-gpt-tool.sh)')

# m2582-reboot: busybox reboot(1) cannot pass a reboot-mode string and
# /sys/class/reboot-mode is read-only here, so a tiny static binary performs
# the reboot(2) syscall with the mode argument.
entries.append('dir /usr 0755 0 0')
entries.append('dir /usr/bin 0755 0 0')
entries.append('file /usr/bin/m2582-reboot %s 0755 0 0'
               % manifest_path(DEVICE / 'm2582-reboot'))
cc = shutil.which('aarch64-linux-gnu-gcc')
strip = shutil.which('aarch64-linux-gnu-strip')
if cc:
    source = DEVICE / 'm2582-reboot.c'
    out = OUT / 'm2582-reboot'
    subprocess.run([cc, '-static', '-O2', '-Wall', '-o', str(out), str(source)],
                   check=True)
    if strip:
        subprocess.run([strip, str(out)], check=True)
    entries.append('file /usr/bin/m2582-reboot.bin %s 0755 0 0' % manifest_path(out))
    assets['m2582-reboot.bin'] = out.stat().st_size
    note(userspace_tool='m2582-reboot', bytes=out.stat().st_size)
else:
    note(userspace_tools='skipped, no aarch64-linux-gnu-gcc')

manifest = OUT / 'manifest.txt'
manifest.write_text('\n'.join(entries) + '\n')
if not GEN_INIT_CPIO.is_file():
    raise SystemExit('build-initramfs: %s is missing; run the kernel build first '
                     '(it builds gen_init_cpio) or set GEN_INIT_CPIO' % GEN_INIT_CPIO)
# -t 0 pins every timestamp in the archive, so two builds of unchanged inputs
# produce byte-identical images.
archive = subprocess.check_output([str(GEN_INIT_CPIO), '-t', '0', str(manifest)])
cpio = OUT / 'initramfs.cpio'
cpio.write_bytes(archive)
gzip_path = OUT / 'initramfs.cpio.gz'
gzip_path.write_bytes(gzip.compress(archive, mtime=0))
report = {'busybox_sha256': busybox_sha256,
          'cpio_sha256': hashlib.sha256(archive).hexdigest(),
          'entries': len(entries), 'bytes': len(archive),
          'assets': assets,
          'purpose': 'RAM-only PID 1 and unauthenticated USB CDC ACM '
                     'diagnostic shell',
          'hardware_tested': False}
(OUT / 'build.json').write_text(json.dumps(report, indent=2) + '\n')
print(json.dumps(report))
