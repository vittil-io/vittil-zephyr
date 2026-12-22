/*
 * The wire: the two doors of the Vittil server, the same as the ESP32 SDK's.
 *
 *   POST /api/ping     {device_id, fw_version, build_id, platform,
 *                       [instrumentation]}
 *   POST /api/crashes  {device_id, fw_version, build_id, platform, idf_ver,
 *                       [reset_reason,] event_id, coredump_b64}
 *                      a summary: summary_b64 in place of coredump_b64
 *                      the no-dump event: the same without the last two
 *
 * This file writes a request's body and hands it to the build's transport
 * (CONFIG_VITTIL_TRANSPORT): Zephyr's HTTP client (vittil_http.c) or the
 * application's three functions (vittil_app.c). The dump is streamed out of
 * the store in pieces, base64 on the way, with the body's length known up
 * front; a summary goes the same way from memory. One request at a time, on
 * the module's thread; every buffer is static.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/sys/base64.h>

#include "vittil_priv.h"

#define RAW_CHUNK 192 /* a multiple of 3: every piece but the last encodes with no padding */
#define B64_CHUNK (RAW_CHUNK / 3 * 4)

/* The request being sent: its head (the JSON up to the bytes), the dump or
 * the summary, the tail, and the two buffers the bytes pass through.
 */
static struct {
	char head[512];
	size_t head_len;
	const uint8_t *mem; /* the summary; NULL for a dump, read from where it is stored */
	size_t len;         /* of the dump or the summary; 0 with neither */
	const char *tail;   /* what closes the JSON after the head or the bytes */
	uint8_t raw[RAW_CHUNK];
	uint8_t b64[B64_CHUNK + 1];
} net;

#if defined(CONFIG_NETWORKING)
/* 1 when Zephyr's default interface is up with an address of the family
 * (AF_INET or AF_INET6).
 */
int vittil_net_has(int family)
{
	struct net_if *iface = net_if_get_default();

	if (iface == NULL || !net_if_is_up(iface)) {
		return 0;
	}
#if defined(CONFIG_NET_IPV4)
	if (family == AF_INET) {
		return net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) != NULL;
	}
#endif
#if defined(CONFIG_NET_IPV6)
	if (family == AF_INET6) {
		return net_if_ipv6_get_global_addr(NET_ADDR_PREFERRED, &iface) != NULL;
	}
#endif
	return 0;
}
#endif

/* The application's network: an interface of Zephyr's up with an address,
 * IPv4 or IPv6. Which of the two reaches the server is the transport's to
 * ask (vittil_http.c). A build with no networking of Zephyr's (the
 * application's transport over a link of its own) has nothing to ask: there
 * the transport's begin fails until it can connect.
 */
int vittil_net_ready(void)
{
#if defined(CONFIG_NETWORKING)
	return vittil_net_has(AF_INET) || vittil_net_has(AF_INET6);
#else
	return 1;
#endif
}

size_t vittil_body_len(void)
{
	return net.head_len + (net.len + 2) / 3 * 4 + strlen(net.tail);
}

/* Sends the body through the transport's write, which returns 0 for a piece
 * sent: the head, the dump or the summary as base64, the tail. Returns 0,
 * or the first error: the write's, or the store's.
 */
int vittil_body_send(int (*write)(void *to, const void *data, size_t len), void *to)
{
	size_t off = 0;
	int ret = write(to, net.head, net.head_len);

	while (ret == 0 && off < net.len) {
		size_t n = MIN((size_t)RAW_CHUNK, net.len - off), olen = 0;

		if (net.mem == NULL) {
			ret = vittil_stored_read(off, net.raw, n);
			if (ret < 0) {
				return ret;
			}
		}
		if (base64_encode(net.b64, sizeof(net.b64), &olen, net.mem ? net.mem + off : net.raw, n) != 0) {
			return -ENOMEM;
		}
		ret = write(to, net.b64, olen);
		off += n;
	}
	if (ret == 0) {
		ret = write(to, net.tail, strlen(net.tail));
	}
	return ret;
}

