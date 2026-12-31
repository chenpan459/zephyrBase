/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ecat_foc_bridge.h"
#include "ecat_output_guard.h"

#include <errno.h>
#include <math.h>
#include <stddef.h>

static float clamp_float(float value, float minimum, float maximum)
{
	if (value < minimum) {
		return minimum;
	}
	if (value > maximum) {
		return maximum;
	}
	return value;
}

int ecat_foc_bridge_init(struct ecat_foc_bridge *bridge,
			 const struct ecat_foc_bridge_config *config)
{
	int ret;

	if (bridge == NULL || config == NULL || config->dt_s <= 0.0f ||
	    config->torque_unit_to_iq_a <= 0.0f ||
	    config->velocity_unit_to_rad_s <= 0.0f ||
	    config->position_unit_to_rad <= 0.0f ||
	    config->max_speed_rad_s <= 0.0f || config->max_iq_a <= 0.0f ||
	    config->position_kp < 0.0f || config->profile_acceleration_rad_s2 <= 0 ||
	    config->quick_stop_deceleration_rad_s2 <= 0 || config->torque_slope_a_s <= 0 ||
	    config->stopped_speed_rad_s <= 0) {
		return -EINVAL;
	}
	const float values[] = {config->dt_s, config->torque_unit_to_iq_a,
		config->velocity_unit_to_rad_s, config->position_unit_to_rad,
		config->position_kp, config->max_speed_rad_s, config->max_iq_a,
		config->profile_acceleration_rad_s2, config->quick_stop_deceleration_rad_s2,
		config->torque_slope_a_s, config->stopped_speed_rad_s,
		config->speed_pi.kp, config->speed_pi.ki};

	for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
		if (!isfinite(values[i])) {
			return -EINVAL;
		}
	}
	if (!isfinite(config->position_unit_to_rad * INT32_MAX) ||
	    !isfinite(config->velocity_unit_to_rad_s * INT32_MAX) ||
	    !isfinite(config->torque_unit_to_iq_a * INT16_MAX)) {
		return -ERANGE;
	}

	*bridge = (struct ecat_foc_bridge){
		.config = *config,
	};

	ret = foc_pi_init(&bridge->speed_pi, &config->speed_pi);
	if (ret != 0) {
		return ret;
	}
	foc_pi_set_output_limits(&bridge->speed_pi, -config->max_iq_a,
				 config->max_iq_a);
	return 0;
}

void ecat_foc_bridge_reset(struct ecat_foc_bridge *bridge)
{
	if (bridge != NULL) {
		foc_pi_reset(&bridge->speed_pi);
		bridge->initialized = false;
		bridge->pp_active = false;
		bridge->pp_pending = false;
		bridge->pp_acknowledged = false;
	}
}

int ecat_foc_bridge_configure_drive(struct ecat_drive *d,
				    const struct ecat_foc_bridge_config *c)
{
	struct ecat_foc_bridge check;

	if (d == NULL || ecat_foc_bridge_init(&check, c) != 0) {
		return -EINVAL;
	}
	double values[] = {(double)c->max_speed_rad_s / (double)c->velocity_unit_to_rad_s,
		(double)c->profile_acceleration_rad_s2 / (double)c->velocity_unit_to_rad_s,
		(double)c->quick_stop_deceleration_rad_s2 / (double)c->velocity_unit_to_rad_s,
		(double)c->torque_slope_a_s / (double)c->torque_unit_to_iq_a,
		(double)c->max_iq_a / (double)c->torque_unit_to_iq_a};

	for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
		if (!isfinite(values[i]) || values[i] < 1 || values[i] > UINT32_MAX) {
			return -ERANGE;
		}
	}
	if (values[4] > UINT16_MAX) {
		return -ERANGE;
	}
	d->profile_velocity = (uint32_t)values[0];
	d->profile_acceleration = (uint32_t)values[1];
	d->profile_deceleration = (uint32_t)values[1];
	d->quick_stop_deceleration = (uint32_t)values[2];
	d->torque_slope = (uint32_t)values[3];
	d->rxpdo.max_torque = (uint16_t)values[4];
	return 0;
}

