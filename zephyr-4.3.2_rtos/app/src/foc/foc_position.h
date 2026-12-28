/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * FOC 位置传感器回读与速度估算。
 */

#ifndef APP_FOC_POSITION_H_
#define APP_FOC_POSITION_H_

#include <stdbool.h>
#include <stdint.h>

#define FOC_POSITION_TWO_PI 6.28318530717958647692f

struct foc_position_config {
	/* 编码器每机械圈四倍频后的总计数。 */
	int32_t counts_per_revolution;
	uint16_t pole_pairs;
	float electrical_offset_rad;
	int8_t direction;
	/* 1.0 表示不进行速度滤波。 */
	float speed_filter_alpha;
};

struct foc_position_state {
	struct foc_position_config config;
	int32_t previous_count;
	int64_t unwrapped_count;
	float speed_rad_s;
	bool initialized;
};

struct foc_position_readback {
	int32_t delta_count;
	int64_t unwrapped_count;
	float mechanical_angle_rad;
	float electrical_angle_rad;
	float speed_rad_s;
};

int foc_position_init(struct foc_position_state *state,
			      const struct foc_position_config *config);

/* 必须先 init；raw_count 必须在 [0, CPR)，硬件计数器须由板级预处理。
 * 相邻采样转动必须严格小于半机械圈；超过半圈无法从单圈计数中识别，
 * 恰好半圈返回 -ERANGE。失败不更新 state/readback，调用者须停用本拍反馈。
 * 首拍仅建立起点、速度为零，不表示多圈绝对位置；同一实例须串行访问。
 */
int foc_position_update(struct foc_position_state *state, int32_t raw_count,
			uint32_t dt_us,
			struct foc_position_readback *readback);

#endif /* APP_FOC_POSITION_H_ */
