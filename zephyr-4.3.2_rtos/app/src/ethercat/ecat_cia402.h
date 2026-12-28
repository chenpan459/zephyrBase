/*
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ETHERCAT_CIA402_H_
#define APP_ETHERCAT_CIA402_H_

#include <stdbool.h>
#include <stdint.h>

enum ecat_cia402_state {
	ECAT_CIA402_NOT_READY = 0,
	ECAT_CIA402_SWITCH_ON_DISABLED,
	ECAT_CIA402_READY_TO_SWITCH_ON,
	ECAT_CIA402_SWITCHED_ON,
	ECAT_CIA402_OPERATION_ENABLED,
	ECAT_CIA402_QUICK_STOP_ACTIVE,
	ECAT_CIA402_FAULT_REACTION_ACTIVE,
	ECAT_CIA402_FAULT,
};

#define ECAT_CIA402_CW_SWITCH_ON     0x0001U
#define ECAT_CIA402_CW_ENABLE_VOLTAGE 0x0002U
#define ECAT_CIA402_CW_QUICK_STOP    0x0004U
#define ECAT_CIA402_CW_ENABLE_OPERATION 0x0008U
#define ECAT_CIA402_CW_FAULT_RESET   0x0080U

#define ECAT_CIA402_ERR_EXTERNAL_FAULT 0x2310U
#define ECAT_CIA402_ERR_OVERCURRENT    0x2310U
#define ECAT_CIA402_ERR_UNDERVOLTAGE   0x3220U
#define ECAT_CIA402_ERR_OVERVOLTAGE    0x3210U

struct ecat_cia402 {
	enum ecat_cia402_state state;
	uint16_t error_code;
	uint16_t previous_control_word;
	int16_t quick_stop_option_code;
	bool quick_stop_completed;
};

struct ecat_cia402_output {
	enum ecat_cia402_state state;
	uint16_t status_word;
	uint16_t error_code;
	bool power_stage_enabled;
	bool operation_enabled;
	bool quick_stop_active;
};

void ecat_cia402_init(struct ecat_cia402 *cia402);
void ecat_cia402_force_fault(struct ecat_cia402 *cia402, uint16_t error_code);
void ecat_cia402_step_with_fault(struct ecat_cia402 *cia402,
				 uint16_t control_word,
				 uint16_t external_error_code,
				 struct ecat_cia402_output *output);
void ecat_cia402_step(struct ecat_cia402 *cia402, uint16_t control_word,
		      bool external_fault, struct ecat_cia402_output *output);

#endif /* APP_ETHERCAT_CIA402_H_ */
