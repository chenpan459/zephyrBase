/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Walk TEST_LED1, TEST_LED2 and TEST_LED3. Each LED is active-low.
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/led.h>

#define LED_STEP_MS 250

static const struct led_dt_spec test_leds[] = {
	LED_DT_SPEC_GET(DT_NODELABEL(test_led1)),
	LED_DT_SPEC_GET(DT_NODELABEL(test_led2)),
	LED_DT_SPEC_GET(DT_NODELABEL(test_led3)),
};

static void led_blink_thread(void *a, void *b, void *c)
{
	size_t on = 0;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	for (size_t i = 0; i < ARRAY_SIZE(test_leds); i++) {
		if (!led_is_ready_dt(&test_leds[i])) {
			printk("TEST_LED%u is not ready\n", (unsigned int)(i + 1));
			return;
		}
	}

	while (true) {
		for (size_t i = 0; i < ARRAY_SIZE(test_leds); i++) {
			int err = (i == on) ? led_on_dt(&test_leds[i])
					    : led_off_dt(&test_leds[i]);

			if (err < 0) {
				printk("TEST_LED%u failed: %d\n",
				       (unsigned int)(i + 1), err);
				return;
			}
		}

		on = (on + 1) % ARRAY_SIZE(test_leds);
		k_msleep(LED_STEP_MS);
	}
}

K_THREAD_DEFINE(test_led_thread, 1024, led_blink_thread, NULL, NULL, NULL, 7, 0, 0);
