/* Vittil for Zephyr: what the module's files share. */
#ifndef VITTIL_PRIV_H_
#define VITTIL_PRIV_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>

/*
 * What differs between Zephyr's releases is asked of the build, not of the
 * release's number: a header that is there, a setting the build has, a type
 * read from Zephyr's own. The one thing nothing in a build tells is in
 * vittil_summary.c.
 */

/* Zephyr's version: its header moved in 3.7. */
#if __has_include(<zephyr/version.h>)
#include <zephyr/version.h>
#else
#include <version.h>
#endif

/* The exception frame the fatal error handler is handed. Zephyr 3.7 named it
 * struct arch_esf, with a header of its own; before, each architecture's type.
 */
#if __has_include(<zephyr/arch/exception.h>)
#include <zephyr/arch/exception.h>
typedef struct arch_esf vittil_esf_t;
#else
typedef z_arch_esf_t vittil_esf_t;
#endif

/*
 * The record inside a core dump or a summary, little-endian. The server
 * finds it by its magic in a memory block of the dump
 * (data_model/zephyr_decode). After the fixed part: fatal_len bytes of the
 * fault's printed lines, then log_len bytes of log text, oldest first.
 */
#define VITTIL_RECORD_MAGIC   0x315a5456u /* "VTZ1" */
#define VITTIL_RECORD_VERSION 1
#define VITTIL_FLAG_FILLED    1u /* the record was filled */
#define VITTIL_FLAG_LOG_CUT   2u /* older log text did not fit the block */
#define VITTIL_FLAG_FATAL_CUT 4u /* the fault's lines did not all fit */

struct vittil_record {
	uint32_t magic;
	uint16_t version;
	uint16_t size; /* of this fixed part */
	uint32_t flags;
	uint32_t fatal_len;
	uint32_t log_len;
	uint32_t build_id_len;
	int64_t uptime_ms; /* k_uptime_get() when the record was filled */
	int64_t epoch;     /* seconds since 1970 then, from the thread's last clock note; 0 with no note */
	uint8_t build_id[20];
	char thread[32]; /* the thread that was running */
	uint32_t reserved;
} __packed;

BUILD_ASSERT(sizeof(struct vittil_record) == 96);

/*
 * The crash summary, little-endian: what the fatal error handler is handed,
 * as it is handed it, for a Cortex-M3 or later. The server reads it beside
 * the ELF; the stack's bytes are what it walks the frames from.
 */
#define VITTIL_SUMMARY_MAGIC   0x31535456u /* "VTS1" */
#define VITTIL_SUMMARY_VERSION 1
#define VITTIL_SUMMARY_STACK   512
#define VITTIL_SUMMARY_FATAL   256
#define VITTIL_SUMMARY_TEXT    768 /* the fault's lines (256), then the log (512) */

struct vittil_summary {
	uint32_t magic;
	uint16_t version;
	uint16_t size;       /* of this struct */
	uint32_t reason;     /* Zephyr's fatal error reason */
	uint32_t frame[8];   /* the exception frame: r0 to r3, r12, lr, pc, xpsr */
	uint32_t callee[9];  /* r4 to r11, then the process stack pointer */
	uint32_t msp;        /* the main stack pointer; 0 for a panic, an oops or an assert */
	uint32_t exc_return;
	uint32_t cfsr;       /* the fault's status and address registers; 0 as msp is */
	uint32_t hfsr;
	uint32_t dfsr;
	uint32_t mmfar;
	uint32_t bfar;
	uint32_t stack_addr; /* where the stack's bytes are from: the exception frame's address */
	uint32_t stack_len;
	uint8_t stack[VITTIL_SUMMARY_STACK];
	uint8_t record[sizeof(struct vittil_record) + VITTIL_SUMMARY_TEXT];
	uint32_t crc;        /* crc32 (IEEE) of everything before it */
} __packed;

BUILD_ASSERT(sizeof(struct vittil_summary) == 1496);

/* vittil_record.c */
int vittil_record_init(void);                         /* with a dump or a summary as the report */
void vittil_record_fill(uintptr_t area, size_t size); /* the record and its texts, in the fatal path */
/* With a dump as the report: the dump's block, filled; in the fatal path, once a crash. */
const uint8_t *vittil_record_block(size_t *size);
/* The record the dump's block was filled with, cut to a smaller block: at
 * most fatal_max bytes of the fault's lines, then the log's newest.
 */
bool vittil_record_cut(uint8_t *dst, size_t size, size_t fatal_max);
void vittil_clock_note(void); /* the wall clock noted for the record's epoch; thread context only */
size_t vittil_build_id(const uint8_t **id);

/*
 * The stored core dump, through Zephyr's query and command calls. A build
 * with no core dump has none stored, and stays clear of Zephyr's header:
 * before 3.7 its stand-ins for such a build do not link from a second file.
 */
#if defined(CONFIG_DEBUG_COREDUMP)
#include <zephyr/debug/coredump.h>

