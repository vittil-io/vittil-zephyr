/*
 * Vittil for Zephyr: where a core dump is kept.
 *
 * The module is Zephyr's core dump backend (coredump_backend_other, the
 * hook for a backend outside Zephyr's tree). A fatal error has Zephyr write
 * the dump's floor, in its own format, through start(), buffer_output() and
 * end(); end() has the module add the rest (vittil_dump.c) before it closes
 * the dump. The module's thread reads it back at the next boot through
 * coredump_query() and coredump_cmd().
 *
 * The store is the flash partition labelled coredump_partition:
 *
 *   the header  written last, by end(): a dump is stored once it is there
 *   the mark    written by a later crash that found a dump stored
 *   the dump    as Zephyr handed it over
 *
 * The first crash is kept: start() reads the header before it erases, and
 * with a dump stored this crash writes its mark and nothing else; the next
 * boot sends the stored dump, then the later crash with why it has none
 * (vittil.c). Every byte Zephyr hands over is counted against the room. The
 * module fits what it adds into the room the floor left. A floor larger
 * than the room is not stored: where a dump's header would be, end() writes that this crash was
 * under the floor, with the floor's size, for the next boot to report
 * (vittil.c). A crash that left no dump is said to the fatal error handler,
 * which takes a summary of it when the build has one.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/debug/coredump.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>

#include "vittil_priv.h"

LOG_MODULE_DECLARE(vittil, CONFIG_VITTIL_LOG_LEVEL);

#ifdef CONFIG_PARTITION_MANAGER_ENABLED
/* nRF Connect SDK with Partition Manager on: the flash areas are Partition
 * Manager's, not the devicetree's, and the partition is the module's own
 * entry there (pm.yml), in the internal flash.
 */
#include <pm_config.h>
#ifdef PM_COREDUMP_PARTITION_ID
#define DUMP_PARTITION_EXISTS 1
#define DUMP_PARTITION_ID     PM_COREDUMP_PARTITION_ID
#else
#define DUMP_PARTITION_EXISTS 0
#define DUMP_PARTITION_ID     0
#endif
#define DUMP_FLASH DT_CHOSEN(zephyr_flash)
#elif DT_NODE_EXISTS(DT_NODELABEL(coredump_partition))
#define DUMP_PARTITION DT_NODELABEL(coredump_partition)
#ifdef DT_PARTITION_ID
/* Zephyr 4.4 on: a partition of a fixed-partitions table, or a mapped one */
#define DUMP_PARTITION_EXISTS DT_PARTITION_EXISTS(DUMP_PARTITION)
#define DUMP_PARTITION_ID     DT_PARTITION_ID(DUMP_PARTITION)
#define DUMP_FLASH            DT_MEM_FROM_PARTITION(DUMP_PARTITION)
#else
/* before: a fixed-partitions table under its flash is the one kind */
#define DUMP_PARTITION_EXISTS DT_NODE_HAS_COMPAT(DT_PARENT(DUMP_PARTITION), fixed_partitions)
#define DUMP_PARTITION_ID     DT_FIXED_PARTITION_ID(DUMP_PARTITION)
#define DUMP_FLASH            DT_GPARENT(DUMP_PARTITION)
#endif
#else
/* The devicetree has no such partition, which the build said in a warning
 * (CMakeLists.txt). Nothing opens: no crash is stored, and each is reported
 * the way a crash whose dump was not stored is.
 */
#define DUMP_NOWHERE 1
#endif

#ifdef DUMP_NOWHERE
#define WRITE_BLOCK 4
#else
BUILD_ASSERT(DUMP_PARTITION_EXISTS, "Vittil keeps the core dump in a flash partition labelled coredump_partition: "
				    "the devicetree's is not one (or, with it on, Partition Manager has none)");

/* Flash is written a whole write block at a time. */
#define WRITE_BLOCK DT_PROP(DUMP_FLASH, write_block_size)
#endif
#define CHUNK       ROUND_UP(64, WRITE_BLOCK)

#define STORE_MAGIC 0x31445456u /* "VTD1": a dump is stored */
#define UNDER_MAGIC 0x31555456u /* "VTU1": the last crash's floor did not fit; size is the floor's */
#define LATER_MARK  0x314c5456u /* "VTL1" */

