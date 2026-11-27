// SPDX-License-Identifier: GPL-2.0-only
/*
 * gpt-tool - minimal GUID Partition Table editor for the M2582 initramfs.
 *
 * The rescue shell has to be able to move a phone between the stock layout and
 * the current dual-system one (sda24 "linux", sda25 "userdata"), and BusyBox
 * fdisk can only rewrite the whole table. This program does three things and
 * nothing else:
 *
 *   gpt-tool list <disk>
 *   gpt-tool rename <disk> <num> <name>
 *   gpt-tool delete <disk> <num>
 *
 * It writes only the partition entry array and the two GPT headers; the
 * protective MBR (LBA 0) and every partition's data are never touched.
 *
 * Every operation re-validates the table before it writes anything: the
 * 'EFI PART' signature, the header CRC32, the entry-array CRC32 and the backup
 * header. A disk whose checksums do not match is refused instead of
 * "repaired". The entry array is written back identically to both copies and
 * both headers get a fresh entry-array CRC and header CRC.
 *
 * The GPT sector size is the device's logical block size: a block device is
 * asked through BLKSSZGET (the UFS disk on this board reports 4096, not 512),
 * and a regular file (a dd image, for testing) defaults to 512 with the
 * GPT_SECTOR_SIZE environment variable as the override.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* BLKSSZGET from <linux/fs.h>; spelled out so no kernel header is needed. */
#ifndef BLKSSZGET
#define BLKSSZGET		0x1268
#endif

#define DEFAULT_SECTOR_SIZE	512
#define MAX_SECTOR_SIZE		65536
#define GPT_SIGNATURE		"EFI PART"
#define HDR_SIGNATURE_LEN	8
#define HDR_MIN_SIZE		92
#define HDR_CRC			16
#define HDR_CURRENT_LBA		24
#define HDR_BACKUP_LBA		32
#define HDR_FIRST_USABLE	40
#define HDR_LAST_USABLE		48
#define HDR_ENTRIES_LBA		72
#define HDR_ENTRY_COUNT		80
#define HDR_ENTRY_SIZE		84
#define HDR_ENTRIES_CRC		88
#define ENTRY_TYPE		0
#define ENTRY_FIRST_LBA		32
#define ENTRY_LAST_LBA		40
#define ENTRY_NAME		56
#define ENTRY_MIN_SIZE		128
#define ENTRY_NAME_BYTES	72
#define NAME_MAX_UNITS		(ENTRY_NAME_BYTES / 2)	/* 36 UTF-16 code units */
#define MAX_ENTRIES		4096
#define MAX_ENTRY_SIZE		4096
#define MAX_ARRAY_BYTES		(4u << 20)

struct gpt {
	const char *path;
	int fd;
	uint32_t sector_size;
	uint64_t last_lba;		/* last LBA of the disk, i.e. the backup header */
	uint64_t header_lba[2];		/* [0] primary (1), [1] backup (last) */
	uint8_t *header[2];		/* one sector each */
	uint8_t *scratch;		/* one sector, for the CRC computation */
	uint8_t *entries[2];		/* primary and backup entry arrays */
	uint64_t entries_lba[2];
	uint32_t num_entries;
	uint32_t entry_size;
	uint64_t entries_bytes;		/* number_of_entries * size_of_entry */
	uint32_t entries_sectors;	/* the same, rounded up to whole sectors */
	size_t array_bytes;		/* bytes read and written per copy */
};

static const char *prog = "gpt-tool";

static void die(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "%s: ", prog);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

static void *xmalloc(size_t len)
{
	void *p = malloc(len);

	if (!p)
		die("out of memory");
	return p;
}

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const uint8_t *p)
{
	return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* The CRC32 the GPT specification uses: reflected IEEE 802.3, no final xor
 * change beyond the usual one, and no table (the arrays are small). */
static uint32_t crc32(const void *buf, size_t len)
{
	const uint8_t *p = buf;
	uint32_t crc = 0xffffffffu;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= p[i];
		for (bit = 0; bit < 8; bit++) {
			if (crc & 1)
				crc = (crc >> 1) ^ 0xedb88320u;
			else
				crc >>= 1;
		}
	}
	return crc ^ 0xffffffffu;
}

static void pread_full(int fd, void *buf, size_t len, uint64_t off,
		       const char *what)
{
	uint8_t *p = buf;

	while (len) {
		ssize_t n = pread(fd, p, len, (off_t)off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			die("read %s: %s", what, strerror(errno));
		}
		if (!n)
			die("read %s: unexpected end of disk", what);
		p += n;
		len -= (size_t)n;
		off += (uint64_t)n;
	}
}

