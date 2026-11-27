/*
 * m2582-reboot.bin -- ask the kernel to reboot into a bootloader mode.
 *
 * The PMK8550's SDAM2 restart-reason field is written by the nvmem-reboot-mode
 * notifier on the way down, and the bootloader reads it to choose between
 * Linux, fastboot and recovery.  busybox's reboot(1) cannot pass a mode and
 * /sys/class/reboot-mode is read-only, so the raw reboot(2) syscall is the only
 * route.  Calling libc's reboot() symbol instead is wrong on both musl and
 * glibc: that is the one-argument BSD form, and the four-argument form returns
 * EINVAL.  SYS_reboot is 142 on arm64.
 *
 * Statically linked so the tool is present whatever userspace the board runs.
 *
 * Usage: m2582-reboot.bin [normal|bootloader|recovery]
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_reboot
#define SYS_reboot 142
#endif

#define LINUX_REBOOT_MAGIC1	0xfee1dead
#define LINUX_REBOOT_MAGIC2	672274793
#define LINUX_REBOOT_CMD_RESTART2 0xa1b2c3d4

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "normal";

	/* The raw reboot syscall does not flush persistent files for us. */
	sync();
	syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		LINUX_REBOOT_CMD_RESTART2, mode);

	/* Reached only if the kernel refused, which it does when the mode is
	 * not one the reboot-mode notifier knows. */
	fprintf(stderr, "m2582-reboot: reboot(%s) failed: %s\n", mode,
		strerror(errno));
	return 1;
}
