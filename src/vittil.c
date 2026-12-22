/*
 * Vittil for Zephyr: the start and the module's one thread.
 *
 * What a crash is reported with is the build's (CONFIG_VITTIL_REPORT): the
 * core dump the module stored (vittil_store.c), or the summary the module's fatal error handler
 * takes (vittil_summary.c) and RAM keeps over the reboot, or neither.
 *
 * At boot: the record's hooks are set (vittil_record.c). Then a
 * thread waits for the application's network. A dump stored by an earlier
 * boot, or with none the summary RAM kept, is sent and erased once the
 * server answers 2xx. A send that got no answer is retried five times with
 * a growing wait; what is still not sent is kept for the next boot. A
 * stored dump that is not whole, or a dump or summary the server refuses
 * (400, 413), is erased, so the next crash has the slot, and the crash
 * goes as its reset reason alone (the no-dump event). So does a boot the
 * watchdog, a CPU lockup or a brownout caused, with nothing stored. A
 * crash under the floor (vittil_store.c) stored no dump: it goes as the
 * summary the fatal error handler took of it, or with none as its reset
 * reason alone, either one saying the floor's size and the partition's
 * room; what the store kept of it is erased once the server answers. A
 * crash that found an earlier crash's dump stored wrote none (the first
 * crash is kept): once the stored dump has left the store it goes the same
 * way, as its summary or its reset reason, saying an earlier dump was
 * kept. Then, unless the build has them off (CONFIG_VITTIL_PING), pings
 * go out on their interval, the first at once. A refused project key (401,
 * 403) ends the thread: nothing more is sent in this boot.
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/net/net_if.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>

#include <vittil.h>
#include "vittil_priv.h"

#if __has_include(<zephyr/app_version.h>)
#include <zephyr/app_version.h>
#endif

LOG_MODULE_REGISTER(vittil, CONFIG_VITTIL_LOG_LEVEL);

#define MAX_DUMP (1024 * 1024) /* the server's limit */
#define RETRIES  5             /* per round, as the ESP32 SDK */

BUILD_ASSERT(sizeof(CONFIG_VITTIL_FW_VERSION) <= 48, "CONFIG_VITTIL_FW_VERSION is longer than 47 characters");

#if defined(APP_VERSION_EXTENDED_STRING)
#define APP_VERSION_TEXT APP_VERSION_EXTENDED_STRING
#else
#define APP_VERSION_TEXT "0.0.0"
#endif

/*
 * What this build is, for the server: it finds this struct by its magic in
 * the uploaded ELF and registers the build under these versions before any
 * device has crashed. The device reports the same two.
 */
const struct vittil_desc {
	char magic[8];
	char fw_version[48];  /* CONFIG_VITTIL_FW_VERSION; empty: app_version stands */
	char app_version[48]; /* the application's VERSION file, else 0.0.0 */
	char sdk_ver[24];     /* Zephyr's version */
} vittil_desc = {
	.magic = {'V', 'T', 'L', 'D', 'E', 'S', 'C', '1'},
	.fw_version = CONFIG_VITTIL_FW_VERSION,
	.app_version = APP_VERSION_TEXT,
	.sdk_ver = "v" KERNEL_VERSION_STRING,
};

/* The resets a crash leaves behind. A watchdog reboots with no fatal error,
 * so Zephyr stores no dump of it: the reset reason is all there is.
 */
#define CRASH_RESETS (RESET_WATCHDOG | RESET_CPU_LOCKUP | RESET_BROWNOUT)

static struct vittil_identity ident;
static bool crash_reset; /* this boot's reset cause is one of CRASH_RESETS */
static K_THREAD_STACK_DEFINE(vittil_stack, CONFIG_VITTIL_STACK_SIZE);
static struct k_thread vittil_thread_data;

#if defined(CONFIG_VITTIL_REBOOT_ON_FATAL)
void k_sys_fatal_error_handler(unsigned int reason, const vittil_esf_t *esf)
{
	if (IS_ENABLED(CONFIG_VITTIL_REPORT_SUMMARY) ||
	    (IS_ENABLED(CONFIG_VITTIL_SUMMARY) && vittil_store_missed())) {
		vittil_summary_take(reason, esf);
	}
	LOG_PANIC();
	sys_reboot(SYS_REBOOT_COLD);
	CODE_UNREACHABLE;
}
#endif

