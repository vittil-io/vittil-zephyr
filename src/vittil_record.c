/*
 * The record: what a core dump cannot say by itself. A logging backend keeps
 * the newest log text in a ring; the exception dump hook keeps what the fault
 * handler prints (Zephyr before 4.5 has no hook: there the backend keeps the
 * kernel's error lines as that text); vittil_record_fill() writes both into a
 * block with the crash's time, thread and build id. With a dump as the report, the store
 * has the block filled once Zephyr has written the crashed thread
 * (vittil_record_block()) and writes it into the dump as one more memory
 * region; a summary holds the same block (vittil_summary.c), filled the same
 * way, or cut from the dump's when the dump was not stored. The clock's note and
 * the build id are every build's.
 *
 * Nothing here decides anything about the crash. The server reads the block.
 */
#include <string.h>
#include <time.h>
#include <zephyr/kernel.h>
#include <zephyr/fatal.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_backend_std.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/sys/cbprintf.h>
#include <zephyr/sys/printk.h>

#include "vittil_priv.h"

/* -- the clock --------------------------------------------------------------- */

/* The wall clock: Zephyr's own where it has one (4.2 on), else the POSIX
 * layer's in a build with it. With neither no time is sent, as with a clock
 * that is not set.
 */
#if __has_include(<zephyr/sys/clock.h>)
#include <zephyr/sys/clock.h>
#define wall_clock(ts) sys_clock_gettime(SYS_CLOCK_REALTIME, ts)
#elif defined(CONFIG_POSIX_TIMERS) || defined(CONFIG_POSIX_CLOCK)
#include <zephyr/posix/time.h>
#define wall_clock(ts) clock_gettime(CLOCK_REALTIME, ts)
#else
#define wall_clock(ts) (-ENOTSUP)
#endif

/* A clock that was never set reads near 1970. */
#define EPOCH_SET_AFTER 1600000000LL

/*
 * Reading the wall clock takes a lock, so the dump callback does not read
 * it. The module's thread notes it here, as the time the uptime was 0, and
 * the callback adds the uptime. One word (good until 2106), so it is read
 * whole with no lock; 0 until the clock is set.
 */
static uint32_t boot_epoch;

void vittil_clock_note(void)
{
	struct timespec ts;

	if (wall_clock(&ts) == 0 && ts.tv_sec > EPOCH_SET_AFTER) {
		boot_epoch = (uint32_t)(ts.tv_sec - k_uptime_get() / 1000);
	}
}

/* -- the build id ------------------------------------------------------------ */

extern const uint8_t __vittil_build_id_note[];

size_t vittil_build_id(const uint8_t **id)
{
	/* An ELF note: namesz, descsz, type, the name padded to 4, the desc. */
	const uint32_t *w = (const uint32_t *)__vittil_build_id_note;
	uint32_t namesz = w[0], descsz = w[1], type = w[2];
	const uint8_t *name = (const uint8_t *)&w[3];

	if (type != 3 || namesz != 4 || memcmp(name, "GNU", 4) != 0 || descsz == 0 || descsz > 20) {
		*id = NULL;
		return 0;
	}
	*id = name + 4;
	return descsz;
}

/* -- the fault's printed lines: the state the log tail reads ----------------- */

#if defined(CONFIG_VITTIL_FATAL_TEXT_BYTES)
static char fatal_text[CONFIG_VITTIL_FATAL_TEXT_BYTES];
static size_t fatal_len;
static bool fatal_cut;
static int64_t fatal_at; /* when the newest of the text was kept */
#if defined(CONFIG_EXCEPTION_DUMP_HOOK)
#define FATAL_BY_HOOK /* else by the log (CONFIG_VITTIL_FATAL_FROM_LOG) */
#endif
#endif

#if defined(FATAL_BY_HOOK)
/*
 * With logging on, every line the fault handler prints is logged as well.
 * Those lines are kept as the fault's text, so they stay out of the log tail
 * and its room goes to what the application logged before the fault. From
 * the handler's first line on (in_fatal), the messages still waiting to be
 * formatted (app_pending of them, logged before the fault) are the last the
 * tail takes.
 */
static bool in_fatal;
static uint32_t app_pending;
#endif

#if defined(CONFIG_VITTIL_FATAL_TEXT_BYTES)
/* Text older than this when more of it comes is another event's (an assert
 * that did not stop the system, a kernel error the system went on from): it
 * is not this fault's.
 */
#define FATAL_FRESH_MS 1000

