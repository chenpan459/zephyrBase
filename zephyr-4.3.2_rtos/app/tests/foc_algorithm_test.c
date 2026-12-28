/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "foc_adc.h"
#include "foc_control.h"
#include "foc_position.h"

static void near(float actual, float expected, float tolerance)
{
	assert(isfinite(actual) && fabsf(actual - expected) <= tolerance);
}

static void adc_test(void)
{
	struct foc_adc_calibration cal;
	struct foc_adc_raw raw = {.ia = 2048, .ib = 2048, .ic = 2048, .ic_valid = true};
	struct foc_adc_config config = {.current_a_per_count = 0.01f,
		.bus_v_per_count = 0.01f, .max_abs_current_a = 2.0f,
		.min_bus_voltage_v = 10.0f, .max_bus_voltage_v = 60.0f};
	struct foc_adc_sample sample;

	assert(foc_adc_calibration_start(&cal, 0, true) == -EINVAL);
	assert(foc_adc_calibration_start(&cal, 4, true) == 0);
	assert(foc_adc_convert(&config, &cal, &raw, &sample) == -EAGAIN);
	assert(sample.faults == FOC_ADC_FAULT_INVALID);
	for (int i = 0; i < 4; i++) {
		assert(foc_adc_calibration_push(&cal, &raw) == (i == 3 ? 1 : 0));
	}
	assert(foc_adc_calibration_push(&cal, &raw) == 1 && cal.samples == 4);
	assert(foc_adc_calibration_ready(&cal));
	raw.ia += 100;
	raw.ib -= 50;
	raw.ic -= 50;
	raw.vbus = 2400;
	assert(foc_adc_convert(&config, &cal, &raw, &sample) == 0);
	near(sample.ia_a, 1, 1e-6f);
	near(sample.ib_a, -0.5f, 1e-6f);
	near(sample.ic_a, -0.5f, 1e-6f);
	near(sample.bus_voltage_v, 24, 1e-6f);
	assert(sample.faults == 0);
	raw.ic_valid = false;
	assert(foc_adc_convert(&config, &cal, &raw, &sample) == -EINVAL);
	cal.ic_valid = false;
	raw.ia = 2348;
	raw.ib = 2048;
	raw.vbus = 500;
	assert(foc_adc_convert(&config, &cal, &raw, &sample) == 0);
	near(sample.ic_a, -3, 1e-6f);
	assert(sample.faults == (FOC_ADC_FAULT_OVERCURRENT | FOC_ADC_FAULT_BUS_UNDERVOLTAGE));

	/* 两个 int32 边界相减，验证转换前已扩展，UBSan 不应报告溢出。 */
	cal.offset_ia = INT32_MIN;
	raw.ia = INT32_MAX;
	config.current_a_per_count = 1;
	config.bus_v_per_count = 1;
	config.vbus_offset_count = INT32_MIN;
	raw.vbus = INT32_MAX;
	assert(foc_adc_convert(&config, &cal, &raw, &sample) == 0);
	near(sample.ia_a, 4294967296.0f, 1);
	near(sample.bus_voltage_v, 4294967296.0f, 1);
	config.current_a_per_count = FLT_MAX;
	assert(foc_adc_convert(&config, &cal, &raw, &sample) == -ERANGE);
	assert(sample.faults == FOC_ADC_FAULT_INVALID);
	config.current_a_per_count = NAN;
	assert(foc_adc_convert(&config, &cal, &raw, &sample) == -EINVAL);
	config.current_a_per_count = 1;
	config.min_bus_voltage_v = 60;
	assert(foc_adc_convert(&config, &cal, &raw, &sample) == -EINVAL);

	struct foc_adc_filter filter;
	assert(foc_adc_filter_init(&filter, NAN) == -EINVAL);
	assert(foc_adc_filter_init(&filter, 0.25f) == 0);
	sample = (struct foc_adc_sample){.ia_a = 0, .bus_voltage_v = 24};
	foc_adc_filter_apply(&filter, &sample);
	sample.ia_a = 4;
	sample.faults = FOC_ADC_FAULT_OVERCURRENT;
	foc_adc_filter_apply(&filter, &sample);
	near(sample.ia_a, 1, 1e-6f);
	assert(sample.faults == FOC_ADC_FAULT_OVERCURRENT);
	sample.ia_a = NAN;
	foc_adc_filter_apply(&filter, &sample);
	assert((sample.faults & FOC_ADC_FAULT_INVALID) && !filter.initialized);
	sample = (struct foc_adc_sample){.ia_a = 2};
	foc_adc_filter_apply(&filter, &sample);
	near(sample.ia_a, 2, 1e-6f);
}