static void hex(char *dst, size_t cap, const uint8_t *src, size_t n)
{
	static const char digits[] = "0123456789abcdef";
	size_t k = 0;

	for (size_t i = 0; i < n && k + 2 < cap; i++) {
		dst[k++] = digits[src[i] >> 4];
		dst[k++] = digits[src[i] & 15];
	}
	dst[k] = '\0';
}

/* The reset cause as the server keys it: the ESP32 SDK's name where it has
 * one for the cause, else Zephyr's. The crash resets first: a cause the
 * application never cleared stays set beside the newer one.
 */
static const char *reset_name(uint32_t cause)
{
	static const struct {
		uint32_t bit;
		const char *name;
	} names[] = {
		{RESET_WATCHDOG, "WDT"},        {RESET_CPU_LOCKUP, "CPU_LOCKUP"}, {RESET_BROWNOUT, "BROWNOUT"},
		{RESET_SOFTWARE, "SW"},         {RESET_POR, "POWERON"},           {RESET_PIN, "EXT"},
		{RESET_DEBUG, "JTAG"},          {RESET_SECURITY, "SECURITY"},     {RESET_LOW_POWER_WAKE, "DEEPSLEEP"},
		{RESET_HARDWARE, "HARDWARE"},   {RESET_USER, "USER"},             {RESET_TEMPERATURE, "TEMPERATURE"},
	};

	for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
		if (cause & names[i].bit) {
			return names[i].name;
		}
	}
	return "";
}

/* The device id: the hardware's own, else the interface's link address. */
static void identity_init(void)
{
	uint8_t raw[16];
	const uint8_t *bid;
	ssize_t n = -ENOTSUP;
	size_t bn;

	if (IS_ENABLED(CONFIG_HWINFO)) {
		n = hwinfo_get_device_id(raw, sizeof(raw));
	}
#if defined(CONFIG_NETWORKING)
	if (n <= 0) {
		struct net_if *iface = net_if_get_default();
		struct net_linkaddr *link = iface ? net_if_get_link_addr(iface) : NULL;

		if (link != NULL && link->len > 0 && link->len <= sizeof(raw)) {
			memcpy(raw, link->addr, link->len);
			n = link->len;
		}
	}
#endif
	if (n > 0) {
		hex(ident.device_id, sizeof(ident.device_id), raw, (size_t)n);
	}

	strncpy(ident.fw_version, vittil_desc.fw_version[0] ? vittil_desc.fw_version : vittil_desc.app_version,
		sizeof(ident.fw_version) - 1);
	strncpy(ident.sdk_ver, vittil_desc.sdk_ver, sizeof(ident.sdk_ver) - 1);
	bn = vittil_build_id(&bid);
	hex(ident.build_id, sizeof(ident.build_id), bid, bn);
}

bool vittil_dump_pending(void)
{
	return vittil_stored_any();
}

/*
 * The stored dump's size and CRC; 0 when there is none to send. What is
 * stored is sent only when the store finds it whole (by its CRC) and it
 * reads. Anything
 * else is erased here, not sent, and *dropped is set: a crash was stored
 * and its dump is gone.
 */
static size_t stored_dump(uint32_t *crc, bool *dropped)
{
	static uint8_t buf[128];
	int size = vittil_stored_size();
	const char *why = NULL;
	size_t off = 0;

	if (size <= 0) {
		return 0;
	}
	if (!vittil_stored_whole()) {
		why = "is not whole";
	} else if (size > MAX_DUMP) {
		why = "is larger than the server takes";
	}
	*crc = 0;
	while (why == NULL && off < (size_t)size) {
		size_t n = MIN(sizeof(buf), (size_t)size - off);

		if (vittil_stored_read(off, buf, n) < 0) {
			why = "does not read";
			break;
		}
		*crc = crc32_ieee_update(*crc, buf, n);
		off += n;
	}
	if (why != NULL) {
		vittil_stored_erase();
		LOG_ERR("the stored dump %s (%d bytes): erased so the next crash has the slot", why, size);
		*dropped = true;
		return 0;
	}
	return (size_t)size;
}

/*
 * One round of a send. An answer under 500 is the server's and ends the
 * round. Anything else (no connection, no answer, a 5xx) is tried again
 * RETRIES times, after CONFIG_VITTIL_RETRY_S doubling each time, each wait
 * drawn between half and full so a fleet does not come back in step.
 * Each round first notes the wall clock for a crash's record.
 * Returns the server's status, or 0 when the round ended without one.
 */
