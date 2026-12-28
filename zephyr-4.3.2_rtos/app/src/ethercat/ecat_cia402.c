/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ecat_cia402.h"

#include <stddef.h>

static bool command_matches(uint16_t control_word, uint16_t mask,
			    uint16_t value)
{
	return (control_word & mask) == value;
}

static uint16_t status_word_for_state(enum ecat_cia402_state state)
{
	switch (state) {
	case ECAT_CIA402_SWITCH_ON_DISABLED:
		return 0x0040U;
	case ECAT_CIA402_READY_TO_SWITCH_ON:
		return 0x0021U;
	case ECAT_CIA402_SWITCHED_ON:
		return 0x0023U;
	case ECAT_CIA402_OPERATION_ENABLED:
		return 0x0027U;
	case ECAT_CIA402_QUICK_STOP_ACTIVE:
		return 0x0007U;
	case ECAT_CIA402_FAULT_REACTION_ACTIVE:
		return 0x000FU;
	case ECAT_CIA402_FAULT:
		return 0x0008U;
	case ECAT_CIA402_NOT_READY:
	default:
		return 0x0000U;
	}
}

void ecat_cia402_init(struct ecat_cia402 *cia402)
{
	if (cia402 == NULL) {
		return;
	}

	*cia402 = (struct ecat_cia402){
		.state = ECAT_CIA402_SWITCH_ON_DISABLED,
		.quick_stop_option_code = 2,
	};
}

void ecat_cia402_force_fault(struct ecat_cia402 *cia402, uint16_t error_code)
{
	if (cia402 == NULL) {
		return;
	}

	cia402->error_code = error_code;
	cia402->state = ECAT_CIA402_FAULT;
}

void ecat_cia402_step_with_fault(struct ecat_cia402 *cia402,
				 uint16_t control_word,
				 uint16_t external_error_code,
				 struct ecat_cia402_output *output)
{
	bool fault_just_detected = false;
	bool fault_reset_rising_edge;

	if (cia402 == NULL || output == NULL) {
		return;
	}

	fault_reset_rising_edge =
		(control_word & ECAT_CIA402_CW_FAULT_RESET) != 0U &&
		(cia402->previous_control_word &
		 ECAT_CIA402_CW_FAULT_RESET) == 0U;

	if (external_error_code != 0U && cia402->state != ECAT_CIA402_FAULT &&
	    cia402->state != ECAT_CIA402_FAULT_REACTION_ACTIVE) {
		cia402->error_code = external_error_code;
		cia402->state = ECAT_CIA402_FAULT_REACTION_ACTIVE;
		fault_just_detected = true;
	}

	if (!fault_just_detected) {
	switch (cia402->state) {
	case ECAT_CIA402_SWITCH_ON_DISABLED:
		if (command_matches(control_word, 0x0087U, 0x0006U)) {
			cia402->state = ECAT_CIA402_READY_TO_SWITCH_ON;
		}
		break;

	case ECAT_CIA402_READY_TO_SWITCH_ON:
		if (command_matches(control_word, 0x0087U, 0x0007U)) {
			cia402->state = ECAT_CIA402_SWITCHED_ON;
		} else if (command_matches(control_word, 0x0082U, 0x0000U)) {
			cia402->state = ECAT_CIA402_SWITCH_ON_DISABLED;
		}
		break;

	case ECAT_CIA402_SWITCHED_ON:
		if (command_matches(control_word, 0x008FU, 0x000FU)) {
			cia402->state = ECAT_CIA402_OPERATION_ENABLED;
		} else if (command_matches(control_word, 0x0087U, 0x0006U)) {
			cia402->state = ECAT_CIA402_READY_TO_SWITCH_ON;
		} else if (command_matches(control_word, 0x0082U, 0x0000U)) {
			cia402->state = ECAT_CIA402_SWITCH_ON_DISABLED;
		}
		break;

	case ECAT_CIA402_OPERATION_ENABLED:
		if (command_matches(control_word, 0x0086U, 0x0002U)) {
			cia402->state = ECAT_CIA402_QUICK_STOP_ACTIVE;
			cia402->quick_stop_completed = false;
		} else if (command_matches(control_word, 0x0087U, 0x0006U)) {
			cia402->state = ECAT_CIA402_READY_TO_SWITCH_ON;
		} else if (command_matches(control_word, 0x008FU, 0x0007U)) {
			cia402->state = ECAT_CIA402_SWITCHED_ON;
		} else if (command_matches(control_word, 0x0082U, 0x0000U)) {
			cia402->state = ECAT_CIA402_SWITCH_ON_DISABLED;
		}
		break;

	case ECAT_CIA402_QUICK_STOP_ACTIVE:
		if ((control_word & ECAT_CIA402_CW_ENABLE_VOLTAGE) == 0U ||
		    (cia402->quick_stop_completed && cia402->quick_stop_option_code == 2)) {
			cia402->state = ECAT_CIA402_SWITCH_ON_DISABLED;
		} else if (cia402->quick_stop_completed &&
			   cia402->quick_stop_option_code == 6 &&
			   command_matches(control_word, 0x008FU, 0x000FU)) {
			cia402->state = ECAT_CIA402_OPERATION_ENABLED;
		}
		break;

	case ECAT_CIA402_FAULT_REACTION_ACTIVE:
		/* 进入 FAULT 状态前必须关闭功率级。 */
		cia402->state = ECAT_CIA402_FAULT;
		break;

	case ECAT_CIA402_FAULT:
		if (fault_reset_rising_edge && external_error_code == 0U) {
			cia402->error_code = 0U;
			cia402->state = ECAT_CIA402_SWITCH_ON_DISABLED;
		}
		break;

	case ECAT_CIA402_NOT_READY:
	default:
		cia402->state = ECAT_CIA402_SWITCH_ON_DISABLED;
		break;
	}
	}

	output->state = cia402->state;
	output->status_word = status_word_for_state(cia402->state);
	output->error_code = cia402->error_code;
	output->operation_enabled =
		cia402->state == ECAT_CIA402_OPERATION_ENABLED;
	output->quick_stop_active =
		cia402->state == ECAT_CIA402_QUICK_STOP_ACTIVE;
	output->power_stage_enabled = output->operation_enabled ||
		output->quick_stop_active;
	cia402->previous_control_word = control_word;
}

void ecat_cia402_step(struct ecat_cia402 *cia402, uint16_t control_word,
		      bool external_fault, struct ecat_cia402_output *output)
{
	ecat_cia402_step_with_fault(
		cia402, control_word,
		external_fault ? ECAT_CIA402_ERR_EXTERNAL_FAULT : 0U,
		output);
}