static void pwrite_full(int fd, const void *buf, size_t len, uint64_t off,
			const char *what)
{
	const uint8_t *p = buf;

	while (len) {
		ssize_t n = pwrite(fd, p, len, (off_t)off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			die("write %s: %s", what, strerror(errno));
		}
		if (!n)
			die("write %s: short write", what);
		p += n;
		len -= (size_t)n;
		off += (uint64_t)n;
	}
}

/* GPT_SECTOR_SIZE=<n>: sector size for an image, where the kernel cannot be
 * asked. Ignored for block devices, which answer for themselves. */
static uint32_t env_sector_size(void)
{
	const char *value = getenv("GPT_SECTOR_SIZE");
	char *end;
	unsigned long size;

	if (!value || !*value)
		return 0;
	errno = 0;
	size = strtoul(value, &end, 10);
	if (errno || *end || !size)
		die("GPT_SECTOR_SIZE=%s is not a positive decimal number", value);
	if (size < DEFAULT_SECTOR_SIZE || size > MAX_SECTOR_SIZE ||
	    (size & (size - 1)))
		die("GPT_SECTOR_SIZE must be a power of two between %d and %d",
		    DEFAULT_SECTOR_SIZE, MAX_SECTOR_SIZE);
	return (uint32_t)size;
}

/* The GPT sector size is the device's logical block size: the UFS disk on
 * this board reports 4096, so assuming 512 puts LBA 1 at the wrong offset. */
static uint32_t block_sector_size(int fd)
{
	unsigned int size = 0;

	if (ioctl(fd, BLKSSZGET, &size) || size < DEFAULT_SECTOR_SIZE ||
	    size > MAX_SECTOR_SIZE || (size & (size - 1)))
		return DEFAULT_SECTOR_SIZE;
	return (uint32_t)size;
}

static uint64_t disk_last_lba(struct gpt *g)
{
	struct stat st;
	off_t bytes;

	if (fstat(g->fd, &st))
		die("%s: %s", g->path, strerror(errno));
	if (!S_ISREG(st.st_mode) && !S_ISBLK(st.st_mode))
		die("%s: not a block device or regular file", g->path);
	bytes = lseek(g->fd, 0, SEEK_END);
	if (bytes < 0)
		die("%s: cannot determine the disk size: %s", g->path,
		    strerror(errno));
	if ((uint64_t)bytes < 4 * (uint64_t)g->sector_size)
		die("%s: %" PRIu64 " bytes is too small to hold a GPT with %u-byte "
		    "sectors", g->path, (uint64_t)bytes, g->sector_size);
	if ((uint64_t)bytes % g->sector_size)
		die("%s: size %" PRIu64 " is not a multiple of the %u-byte sector "
		    "size", g->path, (uint64_t)bytes, g->sector_size);
	return (uint64_t)bytes / g->sector_size - 1;
}

static const char *side_name(int side)
{
	return side ? "backup" : "primary";
}

/* Signature and CRC32 of one header; own_lba is where it was read from. */
static void validate_header(const uint8_t *hdr, uint64_t own_lba, int side,
			    uint32_t sector_size)
{
	static uint8_t tmp[MAX_SECTOR_SIZE];	/* single-threaded program */
	uint32_t size = get_le32(hdr + 12);
	uint32_t stored = get_le32(hdr + HDR_CRC);

	if (memcmp(hdr, GPT_SIGNATURE, HDR_SIGNATURE_LEN))
		die("LBA %" PRIu64 ": signature is not 'EFI PART' (no GPT here, or "
		    "wrong sector size %u)", own_lba, sector_size);
	if (size < HDR_MIN_SIZE || size > sector_size)
		die("%s header at LBA %" PRIu64 ": header size %u does not fit a "
		    "%u-byte sector", side_name(side), own_lba, size, sector_size);
	if (get_le64(hdr + HDR_CURRENT_LBA) != own_lba)
		die("%s header at LBA %" PRIu64 ": claims to reside at LBA %" PRIu64,
		    side_name(side), own_lba, get_le64(hdr + HDR_CURRENT_LBA));
	memcpy(tmp, hdr, size);
	put_le32(tmp + HDR_CRC, 0);
	if (crc32(tmp, size) != stored)
		die("%s header at LBA %" PRIu64 ": CRC32 mismatch (header is corrupt)",
		    side_name(side), own_lba);
}

