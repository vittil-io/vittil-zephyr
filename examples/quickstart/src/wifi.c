/*
 * The example's network: join the Wi-Fi network of CONFIG_EXAMPLE_WIFI_SSID,
 * and join it again when the connection is lost. The address comes by DHCP.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#if __has_include(<zephyr/version.h>)
#include <zephyr/version.h>
#else
#include <version.h> /* before Zephyr 3.7 */
#endif

LOG_MODULE_REGISTER(wifi, LOG_LEVEL_INF);

static K_SEM_DEFINE(join, 1, 1);
static struct net_mgmt_event_callback events;

/* the event's number is 64 bits from Zephyr 4.2, 32 before */
#if ZEPHYR_VERSION_CODE >= ZEPHYR_VERSION(4, 2, 0)
typedef uint64_t event_t;
#else
typedef uint32_t event_t;
#endif

static void on_event(struct net_mgmt_event_callback *cb, event_t event, struct net_if *iface)
{
	const struct wifi_status *status = cb->info;

	ARG_UNUSED(iface);
	if (event == NET_EVENT_WIFI_CONNECT_RESULT && status != NULL && status->status == 0) {
		LOG_INF("joined the network");
		return;
	}
	LOG_WRN("not on the network, joining again: a wrong name or password keeps it here");
	k_sem_give(&join);
}

static void wifi_thread(void *a, void *b, void *c)
{
	struct wifi_connect_req_params params = {
		.ssid = CONFIG_EXAMPLE_WIFI_SSID,
		.ssid_length = strlen(CONFIG_EXAMPLE_WIFI_SSID),
		.psk = CONFIG_EXAMPLE_WIFI_PASSWORD,
		.psk_length = strlen(CONFIG_EXAMPLE_WIFI_PASSWORD),
		.security = WIFI_SECURITY_TYPE_PSK,
		.channel = WIFI_CHANNEL_ANY,
		.band = WIFI_FREQ_BAND_UNKNOWN,
		.mfp = WIFI_MFP_OPTIONAL,
		.timeout = SYS_FOREVER_MS,
	};

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	if (params.ssid_length == 0) {
		LOG_ERR("no Wi-Fi name: set CONFIG_EXAMPLE_WIFI_SSID in prj.conf and build again");
		return;
	}
	if (params.psk_length < 8) {
		LOG_ERR("Wi-Fi password is %d characters, a WPA password has at least 8: set CONFIG_EXAMPLE_WIFI_PASSWORD in prj.conf",
			(int)params.psk_length);
		return;
	}
	net_mgmt_init_event_callback(&events, on_event, NET_EVENT_WIFI_CONNECT_RESULT | NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&events);
	for (;;) {
		k_sem_take(&join, K_FOREVER);
		/* refused until the driver and the supplicant are up */
		while (net_mgmt(NET_REQUEST_WIFI_CONNECT, net_if_get_first_wifi(), &params, sizeof(params)) != 0) {
			k_sleep(K_SECONDS(1));
		}
	}
}

K_THREAD_DEFINE(wifi, 4096, wifi_thread, NULL, NULL, NULL, 8, 0, 0);
