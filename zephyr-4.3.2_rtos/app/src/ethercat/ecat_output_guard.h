/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_OUTPUT_GUARD_H_
#define APP_ECAT_OUTPUT_GUARD_H_
#include "../foc/foc_control.h"

#define ECAT_ERROR_CONTROL 0xFF01U
#define ECAT_ERROR_POWER_STAGE 0xFF02U
#define ECAT_ERROR_MODE 0xFF03U
#define ECAT_ERROR_REFERENCE_TIMEOUT 0xFF04U
#define ECAT_ERROR_FOLLOWING 0xFF05U
#define ECAT_ERROR_CURRENT_TIMEOUT 0xFF06U

typedef void (*ecat_power_callback_t)(bool enabled, void *context);
typedef int (*ecat_pwm_callback_t)(const struct foc_duty_cycle *duty, void *context);

/* 所有函数必须由调用方使用同一把 IRQ/SMP 安全锁串行调用。
 * 回调运行在该临界区内：必须有界、非阻塞、不得重新调用 EtherCAT API。
 */
struct ecat_output_guard {
	uint32_t generation;
	uint64_t deadline_ns;
	uint64_t last_applied_ns, current_loop_timeout_ns;
	uint16_t fault_code;
	bool permitted, enabled;
	bool maintenance;
	ecat_power_callback_t power;
	void *power_context;
	ecat_pwm_callback_t pwm;
	void *pwm_context;
};

void ecat_output_guard_revoke(struct ecat_output_guard *guard);
void ecat_output_guard_fault(struct ecat_output_guard *guard, uint16_t error);
void ecat_output_guard_publish(struct ecat_output_guard *guard, bool permitted);
int ecat_output_guard_apply(struct ecat_output_guard *guard, uint32_t generation,
			    const struct foc_duty_cycle *duty, uint64_t now_ns);
bool ecat_output_guard_check_time(struct ecat_output_guard *guard, uint64_t now_ns);
#endif