struct store_header {
	uint32_t magic;
	uint32_t size; /* of the dump, or of the floor that did not fit */
	uint32_t crc;  /* crc32 (IEEE) of the dump */
};

#define MARK_AT ROUND_UP(sizeof(struct store_header), WRITE_BLOCK)
#define DUMP_AT (MARK_AT + ROUND_UP(sizeof(uint32_t), WRITE_BLOCK))

/* The dump being written. */
static struct {
	const struct flash_area *fa; /* NULL: this crash writes no dump */
	size_t len;                  /* bytes Zephyr handed over */
	size_t written;              /* of them, in flash */
	size_t fill;                 /* of them, in buf */
	uint32_t crc;                /* of the written bytes */
	int err;
	uint8_t buf[CHUNK];
} st;

static bool missed; /* this boot's last crash left no dump: set while one is stored, until it is */

static const struct flash_area *partition(void)
{
#ifdef DUMP_NOWHERE
	return NULL;
#else
	const struct flash_area *fa;

	if (flash_area_open(DUMP_PARTITION_ID, &fa) != 0 || !device_is_ready(flash_area_get_device(fa))) {
		return NULL;
	}
	return fa;
#endif
}

/* The stored dump's header; false when no dump is stored. */
static bool stored(const struct flash_area *fa, struct store_header *hdr)
{
	return fa != NULL && flash_area_read(fa, 0, hdr, sizeof(*hdr)) == 0 && hdr->magic == STORE_MAGIC &&
	       hdr->size > 0 && hdr->size <= fa->fa_size - DUMP_AT;
}

/* The header or the mark, in its own write blocks. */
static int slot_write(const struct flash_area *fa, off_t at, const void *slot, size_t size)
{
	memset(st.buf, 0xff, sizeof(st.buf));
	memcpy(st.buf, slot, size);
	return flash_area_write(fa, at, st.buf, ROUND_UP(size, WRITE_BLOCK));
}

bool vittil_store_later_crash(void)
{
	const struct flash_area *fa = partition();
	uint32_t mark = 0;

	return fa != NULL && flash_area_read(fa, MARK_AT, &mark, sizeof(mark)) == 0 && mark == LATER_MARK;
}

bool vittil_store_under(struct vittil_no_dump *why)
{
	const struct flash_area *fa = partition();
	struct store_header hdr;

	if (fa == NULL || flash_area_read(fa, 0, &hdr, sizeof(hdr)) != 0 || hdr.magic != UNDER_MAGIC) {
		return false;
	}
	why->floor = hdr.size;
	why->room = fa->fa_size - DUMP_AT;
	return true;
}

bool vittil_store_missed(void)
{
	return missed;
}

/*
 * The whole partition back to its erased state: an erase, or with a flash
 * that has no erase of its own in the build (Zephyr has such from 3.7),
 * flash_area_flatten(), which fills that one and erases any other.
 */
static int wipe(const struct flash_area *fa)
{
#if defined(CONFIG_FLASH_HAS_NO_EXPLICIT_ERASE)
	return flash_area_flatten(fa, 0, fa->fa_size);
#else
	return flash_area_erase(fa, 0, fa->fa_size);
#endif
}

static void store_start(void)
{
	const struct flash_area *fa = partition();
	struct store_header hdr;

	memset(&st, 0, sizeof(st));
	missed = true; /* until end() has stored it */
	if (fa == NULL) {
		LOG_ERR("the core dump's partition does not open: this crash is not stored");
		return;
	}
	if (stored(fa, &hdr)) {
		if (!vittil_store_later_crash()) {
			const uint32_t mark = LATER_MARK;

			(void)slot_write(fa, MARK_AT, &mark, sizeof(mark));
		}
		return;
	}
	st.err = wipe(fa);
	st.fa = fa;
}

/* What is in buf goes to flash, the last write block filled out. */
static void flush(void)
{
	if (st.err != 0 || st.fill == 0) {
		return;
	}
	memset(st.buf + st.fill, 0xff, sizeof(st.buf) - st.fill);
	st.err = flash_area_write(st.fa, DUMP_AT + st.written, st.buf, ROUND_UP(st.fill, WRITE_BLOCK));
	st.crc = crc32_ieee_update(st.crc, st.buf, st.fill);
	st.written += st.fill;
	st.fill = 0;
}

