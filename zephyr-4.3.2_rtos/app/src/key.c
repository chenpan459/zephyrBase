/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * KEY_TEST on PA0, active-low with a pull-up. Reports press and release.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/input/input.h>

#define KEY_TEST_DEV DEVICE_DT_GET(DT_PARENT(DT_NODELABEL(key_test)))

static void key_test_callback(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);

	if (evt->type != INPUT_EV_KEY || evt->code != INPUT_KEY_0) {
		return;
	}

	printk("KEY_TEST %s\n", evt->value ? "pressed" : "released");
}

INPUT_CALLBACK_DEFINE(KEY_TEST_DEV, key_test_callback, NULL);
