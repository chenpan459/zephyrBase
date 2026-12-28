/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * 与硬件无关的 FOC ADC 校准、采样转换及滤波。
 */

#ifndef APP_FOC_ADC_H_
#define APP_FOC_ADC_H_

#include <stdbool.h>
#include <stdint.h>

/* 故障位独立于 Zephyr ADC API；INVALID 表示采样或计算不可用。 */
#define FOC_ADC_FAULT_OVERCURRENT (1U << 0)
#define FOC_ADC_FAULT_BUS_UNDERVOLTAGE (1U << 1)
#define FOC_ADC_FAULT_BUS_OVERVOLTAGE (1U << 2)
#define FOC_ADC_FAULT_INVALID (1U << 3)

struct foc_adc_raw {
	int32_t ia;
	int32_t ib;
	int32_t ic;
	int32_t vbus;
	bool ic_valid;
};

struct foc_adc_config {
	/* 去除零偏后换算为安培/伏；电流比例允许负数以适配采样极性。 */
	float current_a_per_count;
	float bus_v_per_count;
	int32_t vbus_offset_count;

	/* 对应限值为零表示关闭该项检查；非零上下限必须一致。 */
	float max_abs_current_a;
	float min_bus_voltage_v;
	float max_bus_voltage_v;
};

struct foc_adc_calibration {
	int64_t sum_ia;
	int64_t sum_ib;
	int64_t sum_ic;
	uint32_t samples;
	uint32_t target_samples;
	int32_t offset_ia;
	int32_t offset_ib;
	int32_t offset_ic;
	bool ic_valid;
	bool complete;
};

struct foc_adc_sample {
	float ia_a;
	float ib_a;
	float ic_a;
	float bus_voltage_v;
	uint32_t faults;
};

struct foc_adc_filter {
	float alpha;
	float ia_a;
	float ib_a;
	float ic_a;
	float bus_voltage_v;
	bool initialized;
};

/* 仅在确认零电流时开始校准，成功返回 0；本模块无法判断栅极实际状态。 */
int foc_adc_calibration_start(struct foc_adc_calibration *cal,
				      uint32_t target_samples, bool ic_valid);

/* 加入原始采样，校准完成返回 1；同一实例须由调用者保证串行访问。 */
int foc_adc_calibration_push(struct foc_adc_calibration *cal,
				     const struct foc_adc_raw *raw);

bool foc_adc_calibration_ready(const struct foc_adc_calibration *cal);

/* 转换采样；双电阻模式重构 Ic。失败置 INVALID，调用者必须检查返回值。 */
int foc_adc_convert(const struct foc_adc_config *config,
			    const struct foc_adc_calibration *cal,
			    const struct foc_adc_raw *raw,
			    struct foc_adc_sample *sample);

/* 一阶低通，Alpha=1 不滤波。保护位保持原始值；数值异常置 INVALID 并复位。 */
int foc_adc_filter_init(struct foc_adc_filter *filter, float alpha);
void foc_adc_filter_reset(struct foc_adc_filter *filter);
void foc_adc_filter_apply(struct foc_adc_filter *filter,
				  struct foc_adc_sample *sample);

#endif /* APP_FOC_ADC_H_ */
