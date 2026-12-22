/*
 * The default transport (CONFIG_VITTIL_TRANSPORT_ZEPHYR): Zephyr's HTTP
 * client over a socket of the module's own.
 *
 * An https server is reached through Zephyr's TLS sockets (CONFIG_VITTIL_TLS)
 * and verified, with its name, against the certificates under the module's
 * credential tags: the module's own roots, or the application's.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/client.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>

#include "vittil_priv.h"

LOG_MODULE_DECLARE(vittil, CONFIG_VITTIL_LOG_LEVEL);

#define IO_TIMEOUT_MS 20000
#define REACH_TIMEOUT_MS 30000

#if defined(CONFIG_VITTIL_TLS_ROOTS)
/* The roots app.vittil.io's certificates chain to, DER. */
static const uint8_t root_gts_r4[] = {
#include "gts_root_r4.der.inc"
};
static const uint8_t root_isrg_x2[] = {
#include "isrg_root_x2.der.inc"
};
static const sec_tag_t tls_tags[] = {CONFIG_VITTIL_TLS_SEC_TAG, CONFIG_VITTIL_TLS_SEC_TAG + 1};
#elif defined(CONFIG_VITTIL_TLS)
static const sec_tag_t tls_tags[] = {CONFIG_VITTIL_TLS_SEC_TAG}; /* the application's */
#endif

/*
 * mbedTLS's memory. The module's defaults for it (Kconfig) count only where
 * no file read before the module's gave one, so the sizes are checked here.
 * A session with the server needs a whole TLS record in and, of mbedTLS's
 * heap, the two buffers and 11 KB: the most a session held over its buffers
 * was 10,840 bytes (app.vittil.io, Zephyr 3.6, 4.3 and 4.5 on the emulator).
 * Before Zephyr 4.4 one setting sizes both buffers.
 */
#if defined(CONFIG_VITTIL_TLS) && defined(CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN)
#define TLS_IN CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN
#define TLS_OUT CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN
#elif defined(CONFIG_VITTIL_TLS) && defined(CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN)
#define TLS_IN CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN
#define TLS_OUT CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN
#endif
#if defined(TLS_IN)
BUILD_ASSERT(TLS_IN >= 16384, "Vittil: mbedTLS's incoming buffer is smaller than a TLS record: set "
			      "CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384 (CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN before Zephyr 4.4)");
#if defined(CONFIG_MBEDTLS_ENABLE_HEAP)
BUILD_ASSERT(CONFIG_MBEDTLS_HEAP_SIZE >= TLS_IN + TLS_OUT + 11264,
	     "Vittil: mbedTLS's heap is too small for a session with the server: set CONFIG_MBEDTLS_HEAP_SIZE to "
	     "its two buffers and 11264 more (40000 with the module's defaults, 56000 before Zephyr 4.4)");
#endif
#endif

static struct {
	bool tls;
	char host[64];
	char port[6];
	char auth[160];
	int resolved; /* the last answer of the resolver, for the log */
	const char *headers[2];
	uint8_t recv[512];
} net;

/* One request's state: http_client_req() hands it to both callbacks. */
struct post_ctx {
	int sock;
	int status;
	int send_err; /* the body's send failed part way: the server may have answered early */
};