static int send_round(enum vittil_report report, const uint8_t *mem, size_t len, uint32_t crc,
		      const struct vittil_no_dump *why)
{
	static const char *const names[] = {[VITTIL_PING] = "ping",
					    [VITTIL_NO_DUMP] = "no-dump event",
					    [VITTIL_DUMP] = "crash",
					    [VITTIL_SUMMARY] = "crash summary"};
	const char *what = names[report];
	uint32_t step = CONFIG_VITTIL_RETRY_S;

	vittil_clock_note();
	for (int retries = 0;; retries++) {
		int status = 0, ret;
		uint32_t wait;

		while (!vittil_net_ready()) {
			k_sleep(K_SECONDS(1));
		}
		ret = vittil_post(report, &ident, mem, len, crc, why, &status);
		if (ret == 0 && status >= 200 && status < 500) {
			return status;
		}
		if (retries >= RETRIES) {
			LOG_WRN("%s not delivered after %d retries", what, retries);
			return 0;
		}
		wait = step / 2 + k_cycle_get_32() % (step / 2);
		LOG_WRN("%s failed (error %d, status %d), retry %d of %d in %u s", what, ret, status, retries + 1,
			RETRIES, (unsigned int)wait);
		k_sleep(K_SECONDS(wait));
		step *= 2;
	}
}

/* A wrong key is fixed only by new firmware: after the server refuses it,
 * nothing more is sent in this boot, as on ESP32.
 */
static bool key_refused(int status)
{
	if (status != 401 && status != 403) {
		return false;
	}
	LOG_ERR("project key refused (HTTP %d): nothing more is sent until the next boot", status);
	return true;
}

/* An answer the same bytes would draw at every boot. */
static bool bytes_refused(int status)
{
	return status == 400 || status == 413;
}

