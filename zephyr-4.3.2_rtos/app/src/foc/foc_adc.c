/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "foc_adc.h"

#include <errno.h>
#include <math.h>
#include <stddef.h>

static float abs_float(float value)
{
	return value < 0.0f ? -value : value;
}

int foc_adc_calibration_start(struct foc_adc_calibration *cal,
				      uint32_t target_samples, bool ic_valid)
{
	if (cal == NULL || target_samples == 0U) {
		return -EINVAL;
	}

	*cal = (struct foc_adc_calibration){
		.target_samples = target_samples,
		.ic_valid = ic_valid,
	};

	return 0;
}

int foc_adc_calibration_push(struct foc_adc_calibration *cal,
				     const struct foc_adc_raw *raw)
{
	if (cal == NULL || raw == NULL || cal->target_samples == 0U ||
	    (!cal->complete && cal->samples >= cal->target_samples)) {
		return -EINVAL;
	}
	if (cal->ic_valid && !raw->ic_valid) {
		return -EINVAL;
	}

	if (cal->complete) {
		return 1;
	}

	cal->sum_ia += raw->ia;
	cal->sum_ib += raw->ib;
	if (cal->ic_valid && raw->ic_valid) {
		cal->sum_ic += raw->ic;
	}
	cal->samples++;

	if (cal->samples < cal->target_samples) {
		return 0;
	}

	cal->offset_ia = (int32_t)(cal->sum_ia / cal->samples);
	cal->offset_ib = (int32_t)(cal->sum_ib / cal->samples);
	if (cal->ic_valid) {
		cal->offset_ic = (int32_t)(cal->sum_ic / cal->samples);
	}
	cal->complete = true;

	return 1;
}

bool foc_adc_calibration_ready(const struct foc_adc_calibration *cal)
{
	return cal != NULL && cal->complete;
}

int foc_adc_convert(const struct foc_adc_config *config,
			    const struct foc_adc_calibration *cal,
			    const struct foc_adc_raw *raw,
			    struct foc_adc_sample *sample)
{
	int64_t ia_count;
	int64_t ib_count;
	int64_t ic_count;
	struct foc_adc_sample converted = {0};

	/* 出错时不得留下上一拍的有效采样。调用者仍必须检查返回值。 */
	if (sample != NULL) {
		*sample = (struct foc_adc_sample){.faults = FOC_ADC_FAULT_INVALID};
	}

	if (config == NULL || cal == NULL || raw == NULL || sample == NULL) {
		return -EINVAL;
	}
	if (!cal->complete) {
		return -EAGAIN;
	}
	if (cal->ic_valid && !raw->ic_valid) {
		return -EINVAL;
	}
	if (!isfinite(config->current_a_per_count) ||
	    !isfinite(config->bus_v_per_count) ||
	    !isfinite(config->max_abs_current_a) ||
	    !isfinite(config->min_bus_voltage_v) ||
	    !isfinite(config->max_bus_voltage_v) ||
	    config->current_a_per_count == 0.0f || config->bus_v_per_count <= 0.0f ||
	    config->max_abs_current_a < 0.0f || config->min_bus_voltage_v < 0.0f ||
	    config->max_bus_voltage_v < 0.0f ||
	    (config->max_bus_voltage_v > 0.0f &&
	     config->min_bus_voltage_v >= config->max_bus_voltage_v)) {
		return -EINVAL;
	}

	ia_count = (int64_t)raw->ia - cal->offset_ia;
	ib_count = (int64_t)raw->ib - cal->offset_ib;
	ic_count = (int64_t)raw->ic - cal->offset_ic;

	converted.ia_a = (float)ia_count * config->current_a_per_count;
	converted.ib_a = (float)ib_count * config->current_a_per_count;
	if (cal->ic_valid) {
		converted.ic_a = (float)ic_count * config->current_a_per_count;
	} else {
		/* Two-shunt reconstruction: ia + ib + ic = 0. */
		converted.ic_a = -(converted.ia_a + converted.ib_a);
	}