int vittil_transport_init(void)
{
	const char *url = CONFIG_VITTIL_SERVER_URL;
	const char *key = CONFIG_VITTIL_PROJECT_KEY;
	const char *host, *colon, *end;
	size_t n;

	net.tls = strncmp(url, "https://", 8) == 0;
	if (net.tls && !IS_ENABLED(CONFIG_VITTIL_TLS)) {
		LOG_ERR("this build sends over http only (CONFIG_VITTIL_TLS is off): nothing is sent to an https server");
		return -ENOTSUP;
	}
	if (!net.tls && strncmp(url, "http://", 7) != 0) {
		LOG_ERR("CONFIG_VITTIL_SERVER_URL must start with https:// or http://");
		return -EINVAL;
	}
	host = url + (net.tls ? 8 : 7);
	end = host + strcspn(host, "/");
	colon = memchr(host, ':', (size_t)(end - host));
	n = (size_t)((colon ? colon : end) - host);
	if (n == 0 || n >= sizeof(net.host)) {
		LOG_ERR("CONFIG_VITTIL_SERVER_URL has no usable host");
		return -EINVAL;
	}
	memcpy(net.host, host, n);
	net.host[n] = '\0';
	if (colon) {
		n = (size_t)(end - colon - 1);
		if (n == 0 || n >= sizeof(net.port)) {
			LOG_ERR("CONFIG_VITTIL_SERVER_URL has no usable port");
			return -EINVAL;
		}
		memcpy(net.port, colon + 1, n);
		net.port[n] = '\0';
	} else {
		strcpy(net.port, net.tls ? "443" : "80");
	}
#if defined(CONFIG_VITTIL_TLS_ROOTS)
	if (net.tls) {
		int a = tls_credential_add(tls_tags[0], TLS_CREDENTIAL_CA_CERTIFICATE, root_gts_r4, sizeof(root_gts_r4));
		int b = tls_credential_add(tls_tags[1], TLS_CREDENTIAL_CA_CERTIFICATE, root_isrg_x2, sizeof(root_isrg_x2));

		if (a != 0 || b != 0) {
			LOG_ERR("the server's root certificates were not registered (%d, %d): raise "
				"CONFIG_TLS_MAX_CREDENTIALS_NUMBER, or move CONFIG_VITTIL_TLS_SEC_TAG", a, b);
			return -ENOMEM;
		}
	}
#endif
	n = (size_t)snprintf(net.auth, sizeof(net.auth), "Authorization: Bearer %s\r\n", key);
	if (n >= sizeof(net.auth)) {
		LOG_ERR("CONFIG_VITTIL_PROJECT_KEY is too long");
		return -EINVAL;
	}
	net.headers[0] = net.auth;
	net.headers[1] = NULL;
	return 0;
}

/* One try at the server: its name resolved, then a connection to the first
 * of its addresses whose kind (IPv4, IPv6) this device has an address of.
 * Returns the socket, or what stopped it: -EHOSTUNREACH for a name that did
 * not resolve, -EADDRNOTAVAIL with no address of the server's kind.
 */
static int open_socket(void)
{
	struct zsock_addrinfo hints = {.ai_socktype = SOCK_STREAM};
	struct zsock_addrinfo *res = NULL, *to;
	struct zsock_timeval tv = {.tv_sec = IO_TIMEOUT_MS / 1000};
	int sock, ret;

	net.resolved = zsock_getaddrinfo(net.host, net.port, &hints, &res);
	if (net.resolved != 0 || res == NULL) {
		return -EHOSTUNREACH;
	}
	for (to = res; to != NULL && !vittil_net_has(to->ai_family); to = to->ai_next) {
	}
	if (to == NULL) {
		zsock_freeaddrinfo(res);
		return -EADDRNOTAVAIL;
	}
	sock = zsock_socket(to->ai_family, to->ai_socktype, net.tls ? IPPROTO_TLS_1_2 : to->ai_protocol);
	if (sock < 0) {
		ret = -errno;
		zsock_freeaddrinfo(res);
		return ret;
	}
#if defined(CONFIG_VITTIL_TLS)
	/* the server is verified against the tags' certificates, by its name */
	if (net.tls && (zsock_setsockopt(sock, SOL_TLS, TLS_SEC_TAG_LIST, tls_tags, sizeof(tls_tags)) < 0 ||
			zsock_setsockopt(sock, SOL_TLS, TLS_HOSTNAME, net.host, strlen(net.host) + 1) < 0)) {
		ret = -errno;
		zsock_freeaddrinfo(res);
		zsock_close(sock);
		return ret;
	}
#endif
	(void)zsock_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	(void)zsock_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	ret = zsock_connect(sock, to->ai_addr, to->ai_addrlen);
	zsock_freeaddrinfo(res);
	if (ret < 0) {
		ret = -errno;
		zsock_close(sock);
		return ret;
	}
	return sock;
}