static void vittil_thread(void *a, void *b, void *c)
{
	bool event = crash_reset; /* this boot is reported by its reset reason alone */
	bool dropped = false;     /* a crash has no dump and no summary to send, or lost it unsent */
	const struct vittil_summary *sum = IS_ENABLED(CONFIG_VITTIL_SUMMARY) ? vittil_summary_kept() : NULL;
	struct vittil_no_dump no_dump = {0};
	const struct vittil_no_dump *why = NULL; /* why the summary's or the event's crash stored no dump */
	bool marked = false;                     /* the store says the crash was under the floor */
	bool later;                              /* a crash after the stored dump's wrote none */
	size_t dump_len;
	uint32_t crc = 0;
	int status;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	if (sizeof(CONFIG_VITTIL_PROJECT_KEY) == 1) {
		LOG_WRN("no project key (CONFIG_VITTIL_PROJECT_KEY): nothing is sent");
		return;
	}
	if (vittil_transport_init() != 0) {
		return;
	}
	while (!vittil_net_ready()) {
		/* a crash before the network is up carries its time too */
		vittil_clock_note();
		k_sleep(K_SECONDS(1));
	}
	identity_init();
	if (ident.device_id[0] == '\0') {
		LOG_ERR("no device id (no hwinfo, no link address): nothing is sent");
		return;
	}
	if (ident.build_id[0] == '\0') {
		LOG_ERR("no build id in this image: nothing is sent");
		return;
	}

	later = IS_ENABLED(CONFIG_VITTIL_REPORT_DUMP) && vittil_store_later_crash();
	dump_len = stored_dump(&crc, &dropped);
	if (later) {
		/* the summary, when one is kept, is the later crash's */
		LOG_WRN("a later crash found this dump stored and wrote none: the first crash is kept");
		why = &no_dump;
	} else if (dump_len > 0 && sum != NULL) {
		vittil_summary_clear();
		sum = NULL;
		LOG_INF("crash summary dropped: the stored dump holds the crash");
	} else if (dump_len == 0 && IS_ENABLED(CONFIG_VITTIL_REPORT_DUMP) && vittil_store_under(&no_dump)) {
		LOG_WRN("the last crash stored no dump: its floor is %u bytes, the partition's room %u",
			(unsigned int)no_dump.floor, (unsigned int)no_dump.room);
		why = &no_dump;
		marked = true;
	}
	if (dump_len > 0) {
		event = false; /* the dump is the boot's report */
		status = send_round(VITTIL_DUMP, NULL, dump_len, crc, NULL);
		if (key_refused(status)) {
			return;
		}
		if (status >= 200 && status < 300) {
			vittil_stored_erase();
			LOG_INF("crash sent (%u bytes), the stored dump erased", (unsigned int)dump_len);
		} else if (bytes_refused(status)) {
			vittil_stored_erase();
			LOG_ERR("crash refused (HTTP %d): the stored dump erased so the next crash has the slot",
				status);
			dropped = true;
		} else {
			LOG_WRN("crash not sent (status %d): the stored dump is kept for the next boot", status);
			/* and with it the later crash, which the store still names */
			sum = NULL;
			why = NULL;
		}
	}
	if (sum != NULL) {
		event = false; /* the summary is the boot's report */
		status = send_round(VITTIL_SUMMARY, (const uint8_t *)sum, sizeof(*sum), sum->crc, why);
		if (key_refused(status)) {
			return;
		}
		if ((status >= 200 && status < 300) || bytes_refused(status)) {
			vittil_summary_clear();
			if (marked) {
				vittil_stored_erase();
				marked = false;
			}
		}
		if (status >= 200 && status < 300) {
			LOG_INF("crash summary sent (%u bytes), the summary erased", (unsigned int)sizeof(*sum));
		} else if (bytes_refused(status)) {
			LOG_ERR("crash summary refused (HTTP %d): the summary erased so the next crash has the slot",
				status);
			dropped = true;
		} else {
			LOG_WRN("crash summary not sent (status %d): the summary is kept for the next boot", status);
		}
	} else if (why != NULL) {
		dropped = true; /* the crash has its reason and nothing else */
	}
	if (dropped) {
		/* A dump is stored and a summary taken by a fatal error, whose
		 * reboot is a software reset: the server counts that as a crash under ESP32's name
		 * for it, unless this boot's own cause already is one.
		 */
		if (!crash_reset) {
			strcpy(ident.reset_reason, "PANIC");
		}
		event = true;
	}
	if (event) {
		/* Sent in this boot or not at all: nothing is stored to try
		 * again from, but for a crash under the floor, which the store
		 * still names at the next boot.
		 */
		status = send_round(VITTIL_NO_DUMP, NULL, 0, 0, why);
		if (key_refused(status)) {
			return;
		}
		if (marked && ((status >= 200 && status < 300) || bytes_refused(status))) {
			vittil_stored_erase();
			marked = false;
		}
		if (status >= 200 && status < 300) {
			LOG_INF("no-dump event sent (%s%s)", ident.reset_reason,
				why == NULL ? "" : why->floor > 0 ? ", under the floor" : ", an earlier dump kept");
		} else {
			LOG_WRN("no-dump event not delivered (status %d), %s", status,
				marked ? "tried again at the next boot" : "dropped");
		}
	}
#if defined(CONFIG_VITTIL_PING)
	/* One info line when the pings start reaching the server (the boot's
	 * first, or the first after one that did not), debug after: the ping
	 * every interval is not a line each time. As on ESP32.
	 */
	for (bool delivering = false;;) {
		status = send_round(VITTIL_PING, NULL, 0, 0, NULL);
		if (key_refused(status)) {
			return;
		}
		if (status >= 200 && status < 300 && !delivering) {
			LOG_INF("ping delivered (HTTP %d), every %d s from here", status,
				CONFIG_VITTIL_PING_INTERVAL_S);
		} else if (status >= 200 && status < 300) {
			LOG_DBG("ping delivered (HTTP %d)", status);
		} else if (status != 0) {
			LOG_WRN("ping answered HTTP %d", status);
		}
		delivering = status >= 200 && status < 300;
		k_sleep(K_SECONDS(CONFIG_VITTIL_PING_INTERVAL_S));
	}
#else
	LOG_INF("no ping (CONFIG_VITTIL_PING is off): nothing more is sent in this boot");
#endif
}

static int vittil_init(void)
{
	uint32_t cause = 0;

	if (IS_ENABLED(CONFIG_VITTIL_RECORD) && vittil_record_init() != 0) {
		LOG_ERR("the record is not registered: dumps carry no log tail");
	}
	if (IS_ENABLED(CONFIG_VITTIL_SUMMARY)) {
		vittil_summary_check();
	}
	/* Read here, before main(): an application may clear the cause at its
	 * start. The module never clears it; that is the application's to do.
	 */
	if (IS_ENABLED(CONFIG_HWINFO) && hwinfo_get_reset_cause(&cause) == 0) {
		strncpy(ident.reset_reason, reset_name(cause), sizeof(ident.reset_reason) - 1);
		crash_reset = (cause & CRASH_RESETS) != 0;
	}
	k_thread_create(&vittil_thread_data, vittil_stack, K_THREAD_STACK_SIZEOF(vittil_stack), vittil_thread, NULL,
			NULL, NULL, CONFIG_VITTIL_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&vittil_thread_data, "vittil");
	return 0;
}

SYS_INIT(vittil_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
