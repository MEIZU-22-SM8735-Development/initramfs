# Notices

The scripts and Python tooling in this repository are licensed under
GPL-2.0-only; see `LICENSE`.

## Built dependencies

Nothing third-party is vendored here; the build scripts fetch and compile
pinned upstream sources:

- **BusyBox 1.37.0** (GPL-2.0-only), https://busybox.net
- **qbootctl 0.2.2** (Apache-2.0), DebianOnMobile qbootctl; the build script pins
  commit `8c6bc77586cea5033440757ef968c34fff4e1333` and checks `git rev-parse HEAD`.
  Apache-2.0 license text: https://www.apache.org/licenses/LICENSE-2.0
- **e2fsprogs 1.47.2** (GPL-2.0 / LGPL-2.1), https://e2fsprogs.sourceforge.net;
  only `mke2fs` is built, statically, for the rescue shell.

Firmware is not part of this repository; it is staged into `./firmware` from
the organisation's `firmware` repository before packing the initramfs.