static inline bool vittil_stored_any(void)
{
	return coredump_query(COREDUMP_QUERY_HAS_STORED_DUMP, NULL) == 1;
}

static inline int vittil_stored_size(void) /* 0 or less: none */
{
	return coredump_query(COREDUMP_QUERY_GET_STORED_DUMP_SIZE, NULL);
}

static inline bool vittil_stored_whole(void)
{
	return coredump_cmd(COREDUMP_CMD_VERIFY_STORED_DUMP, NULL) == 1;
}

static inline int vittil_stored_read(size_t off, uint8_t *buf, size_t n) /* negative: not read */
{
	struct coredump_cmd_copy_arg arg = {.offset = (off_t)off, .buffer = buf, .length = n};

	return coredump_cmd(COREDUMP_CMD_COPY_STORED_DUMP, &arg);
}

static inline void vittil_stored_erase(void)
{
	(void)coredump_cmd(COREDUMP_CMD_ERASE_STORED_DUMP, NULL);
}
#else
static inline bool vittil_stored_any(void)
{
	return false;
}

static inline int vittil_stored_size(void)
{
	return 0;
}

static inline bool vittil_stored_whole(void)
{
	return false;
}

static inline int vittil_stored_read(size_t off, uint8_t *buf, size_t n)
{
	ARG_UNUSED(off);
	ARG_UNUSED(buf);
	ARG_UNUSED(n);
	return -ENOTSUP;
}

static inline void vittil_stored_erase(void)
{
}
#endif

/* vittil_dump.c, with a core dump as the report only */
/* What the dump holds above the floor, fitted into what the floor left of
 * the partition's room for a dump (budget), with the note of what was left
 * out; called once Zephyr has written the floor.
 */
void vittil_dump_rest(size_t budget, size_t floor);

/* Why a crash stored no dump: its floor was larger than the partition's
 * room for a dump (under the floor), or an earlier crash's dump was stored
 * and is kept.
 */
struct vittil_no_dump {
	uint32_t floor; /* under the floor: the floor's bytes; 0: an earlier crash's dump was kept */
	uint32_t room;  /* under the floor: the partition's room for a dump */
};

/* vittil_store.c, with a core dump as the report only */
bool vittil_store_later_crash(void); /* a later crash found the stored dump and wrote none */
bool vittil_store_under(struct vittil_no_dump *why); /* the last crash was under the floor: by how much */
bool vittil_store_missed(void); /* in the fatal path: this crash has no dump stored (yet, or at all) */

/* vittil_summary.c, with the summary in the build (CONFIG_VITTIL_SUMMARY) */
void vittil_summary_check(void); /* at boot: what is kept is a whole summary, or is zeroed */
const struct vittil_summary *vittil_summary_kept(void); /* after the check: the kept summary, or NULL */
void vittil_summary_clear(void);
void vittil_summary_take(unsigned int reason, const vittil_esf_t *esf); /* from the fatal error handler */

/* vittil_net.c */
struct vittil_identity {
	char device_id[40];
	char fw_version[48];
	char build_id[41];
	char sdk_ver[24];
	char reset_reason[24];
};

int vittil_net_ready(void); /* 1 when an interface is up with an address */
int vittil_net_has(int family); /* 1 when it has one of the family, AF_INET or AF_INET6 */

/* What one request carries. len and crc are the stored dump's or the
 * summary's; mem is the summary, NULL for a dump, which is read from the
 * store. why is why a summary's or a no-dump event's crash stored no dump,
 * when the store knows; else NULL.
 */
enum vittil_report {
	VITTIL_PING,    /* the identity */
	VITTIL_NO_DUMP, /* a crash reset that left no dump: the reset reason alone */
	VITTIL_DUMP,    /* the stored dump */
	VITTIL_SUMMARY, /* the kept summary */
};

int vittil_post(enum vittil_report report, const struct vittil_identity *id, const uint8_t *mem, size_t len,
		uint32_t crc, const struct vittil_no_dump *why, int *status);

/* The body of the request vittil_post() has written, for the transport. */
size_t vittil_body_len(void); /* the bytes vittil_body_send() writes */
int vittil_body_send(int (*write)(void *to, const void *data, size_t len), void *to);

/* The transport, one by the build (CONFIG_VITTIL_TRANSPORT): vittil_http.c
 * or vittil_app.c. A request is addressed by its path for Zephyr's client,
 * which has the server from the URL, and by the whole URL for the
 * application's.
 */
#if defined(CONFIG_VITTIL_TRANSPORT_APP)
#define VITTIL_DOOR CONFIG_VITTIL_SERVER_URL
#else
#define VITTIL_DOOR ""
#endif

int vittil_transport_init(void); /* 0, or -errno when it cannot be used: nothing is sent */
/* Sends the request vittil_post() has written. 0 with the server's answer in *status, or -errno. */
int vittil_transport_post(const char *door, int *status);

#endif /* VITTIL_PRIV_H_ */