static int entry_is_empty(const uint8_t *entry)
{
	static const uint8_t zero[16];

	return !memcmp(entry + ENTRY_TYPE, zero, sizeof(zero));
}

static void validate_entries(struct gpt *g, uint64_t first_usable,
			     uint64_t last_usable)
{
	uint32_t i;

	for (i = 1; i <= g->num_entries; i++) {
		const uint8_t *e = g->entries[0] + (uint64_t)(i - 1) * g->entry_size;
		uint64_t first = get_le64(e + ENTRY_FIRST_LBA);
		uint64_t last = get_le64(e + ENTRY_LAST_LBA);

		if (entry_is_empty(e))
			continue;
		if (first < first_usable || last > last_usable || last < first)
			die("partition %u covers LBA %" PRIu64 "..%" PRIu64
			    ", outside the usable range %" PRIu64 "..%" PRIu64,
			    i, first, last, first_usable, last_usable);
	}
}

/* Read and validate everything; called again after a write as a read-back
 * check. On failure nothing has been written yet. */
static void gpt_read(struct gpt *g)
{
	uint64_t backup_lba, first_usable, last_usable;
	uint32_t num, size;
	uint8_t *p, *q;

	free(g->header[0]);
	free(g->header[1]);
	free(g->scratch);
	free(g->entries[0]);
	free(g->entries[1]);
	g->header[0] = g->header[1] = g->scratch = NULL;
	g->entries[0] = g->entries[1] = NULL;

	g->last_lba = disk_last_lba(g);
	g->header_lba[0] = 1;
	g->header_lba[1] = g->last_lba;
	g->header[0] = xmalloc(g->sector_size);
	g->header[1] = xmalloc(g->sector_size);
	g->scratch = xmalloc(g->sector_size);

	pread_full(g->fd, g->header[0], g->sector_size,
		   (uint64_t)1 * g->sector_size, "primary GPT header");
	validate_header(g->header[0], 1, 0, g->sector_size);
	p = g->header[0];

	backup_lba = get_le64(p + HDR_BACKUP_LBA);
	first_usable = get_le64(p + HDR_FIRST_USABLE);
	last_usable = get_le64(p + HDR_LAST_USABLE);
	num = get_le32(p + HDR_ENTRY_COUNT);
	size = get_le32(p + HDR_ENTRY_SIZE);

	if (backup_lba != g->last_lba)
		die("backup header claims LBA %" PRIu64 " but the disk ends at LBA "
		    "%" PRIu64 " (a grown or shrunk image needs its GPT repaired "
		    "first)", backup_lba, g->last_lba);
	if (!num || num > MAX_ENTRIES)
		die("implausible partition entry count %u", num);
	if (size < ENTRY_MIN_SIZE || size > MAX_ENTRY_SIZE || size % ENTRY_MIN_SIZE)
		die("implausible partition entry size %u", size);

	g->num_entries = num;
	g->entry_size = size;
	g->entries_bytes = (uint64_t)num * size;
	if (g->entries_bytes > MAX_ARRAY_BYTES)
		die("partition entry array of %" PRIu64 " bytes is too large",
		    g->entries_bytes);
	g->entries_sectors = (uint32_t)
		((g->entries_bytes + g->sector_size - 1) / g->sector_size);
	g->array_bytes = (size_t)g->entries_sectors * g->sector_size;

	g->entries_lba[0] = get_le64(p + HDR_ENTRIES_LBA);
	if (g->entries_lba[0] < 2 ||
	    g->entries_lba[0] + g->entries_sectors > first_usable)
		die("primary entry array at LBA %" PRIu64 " does not fit before the "
		    "first usable LBA %" PRIu64,
		    g->entries_lba[0], first_usable);
	if (first_usable > last_usable || last_usable >= g->last_lba)
		die("usable LBA range %" PRIu64 "..%" PRIu64 " is invalid",
		    first_usable, last_usable);

	g->entries[0] = xmalloc(g->array_bytes);
	pread_full(g->fd, g->entries[0], g->array_bytes,
		   g->entries_lba[0] * g->sector_size,
		   "primary partition entries");
	if (crc32(g->entries[0], (size_t)g->entries_bytes) !=
	    get_le32(p + HDR_ENTRIES_CRC))
		die("primary partition entry CRC32 mismatch (entries at LBA %" PRIu64
		    " are corrupt)", g->entries_lba[0]);

	pread_full(g->fd, g->header[1], g->sector_size,
		   g->header_lba[1] * g->sector_size, "backup GPT header");
	validate_header(g->header[1], g->header_lba[1], 1, g->sector_size);
	q = g->header[1];
	if (get_le64(q + HDR_BACKUP_LBA) != 1)
		die("backup header does not point back at LBA 1");
	if (get_le32(q + HDR_ENTRY_COUNT) != num ||
	    get_le32(q + HDR_ENTRY_SIZE) != size)
		die("backup header disagrees about the partition entry array");
	if (get_le64(q + HDR_FIRST_USABLE) != first_usable ||
	    get_le64(q + HDR_LAST_USABLE) != last_usable)
		die("backup header disagrees about the usable LBA range");

	g->entries_lba[1] = get_le64(q + HDR_ENTRIES_LBA);
	if (g->entries_lba[1] < 2 ||
	    g->entries_lba[1] + g->entries_sectors > g->last_lba)
		die("backup entry array at LBA %" PRIu64 " does not fit before the "
		    "backup header at LBA %" PRIu64,
		    g->entries_lba[1], g->last_lba);
	g->entries[1] = xmalloc(g->array_bytes);
	pread_full(g->fd, g->entries[1], g->array_bytes,
		   g->entries_lba[1] * g->sector_size,
		   "backup partition entries");
	if (crc32(g->entries[1], (size_t)g->entries_bytes) !=
	    get_le32(q + HDR_ENTRIES_CRC))
		die("backup partition entry CRC32 mismatch (entries at LBA %" PRIu64
		    " are corrupt)", g->entries_lba[1]);

	validate_entries(g, first_usable, last_usable);
}

