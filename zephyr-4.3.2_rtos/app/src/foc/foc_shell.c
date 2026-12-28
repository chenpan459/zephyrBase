/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Small on-target self-test for the acquisition/readback algorithms.
 */

#include <math.h>
#include <zephyr/shell/shell.h>

#include "foc_adc.h"
#include "foc_position.h"

static bool close_enough(float actual, float expected, float tolerance)
{
	return fabsf(actual - expected) <= tolerance;
}

static int cmd_foc_selftest(const struct shell *sh, size_t argc, char **argv)
{
	struct foc_adc_calibration cal;
	struct foc_adc_config adc_config = {
		.current_a_per_count = 0.01f,
		.bus_v_per_count = 0.01f,
		.max_abs_current_a = 10.0f,
		.min_bus_voltage_v = 10.0f,
		.max_bus_voltage_v = 60.0f,
	};
	struct foc_adc_raw zero = {
		.ia = 2048,
		.ib = 2048,
		.vbus = 0,
		.ic_valid = false,
	};
	struct foc_adc_raw raw = {
		.ia = 2148,
		.ib = 1948,
		.vbus = 2400,
		.ic_valid = false,
	};
	struct foc_adc_sample sample;
	struct foc_position_state position;
	struct foc_position_readback readback;
	struct foc_position_config position_config = {
		.counts_per_revolution = 4096,
		.pole_pairs = 7,
		.speed_filter_alpha = 1.0f,
		.direction = 1,
	};
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = foc_adc_calibration_start(&cal, 16U, false);
	if (ret != 0) {
		shell_error(sh, "ADC calibration init failed: %d", ret);
		return ret;
	}
	for (int i = 0; i < 16; i++) {
		ret = foc_adc_calibration_push(&cal, &zero);
		if (ret < 0) {
			shell_error(sh, "ADC calibration failed: %d", ret);
			return ret;
		}
	}

	ret = foc_adc_convert(&adc_config, &cal, &raw, &sample);
	if (ret != 0 || sample.faults != 0U ||
	    !close_enough(sample.ia_a, 1.0f, 0.001f) ||
	    !close_enough(sample.ib_a, -1.0f, 0.001f) ||
	    !close_enough(sample.ic_a, 0.0f, 0.001f) ||
	    !close_enough(sample.bus_voltage_v, 24.0f, 0.001f)) {
		shell_error(sh, "ADC algorithm self-test failed");
		return -1;
	}

	ret = foc_position_init(&position, &position_config);
	if (ret == 0) {
		ret = foc_position_update(&position, 0, 50U, &readback);
	}
	if (ret == 0) {
		ret = foc_position_update(&position, 41, 50U, &readback);
	}
	if (ret != 0 || readback.delta_count != 41 ||
	    !close_enough(readback.mechanical_angle_rad,
			  41.0f * FOC_POSITION_TWO_PI / 4096.0f, 0.001f) ||
	    !close_enough(readback.speed_rad_s,
			  41.0f * FOC_POSITION_TWO_PI / 4096.0f / 0.00005f,
			  0.1f)) {
		shell_error(sh, "position algorithm self-test failed");
		return -1;
	}

	shell_print(sh, "FOC acquisition/readback self-test: PASS");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(foc_cmds,
	SHELL_CMD(selftest, NULL, "Test ADC and position algorithms", cmd_foc_selftest),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(foc, &foc_cmds, "FOC algorithm commands", NULL);
