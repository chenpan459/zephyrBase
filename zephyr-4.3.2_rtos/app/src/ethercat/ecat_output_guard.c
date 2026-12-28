/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_output_guard.h"
#include <errno.h>
#include <math.h>
#include <stddef.h>

void ecat_output_guard_revoke(struct ecat_output_guard *g)
{
	g->generation++;
	g->permitted = false;
	g->enabled = false;
	if (g->power != NULL) {
		g->power(false, g->power_context);
	}
}

void ecat_output_guard_fault(struct ecat_output_guard *g, uint16_t error)
{
	g->fault_code = error;
	/* 清除故障也不恢复旧许可，必须由新一轮 CiA402 命令重新发布。 */
	ecat_output_guard_revoke(g);
}

void ecat_output_guard_publish(struct ecat_output_guard *g, bool permitted)
{
	if (!permitted || g->fault_code != 0 || g->maintenance) {
		ecat_output_guard_revoke(g);
		return;
	}
	g->generation++;
	g->permitted = true;
}

bool ecat_output_guard_check_time(struct ecat_output_guard *g, uint64_t now)
{
	if (g->enabled && g->current_loop_timeout_ns != 0 &&
	    now - g->last_applied_ns > g->current_loop_timeout_ns) {
		ecat_output_guard_fault(g, ECAT_ERROR_CURRENT_TIMEOUT);
	}
	if (g->permitted && g->deadline_ns != 0 && now > g->deadline_ns) {
		ecat_output_guard_fault(g, ECAT_ERROR_REFERENCE_TIMEOUT);
	}
	return g->fault_code == 0;
}

int ecat_output_guard_apply(struct ecat_output_guard *g, uint32_t generation,
			    const struct foc_duty_cycle *duty, uint64_t now_ns)
{
	(void)ecat_output_guard_check_time(g, now_ns);
	if (!g->permitted || g->fault_code != 0 || g->maintenance) {
		ecat_output_guard_revoke(g);
		return -EACCES;
	}
	if (generation != g->generation) {
		/* 计算期间参考值或许可已变化，旧 PWM 不得重新打开栅极。 */
		g->enabled = false;
		if (g->power != NULL) {
			g->power(false, g->power_context);
		}
		return -EAGAIN;
	}
	if (duty == NULL || !isfinite(duty->a) || !isfinite(duty->b) ||
	    !isfinite(duty->c) || duty->a < 0 || duty->a > 1 ||
	    duty->b < 0 || duty->b > 1 || duty->c < 0 || duty->c > 1) {
		ecat_output_guard_fault(g, ECAT_ERROR_CONTROL);
		return -EINVAL;
	}
	if (g->pwm == NULL || g->power == NULL) {
		ecat_output_guard_revoke(g);
		return -ENODEV;
	}
	int ret = g->pwm(duty, g->pwm_context);

	if (ret != 0) {
		ecat_output_guard_fault(g, ECAT_ERROR_POWER_STAGE);
		return ret;
	}
	/* 与最终故障检查、PWM 提交同处一个临界区。 */
	g->power(true, g->power_context);
	g->enabled = true;
	g->last_applied_ns = now_ns;
	return 0;
}
