/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_dc.h"
#include <errno.h>
#include <stddef.h>

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int read_time(const struct ecat_esc *esc, uint16_t reg,
		     bool wide, uint64_t *time)
{
	uint8_t low[4], high[4], check[4];
	int ret;

	/* CSR 分次读取时处理低 32 位翻转。 */
	for (unsigned int attempt = 0; attempt < 3; attempt++) {
		if (wide) {
			ret = ecat_esc_read(esc, reg + 4, high, 4);
			if (ret != 0) {
				return ret;
			}
		}
		ret = ecat_esc_read(esc, reg, low, 4);
		if (ret != 0) {
			return ret;
		}
		if (!wide) {
			*time = le32(low);
			return 0;
		}
		ret = ecat_esc_read(esc, reg + 4, check, 4);
		if (ret != 0) {
			return ret;
		}
		if (le32(high) == le32(check)) {
			*time = ((uint64_t)le32(high) << 32) | le32(low);
			return 0;
		}
	}
	return -EAGAIN;
}

int ecat_dc_read_status(const struct ecat_esc *esc, struct ecat_dc_status *s)
{
	uint8_t features[2], activation, cycle[4];
	int ret;

	if (s == NULL) {
		return -EINVAL;
	}
	*s = (struct ecat_dc_status){0};
	ret = ecat_esc_read(esc, 0x0008, features, 2);
	if (ret != 0) {
		return ret;
	}
	s->supported = (features[0] & 4U) != 0;
	s->time_64bit = (features[0] & 8U) != 0;
	if (!s->supported) {
		return 0;
	}
	ret = ecat_esc_read(esc, 0x0981, &activation, 1);
	if (ret != 0) {
		return ret;
	}
	s->sync0_enabled = (activation & 3U) == 3U;
	ret = ecat_esc_read(esc, 0x09a0, cycle, 4);
	if (ret != 0) {
		return ret;
	}
	s->cycle_ns = le32(cycle);
	if (s->sync0_enabled && s->cycle_ns == 0) {
		return -EINVAL;
	}
	ret = read_time(esc, 0x0910, s->time_64bit, &s->system_time_ns);
	if (ret != 0) {
		return ret;
	}
	return read_time(esc, 0x0990, s->time_64bit, &s->next_sync0_ns);
}
