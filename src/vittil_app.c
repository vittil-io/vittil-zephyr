/*
 * The application's transport (CONFIG_VITTIL_TRANSPORT_APP): every request
 * goes through the three functions the application names with
 * VITTIL_TRANSPORT_DEFINE() (vittil.h), and the module links no socket, no
 * HTTP client and no TLS of its own.
 */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <vittil.h>
#include "vittil_priv.h"

LOG_MODULE_DECLARE(vittil, CONFIG_VITTIL_LOG_LEVEL);

int vittil_transport_init(void)
{
	const struct vittil_transport *t = &vittil_app_transport;

	if (t->begin == NULL || t->write == NULL || t->end == NULL) {
		LOG_ERR("VITTIL_TRANSPORT_DEFINE() names no function for begin, write or end: nothing is sent");
		return -EINVAL;
	}
	return 0;
}

int vittil_transport_post(const char *url, int *status)
{
	const struct vittil_transport *t = &vittil_app_transport;
	void *handle = NULL;
	int ret;

	*status = 0;
	ret = t->begin(url, "Bearer " CONFIG_VITTIL_PROJECT_KEY, vittil_body_len(), &handle);
	if (ret != 0) {
		return ret < 0 ? ret : -EIO;
	}
	if (vittil_body_send(t->write, handle) != 0) {
		(void)t->end(handle, false);
		return -EIO;
	}
	ret = t->end(handle, true);
	if (ret <= 0) {
		return -EIO; /* no answer */
	}
	*status = ret;
	return 0;
}