static void fatal_fresh(void)
{
	int64_t now = k_uptime_get();

	if (fatal_len > 0 && now - fatal_at > FATAL_FRESH_MS) {
		fatal_len = 0;
		fatal_cut = false;
	}
	fatal_at = now;
}
#endif

#if defined(CONFIG_VITTIL_FATAL_FROM_LOG)
static int fatal_putc(int c, void *ctx)
{
	ARG_UNUSED(ctx);
	if (sizeof(fatal_text) - fatal_len <= 1) {
		fatal_cut = true;
	} else {
		fatal_text[fatal_len++] = (char)c;
	}
	return c;
}

/* The number of a local log line's source, from the source the message
 * holds, as Zephyr's own output finds it; negative when it names none.
 */
static int16_t source_of(struct log_msg *msg)
{
	void *source = (void *)log_msg_get_source(msg);

	if (source == NULL) {
		return -1;
	}
	return (int16_t)(IS_ENABLED(CONFIG_LOG_RUNTIME_FILTERING) ? log_dynamic_source_id(source)
								  : log_const_source_id(source));
}

/*
 * Zephyr before 4.5: the fault handler prints through LOG_ERR as the kernel
 * (the log source "os"). Such a line is kept as the fault's text, as the
 * handler wrote it, and stays out of the log tail. True when it was one.
 */
static bool fatal_from_log(struct log_msg *msg)
{
	int16_t source;
	const char *name;
	size_t len;
	uint8_t *package;

	if (log_msg_get_level(msg) != LOG_LEVEL_ERR || log_msg_get_domain(msg) != Z_LOG_LOCAL_DOMAIN_ID) {
		return false;
	}
	source = source_of(msg);
	name = source < 0 ? NULL : log_source_name_get(Z_LOG_LOCAL_DOMAIN_ID, source);
	if (name == NULL || strcmp(name, "os") != 0) {
		return false;
	}
	fatal_fresh();
	package = log_msg_get_package(msg, &len);
	if (len > 0) {
		(void)cbpprintf(fatal_putc, NULL, package);
		(void)fatal_putc('\n', NULL);
	}
	return true;
}
#endif

/* -- the log tail ------------------------------------------------------------ */

#if defined(CONFIG_VITTIL_LOG_TAIL_BYTES)
#define TAIL_BYTES CONFIG_VITTIL_LOG_TAIL_BYTES

static uint8_t tail[TAIL_BYTES];
static uint32_t tail_head; /* bytes ever written; head % TAIL_BYTES is the next slot */
static struct k_spinlock tail_lock;
static uint8_t line_buf[64];

static int tail_out(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);
	k_spinlock_key_t key = k_spin_lock(&tail_lock);

	for (size_t i = 0; i < length; i++) {
		tail[tail_head % TAIL_BYTES] = data[i];
		tail_head++;
	}
	k_spin_unlock(&tail_lock, key);
	return (int)length;
}

LOG_OUTPUT_DEFINE(vittil_log_output, tail_out, line_buf, sizeof(line_buf));

static void backend_process(const struct log_backend *const backend, union log_msg_generic *msg)
{
	ARG_UNUSED(backend);
#if defined(FATAL_BY_HOOK)
	if (in_fatal) {
		if (app_pending == 0) {
			return; /* the fault handler's own line: kept as the fault's text */
		}
		app_pending--;
	}
#elif defined(CONFIG_VITTIL_FATAL_FROM_LOG)
	if (fatal_from_log(&msg->log)) {
		return;
	}
#endif
	/* The console's own line, without colour, one \n per line. */
	uint32_t flags = (log_backend_std_get_flags() & ~LOG_OUTPUT_FLAG_COLORS) |
			 LOG_OUTPUT_FLAG_CRLF_LFONLY;

	log_format_func_t_get(LOG_OUTPUT_TEXT)(&vittil_log_output, &msg->log, flags);
}

static void backend_panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
	log_output_flush(&vittil_log_output);
}

static const struct log_backend_api vittil_backend_api = {
	.process = backend_process,
	.panic = backend_panic,
};

LOG_BACKEND_DEFINE(vittil_log_backend, vittil_backend_api, true);

/* The newest `room` bytes of the ring, oldest first; the count copied. */
static size_t tail_copy(uint8_t *dst, size_t room, bool *cut)
{
	uint32_t head = tail_head;
	size_t have = head < TAIL_BYTES ? head : TAIL_BYTES;
	size_t n = have < room ? have : room;

	*cut = head > TAIL_BYTES || n < have;
	for (size_t i = 0; i < n; i++) {
		dst[i] = tail[(head - n + i) % TAIL_BYTES];
	}
	return n;
}
#elif defined(CONFIG_VITTIL_RECORD)
static size_t tail_copy(uint8_t *dst, size_t room, bool *cut)
{
	ARG_UNUSED(dst);
	ARG_UNUSED(room);
	*cut = false;
	return 0;
}
#endif /* CONFIG_VITTIL_LOG_TAIL_BYTES */

