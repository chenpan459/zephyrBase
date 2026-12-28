/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_al.h"
#include "ecat_mailbox.h"
#include "ecat_dc.h"
#include <errno.h>
#include <stddef.h>

static uint16_t le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static int write16(const struct ecat_esc *esc, uint16_t address, uint16_t v)
{
	uint8_t data[2] = {(uint8_t)v, (uint8_t)(v >> 8)};

	return ecat_esc_write(esc, address, data, 2);
}

void ecat_al_init(struct ecat_al *al)
{
	*al = (struct ecat_al){.state = ECAT_AL_INIT};
}

bool ecat_al_outputs_allowed(const struct ecat_al *al)
{
	return al != NULL && al->published && al->state == ECAT_AL_OP &&
	       al->error_code == 0;
}

static uint16_t validate_sms(const uint8_t sm[32], bool process_data,
			     const struct ecat_process_image_config *config)
{
	uint32_t start[4], end[4];
	unsigned int channels = process_data ? 4 : 2;

	for (unsigned int i = 0; i < channels; i++) {
		const uint8_t *s = sm + 8 * i;
		uint16_t length = le16(s + 2);

		start[i] = le16(s);
		end[i] = start[i] + length * (i < 2 ? 1U : 3U);
		if ((s[6] & 1U) == 0 || (s[7] & 1U) != 0 ||
		    start[i] < 0x1000 || end[i] > 0x2000 || length == 0) {
			return i < 2 ? 0x0016 : 0x0017;
		}
		if (i < 2) {
			if (length < 42 || length > ECAT_MBX_MAX ||
			    (s[4] & 15U) != (i == 0 ? 6U : 2U)) {
				return 0x0016;
			}
		} else if (length != (i == 2 ? ECAT_RXPDO_SIZE : ECAT_TXPDO_SIZE) ||
			   start[i] != (i == 2 ? config->rxpdo_address : config->txpdo_address) ||
			   (s[4] & 15U) != (i == 2 ? 4U : 0U)) {
			return i == 2 ? 0x001d : 0x001e;
		}
		for (unsigned int j = 0; j < i; j++) {
			if (start[i] < end[j] && start[j] < end[i]) {
				return 0x0017;
			}
		}
	}
	return 0;
}

static bool transition_allowed(uint8_t from, uint8_t to)
{
	if (from == to || to == ECAT_AL_INIT) {
		return true;
	}
	if (from == ECAT_AL_BOOT) {
		return false;
	}
	if (to == ECAT_AL_PREOP) {
		return true;
	}
	return (from == ECAT_AL_INIT && to == ECAT_AL_BOOT) ||
	       (from == ECAT_AL_PREOP && to == ECAT_AL_SAFEOP) ||
	       (from == ECAT_AL_SAFEOP && to == ECAT_AL_OP) ||
	       (from == ECAT_AL_OP && to == ECAT_AL_SAFEOP);
}

