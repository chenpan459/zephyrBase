/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_DC_H_
#define APP_ECAT_DC_H_
#include <stdbool.h>
#include "ecat_esc.h"

struct ecat_dc_status {
	bool supported, time_64bit, sync0_enabled;
	uint32_t cycle_ns;
	uint64_t system_time_ns, next_sync0_ns;
};

/* DC 偏移、传播延迟、启动时刻由主站设置；从站读取并验证同步配置。 */
int ecat_dc_read_status(const struct ecat_esc *esc, struct ecat_dc_status *status);
#endif