/* -- the fault's printed lines ----------------------------------------------- */

#if defined(CONFIG_VITTIL_FATAL_TEXT_BYTES)
#if defined(FATAL_BY_HOOK) || defined(CONFIG_VITTIL_ASSERT_TEXT)
static void fatal_add(const char *format, va_list args)
{
	size_t room = sizeof(fatal_text) - fatal_len;
	int n;

	if (format == NULL || room <= 1) {
		fatal_cut = true;
		return;
	}
	n = vsnprintk(fatal_text + fatal_len, room, format, args);
	if (n < 0) {
		return;
	}
	if ((size_t)n >= room) {
		n = (int)room - 1;
		fatal_cut = true;
	}
	fatal_len += (size_t)n;
}
#endif

#if defined(FATAL_BY_HOOK)
/* Zephyr's exception dump hook: one call per line the fault handler prints. */
static void fatal_hook(const char *format, va_list args)
{
	if (!in_fatal) {
		fatal_fresh();
		app_pending = IS_ENABLED(CONFIG_LOG_MODE_DEFERRED) ? log_buffered_cnt() : 0;
		in_fatal = true;
	}
	fatal_add(format, args);
}
#endif

#if defined(CONFIG_VITTIL_ASSERT_TEXT) && defined(FATAL_BY_HOOK)
/*
 * Zephyr's one place for an assert's text (sys/zassert.h). The panic that
 * follows says "Kernel panic" and nothing of which assert it was, so the
 * text is kept here with the fault's lines, and printed as before.
 */
void zassert_vprint(const char *fmt, va_list ap)
{
	va_list copy;

	if (fatal_len == 0) {
		fatal_at = k_uptime_get();
	}
	va_copy(copy, ap);
	fatal_add(fmt, copy);
	va_end(copy);
	vprintk(fmt, ap);
}
#elif defined(CONFIG_VITTIL_ASSERT_TEXT)
static void fatal_addf(const char *format, ...)
{
	va_list args;

	va_start(args, format);
	fatal_add(format, args);
	va_end(args);
}

/*
 * Zephyr before 4.5: an assert's text goes to printk alone, and the one
 * place an application has is what follows it, which is handed the file and
 * the line. They are kept with the fault's lines; then what Zephyr's own
 * post action does.
 */
void assert_post_action(const char *file, unsigned int line)
{
	fatal_fresh();
	fatal_addf("ASSERTION FAIL @ %s:%u\n", file, line);
	if (IS_ENABLED(CONFIG_VITTIL_REPORT_DUMP) && vittil_store_missed()) {
		/* An assert while the crash's dump is being stored: the nRF
		 * SoCs' flash driver takes a lock, which asserts in an
		 * exception. A panic from here is a fault inside the handling
		 * of a fault, and before Zephyr 4.5 the next one is inside the
		 * hard fault's handler: the CPU locks up, the board resets and
		 * the crash is lost (seen on the nRF5340, Zephyr 3.6 to 4.4).
		 * So no panic: what a fatal error ends with is done here, and
		 * the crash goes as its summary, this assert's line in it.
		 */
		k_sys_fatal_error_handler(K_ERR_KERNEL_PANIC, NULL);
		k_fatal_halt(K_ERR_KERNEL_PANIC); /* an application's handler that returns */
	}
#if defined(CONFIG_USERSPACE)
	if (k_is_user_context()) {
		k_oops();
	}
#endif
	k_panic();
}
#endif
#endif /* CONFIG_VITTIL_FATAL_TEXT_BYTES */

/* -- the block --------------------------------------------------------------- */

#if defined(CONFIG_VITTIL_RECORD)
#if defined(CONFIG_VITTIL_REPORT_DUMP) && defined(CONFIG_VITTIL_SUMMARY)
/* A crash whose dump is not stored goes as a summary, whose record is cut
 * from the one the dump's block was filled with.
 */
#define DUMP_RECORD_CUT
static const uint8_t *dump_record; /* the dump's block, once filled */
#endif