static void gpt_open(struct gpt *g, const char *path, int writable)
{
	uint32_t override = env_sector_size();
	struct stat st;

	memset(g, 0, sizeof(*g));
	g->path = path;
	g->fd = open(path, writable ? O_RDWR : O_RDONLY);
	if (g->fd < 0)
		die("%s: %s", path, strerror(errno));
	if (fstat(g->fd, &st))
		die("%s: %s", path, strerror(errno));
	if (S_ISBLK(st.st_mode))
		g->sector_size = block_sector_size(g->fd);
	else if (S_ISREG(st.st_mode))
		g->sector_size = override ? override : DEFAULT_SECTOR_SIZE;
	else
		die("%s: not a block device or regular file", path);
	gpt_read(g);
}

static uint32_t parse_index(struct gpt *g, const char *arg)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(arg, &end, 10);
	if (errno || !*arg || *end || arg[0] == '-')
		die("partition number '%s' is not a positive decimal number", arg);
	if (!value || value > g->num_entries)
		die("partition number %lu is out of range (1..%u)", value,
		    g->num_entries);
	return (uint32_t)value;
}

/* Decode one UTF-8 sequence; returns its length or 0 when invalid. */
static size_t utf8_decode(const char *s, uint32_t *cp)
{
	const uint8_t *p = (const uint8_t *)s;
	uint32_t c = p[0];
	size_t len, i;

	if (c < 0x80) {
		*cp = c;
		return 1;
	}
	if ((c & 0xe0) == 0xc0) {
		len = 2;
		c &= 0x1f;
	} else if ((c & 0xf0) == 0xe0) {
		len = 3;
		c &= 0x0f;
	} else if ((c & 0xf8) == 0xf0) {
		len = 4;
		c &= 0x07;
	} else {
		return 0;
	}
	for (i = 1; i < len; i++) {
		if ((p[i] & 0xc0) != 0x80)
			return 0;
		c = (c << 6) | (p[i] & 0x3f);
	}
	/* Reject overlong forms, UTF-16 surrogates and values past U+10FFFF. */
	if ((len == 2 && c < 0x80) || (len == 3 && c < 0x800) ||
	    (len == 4 && c < 0x10000))
		return 0;
	if (c >= 0xd800 && c <= 0xdfff)
		return 0;
	if (c > 0x10ffff)
		return 0;
	*cp = c;
	return len;
}

static void utf8_emit(uint8_t *out, size_t *pos, uint32_t cp)
{
	if (cp < 0x80) {
		out[(*pos)++] = (uint8_t)cp;
	} else if (cp < 0x800) {
		out[(*pos)++] = (uint8_t)(0xc0 | (cp >> 6));
		out[(*pos)++] = (uint8_t)(0x80 | (cp & 0x3f));
	} else if (cp < 0x10000) {
		out[(*pos)++] = (uint8_t)(0xe0 | (cp >> 12));
		out[(*pos)++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3f));
		out[(*pos)++] = (uint8_t)(0x80 | (cp & 0x3f));
	} else {
		out[(*pos)++] = (uint8_t)(0xf0 | (cp >> 18));
		out[(*pos)++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3f));
		out[(*pos)++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3f));
		out[(*pos)++] = (uint8_t)(0x80 | (cp & 0x3f));
	}
}