/*
 * A socket connected to the server. A network's first seconds are not
 * settled: the IPv6 address is there before the IPv4 one the server is
 * reached over, the resolver has no server yet, a router does not yet pass
 * the new device's connections (seen on the nRF7002 DK: no answer for up to
 * 3 s after the DHCP lease, which is all Zephyr's connect waits). So the
 * server is given REACH_TIMEOUT_MS to be reached, a try a second, while what
 * stops a try is one of those. Anything else (the server refusing the
 * connection, its certificate not accepted) ends it at once.
 */
static int reach_server(void)
{
	int64_t end = k_uptime_get() + REACH_TIMEOUT_MS;
	int sock;

	for (;;) {
		sock = open_socket();
		if (sock >= 0) {
			return sock;
		}
		if (k_uptime_get() >= end || (sock != -EHOSTUNREACH && sock != -EADDRNOTAVAIL && sock != -ETIMEDOUT &&
					      sock != -ENETUNREACH)) {
			break;
		}
		k_sleep(K_SECONDS(1));
	}
	if (sock == -EHOSTUNREACH) {
		LOG_WRN("the server's address did not resolve (%d)", net.resolved);
	} else if (sock == -EADDRNOTAVAIL) {
		LOG_WRN("this device has no address of the server's kind (IPv4 or IPv6)");
	} else if (net.tls) {
		LOG_WRN("no TLS session with the server (error %d): not reached, or its certificate not accepted", sock);
	}
	return sock;
}

/* What Zephyr's response callback returns, read from Zephyr's own type for
 * it: an int from 4.2 on (0: go on), nothing before.
 */
typedef __typeof__(((http_response_cb_t)0)(NULL, HTTP_DATA_FINAL, NULL)) response_ret_t;

static response_ret_t on_response(struct http_response *rsp, enum http_final_call final, void *user_data)
{
	struct post_ctx *ctx = user_data;

	ARG_UNUSED(final);
	if (rsp != NULL && ctx != NULL && rsp->http_status_code != 0) {
		ctx->status = rsp->http_status_code;
	}
	return (response_ret_t)0;
}

/* The body's write (vittil_body_send): one piece to the socket, whole. */
static int send_all(void *to, const void *data, size_t len)
{
	struct post_ctx *ctx = to;
	const uint8_t *p = data;

	while (len > 0) {
		ssize_t n = zsock_send(ctx->sock, p, len, 0);

		if (n <= 0) {
			ctx->send_err = n < 0 ? -errno : -EIO;
			return ctx->send_err;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

/* A server that refuses the request (a wrong key) answers from the headers
 * and closes without reading the body, so a send that fails ends the body
 * there and the client goes on to read the answer; vittil_transport_post()
 * decides what a short body's answer is worth.
 */
static int body_payload(int sock, struct http_request *req, void *user_data)
{
	struct post_ctx *ctx = user_data;
	int ret;

	ARG_UNUSED(sock);
	ret = vittil_body_send(send_all, ctx);
	if (ctx->send_err != 0) {
		return 0;
	}
	return ret < 0 ? ret : (int)req->payload_len;
}

int vittil_transport_post(const char *path, int *status)
{
	struct http_request req = {0};
	struct post_ctx ctx = {0};
	int ret;

	*status = 0;
	ctx.sock = reach_server();
	if (ctx.sock < 0) {
		return ctx.sock;
	}
	req.method = HTTP_POST;
	req.url = path;
	req.host = net.host;
	req.port = net.port;
	req.protocol = "HTTP/1.1";
	req.header_fields = net.headers;
	req.content_type_value = "application/json";
	req.payload_cb = body_payload;
	req.payload_len = vittil_body_len();
	req.response = on_response;
	req.recv_buf = net.recv;
	req.recv_buf_len = sizeof(net.recv);
	ret = http_client_req(ctx.sock, &req, IO_TIMEOUT_MS, &ctx);
	zsock_close(ctx.sock);
	if (ctx.send_err != 0 && ctx.status < 400) {
		/* a short body is answered by a refusal or by nothing */
		return ctx.send_err;
	}
	*status = ctx.status;
	return ret < 0 ? ret : 0;
}
