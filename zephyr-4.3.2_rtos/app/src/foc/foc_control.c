/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "foc_control.h"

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

static bool pi_config_valid(const struct foc_pi_config *config)
{
	return config != NULL && isfinite(config->kp) && isfinite(config->ki) &&
		isfinite(config->output_min) && isfinite(config->output_max) &&
		config->kp >= 0.0f && config->ki >= 0.0f &&
		config->output_min < config->output_max;
}

void foc_clarke(float ia_a, float ib_a, float ic_a,
		struct foc_alpha_beta *alpha_beta)
{
	if (alpha_beta == NULL) {
		return;
	}

	/* 三相等幅 Clarke：去除零序分量；两电阻重构时与原公式等价。 */
	alpha_beta->alpha = (2.0f / 3.0f) * ia_a - ib_a / 3.0f - ic_a / 3.0f;
	alpha_beta->beta = ib_a * FOC_INV_SQRT3 - ic_a * FOC_INV_SQRT3;
}

void foc_park(const struct foc_alpha_beta *alpha_beta, float electrical_angle_rad,
	      struct foc_dq *dq)
{
	float sine;
	float cosine;

	if (alpha_beta == NULL || dq == NULL) {
		return;
	}

	sine = sinf(electrical_angle_rad);
	cosine = cosf(electrical_angle_rad);
	dq->d = alpha_beta->alpha * cosine + alpha_beta->beta * sine;
	dq->q = -alpha_beta->alpha * sine + alpha_beta->beta * cosine;
}

void foc_inverse_park(const struct foc_dq *dq, float electrical_angle_rad,
		     struct foc_alpha_beta *alpha_beta)
{
	float sine;
	float cosine;

	if (dq == NULL || alpha_beta == NULL) {
		return;
	}

	sine = sinf(electrical_angle_rad);
	cosine = cosf(electrical_angle_rad);
	alpha_beta->alpha = dq->d * cosine - dq->q * sine;
	alpha_beta->beta = dq->d * sine + dq->q * cosine;
}

int foc_pi_init(struct foc_pi *pi, const struct foc_pi_config *config)
{
	if (pi == NULL || !pi_config_valid(config)) {
		return -EINVAL;
	}

	*pi = (struct foc_pi){
		.config = *config,
	};
	return 0;
}

void foc_pi_reset(struct foc_pi *pi)
{
	if (pi != NULL) {
		pi->integrator = 0.0f;
	}
}

void foc_pi_set_output_limits(struct foc_pi *pi, float output_min,
			      float output_max)
{
	if (pi == NULL || !isfinite(output_min) || !isfinite(output_max) ||
	    output_min >= output_max) {
		return;
	}

	pi->config.output_min = output_min;
	pi->config.output_max = output_max;
	pi->integrator = clamp_float(pi->integrator, output_min, output_max);
}

float foc_pi_update(struct foc_pi *pi, float reference, float feedback,
			   float dt_s)
{
	float error;
	float proportional;
	float candidate;
	float integrated;
	float output;

	if (pi == NULL || !pi_config_valid(&pi->config) || !isfinite(reference) ||
	    !isfinite(feedback) || !isfinite(dt_s) || dt_s <= 0.0f ||
	    !isfinite(pi->integrator)) {
		foc_pi_reset(pi);
		return NAN;
	}

	error = reference - feedback;
	proportional = pi->config.kp * error;
	candidate = proportional + pi->integrator;
	if (!isfinite(error) || !isfinite(proportional) || !isfinite(candidate)) {
		foc_pi_reset(pi);
		return NAN;
	}
	output = clamp_float(candidate, pi->config.output_min,
			    pi->config.output_max);

	/* Conditional integration prevents further windup while saturated. */
	integrated = pi->integrator + pi->config.ki * error * dt_s;
	if (!isfinite(integrated)) {
		foc_pi_reset(pi);
		return NAN;
	}
	if (!((candidate >= pi->config.output_max && error > 0.0f) ||
	      (candidate <= pi->config.output_min && error < 0.0f))) {
		pi->integrator = clamp_float(integrated, pi->config.output_min,
					     pi->config.output_max);
	}

	return output;
}

