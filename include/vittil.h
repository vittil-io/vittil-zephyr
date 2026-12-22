/*
 * Vittil for Zephyr. The module starts by itself (SYS_INIT) when CONFIG_VITTIL
 * is set: there is no call to make. The network is the application's; the
 * module waits for an interface with an address and never brings one up.
 */
#ifndef VITTIL_H_
#define VITTIL_H_

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** True while a core dump from an earlier boot is stored and not yet sent. */
bool vittil_dump_pending(void);

/**
 * The application's transport (CONFIG_VITTIL_TRANSPORT_APP). By default the
 * module sends through Zephyr's HTTP client over a socket of its own. An
 * application that already has an HTTP path (its own client, its own
 * certificates, a modem's) names these three functions instead, and the
 * module links no socket, no HTTP client and no TLS.
 *
 * begin opens a POST of len bytes to url (https://app.vittil.io/api/...)
 * with two headers, Content-Type: application/json and Authorization: auth
 * (the project key as "Bearer <key>"). It returns 0, with a handle of its
 * own in *handle for the two other calls, or a negative errno when it cannot
 * connect, which the module logs and retries.
 * write sends one piece of the body: 0, or a negative errno when the
 * connection dropped it.
 * end finishes the request and frees the handle on every path. With whole
 * true the body went entirely: it reads the answer and returns the HTTP
 * status, or -1 when no answer came. With whole false the body is short: it
 * only frees, and returns -1.
 *
 * The module calls them from its own thread only, one request at a time: a
 * head of at most 511 bytes, then pieces of at most 256.
 *
 * The network is the application's. With Zephyr's networking in the build
 * the module waits, as long as it takes, for an interface that is up with an
 * IP address before it calls begin. Without it (a modem the application
 * drives itself) the module cannot see the link: a begin that fails is
 * retried five times with a growing wait, and after that a stored dump is
 * kept for the next boot and the ping waits for its interval. begin runs on
 * the module's thread and may wait for its link there instead of failing.
 */
struct vittil_transport {
	int (*begin)(const char *url, const char *auth, size_t len, void **handle);
	int (*write)(void *handle, const void *data, size_t len);
	int (*end)(void *handle, bool whole);
};

/**
 * Names the application's three functions: one line at file scope in one of
 * its source files. A build with CONFIG_VITTIL_TRANSPORT_APP and no such
 * line does not link (vittil_app_transport is undefined). With the default
 * transport the line changes nothing.
 */
#define VITTIL_TRANSPORT_DEFINE(begin_fn, write_fn, end_fn)                                                           \
	const struct vittil_transport vittil_app_transport = {.begin = (begin_fn), .write = (write_fn), .end = (end_fn)}

extern const struct vittil_transport vittil_app_transport;

#ifdef __cplusplus
}
#endif

#endif /* VITTIL_H_ */