static void position_test(void)
{
	struct foc_position_config config = {.counts_per_revolution = 4096,
		.pole_pairs = 7, .direction = 1, .speed_filter_alpha = 1};
	struct foc_position_state state = {0};
	struct foc_position_readback result;

	assert(foc_position_update(&state, 0, 50, &result) == -EINVAL);
	config.electrical_offset_rad = INFINITY;
	assert(foc_position_init(&state, &config) == -EINVAL);
	config.electrical_offset_rad = FLT_MAX;
	assert(foc_position_init(&state, &config) == 0);
	assert(foc_position_update(&state, 4090, 1000, &result) == 0);
	assert(foc_position_update(&state, 4, 1000, &result) == 0);
	assert(result.delta_count == 10 && result.unwrapped_count == 4100);
	near(result.speed_rad_s, 10.0f * FOC_POSITION_TWO_PI / 4.096f, 1e-4f);
	assert(result.electrical_angle_rad >= 0 && result.electrical_angle_rad < FOC_POSITION_TWO_PI);
	assert(foc_position_update(&state, 4090, 1000, &result) == 0);
	assert(result.delta_count == -10 && result.unwrapped_count == 4090);
	struct foc_position_state saved = state;
	assert(foc_position_update(&state, 2042, 1000, &result) == -ERANGE);
	assert(memcmp(&state, &saved, sizeof(state)) == 0);
	assert(foc_position_update(&state, 4096, 1000, &result) == -EINVAL);
	assert(foc_position_update(&state, -1, 1000, &result) == -EINVAL);
	assert(foc_position_update(&state, 1, 0, &result) == -EINVAL);
	state.unwrapped_count = INT64_MAX;
	assert(foc_position_update(&state, 4091, 1000, &result) == -ERANGE);
	assert(state.unwrapped_count == INT64_MAX);
	config.direction = -1;
	config.electrical_offset_rad = -0.25f;
	assert(foc_position_init(&state, &config) == 0);
	assert(foc_position_update(&state, 0, 1000, &result) == 0);
	assert(foc_position_update(&state, 1, 1000, &result) == 0);
	assert(result.delta_count == -1 && result.unwrapped_count == -1);
	assert(result.mechanical_angle_rad > 6 && result.speed_rad_s < 0);
	state.unwrapped_count = INT64_MIN;
	assert(foc_position_update(&state, 2, 1000, &result) == -ERANGE);
	config.counts_per_revolution = 5;
	assert(foc_position_init(&state, &config) == 0);
	assert(foc_position_update(&state, 4, 1000, &result) == 0);
	assert(foc_position_update(&state, 1, 1000, &result) == 0);
	assert(result.delta_count == -2);
	config.counts_per_revolution = INT32_MAX;
	config.pole_pairs = UINT16_MAX;
	config.direction = 1;
	config.electrical_offset_rad = 0;
	assert(foc_position_init(&state, &config) == 0);
	assert(foc_position_update(&state, INT32_MAX - 1, 1000, &result) == 0);
	near(result.electrical_angle_rad,
		(1.0f - (float)UINT16_MAX / (float)INT32_MAX) * FOC_POSITION_TWO_PI, 1e-6f);
}

static void transform_and_pwm_test(void)
{
	struct foc_alpha_beta ab;
	struct foc_dq dq;
	struct foc_duty_cycle duty;

	foc_clarke(4, 1, 1, &ab);
	near(ab.alpha, 2, 1e-6f);
	near(ab.beta, 0, 1e-6f);
	for (int i = 0; i < 3600; i++) {
		float angle = (float)i * FOC_POSITION_TWO_PI / 3600;
		struct foc_alpha_beta input = {.alpha = 8 * cosf(angle), .beta = 8 * sinf(angle)};
		foc_park(&input, angle, &dq);
		near(dq.d, 8, 3e-6f);
		near(dq.q, 0, 1e-6f);
		foc_inverse_park(&dq, angle, &ab);
		near(ab.alpha, input.alpha, 4e-6f);
		near(ab.beta, input.beta, 4e-6f);
		assert(foc_svpwm(&input, 24, &duty) == 0 && !duty.saturated);
		assert(duty.a >= 0 && duty.a <= 1 && duty.b >= 0 && duty.b <= 1 &&
		       duty.c >= 0 && duty.c <= 1);
		/* 从三相占空比还原电压，验证调制幅值、相序及共模消除。 */
		near((duty.a - 0.5f * (duty.b + duty.c)) * 16, input.alpha, 4e-6f);
		near((duty.b - duty.c) * 24 * FOC_INV_SQRT3, input.beta, 4e-6f);
	}
	ab = (struct foc_alpha_beta){0};
	assert(foc_svpwm(&ab, 24, &duty) == 0);
	near(duty.a, 0.5f, 0);
	near(duty.b, 0.5f, 0);
	near(duty.c, 0.5f, 0);
	ab.alpha = 100;
	assert(foc_svpwm(&ab, 24, &duty) == 0 && duty.saturated);
	ab.alpha = NAN;
	assert(foc_svpwm(&ab, 24, &duty) == -EINVAL && duty.a == 0);
	ab.alpha = FLT_MAX / 2;
	ab.beta = FLT_MAX / 2;
	assert(foc_svpwm(&ab, 24, &duty) == 0 && duty.saturated);
	assert(isfinite(duty.a) && isfinite(duty.b) && isfinite(duty.c));
	assert(foc_svpwm(&ab, INFINITY, &duty) == -EINVAL);
}

