/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * 将 CiA402 过程数据转换为 FOC 控制参考值。
 */

#ifndef APP_ETHERCAT_FOC_BRIDGE_H_
#define APP_ETHERCAT_FOC_BRIDGE_H_

#include <stdbool.h>
#include <stdint.h>

#include "ecat_drive.h"
#include "../foc/foc_control.h"

/* 本转换模块使用的 CiA402 运行模式。 */

struct ecat_foc_bridge_config {
	float dt_s;
	/* 将 CiA402 目标转矩单位换算为 Iq 电流（安培）的系数。 */
	float torque_unit_to_iq_a;
	/* 将目标速度单位换算为弧度每秒的系数。 */
	float velocity_unit_to_rad_s;
	/* 将位置计数换算为机械角度（弧度）的系数。 */
	float position_unit_to_rad;
	float position_kp;
	float max_speed_rad_s;
	float max_iq_a;
	/* 由板级配置提供，单位分别为 rad/s²、A/s、rad/s。 */
	float profile_acceleration_rad_s2;
	float quick_stop_deceleration_rad_s2;
	float torque_slope_a_s;
	float stopped_speed_rad_s;
	struct foc_pi_config speed_pi;
};

struct ecat_foc_bridge {
	struct ecat_foc_bridge_config config;
	struct foc_pi speed_pi;
	float ramp_velocity, ramp_torque, demand_position, target_position;
	float pending_position, settled_s, following_error_s;
	uint16_t previous_control;
	int8_t previous_mode;
	enum ecat_cia402_state previous_state;
	bool initialized, pp_active, pp_pending, pp_acknowledged;
};

struct ecat_foc_command {
	int8_t mode;
	float id_reference_a;
	float iq_reference_a;
	float velocity_reference_rad_s;
	float position_reference_rad;
	bool power_stage_enabled;
	bool supported;
};

int ecat_foc_bridge_init(struct ecat_foc_bridge *bridge,
			 const struct ecat_foc_bridge_config *config);
void ecat_foc_bridge_reset(struct ecat_foc_bridge *bridge);
int ecat_foc_bridge_configure_drive(struct ecat_drive *drive,
				    const struct ecat_foc_bridge_config *config);

/* 根据当前 EtherCAT 命令和实际反馈计算 FOC 控制目标。 */
int ecat_foc_bridge_update(struct ecat_foc_bridge *bridge,
			   struct ecat_drive *drive,
			   int32_t actual_position,
			   int32_t actual_velocity,
			   struct ecat_foc_command *command);

#endif /* APP_ETHERCAT_FOC_BRIDGE_H_ */