/* Encode a UTF-8 name into the fixed 72-byte UTF-16LE field. */
static void encode_name(const char *name, uint8_t *field)
{
	uint8_t units[ENTRY_NAME_BYTES];
	size_t pos = 0, len = strlen(name), count = 0;

	memset(field, 0, ENTRY_NAME_BYTES);
	while (pos < len) {
		uint32_t cp;
		size_t used = utf8_decode(name + pos, &cp);

		if (!used)
			die("name is not valid UTF-8 at byte %zu", pos);
		pos += used;
		if (cp < 0x10000) {
			if (count + 1 > NAME_MAX_UNITS)
				die("name is longer than the %d UTF-16 code units a GPT "
				    "entry allows", NAME_MAX_UNITS);
			put_le16(units + 2 * count, (uint16_t)cp);
			count += 1;
		} else {
			if (count + 2 > NAME_MAX_UNITS)
				die("name is longer than the %d UTF-16 code units a GPT "
				    "entry allows", NAME_MAX_UNITS);
			cp -= 0x10000;
			put_le16(units + 2 * count, (uint16_t)(0xd800 + (cp >> 10)));
			put_le16(units + 2 * count + 2, (uint16_t)(0xdc00 | (cp & 0x3ff)));
			count += 2;
		}
	}
	memcpy(field, units, count * 2);
}

static void fmt_guid(const uint8_t *guid, char *out, size_t len)
{
	snprintf(out, len, "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
		 get_le32(guid), get_le16(guid + 4), get_le16(guid + 6),
		 guid[8], guid[9], guid[10], guid[11], guid[12], guid[13],
		 guid[14], guid[15]);
}

static void fmt_name(const uint8_t *field, char *out, size_t len)
{
	size_t pos = 0, i;

	for (i = 0; i + 1 < ENTRY_NAME_BYTES && pos + 4 < len; i += 2) {
		uint32_t cp = get_le16(field + i);

		if (!cp)
			break;
		if (cp >= 0xd800 && cp <= 0xdbff && i + 3 < ENTRY_NAME_BYTES) {
			uint32_t low = get_le16(field + i + 2);

			if (low >= 0xdc00 && low <= 0xdfff) {
				cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
				i += 2;
			}
		}
		utf8_emit((uint8_t *)out, &pos, cp);
	}
	out[pos] = '\0';
}

static void fmt_size(uint64_t bytes, char *out, size_t len)
{
	static const char *const unit[] = { "B", "KiB", "MiB", "GiB", "TiB" };
	double value = (double)bytes;
	int i = 0;

	while (value >= 1024.0 && i < 4) {
		value /= 1024.0;
		i++;
	}
	if (i)
		snprintf(out, len, "%.1f %s", value, unit[i]);
	else
		snprintf(out, len, "%" PRIu64 " %s", bytes, unit[i]);
}

static void cmd_list(struct gpt *g)
{
	uint32_t i;

	/* A wrong sector size is the one failure that looks like "no GPT",
	 * so say what was assumed whenever it is not the 512-byte default. */
	if (g->sector_size != DEFAULT_SECTOR_SIZE)
		fprintf(stderr, "%s: %s: %u-byte sectors\n", prog, g->path,
			g->sector_size);
	printf("%3s %12s %12s %10s  %-36s  %s\n", "#", "start LBA", "end LBA",
	       "size", "type GUID", "name");
	for (i = 1; i <= g->num_entries; i++) {
		const uint8_t *e = g->entries[0] + (uint64_t)(i - 1) * g->entry_size;
		char size[32], guid[40], name[NAME_MAX_UNITS * 4 + 4];
		uint64_t first = get_le64(e + ENTRY_FIRST_LBA);
		uint64_t last = get_le64(e + ENTRY_LAST_LBA);

		if (entry_is_empty(e))
			continue;
		fmt_size((last - first + 1) * g->sector_size, size, sizeof(size));
		fmt_guid(e + ENTRY_TYPE, guid, sizeof(guid));
		fmt_name(e + ENTRY_NAME, name, sizeof(name));
		printf("%3u %12" PRIu64 " %12" PRIu64 " %10s  %s  \"%s\"\n",
		       i, first, last, size, guid, name);
	}
}