void vittil_record_fill(uintptr_t area, size_t size)
{
	struct vittil_record rec = {
		.magic = VITTIL_RECORD_MAGIC,
		.version = VITTIL_RECORD_VERSION,
		.size = sizeof(struct vittil_record),
		.flags = VITTIL_FLAG_FILLED,
	};
	uint8_t *p = (uint8_t *)area;
	size_t room;
	const uint8_t *id;
	bool cut = false;

	if (p == NULL || size < sizeof(rec)) {
		return;
	}
	/* What was logged and not yet formatted reaches the ring here: the
	 * fatal path is about to switch logging to its panic mode anyway.
	 */
	LOG_PANIC();

	rec.uptime_ms = k_uptime_get();
	if (boot_epoch != 0) {
		rec.epoch = (int64_t)boot_epoch + rec.uptime_ms / 1000;
	}
	rec.build_id_len = vittil_build_id(&id);
	if (rec.build_id_len) {
		memcpy(rec.build_id, id, rec.build_id_len);
	}
	if (IS_ENABLED(CONFIG_THREAD_NAME) && !k_is_pre_kernel()) {
		const char *name = k_thread_name_get(k_current_get());

		if (name != NULL) {
			strncpy(rec.thread, name, sizeof(rec.thread) - 1);
		}
	}

	room = size - sizeof(rec);
	p += sizeof(rec);
#if defined(CONFIG_VITTIL_FATAL_TEXT_BYTES)
	rec.fatal_len = fatal_len < room ? fatal_len : room;
	memcpy(p, fatal_text, rec.fatal_len);
	if (fatal_cut || rec.fatal_len < fatal_len) {
		rec.flags |= VITTIL_FLAG_FATAL_CUT;
	}
	p += rec.fatal_len;
	room -= rec.fatal_len;
	/* a second fatal error of this boot starts its own text */
	fatal_len = 0;
	fatal_cut = false;
#if defined(FATAL_BY_HOOK)
	in_fatal = false;
#endif
#endif
	rec.log_len = tail_copy(p, room, &cut);
	if (cut) {
		rec.flags |= VITTIL_FLAG_LOG_CUT;
	}
	memcpy((void *)area, &rec, sizeof(rec));
#if defined(DUMP_RECORD_CUT)
	dump_record = (const uint8_t *)area;
#endif
}

#if defined(DUMP_RECORD_CUT)
bool vittil_record_cut(uint8_t *dst, size_t size, size_t fatal_max)
{
	struct vittil_record rec;
	const uint8_t *text;
	size_t fatal, logged;

	if (dump_record == NULL || size < sizeof(rec)) {
		return false; /* no dump was begun: nothing to cut from */
	}
	memcpy(&rec, dump_record, sizeof(rec));
	text = dump_record + sizeof(rec);
	fatal = MIN(MIN(rec.fatal_len, fatal_max), size - sizeof(rec));
	logged = MIN(rec.log_len, size - sizeof(rec) - fatal);
	memcpy(dst + sizeof(rec), text, fatal);
	memcpy(dst + sizeof(rec) + fatal, text + rec.fatal_len + rec.log_len - logged, logged);
	if (fatal < rec.fatal_len) {
		rec.flags |= VITTIL_FLAG_FATAL_CUT;
	}
	if (logged < rec.log_len) {
		rec.flags |= VITTIL_FLAG_LOG_CUT;
	}
	rec.fatal_len = fatal;
	rec.log_len = logged;
	memcpy(dst, &rec, sizeof(rec));
	return true;
}
#endif

#if defined(CONFIG_VITTIL_REPORT_DUMP)
/* The dump's block: the record's fixed part, then room for all of the
 * fault's lines and all of the log tail the build keeps.
 */
#if defined(CONFIG_VITTIL_FATAL_TEXT_BYTES)
#define BLOCK_FATAL CONFIG_VITTIL_FATAL_TEXT_BYTES
#else
#define BLOCK_FATAL 0
#endif
#if defined(CONFIG_VITTIL_LOG_TAIL_BYTES)
#define BLOCK_TAIL CONFIG_VITTIL_LOG_TAIL_BYTES
#else
#define BLOCK_TAIL 0
#endif

static uint8_t block[sizeof(struct vittil_record) + BLOCK_FATAL + BLOCK_TAIL];

const uint8_t *vittil_record_block(size_t *size)
{
	vittil_record_fill((uintptr_t)block, sizeof(block));
	*size = sizeof(block);
	return block;
}
#endif

int vittil_record_init(void)
{
#if defined(FATAL_BY_HOOK)
	arch_exception_set_dump_hook(fatal_hook, NULL);
#endif
	return 0;
}
#endif /* CONFIG_VITTIL_RECORD */