int foc_svpwm(const struct foc_alpha_beta *voltage_alpha_beta,
	      float bus_voltage_v, struct foc_duty_cycle *duty)
{
	float phase_a;
	float phase_b;
	float phase_c;
	float maximum;
	float minimum;
	float common_mode;
	float max_phase_voltage;
	float magnitude;
	float scale = 1.0f;

	if (duty != NULL) {
		*duty = (struct foc_duty_cycle){0};
	}
	if (voltage_alpha_beta == NULL || duty == NULL || !isfinite(bus_voltage_v) ||
	    bus_voltage_v <= 0.0f || !isfinite(voltage_alpha_beta->alpha) ||
	    !isfinite(voltage_alpha_beta->beta)) {
		return -EINVAL;
	}

	/* SVPWM linear modulation limit: |Vab| <= Vbus / sqrt(3). */
	max_phase_voltage = bus_voltage_v * FOC_INV_SQRT3;
	magnitude = hypotf(voltage_alpha_beta->alpha, voltage_alpha_beta->beta);
	if (!isfinite(magnitude) || max_phase_voltage <= 0.0f) {
		return -ERANGE;
	}
	if (magnitude > max_phase_voltage && magnitude > 0.0f) {
		scale = max_phase_voltage / magnitude;
		duty->saturated = true;
	} else {
		duty->saturated = false;
	}

	phase_a = voltage_alpha_beta->alpha * scale;
	/* 先缩放再相加，避免有限的大输入在中间步骤溢出。 */
	phase_b = -0.5f * phase_a +
		0.5f * FOC_SQRT3 * (voltage_alpha_beta->beta * scale);
	phase_c = -0.5f * phase_a -
		0.5f * FOC_SQRT3 * (voltage_alpha_beta->beta * scale);

	maximum = fmaxf(phase_a, fmaxf(phase_b, phase_c));
	minimum = fminf(phase_a, fminf(phase_b, phase_c));
	common_mode = 0.5f * (maximum + minimum);

	duty->a = clamp_float(0.5f + (phase_a - common_mode) / bus_voltage_v,
			     0.0f, 1.0f);
	duty->b = clamp_float(0.5f + (phase_b - common_mode) / bus_voltage_v,
			     0.0f, 1.0f);
	duty->c = clamp_float(0.5f + (phase_c - common_mode) / bus_voltage_v,
			     0.0f, 1.0f);

	return 0;
}

int foc_current_controller_init(struct foc_current_controller *controller,
				const struct foc_current_controller_config *config)
{
	struct foc_current_controller initialized;
	int ret;

	if (controller == NULL || config == NULL || !isfinite(config->dt_s) ||
	    config->dt_s <= 0.0f || !pi_config_valid(&config->id_pi) ||
	    !pi_config_valid(&config->iq_pi) || config->id_pi.output_min > 0.0f ||
	    config->id_pi.output_max < 0.0f || config->iq_pi.output_min > 0.0f ||
	    config->iq_pi.output_max < 0.0f) {
		return -EINVAL;
	}

	ret = foc_pi_init(&initialized.id_pi, &config->id_pi);
	if (ret != 0) {
		return ret;
	}
	ret = foc_pi_init(&initialized.iq_pi, &config->iq_pi);
	if (ret != 0) {
		return ret;
	}
	initialized.dt_s = config->dt_s;
	*controller = initialized;
	return 0;
}

void foc_current_controller_reset(struct foc_current_controller *controller)
{
	if (controller == NULL) {
		return;
	}

	foc_pi_reset(&controller->id_pi);
	foc_pi_reset(&controller->iq_pi);
}