	converted.bus_voltage_v =
		(float)((int64_t)raw->vbus - config->vbus_offset_count) *
		config->bus_v_per_count;
	if (!isfinite(converted.ia_a) || !isfinite(converted.ib_a) ||
	    !isfinite(converted.ic_a) || !isfinite(converted.bus_voltage_v)) {
		return -ERANGE;
	}
	*sample = converted;

	if (config->max_abs_current_a > 0.0f &&
	    (abs_float(sample->ia_a) > config->max_abs_current_a ||
	     abs_float(sample->ib_a) > config->max_abs_current_a ||
	     abs_float(sample->ic_a) > config->max_abs_current_a)) {
		sample->faults |= FOC_ADC_FAULT_OVERCURRENT;
	}
	if (config->min_bus_voltage_v > 0.0f &&
	    sample->bus_voltage_v < config->min_bus_voltage_v) {
		sample->faults |= FOC_ADC_FAULT_BUS_UNDERVOLTAGE;
	}
	if (config->max_bus_voltage_v > 0.0f &&
	    sample->bus_voltage_v > config->max_bus_voltage_v) {
		sample->faults |= FOC_ADC_FAULT_BUS_OVERVOLTAGE;
	}

	return 0;
}

int foc_adc_filter_init(struct foc_adc_filter *filter, float alpha)
{
	if (filter == NULL || !isfinite(alpha) || alpha <= 0.0f || alpha > 1.0f) {
		return -EINVAL;
	}

	*filter = (struct foc_adc_filter){
		.alpha = alpha,
	};
	return 0;
}

void foc_adc_filter_reset(struct foc_adc_filter *filter)
{
	if (filter == NULL) {
		return;
	}

	filter->ia_a = 0.0f;
	filter->ib_a = 0.0f;
	filter->ic_a = 0.0f;
	filter->bus_voltage_v = 0.0f;
	filter->initialized = false;
}

void foc_adc_filter_apply(struct foc_adc_filter *filter,
				  struct foc_adc_sample *sample)
{
	float a;

	if (sample == NULL) {
		return;
	}
	if (filter == NULL || !isfinite(filter->alpha) || filter->alpha <= 0.0f ||
	    filter->alpha > 1.0f || !isfinite(sample->ia_a) ||
	    !isfinite(sample->ib_a) || !isfinite(sample->ic_a) ||
	    !isfinite(sample->bus_voltage_v) || (sample->faults & FOC_ADC_FAULT_INVALID) ||
	    (filter->initialized && (!isfinite(filter->ia_a) ||
	     !isfinite(filter->ib_a) || !isfinite(filter->ic_a) ||
	     !isfinite(filter->bus_voltage_v)))) {
		sample->faults |= FOC_ADC_FAULT_INVALID;
		foc_adc_filter_reset(filter);
		return;
	}

	a = filter->alpha;
	if (!filter->initialized) {
		filter->ia_a = sample->ia_a;
		filter->ib_a = sample->ib_a;
		filter->ic_a = sample->ic_a;
		filter->bus_voltage_v = sample->bus_voltage_v;
		filter->initialized = true;
	} else {
		/* 加权和避免异号大数先相减溢出；保护位保持原始采样结果。 */
		filter->ia_a = (1.0f - a) * filter->ia_a + a * sample->ia_a;
		filter->ib_a = (1.0f - a) * filter->ib_a + a * sample->ib_a;
		filter->ic_a = (1.0f - a) * filter->ic_a + a * sample->ic_a;
		filter->bus_voltage_v =
			(1.0f - a) * filter->bus_voltage_v + a * sample->bus_voltage_v;
	}
	if (!isfinite(filter->ia_a) || !isfinite(filter->ib_a) ||
	    !isfinite(filter->ic_a) || !isfinite(filter->bus_voltage_v)) {
		sample->faults |= FOC_ADC_FAULT_INVALID;
		foc_adc_filter_reset(filter);
		return;
	}

	/* Keep protection decisions based on the unfiltered sample. */
	sample->ia_a = filter->ia_a;
	sample->ib_a = filter->ib_a;
	sample->ic_a = filter->ic_a;
	sample->bus_voltage_v = filter->bus_voltage_v;
}
