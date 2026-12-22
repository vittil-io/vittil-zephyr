/*
 * The crash summary: the report of a build that keeps no core dump, and of
 * a crash whose core dump was not stored (under the floor, or the flash
 * failed). The module's fatal error handler calls vittil_summary_take()
 * before it reboots; no core dump subsystem is needed in the build.
 * Everything is copied as Zephyr hands it over; the server reads it.
 *
 * It is kept in RAM the boot does not clear. The next boot takes it as a
 * summary only when its CRC holds: the CRC is written last, so a summary
 * cut short by a reset does not pass, nor does what a power-on leaves. The
 * module's thread sends it and clears it (vittil.c).
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/crc.h>

#include "vittil_priv.h"

LOG_MODULE_DECLARE(vittil, CONFIG_VITTIL_LOG_LEVEL);

#define RAM_START ((uint32_t)CONFIG_SRAM_BASE_ADDRESS)
#define RAM_END   (RAM_START + KB((uint32_t)CONFIG_SRAM_SIZE))
#define ON_PSP    BIT(2) /* in exc_return: the frame is on the process stack */

static __noinit struct vittil_summary summary;

void vittil_summary_check(void)
{
	const struct vittil_summary *s = &summary;

	if (s->magic == VITTIL_SUMMARY_MAGIC && s->version == VITTIL_SUMMARY_VERSION && s->size == sizeof(*s) &&
	    s->crc == crc32_ieee((const uint8_t *)s, offsetof(struct vittil_summary, crc))) {
		LOG_INF("crash summary kept from the last boot (fatal error %u in %s)", (unsigned int)s->reason,
			((const struct vittil_record *)s->record)->thread);
		return;
	}
	memset(&summary, 0, sizeof(summary));
}

const struct vittil_summary *vittil_summary_kept(void)
{
	return summary.magic == VITTIL_SUMMARY_MAGIC ? &summary : NULL;
}

void vittil_summary_clear(void)
{
	memset(&summary, 0, sizeof(summary));
}

/* True when the n bytes of the exception frame Zephyr handed over lie at addr. */
static bool frame_at(uint32_t addr, const void *frame, size_t n)
{
	return addr >= RAM_START && addr < RAM_END && RAM_END - addr >= n &&
	       memcmp((const void *)(uintptr_t)addr, frame, n) == 0;
}

void vittil_summary_take(unsigned int reason, const vittil_esf_t *esf)
{
	struct vittil_summary *s = &summary;
	const struct vittil_record *rec = (const struct vittil_record *)s->record;

	memset(s, 0, sizeof(*s));
	s->magic = VITTIL_SUMMARY_MAGIC;
	s->version = VITTIL_SUMMARY_VERSION;
	s->size = sizeof(*s);
	s->reason = reason;
	if (esf != NULL) {
		const struct __extra_esf_info *x = &esf->extra_info;

		BUILD_ASSERT(sizeof(esf->basic) == sizeof(s->frame));
		BUILD_ASSERT(sizeof(*x->callee) >= sizeof(s->callee));
		memcpy(s->frame, &esf->basic, sizeof(s->frame));
		if (x->callee != NULL) {
			memcpy(s->callee, x->callee, sizeof(s->callee));
		}
		s->msp = x->msp;
		s->exc_return = x->exc_return;
		/* Zephyr before 4.4 hands the handler no fault registers, and
		 * has cleared them by now: they stay 0, and the fault's lines
		 * say what they held. The module's one question of Zephyr's
		 * number: nothing in a build says the struct has the fields.
		 */
#if ZEPHYR_VERSION_CODE >= ZEPHYR_VERSION(4, 4, 0)
		s->cfsr = x->cfsr;
		s->hfsr = x->hfsr;
		s->dfsr = x->dfsr;
		s->mmfar = x->mmfar;
		s->bfar = x->bfar;
#endif
		/* the stack the frame was pushed on */
		if (s->exc_return != 0) {
			s->stack_addr = (s->exc_return & ON_PSP) ? s->callee[8] : s->msp;
		} else if (frame_at(s->callee[8], s->frame, sizeof(s->frame))) {
			/* Zephyr before 4.4 hands a panic no EXC_RETURN: the
			 * frame found at the thread's stack pointer says the
			 * stack is the thread's.
			 */
			s->stack_addr = s->callee[8];
		}
	} else {
		/* No frame handed over: the module's own end of a fatal error
		 * whose handling asserted (vittil_record.c). The crashed
		 * thread's stack pointer still points at the frame the CPU
		 * pushed when the first exception was taken, the crash's own
		 * when it was the thread's (an interrupt's crash leaves the
		 * frame of the thread it interrupted). The frame is the
		 * stack's first bytes.
		 */
		s->callee[8] = __get_PSP();
		s->stack_addr = s->callee[8];
	}
	/* The stack from the frame up. Read only where it lies in the image's
	 * RAM, whatever the crash left in the stack pointer.
	 */
	if (s->stack_addr >= RAM_START && s->stack_addr < RAM_END) {
		s->stack_len = MIN(sizeof(s->stack), RAM_END - s->stack_addr);
		memcpy(s->stack, (const void *)(uintptr_t)s->stack_addr, s->stack_len);
	}
	if (esf == NULL && s->stack_len >= sizeof(s->frame)) {
		memcpy(s->frame, s->stack, sizeof(s->frame));
	}
	/* The record: cut from the dump's, which Zephyr had filled before the
	 * handler ran; filled here in a summary build, and when no dump was
	 * begun.
	 */
	if (!IS_ENABLED(CONFIG_VITTIL_REPORT_DUMP) ||
	    !vittil_record_cut(s->record, sizeof(s->record), VITTIL_SUMMARY_FATAL)) {
		vittil_record_fill((uintptr_t)s->record, sizeof(s->record));
	}
	s->crc = crc32_ieee((const uint8_t *)s, offsetof(struct vittil_summary, crc));
	LOG_ERR("crash summary taken (fatal error %u in %s, %u bytes of stack, %u of log)", reason, rec->thread,
		(unsigned int)s->stack_len, (unsigned int)rec->log_len);
}
