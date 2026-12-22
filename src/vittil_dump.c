/*
 * Vittil for Zephyr: what a core dump holds, in what order, and what is
 * left out when the partition is short.
 *
 * The floor comes first and is never cut. Zephyr writes it, in its minimal
 * mode: the header, the registers, the kernel's thread list head, the
 * struct and stack of the thread that was running. When Zephyr is done the
 * store writes the module's record (vittil_record.c), the floor's last
 * block, then calls vittil_dump_rest() for what is above the floor: the fit note, the
 * interrupt stack (the crashed stack when the fault came from an
 * interrupt), the other threads, the variables. Every piece is a memory
 * region of Zephyr's dump format.
 *
 * The room is given out before anything is written, to the pieces in the
 * order they are kept: the interrupt stack, the other threads' structs,
 * their stacks, .data, .bss. A piece gets room only when every piece
 * before it got all it asked for, so what is left out is, in order: .bss,
 * .data, the stacks from the last thread of the kernel's list back to its
 * first, the structs the same way, the interrupt stack. A piece is written
 * whole or not at all.
 *
 * The fit note says what the plan came to: the room, the dump with nothing
 * left out, the dump as stored, and for each kind of piece how many were
 * wanted and how many are in. It is the first block above the floor, so the
 * server reads what is missing from the dump itself. Only a partition with
 * no room for the note after the floor gets a dump without one, and that
 * dump is the floor alone.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/debug/coredump.h>
#include <zephyr/linker/linker-defs.h>

#include "vittil_priv.h"

/* A thread list damaged by the crash does not walk forever. */
#define THREADS_MAX 4096

/* What a memory region of this many bytes takes in the dump. */
#define BLOCK(bytes) (sizeof(struct coredump_mem_hdr_t) + (bytes))

/*
 * The fit note, little-endian. The server finds it by its magic in a
 * memory block of the dump. Bytes are bytes of the dump, so a kind's are
 * its regions with their block headers, and
 *   wanted - stored  is  the sum over the kinds of  bytes - kept_bytes.
 * A kind with no pieces was not asked for (the variables, with
 * CONFIG_VITTIL_DUMP_GLOBALS off); one with fewer kept than pieces was cut
 * to fit. The pieces kept are the first of their kind: the threads in the
 * order of the kernel's list, the crashed thread not counted.
 */
#define FIT_MAGIC   0x31465456u /* "VTF1" */
#define FIT_VERSION 1

enum { FIT_ISR_STACK, FIT_STRUCTS, FIT_STACKS, FIT_DATA, FIT_BSS, FIT_KINDS };

struct fit_kind {
	uint32_t pieces;
	uint32_t bytes;
	uint32_t kept;
	uint32_t kept_bytes;
};

static struct {
	uint32_t magic;
	uint16_t version;
	uint16_t size;   /* of this note */
	uint32_t budget; /* the partition's room for a dump */
	uint32_t wanted; /* the dump with nothing left out */
	uint32_t stored; /* the dump as it is stored */
	struct fit_kind kind[FIT_KINDS]; /* in the order they are kept */
} fit;

BUILD_ASSERT(sizeof(fit) == 100);

static size_t room; /* what is left of the budget */
static bool cut;    /* a piece got no room: nothing after it gets any */

/* `pieces` pieces of `block` bytes of the dump each ask for room: as many
 * whole ones as fit get it.
 */
static void plan(struct fit_kind *kind, uint32_t pieces, size_t block)
{
	const uint32_t kept = cut ? 0 : MIN(pieces, room / block);

	kind->pieces += pieces;
	kind->bytes += pieces * block;
	kind->kept += kept;
	kind->kept_bytes += kept * block;
	fit.wanted += pieces * block;
	room -= kept * block;
	cut = cut || kept < pieces;
}

static void region(uintptr_t start, size_t size)
{
	coredump_memory_dump(start, start + size);
}

void vittil_dump_rest(size_t budget, size_t floor)
{
	const struct k_thread *crashed = k_current_get();
	const size_t data = (uintptr_t)__data_region_end - (uintptr_t)__data_region_start;
	const size_t bss = (uintptr_t)__bss_end - (uintptr_t)__bss_start;
	const uint32_t globals = IS_ENABLED(CONFIG_VITTIL_DUMP_GLOBALS) ? 1 : 0;
	struct fit_kind *kind = fit.kind;
	const struct k_thread *t;
	uint32_t others = 0, n, i;

	if (budget - floor < BLOCK(sizeof(fit))) {
		return;
	}
	memset(&fit, 0, sizeof(fit));
	fit.magic = FIT_MAGIC;
	fit.version = FIT_VERSION;
	fit.size = sizeof(fit);
	fit.budget = budget;
	fit.wanted = floor + BLOCK(sizeof(fit));
	room = budget - fit.wanted;
	cut = false;

	for (t = _kernel.threads, n = 0; t != NULL && n < THREADS_MAX; t = t->next_thread, n++) {
		others += t != crashed;
	}
	plan(&kind[FIT_ISR_STACK], CONFIG_MP_MAX_NUM_CPUS, BLOCK(CONFIG_ISR_STACK_SIZE));
	plan(&kind[FIT_STRUCTS], others, BLOCK(sizeof(*t)));
	for (t = _kernel.threads, n = 0; t != NULL && n < THREADS_MAX; t = t->next_thread, n++) {
		if (t != crashed) {
			plan(&kind[FIT_STACKS], 1, BLOCK(t->stack_info.size));
		}
	}
	plan(&kind[FIT_DATA], globals, BLOCK(data));
	plan(&kind[FIT_BSS], globals, BLOCK(bss));
	fit.stored = budget - room;

	region((uintptr_t)&fit, sizeof(fit));
	for (i = 0; i < kind[FIT_ISR_STACK].kept; i++) {
		region((uintptr_t)_kernel.cpus[i].irq_stack - CONFIG_ISR_STACK_SIZE, CONFIG_ISR_STACK_SIZE);
	}
	for (t = _kernel.threads, n = 0, i = 0; t != NULL && n < THREADS_MAX; t = t->next_thread, n++) {
		if (t == crashed) {
			continue;
		}
		if (i < kind[FIT_STRUCTS].kept) {
			region((uintptr_t)t, sizeof(*t));
		}
		if (i < kind[FIT_STACKS].kept) {
			region(t->stack_info.start, t->stack_info.size);
		}
		i++;
	}
	if (kind[FIT_DATA].kept) {
		region((uintptr_t)__data_region_start, data);
	}
	if (kind[FIT_BSS].kept) {
		region((uintptr_t)__bss_start, bss);
	}
}