int ecat_al_poll(struct ecat_al *al, const struct ecat_esc *esc,
		 const struct ecat_process_image_config *config,
		 const struct ecat_al_inputs *inputs)
{
	uint8_t command[2], sm[32], events[4];
	struct ecat_al next;
	int ret;

	if (al == NULL || config == NULL || inputs == NULL) {
		return -EINVAL;
	}
	next = *al;
	ret = ecat_esc_read(esc, 0x0220, events, sizeof(events));
	if (ret != 0) {
		return ret;
	}
	ret = ecat_esc_read(esc, 0x0120, command, 2);
	if (ret != 0) {
		return ret;
	}
	uint8_t target = command[0] & 15U;

	/* 复位后主站可能尚未写 AL Control，此时保持 INIT。 */
	if (target == 0 && al->state == ECAT_AL_INIT && al->previous_control == 0) {
		target = ECAT_AL_INIT;
	}
	if ((command[0] & 0x10U) != 0 &&
	    ((al->previous_control & 0x10U) == 0 || (events[0] & 1U) != 0)) {
		next.error_code = 0;
		next.waiting = false;
	}
	next.previous_control = le16(command);
	if (target != ECAT_AL_OP) {
		next.waiting = false;
	}
	if (target != 1 && target != 2 && target != 3 && target != 4 && target != 8) {
		next.error_code = 0x0012;
	} else if (!transition_allowed(next.state, target)) {
		next.error_code = 0x0011;
	} else if (target == ECAT_AL_BOOT && !inputs->boot_supported) {
		next.error_code = 0x0013;
	} else if (target == ECAT_AL_INIT) {
		next.state = ECAT_AL_INIT;
	} else if (next.error_code != 0) {
		/* 错误未确认时只允许向下回退，不允许重新进入运行态。 */
		if (target == ECAT_AL_PREOP && next.state != ECAT_AL_INIT &&
		    next.state != ECAT_AL_BOOT) {
			next.state = ECAT_AL_PREOP;
		} else if (target == ECAT_AL_SAFEOP && next.state == ECAT_AL_OP) {
			next.state = ECAT_AL_SAFEOP;
		}
	} else {
		ret = ecat_esc_read(esc, 0x0800, sm, sizeof(sm));
		if (ret != 0) {
			return ret;
		}
		bool process = target == ECAT_AL_SAFEOP || target == ECAT_AL_OP;
		uint16_t error = validate_sms(sm, process, config);

		if (error != 0) {
			next.error_code = error;
			if (next.state == ECAT_AL_OP) {
				next.state = ECAT_AL_SAFEOP;
			}
		} else {
			struct ecat_dc_status dc = {0};

			if (process) {
				ret = ecat_dc_read_status(esc, &dc);
				if (ret == -EINVAL) {
					next.error_code = 0x0030;
					if (next.state == ECAT_AL_OP) {
						next.state = ECAT_AL_SAFEOP;
					}
				} else if (ret != 0) {
					return ret;
				}
			}
			if (process && inputs->sync_selected &&
			    dc.sync0_enabled != (inputs->requested_sync_type == 2)) {
				next.error_code = 0x0030;
				if (next.state == ECAT_AL_OP) {
					next.state = ECAT_AL_SAFEOP;
				}
			}
			if (next.error_code != 0) {
				/* 错误状态保持在进入校验前的安全级别。 */
			} else if (target == ECAT_AL_OP && next.state == ECAT_AL_OP &&
				   (!inputs->outputs_valid || !inputs->application_ready)) {
				next.state = ECAT_AL_SAFEOP;
				next.error_code = !inputs->outputs_valid ? 0x0018 : 0x0019;
			} else if (target == ECAT_AL_OP && dc.sync0_enabled && !inputs->dc_ready &&
			    next.state == ECAT_AL_OP) {
				next.state = ECAT_AL_SAFEOP;
				next.error_code = 0x001a;
			} else if (target == ECAT_AL_OP &&
				   (!inputs->outputs_valid || !inputs->application_ready ||
				    (dc.sync0_enabled && !inputs->dc_ready))) {
				/* 等待首个 PDO/SYNC0，不提前确认 OP。 */
				if (!next.waiting) {
					next.waiting = true;
					next.wait_started_ms = inputs->now_ms;
				} else if (inputs->now_ms - next.wait_started_ms >= 5000U) {
					next.error_code = !inputs->outputs_valid ? 0x0018 :
						!inputs->application_ready ? 0x0019 : 0x0034;
				}
			} else {
				next.state = target;
				next.waiting = false;
			}
			if (next.state == ECAT_AL_OP && (sm[20] & 0x40U) != 0) {
				uint8_t timeout[2], status[2];

				ret = ecat_esc_read(esc, 0x0420, timeout, 2);
				if (ret != 0) {
					return ret;
				}
				ret = ecat_esc_read(esc, 0x0440, status, 2);
				if (ret != 0) {
					return ret;
				}
				if (le16(timeout) != 0 && (status[0] & 1U) == 0) {
					next.state = ECAT_AL_SAFEOP;
					next.error_code = 0x001b;
				}
			}
		}
	}
	if (!al->published || next.state != al->state || next.error_code != al->error_code) {
		/* 先写原因，再提交 AL Status；任一写失败均不允许上层输出。 */
		ret = write16(esc, 0x0134, next.error_code);
		if (ret != 0) {
			return ret;
		}
		ret = write16(esc, 0x0130, next.state | (next.error_code != 0 ? 0x10 : 0));
		if (ret != 0) {
			return ret;
		}
	}
	next.published = true;
	*al = next;
	return 0;
}