/* Adds to the body's head at *n; false when it does not fit. */
static bool head_add(size_t *n, const char *fmt, ...)
{
	va_list ap;
	int k;

	va_start(ap, fmt);
	k = vsnprintf(net.head + *n, sizeof(net.head) - *n, fmt, ap);
	va_end(ap);
	if (k < 0 || *n + (size_t)k >= sizeof(net.head)) {
		return false;
	}
	*n += (size_t)k;
	return true;
}

/*
 * A ping's reading, under the ESP32 SDK's names for it: the kernel's heap
 * (k_malloc's) as this ping finds it, name=value pairs with a tab between
 * them, written as its JSON escape. Free now and the least free since boot.
 * Not the largest free block, which ESP32 sends: Zephyr finds it by walking
 * the heap's free list, which is safe only under the heap's own lock. A
 * build with no such heap, or without its statistics, sends no reading.
 * Zephyr declares the heap in no header; its own shell names it this way.
 */
#if defined(CONFIG_SYS_HEAP_RUNTIME_STATS) && K_HEAP_MEM_POOL_SIZE > 0
extern struct k_heap _system_heap;
#endif

static bool head_add_heap(size_t *n)
{
#if defined(CONFIG_SYS_HEAP_RUNTIME_STATS) && K_HEAP_MEM_POOL_SIZE > 0
	struct sys_memory_stats heap;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &heap) == 0) {
		/*
		 * The least free is the heap's bytes less the most ever allocated.
		 * Zephyr counts the bytes without each block's header, so the sum
		 * moves by a few bytes as blocks split and join (seen on the
		 * nRF5340: 4 bytes up between two pings). The lowest value found
		 * is kept, so the reading never rises (and is never above the
		 * free now, which each sum is under). Only the module's thread
		 * comes here.
		 */
		static size_t least = SIZE_MAX;

		least = MIN(least, heap.free_bytes + heap.allocated_bytes - heap.max_allocated_bytes);
		return head_add(n, ",\"instrumentation\":\"system_free=%u\\tsystem_min_free=%u\"",
				(unsigned int)heap.free_bytes, (unsigned int)least);
	}
#else
	ARG_UNUSED(n);
#endif
	return true;
}

int vittil_post(enum vittil_report report, const struct vittil_identity *id, const uint8_t *mem, size_t len,
		uint32_t crc, const struct vittil_no_dump *why, int *status)
{
	size_t n = 0;
	bool ok;

	net.mem = NULL;
	net.len = 0;
	net.tail = "}";
	ok = head_add(&n, "{\"device_id\":\"%s\",\"fw_version\":\"%s\",\"build_id\":\"%s\",\"platform\":\"zephyr\"",
			   id->device_id, id->fw_version, id->build_id);

	if (report == VITTIL_PING) {
		ok = ok && head_add_heap(&n);
	} else {
		ok = ok && head_add(&n, ",\"idf_ver\":\"%s\"", id->sdk_ver);
		if (id->reset_reason[0]) {
			ok = ok && head_add(&n, ",\"reset_reason\":\"%s\"", id->reset_reason);
		}
	}
	if (why != NULL && why->floor > 0) {
		/* as the ESP32 SDK says it */
		ok = ok && head_add(&n, ",\"no_dump\":\"under_floor\",\"floor\":%u,\"partition\":%u",
				    (unsigned int)why->floor, (unsigned int)why->room);
	} else if (why != NULL) {
		ok = ok && head_add(&n, ",\"no_dump\":\"earlier_dump\"");
	}
	if (report == VITTIL_DUMP || report == VITTIL_SUMMARY) {
		/* the id is the bytes' checksum, so a retry is the same crash */
		ok = ok && head_add(&n, ",\"event_id\":\"%s-%s%08x\",\"%s_b64\":\"", id->device_id, mem ? "s" : "",
				    (unsigned int)crc, mem ? "summary" : "coredump");
		net.mem = mem;
		net.len = len;
		net.tail = "\"}";
	}
	if (!ok) {
		return -ENOMEM;
	}
	net.head_len = n;
	return vittil_transport_post(report == VITTIL_PING ? VITTIL_DOOR "/api/ping" : VITTIL_DOOR "/api/crashes", status);
}