static void pi_and_controller_test(void)
{
	struct foc_pi_config pi_config = {.kp = 1, .ki = 10, .output_min = -2, .output_max = 2};
	struct foc_pi pi;
	assert(foc_pi_init(&pi, &pi_config) == 0);
	for (int i = 0; i < 1000; i++) {
		near(foc_pi_update(&pi, 10, 0, 0.001f), 2, 0);
	}
	near(pi.integrator, 0, 0);
	assert(isnan(foc_pi_update(&pi, NAN, 0, 0.001f)) && pi.integrator == 0);
	pi_config.ki = NAN;
	assert(foc_pi_init(&pi, &pi_config) == -EINVAL);
	foc_pi_set_output_limits(&pi, NAN, 2);
	near(pi.config.output_min, -2, 0);
	assert(isnan(foc_pi_update(&pi, FLT_MAX, -FLT_MAX, 0.001f)));

	struct foc_current_controller_config config = {.dt_s = 0.001f,
		.id_pi = {.kp = 0.8f, .ki = 10, .output_min = -50, .output_max = 50},
		.iq_pi = {.kp = 0.8f, .ki = 10, .output_min = -50, .output_max = 50}};
	struct foc_current_controller controller;
	struct foc_current_control_output output;
	assert(foc_current_controller_init(&controller, &config) == 0);
	for (int i = 0; i < 1000; i++) {
		assert(foc_current_controller_update(&controller, 0, 0, 0, 0, 8, 8, 12, &output) == 0);
		assert(output.voltage_saturated);
		assert(hypotf(output.voltage_dq.d, output.voltage_dq.q) <= 12 * FOC_INV_SQRT3 + 1e-6f);
	}
	/* 单轴均未到限值，但矢量已饱和：两轴积分都不应继续增加。 */
	near(controller.id_pi.integrator, 0, 0);
	near(controller.iq_pi.integrator, 0, 0);
	near(controller.id_pi.config.output_max, 50, 0);
	assert(foc_current_controller_update(&controller, 0, 0, 0, 0, 8, 8, 24, &output) == 0);
	assert(controller.id_pi.integrator > 0 && !output.voltage_saturated);

	config.id_pi.output_min = -1;
	config.id_pi.output_max = 1;
	config.iq_pi.output_min = -2;
	config.iq_pi.output_max = 2;
	assert(foc_current_controller_init(&controller, &config) == 0);
	assert(foc_current_controller_update(&controller, 0, 0, 0, 0, 100, 100, 24, &output) == 0);
	near(output.voltage_dq.d, 1, 0);
	near(output.voltage_dq.q, 2, 0);
	assert(output.voltage_saturated);
	assert(foc_current_controller_update(&controller, NAN, 0, 0, 0, 0, 0, 24, &output) == -EINVAL);
	assert(output.duty.a == 0 && controller.id_pi.integrator == 0);
	assert(foc_current_controller_update(&controller, 0, 0, 0, 0, FLT_MAX, 0, 24, &output) == -ERANGE);
	assert(output.duty.a == 0);
	struct foc_current_controller saved = controller;
	config.iq_pi.kp = NAN;
	assert(foc_current_controller_init(&controller, &config) == -EINVAL);
	assert(memcmp(&controller, &saved, sizeof(controller)) == 0);
	config.iq_pi.kp = 1;
	config.dt_s = INFINITY;
	assert(foc_current_controller_init(&controller, &config) == -EINVAL);
}

int main(void)
{
	adc_test();
	position_test();
	transform_and_pwm_test();
	pi_and_controller_test();
	puts("FOC acquisition, position, transforms, PI and SVPWM: PASS");
	return 0;
}
