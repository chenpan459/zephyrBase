/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "foc_position.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>

static float wrap_angle(float angle)
{
	float wrapped = fmodf(angle, FOC_POSITION_TWO_PI);

	if (wrapped < 0.0f) {
		wrapped += FOC_POSITION_TWO_PI;
	}
	return wrapped >= FOC_POSITION_TWO_PI ? 0.0f : wrapped;
}

static bool config_valid(const struct foc_position_config *config)
{
	return config->counts_per_revolution >= 2 && config->pole_pairs > 0U &&
		(config->direction == 1 || config->direction == -1) &&
		isfinite(config->electrical_offset_rad) &&
		isfinite(config->speed_filter_alpha) &&
		config->speed_filter_alpha > 0.0f && config->speed_filter_alpha <= 1.0f;
}

int foc_position_init(struct foc_position_state *state,
			      const struct foc_position_config *config)
{
	if (state == NULL || config == NULL || !config_valid(config)) {
		return -EINVAL;
	}

	*state = (struct foc_position_state){
		.config = *config,
	};
	state->config.electrical_offset_rad = wrap_angle(config->electrical_offset_rad);
	return 0;
}

int foc_position_update(struct foc_position_state *state, int32_t raw_count,
			uint32_t dt_us,
			struct foc_position_readback *readback)
{
	const struct foc_position_config *config;
	int32_t count;
	int32_t delta;
	int32_t half_cpr;
	float mechanical_angle;
	float electrical_angle;
	float raw_speed;
	int64_t angle_count;
	struct foc_position_state next;
	struct foc_position_state *destination = state;

	if (state == NULL || readback == NULL || dt_us == 0U) {
		return -EINVAL;
	}
	if (!config_valid(&state->config) || raw_count < 0 ||
	    raw_count >= state->config.counts_per_revolution ||
	    (state->initialized && (state->previous_count < 0 ||
	     state->previous_count >= state->config.counts_per_revolution ||
	     !isfinite(state->speed_rad_s)))) {
		return -EINVAL;
	}
	/* 失败时保持上一拍位置和速度，避免部分更新。 */
	next = *state;
	state = &next;

	config = &state->config;
	count = raw_count;

	if (!state->initialized) {
		state->previous_count = count;
		state->unwrapped_count =
			(int64_t)count * config->direction;
		state->initialized = true;
		delta = 0;
		state->speed_rad_s = 0.0f;
	} else {
		delta = count - state->previous_count;
		half_cpr = config->counts_per_revolution / 2;
		/* 恰好半圈无法辨别方向，不能猜测一个方向继续控制。 */
		if (config->counts_per_revolution % 2 == 0 &&
		    (delta == half_cpr || delta == -half_cpr)) {
			return -ERANGE;
		}
		if (delta > half_cpr) {
			delta -= config->counts_per_revolution;
		} else if (delta < -half_cpr) {
			delta += config->counts_per_revolution;
		}

		delta *= config->direction;
		if ((delta > 0 && state->unwrapped_count > INT64_MAX - delta) ||
		    (delta < 0 && state->unwrapped_count < INT64_MIN - delta)) {
			return -ERANGE;
		}
		state->previous_count = count;
		state->unwrapped_count += delta;

		raw_speed = ((float)delta * FOC_POSITION_TWO_PI * 1000000.0f) /
			((float)config->counts_per_revolution * (float)dt_us);
		state->speed_rad_s = (1.0f - config->speed_filter_alpha) * state->speed_rad_s +
			config->speed_filter_alpha * raw_speed;
	}

	angle_count = state->unwrapped_count % config->counts_per_revolution;
	if (angle_count < 0) {
		angle_count += config->counts_per_revolution;
	}

	mechanical_angle = ((float)angle_count * FOC_POSITION_TWO_PI) /
		(float)config->counts_per_revolution;
	/* 先在整数域取电周期余数，避免高极对数放大浮点角度误差。 */
	electrical_angle =
		(float)((angle_count * config->pole_pairs) % config->counts_per_revolution) /
		(float)config->counts_per_revolution * FOC_POSITION_TWO_PI +
		config->electrical_offset_rad;

	*readback = (struct foc_position_readback){
		.delta_count = delta,
		.unwrapped_count = state->unwrapped_count,
		.mechanical_angle_rad = wrap_angle(mechanical_angle),
		.electrical_angle_rad = wrap_angle(electrical_angle),
		.speed_rad_s = state->speed_rad_s,
	};
	*destination = next;

	return 0;
}