int foc_current_controller_update(
	struct foc_current_controller *controller,
	float ia_a, float ib_a, float ic_a,
	float electrical_angle_rad, float id_reference_a, float iq_reference_a,
	float bus_voltage_v, struct foc_current_control_output *output)
{
	struct foc_alpha_beta current_alpha_beta;
	struct foc_dq voltage_dq;
	struct foc_dq requested;
	struct foc_current_controller next;
	struct foc_current_control_output result = {0};
	float previous_d_integrator;
	float previous_q_integrator;
	float voltage_limit;
	float voltage_magnitude;
	float scale;
	int ret;

	if (output != NULL) {
		*output = (struct foc_current_control_output){0};
	}
	if (controller == NULL || output == NULL || !isfinite(bus_voltage_v) ||
	    bus_voltage_v <= 0.0f || !isfinite(ia_a) || !isfinite(ib_a) ||
	    !isfinite(ic_a) || !isfinite(electrical_angle_rad) ||
	    !isfinite(id_reference_a) || !isfinite(iq_reference_a) ||
	    !isfinite(controller->dt_s) || controller->dt_s <= 0.0f ||
	    !pi_config_valid(&controller->id_pi.config) ||
	    !pi_config_valid(&controller->iq_pi.config) ||
	    controller->id_pi.config.output_min > 0.0f ||
	    controller->id_pi.config.output_max < 0.0f ||
	    controller->iq_pi.config.output_min > 0.0f ||
	    controller->iq_pi.config.output_max < 0.0f) {
		foc_current_controller_reset(controller);
		return -EINVAL;
	}
	next = *controller;

	foc_clarke(ia_a, ib_a, ic_a, &current_alpha_beta);
	foc_park(&current_alpha_beta, electrical_angle_rad,
		 &result.measured_current);

	voltage_limit = bus_voltage_v * FOC_INV_SQRT3;
	if (voltage_limit <= 0.0f) {
		goto range_error;
	}
	/* 母线能力与用户配置取交集；禁止永久覆盖用户的电压限值。 */
	foc_pi_set_output_limits(&next.id_pi,
		fmaxf(next.id_pi.config.output_min, -voltage_limit),
		fminf(next.id_pi.config.output_max, voltage_limit));
	foc_pi_set_output_limits(&next.iq_pi,
		fmaxf(next.iq_pi.config.output_min, -voltage_limit),
		fminf(next.iq_pi.config.output_max, voltage_limit));
	previous_d_integrator = next.id_pi.integrator;
	previous_q_integrator = next.iq_pi.integrator;

	voltage_dq.d = foc_pi_update(&next.id_pi, id_reference_a,
				     result.measured_current.d, next.dt_s);
	voltage_dq.q = foc_pi_update(&next.iq_pi, iq_reference_a,
				     result.measured_current.q, next.dt_s);
	if (!isfinite(voltage_dq.d) || !isfinite(voltage_dq.q)) {
		goto range_error;
	}
	requested = voltage_dq;
	voltage_magnitude = hypotf(voltage_dq.d, voltage_dq.q);
	if (!isfinite(voltage_magnitude)) {
		goto range_error;
	}
	if (voltage_magnitude > voltage_limit && voltage_magnitude > 0.0f) {
		scale = voltage_limit / voltage_magnitude;
		voltage_dq.d *= scale;
		voltage_dq.q *= scale;
		result.voltage_saturated = true;
		/* 合成矢量饱和时，阻止各轴沿饱和方向继续累积积分。 */
		if ((requested.d > voltage_dq.d && id_reference_a > result.measured_current.d) ||
		    (requested.d < voltage_dq.d && id_reference_a < result.measured_current.d)) {
			next.id_pi.integrator = previous_d_integrator;
		}
		if ((requested.q > voltage_dq.q && iq_reference_a > result.measured_current.q) ||
		    (requested.q < voltage_dq.q && iq_reference_a < result.measured_current.q)) {
			next.iq_pi.integrator = previous_q_integrator;
		}
	}

	result.voltage_saturated |=
		requested.d <= next.id_pi.config.output_min ||
		requested.d >= next.id_pi.config.output_max ||
		requested.q <= next.iq_pi.config.output_min ||
		requested.q >= next.iq_pi.config.output_max;
	result.voltage_dq = voltage_dq;
	foc_inverse_park(&voltage_dq, electrical_angle_rad,
			 &result.voltage_alpha_beta);
	ret = foc_svpwm(&result.voltage_alpha_beta, bus_voltage_v, &result.duty);
	if (ret != 0) {
		goto range_error;
	}
	/* 所有计算成功后再提交状态，异常拍不会污染后续积分。 */
	controller->id_pi.integrator = next.id_pi.integrator;
	controller->iq_pi.integrator = next.iq_pi.integrator;
	*output = result;
	return 0;

range_error:
	foc_current_controller_reset(controller);
	return -ERANGE;
}
