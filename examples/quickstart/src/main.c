/*
 * Vittil quickstart: the board joins Wi-Fi (src/wifi.c) and crashes on
 * purpose when button 1 is pressed. Vittil needs no code here: it starts by
 * itself and sends the crash after the reboot.
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(quickstart, LOG_LEVEL_INF);

static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static struct gpio_callback button_cb;
static K_SEM_DEFINE(pressed, 0, 1);

static void on_button(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);
	k_sem_give(&pressed);
}

int main(void)
{
	if (!gpio_is_ready_dt(&button) || gpio_pin_configure_dt(&button, GPIO_INPUT) != 0 ||
	    gpio_pin_interrupt_configure_dt(&button, GPIO_INT_EDGE_TO_ACTIVE) != 0) {
		LOG_ERR("button 1 is not ready: no test crash");
		return 0;
	}
	gpio_init_callback(&button_cb, on_button, BIT(button.pin));
	gpio_add_callback(button.port, &button_cb);

	LOG_INF("press button 1 for a test crash");
	k_sem_take(&pressed, K_FOREVER);
	LOG_WRN("button 1 pressed: test crash");
	k_panic();
	return 0;
}