static float slew(float current, float target, float delta)
{
	return current + clamp_float(target - current, -delta, delta);
}

int ecat_foc_bridge_update(struct ecat_foc_bridge *bridge,
			   struct ecat_drive *drive,
			   int32_t actual_position,
			   int32_t actual_velocity,
			   struct ecat_motor_command *command)
{
	const struct ecat_foc_bridge_config *config;
	float actual_position_rad;
	float actual_velocity_rad_s;
	float target_position_rad;
	float target_velocity_rad_s;
	float position_error_rad;
	float iq_reference;
	float torque_limit_iq;

	if (bridge == NULL || drive == NULL || command == NULL) {
		return -EINVAL;
	}

	config = &bridge->config;
	*command = (struct ecat_motor_command){
		.mode = drive->mode_display,
		.supported = false,
	};

	if (drive->cia402.state != ECAT_CIA402_OPERATION_ENABLED &&
	    drive->cia402.state != ECAT_CIA402_QUICK_STOP_ACTIVE) {
		ecat_foc_bridge_reset(bridge);
		drive->motion_status = 0;
		return 0;
	}

	command->power_stage_enabled = true;
	actual_position_rad = (float)actual_position * config->position_unit_to_rad;
	actual_velocity_rad_s =
		(float)actual_velocity * config->velocity_unit_to_rad_s;
	if (!isfinite(actual_position_rad) || !isfinite(actual_velocity_rad_s)) {
		return -ERANGE;
	}
	uint16_t control = drive->rxpdo.control_word;
	bool halt = (control & 0x0100U) != 0;
	float dt = config->dt_s;
	float acceleration = drive->profile_acceleration * config->velocity_unit_to_rad_s;
	float deceleration = drive->profile_deceleration * config->velocity_unit_to_rad_s;
	float stop_deceleration = drive->quick_stop_deceleration * config->velocity_unit_to_rad_s;
	float torque_slope = drive->torque_slope * config->torque_unit_to_iq_a;
	float profile_speed = clamp_float(drive->profile_velocity * config->velocity_unit_to_rad_s,
					 0, config->max_speed_rad_s);

	if (!isfinite(dt) || dt <= 0 || !isfinite(acceleration) || acceleration <= 0 ||
	    !isfinite(deceleration) || deceleration <= 0 ||
	    !isfinite(stop_deceleration) || stop_deceleration <= 0 ||
	    !isfinite(torque_slope) || torque_slope <= 0) {
		return -EINVAL;
	}
	if (!bridge->initialized || bridge->previous_mode != drive->mode_display ||
	    bridge->previous_state != drive->cia402.state) {
		foc_pi_reset(&bridge->speed_pi);
		bridge->ramp_velocity = actual_velocity_rad_s;
		bridge->ramp_torque = drive->actuals.torque * config->torque_unit_to_iq_a;
		bridge->demand_position = actual_position_rad;
		bridge->target_position = actual_position_rad;
		bridge->previous_control = 0;
		bridge->settled_s = 0;
		bridge->following_error_s = 0;
		bridge->pp_active = bridge->pp_pending = bridge->pp_acknowledged = false;
		bridge->initialized = true;
	}
	bridge->previous_mode = drive->mode_display;
	bridge->previous_state = drive->cia402.state;
	drive->motion_status = 0;

	if (drive->cia402.state == ECAT_CIA402_QUICK_STOP_ACTIVE) {
		/* 按 0x6085 限定减速度，实际速度达到停机窗口后通知 CiA402。 */
		bridge->ramp_velocity = slew(bridge->ramp_velocity, 0, stop_deceleration * dt);
		command->velocity_reference_rad_s = bridge->ramp_velocity;
		iq_reference = foc_pi_update(&bridge->speed_pi, bridge->ramp_velocity,
					     actual_velocity_rad_s, config->dt_s);
		drive->cia402.quick_stop_completed = bridge->ramp_velocity == 0 &&
			fabsf(actual_velocity_rad_s) <= config->stopped_speed_rad_s;
		command->supported = true;
		command->id_reference_a = 0.0f;
		float limit = fminf(config->max_iq_a,
			drive->rxpdo.max_torque * config->torque_unit_to_iq_a);

		command->iq_reference_a = clamp_float(iq_reference, -limit, limit);
		return 0;
	}