/* Write the entry array to both copies, then both headers with fresh CRCs. */
static void gpt_store(struct gpt *g)
{
	uint32_t entries_crc = crc32(g->entries[0], (size_t)g->entries_bytes);
	int side;

	/* The primary copy is authoritative: it is what was just edited, and
	 * both copies are kept identical from here on. */
	memcpy(g->entries[1], g->entries[0], (size_t)g->entries_bytes);
	if (g->array_bytes > (size_t)g->entries_bytes)
		memset(g->entries[1] + g->entries_bytes, 0,
		       g->array_bytes - (size_t)g->entries_bytes);

	for (side = 0; side < 2; side++)
		pwrite_full(g->fd, g->entries[side], g->array_bytes,
			    g->entries_lba[side] * g->sector_size,
			    "partition entries");

	for (side = 0; side < 2; side++) {
		uint32_t hdr_size = get_le32(g->header[side] + 12);

		put_le32(g->header[side] + HDR_ENTRIES_CRC, entries_crc);
		memcpy(g->scratch, g->header[side], hdr_size);
		put_le32(g->scratch + HDR_CRC, 0);
		put_le32(g->header[side] + HDR_CRC, crc32(g->scratch, hdr_size));
		pwrite_full(g->fd, g->header[side], g->sector_size,
			    g->header_lba[side] * g->sector_size, "GPT header");
	}
	if (fsync(g->fd))
		die("%s: fsync: %s", g->path, strerror(errno));

	/* Read everything back and re-check the CRCs: a write that did not
	 * land must not look like success. */
	gpt_read(g);
}

static void cmd_rename(struct gpt *g, const char *arg, const char *name)
{
	uint32_t index = parse_index(g, arg);
	uint8_t *entry = g->entries[0] + (uint64_t)(index - 1) * g->entry_size;
	uint8_t field[ENTRY_NAME_BYTES];

	if (entry_is_empty(entry))
		die("partition %u is empty; nothing to rename", index);
	encode_name(name, field);
	memcpy(entry + ENTRY_NAME, field, ENTRY_NAME_BYTES);
	gpt_store(g);
	printf("renamed partition %u to \"%s\"\n", index, name);
}

static void cmd_delete(struct gpt *g, const char *arg)
{
	uint32_t index = parse_index(g, arg);
	uint8_t *entry = g->entries[0] + (uint64_t)(index - 1) * g->entry_size;

	if (entry_is_empty(entry))
		die("partition %u is empty; nothing to delete", index);
	memset(entry, 0, g->entry_size);
	gpt_store(g);
	printf("deleted partition %u\n", index);
}

static void usage(FILE *out, int status)
{
	fprintf(out,
		"usage: gpt-tool list <disk>\n"
		"       gpt-tool rename <disk> <num> <name>\n"
		"       gpt-tool delete <disk> <num>\n"
		"\n"
		"<disk> is a block device or a disk image; partitions are numbered "
		"from 1.\n"
		"The GPT sector size is the block device's logical block size, and "
		"%d otherwise;\n"
		"GPT_SECTOR_SIZE=<n> overrides it for an image (e.g. 4096).\n"
		"rename accepts up to %d UTF-16 code units and clears the name when "
		"<name> is empty.\n"
		"Only the GPT entry array and its two headers are written.\n",
		DEFAULT_SECTOR_SIZE, NAME_MAX_UNITS);
	exit(status);
}

int main(int argc, char **argv)
{
	struct gpt g;

	if (argc < 2)
		usage(stderr, 2);
	if (!strcmp(argv[1], "list")) {
		if (argc != 3)
			usage(stderr, 2);
		gpt_open(&g, argv[2], 0);
		cmd_list(&g);
	} else if (!strcmp(argv[1], "rename")) {
		if (argc != 5)
			usage(stderr, 2);
		gpt_open(&g, argv[2], 1);
		cmd_rename(&g, argv[3], argv[4]);
	} else if (!strcmp(argv[1], "delete")) {
		if (argc != 4)
			usage(stderr, 2);
		gpt_open(&g, argv[2], 1);
		cmd_delete(&g, argv[3]);
	} else if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help") ||
		   !strcmp(argv[1], "help")) {
		usage(stdout, 0);
	} else {
		usage(stderr, 2);
	}
	close(g.fd);
	return 0;
}
