/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_AL_H_
#define APP_ECAT_AL_H_
#include "ecat_drive.h"

enum ecat_al_state {
	ECAT_AL_INIT = 1,
	ECAT_AL_PREOP = 2,
	ECAT_AL_BOOT = 3,
	ECAT_AL_SAFEOP = 4,
	ECAT_AL_OP = 8,
};

struct ecat_al {
	uint8_t state;
	uint16_t error_code;
	uint16_t previous_control;
	bool published;
	bool waiting;
	uint64_t wait_started_ms;
};

struct ecat_al_inputs {
	bool application_ready;
	bool outputs_valid;
	bool dc_ready;
	bool boot_supported;
	bool sync_selected;
	uint16_t requested_sync_type;
	uint64_t now_ms;
};

void ecat_al_init(struct ecat_al *al);
/* 校验固定 SM0/1 邮箱和 SM2/3 PDO，处理 AL Control 和错误确认。
 * 返回负数表示 ESC 访问失败，调用方必须撤销功率级许可。
 */
int ecat_al_poll(struct ecat_al *al, const struct ecat_esc *esc,
		 const struct ecat_process_image_config *config,
		 const struct ecat_al_inputs *inputs);
bool ecat_al_outputs_allowed(const struct ecat_al *al);
#endif