	if (!drive->mode_valid) {
		return -ENOTSUP;
	}
	switch (drive->mode_display) {
	case ECAT_MODE_PROFILE_TORQUE:
	case ECAT_MODE_CST:
		/* 将目标转矩按换算系数转换为 q 轴电流目标。 */
		iq_reference = (float)drive->rxpdo.target_torque *
			config->torque_unit_to_iq_a;
		torque_limit_iq = fminf(config->max_iq_a,
			drive->rxpdo.max_torque * config->torque_unit_to_iq_a);
		float requested_iq = iq_reference;

		iq_reference = clamp_float(iq_reference, -torque_limit_iq, torque_limit_iq);
		if (iq_reference != requested_iq) {
			drive->motion_status |= 0x0800U;
		}
		if (drive->mode_display == ECAT_MODE_PROFILE_TORQUE) {
			bridge->ramp_torque = slew(bridge->ramp_torque, halt ? 0 : iq_reference,
						  torque_slope * dt);
			iq_reference = bridge->ramp_torque;
		}
		command->supported = true;
		break;

	case ECAT_MODE_PROFILE_VELOCITY:
	case ECAT_MODE_CSV:
		target_velocity_rad_s =
			(float)drive->rxpdo.target_velocity *
			config->velocity_unit_to_rad_s;
		if (drive->mode_display == ECAT_MODE_PROFILE_VELOCITY) {
			target_velocity_rad_s = halt ? 0 : clamp_float(target_velocity_rad_s,
							     -profile_speed, profile_speed);
			float rate = fabsf(target_velocity_rad_s) < fabsf(bridge->ramp_velocity) ?
				deceleration : acceleration;

			bridge->ramp_velocity = slew(bridge->ramp_velocity, target_velocity_rad_s,
						    rate * dt);
			target_velocity_rad_s = bridge->ramp_velocity;
		}
		command->velocity_reference_rad_s = clamp_float(
			target_velocity_rad_s, -config->max_speed_rad_s,
			config->max_speed_rad_s);
		iq_reference = foc_pi_update(&bridge->speed_pi,
			command->velocity_reference_rad_s,
			actual_velocity_rad_s, config->dt_s);
		command->supported = true;
		break;

	case ECAT_MODE_PROFILE_POSITION:
	case ECAT_MODE_CSP:
		target_position_rad =
			(float)drive->rxpdo.target_position *
			config->position_unit_to_rad;
		if (!isfinite(target_position_rad)) {
			return -ERANGE;
		}
		if (drive->mode_display == ECAT_MODE_PROFILE_POSITION) {
			bool rising = (control & 0x0010U) != 0 &&
				(bridge->previous_control & 0x0010U) == 0;

			if ((control & 0x0010U) == 0) {
				bridge->pp_acknowledged = false;
			} else if (rising) {
				if ((control & 0x0040U) != 0) {
					target_position_rad += bridge->pp_active ?
						bridge->target_position : actual_position_rad;
					if (!isfinite(target_position_rad)) {
						return -ERANGE;
					}
				}
				if (bridge->pp_active && (control & 0x0020U) == 0) {
					/* 单个排队目标；满时不确认，主站需重新握手。 */
					if (!bridge->pp_pending) {
						bridge->pending_position = target_position_rad;
						bridge->pp_pending = true;
						bridge->pp_acknowledged = true;
					}
				} else {
					bridge->target_position = target_position_rad;
					bridge->pp_active = true;
					bridge->pp_pending = false;
					bridge->settled_s = 0;
					bridge->pp_acknowledged = true;
				}
			}
			float error = bridge->target_position - bridge->demand_position;
			float desired = halt ? 0 : copysignf(fminf(profile_speed,
				sqrtf(deceleration * deceleration * dt * dt +
				      2 * deceleration * fabsf(error)) - deceleration * dt), error);
			float rate = fabsf(desired) < fabsf(bridge->ramp_velocity) ?
				deceleration : acceleration;
			float previous_velocity = bridge->ramp_velocity;

			bridge->ramp_velocity = slew(bridge->ramp_velocity, desired, rate * dt);
			float travel = bridge->ramp_velocity * dt;

			if (!halt && fabsf(travel) >= fabsf(error) && travel * error >= 0 &&
			    fabsf(previous_velocity) <= deceleration * dt) {
				bridge->demand_position = bridge->target_position;
				bridge->ramp_velocity = 0;
			} else {
				bridge->demand_position += travel;
			}
			float window = drive->position_window * config->position_unit_to_rad;
			bool reached = !halt && bridge->ramp_velocity == 0 &&
				fabsf(bridge->target_position - actual_position_rad) <= window;

			bridge->settled_s = reached ? bridge->settled_s + dt : 0;
			if (reached && bridge->settled_s * 1000 >= drive->position_window_time_ms) {
				drive->motion_status |= 0x0400U;
				bridge->pp_active = false;
				if (bridge->pp_pending) {
					bridge->target_position = bridge->pending_position;
					bridge->pp_pending = false;
					bridge->pp_active = true;
					bridge->settled_s = 0;
					drive->motion_status &= (uint16_t)~0x0400U;
				}
			}
			if (bridge->pp_acknowledged) {
				drive->motion_status |= 0x1000U;
			}
			if (halt && bridge->ramp_velocity == 0 &&
			    fabsf(actual_velocity_rad_s) <= config->stopped_speed_rad_s) {
				drive->motion_status |= 0x0400U;
			}
			target_position_rad = bridge->demand_position;
		}
		command->position_reference_rad = target_position_rad;
		position_error_rad = target_position_rad - actual_position_rad;
		if (drive->following_error_window != UINT32_MAX) {
			float window = drive->following_error_window * config->position_unit_to_rad;

			bridge->following_error_s = fabsf(position_error_rad) > window ?
				bridge->following_error_s + dt : 0;
			if (fabsf(position_error_rad) > window &&
			    bridge->following_error_s * 1000 >= drive->following_error_time_ms) {
				drive->motion_status |= 0x2000U;
				ecat_cia402_force_fault(&drive->cia402, ECAT_ERROR_FOLLOWING);
				command->power_stage_enabled = false;
				return -ERANGE;
			}
		}
		target_velocity_rad_s = clamp_float(
			position_error_rad * config->position_kp +
			(drive->mode_display == ECAT_MODE_PROFILE_POSITION ? bridge->ramp_velocity : 0),
			-config->max_speed_rad_s, config->max_speed_rad_s);
		command->velocity_reference_rad_s = target_velocity_rad_s;
		iq_reference = foc_pi_update(&bridge->speed_pi,
			target_velocity_rad_s, actual_velocity_rad_s, config->dt_s);
		command->supported = true;
		break;

	default:
		ecat_foc_bridge_reset(bridge);
		return -ENOTSUP;
	}
	bridge->previous_control = control;
	if (drive->mode_display == ECAT_MODE_CSP || drive->mode_display == ECAT_MODE_CSV ||
	    drive->mode_display == ECAT_MODE_CST) {
		drive->motion_status |= 0x1000U;
	}

	if (!isfinite(iq_reference)) {
		ecat_foc_bridge_reset(bridge);
		*command = (struct ecat_motor_command){0};
		return -ERANGE;
	}
	command->id_reference_a = 0.0f;
	float limit = fminf(config->max_iq_a,
		drive->rxpdo.max_torque * config->torque_unit_to_iq_a);

	command->iq_reference_a = clamp_float(iq_reference, -limit, limit);
	if (command->iq_reference_a != iq_reference) {
		drive->motion_status |= 0x0800U;
	}
	return 0;
}
