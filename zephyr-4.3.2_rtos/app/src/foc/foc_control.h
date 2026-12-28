/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * 与硬件无关的 FOC 坐标变换、电流 PI 环和 SVPWM。
 */

#ifndef APP_FOC_CONTROL_H_
#define APP_FOC_CONTROL_H_

#include <stdbool.h>
#include <stdint.h>

#include "foc_position.h"

#define FOC_SQRT3 1.73205080756887729352f
#define FOC_INV_SQRT3 0.57735026918962576451f

struct foc_alpha_beta {
	float alpha;
	float beta;
};

struct foc_dq {
	float d;
	float q;
};

struct foc_duty_cycle {
	float a;
	float b;
	float c;
	bool saturated;
};

struct foc_pi_config {
	float kp;
	float ki;
	/* 电流环中单位为伏，始终与当前母线能力取交集，不会被母线限值覆盖。 */
	float output_min;
	float output_max;
};

struct foc_pi {
	struct foc_pi_config config;
	float integrator;
};

struct foc_current_controller_config {
	float dt_s;
	struct foc_pi_config id_pi;
	struct foc_pi_config iq_pi;
};

struct foc_current_controller {
	struct foc_pi id_pi;
	struct foc_pi iq_pi;
	float dt_s;
};

struct foc_current_control_output {
	struct foc_dq measured_current;
	struct foc_dq voltage_dq;
	struct foc_alpha_beta voltage_alpha_beta;
	struct foc_duty_cycle duty;
	bool voltage_saturated;
};

void foc_clarke(float ia_a, float ib_a, float ic_a,
		struct foc_alpha_beta *alpha_beta);
void foc_park(const struct foc_alpha_beta *alpha_beta, float electrical_angle_rad,
	      struct foc_dq *dq);
void foc_inverse_park(const struct foc_dq *dq, float electrical_angle_rad,
		     struct foc_alpha_beta *alpha_beta);

int foc_pi_init(struct foc_pi *pi, const struct foc_pi_config *config);
void foc_pi_reset(struct foc_pi *pi);
void foc_pi_set_output_limits(struct foc_pi *pi, float output_min,
			      float output_max);
/* 非法参数或运算溢出返回 NAN 并清除积分；调用者必须检查 isfinite。
 * 输出使用本拍更新前的积分；本拍积分作用于下一拍。
 */
float foc_pi_update(struct foc_pi *pi, float reference, float feedback,
			   float dt_s);

/* 电压矢量（伏）转为 [0,1] 占空比；失败清零 duty，禁止提交失败结果。 */
int foc_svpwm(const struct foc_alpha_beta *voltage_alpha_beta,
	      float bus_voltage_v, struct foc_duty_cycle *duty);

int foc_current_controller_init(struct foc_current_controller *controller,
				const struct foc_current_controller_config *config);
void foc_current_controller_reset(struct foc_current_controller *controller);

/* 单步电流环，不操作硬件。同一实例须由单一执行上下文使用或由调用者加锁。
 * 配置限值必须包含零。失败清零 output 并复位积分，调用者须立即撤销栅极许可；
 * 三相占空比全零不等同于硬件关断。
 */
int foc_current_controller_update(
	struct foc_current_controller *controller,
	float ia_a, float ib_a, float ic_a,
	float electrical_angle_rad, float id_reference_a, float iq_reference_a,
	float bus_voltage_v, struct foc_current_control_output *output);

#endif /* APP_FOC_CONTROL_H_ */