static void store_buffer_output(uint8_t *buf, size_t len)
{
	if (st.fa == NULL) {
		return;
	}
	st.len += len;
	if (st.err == 0 && st.len > st.fa->fa_size - DUMP_AT) {
		st.err = -ENOSPC;
	}
	while (st.err == 0 && len > 0) {
		size_t n = MIN(len, sizeof(st.buf) - st.fill);

		memcpy(st.buf + st.fill, buf, n);
		st.fill += n;
		buf += n;
		len -= n;
		if (st.fill == sizeof(st.buf)) {
			flush();
		}
	}
}

static void store_end(void)
{
	/* Filled for every crash: one that stores no dump has its summary's
	 * record cut from this block.
	 */
	size_t size;
	const uint8_t *record = vittil_record_block(&size);

	if (st.fa == NULL) {
		return;
	}
	if (st.err == 0) {
		/* Zephyr's part of the floor is in; the record ends the floor */
		coredump_memory_dump((uintptr_t)record, (uintptr_t)record + size);
	}
	if (st.err == 0) {
		vittil_dump_rest(st.fa->fa_size - DUMP_AT, st.len);
	}
	flush();
	if (st.err == 0) {
		const struct store_header hdr = {.magic = STORE_MAGIC, .size = st.len, .crc = st.crc};

		st.err = slot_write(st.fa, 0, &hdr, sizeof(hdr));
	}
	if (st.err == -ENOSPC) {
		/* every byte Zephyr handed over was the floor's */
		const struct store_header hdr = {.magic = UNDER_MAGIC, .size = st.len};

		(void)slot_write(st.fa, 0, &hdr, sizeof(hdr));
		LOG_ERR("the dump's floor (%u bytes) is larger than the partition's room (%u): the dump is not stored",
			(unsigned int)st.len, (unsigned int)(st.fa->fa_size - DUMP_AT));
	} else if (st.err != 0) {
		LOG_ERR("the dump is not stored (flash error %d)", st.err);
	}
	missed = st.err != 0;
	st.fa = NULL;
}

static int store_query(enum coredump_query_id id, void *arg)
{
	const struct flash_area *fa = partition();
	struct store_header hdr;

	ARG_UNUSED(arg);
	switch (id) {
	case COREDUMP_QUERY_HAS_STORED_DUMP:
		return stored(fa, &hdr) ? 1 : 0;
	case COREDUMP_QUERY_GET_STORED_DUMP_SIZE:
		return stored(fa, &hdr) ? (int)hdr.size : 0;
	default:
		return -ENOTSUP;
	}
}

/* 1 when the stored dump's bytes are the ones the header was written for. */
static int verify(const struct flash_area *fa, const struct store_header *hdr)
{
	uint8_t buf[64];
	uint32_t crc = 0;

	for (size_t off = 0; off < hdr->size; off += sizeof(buf)) {
		size_t n = MIN(sizeof(buf), hdr->size - off);

		if (flash_area_read(fa, DUMP_AT + off, buf, n) != 0) {
			return 0;
		}
		crc = crc32_ieee_update(crc, buf, n);
	}
	return crc == hdr->crc ? 1 : 0;
}

static int store_cmd(enum coredump_cmd_id id, void *arg)
{
	const struct flash_area *fa = partition();
	struct coredump_cmd_copy_arg *copy = arg;
	struct store_header hdr;

	if (fa == NULL) {
		return -ENODEV;
	}
	switch (id) {
	case COREDUMP_CMD_VERIFY_STORED_DUMP:
		return stored(fa, &hdr) ? verify(fa, &hdr) : 0;
	case COREDUMP_CMD_COPY_STORED_DUMP:
		if (copy == NULL || !stored(fa, &hdr) || copy->offset < 0 || copy->length > hdr.size ||
		    (size_t)copy->offset > hdr.size - copy->length) {
			return -EINVAL;
		}
		if (flash_area_read(fa, DUMP_AT + copy->offset, copy->buffer, copy->length) != 0) {
			return -EIO;
		}
		return (int)copy->length;
	case COREDUMP_CMD_ERASE_STORED_DUMP:
		return wipe(fa);
	default:
		return -ENOTSUP;
	}
}

struct coredump_backend_api coredump_backend_other = {
	.start = store_start,
	.end = store_end,
	.buffer_output = store_buffer_output,
	.query = store_query,
	.cmd = store_cmd,
};
