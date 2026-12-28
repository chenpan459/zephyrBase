/* SPDX-License-Identifier: Apache-2.0 */
#define DT_DRV_COMPAT gd_gd32f470_trng
#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/kernel.h>
#include <gd32f4xx_rcu.h>
#include <gd32f4xx_trng.h>

K_MUTEX_DEFINE(trng_lock);

static int get_entropy(const struct device *device, uint8_t *buffer, uint16_t length)
{
	ARG_UNUSED(device);
	if (buffer == NULL || k_is_in_isr()) {
		return -EINVAL;
	}
	k_mutex_lock(&trng_lock, K_FOREVER);
	int ret = 0;

	while (length != 0) {
		bool ready = false;

		for (unsigned int waited = 0; waited < 10000; waited += 5) {
			if (trng_flag_get(TRNG_FLAG_CECS) != RESET ||
			    trng_flag_get(TRNG_FLAG_SECS) != RESET) {
				ret = -EIO;
				break;
			}
			if (trng_flag_get(TRNG_FLAG_DRDY) != RESET) {
				ready = true;
				break;
			}
			k_busy_wait(5);
		}
		if (!ready) {
			ret = ret != 0 ? ret : -ETIMEDOUT;
			break;
		}
		uint32_t value = trng_get_true_random_data();
		size_t count = length < sizeof(value) ? length : sizeof(value);

		memcpy(buffer, &value, count);
		buffer += count;
		length -= count;
	}
	k_mutex_unlock(&trng_lock);
	return ret;
}

static int initialize(const struct device *device)
{
	ARG_UNUSED(device);
	rcu_periph_clock_enable(RCU_TRNG);
	trng_deinit();
	trng_enable();
	return 0;
}

static DEVICE_API(entropy, entropy_api) = {.get_entropy = get_entropy};
DEVICE_DT_INST_DEFINE(0, initialize, NULL, NULL, NULL, POST_KERNEL,
	CONFIG_ENTROPY_INIT_PRIORITY, &entropy_api);
