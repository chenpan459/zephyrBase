/*
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ETHERCAT_DRIVE_H_
#define APP_ETHERCAT_DRIVE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ecat_cia402.h"
#include "ecat_esc.h"
#include "ecat_pdo.h"

#define ECAT_MODE_PROFILE_POSITION 1
#define ECAT_MODE_PROFILE_VELOCITY 3
#define ECAT_MODE_PROFILE_TORQUE 4
#define ECAT_MODE_CSP 8
#define ECAT_MODE_CSV 9
#define ECAT_MODE_CST 10
#define ECAT_SUPPORTED_MODES 0x0000038DU

struct ecat_identity {
	uint32_t vendor_id, product_code, revision, serial_number;
};
struct ecat_emergency {
	uint16_t code;
	uint8_t error_register;
};

struct ecat_drive_actuals {
	int32_t position;
	int32_t velocity;
	int16_t torque;
	uint16_t error_code;
	uint8_t error_register;
};

struct ecat_drive {
	struct ecat_cia402 cia402;
	struct ecat_rxpdo rxpdo;
	struct ecat_txpdo txpdo;
	struct ecat_drive_actuals actuals;
	struct ecat_cia402_output cia402_output;
	int8_t mode_display;
	bool mode_valid, voltage_enabled;
	uint16_t motion_status;
	uint32_t profile_velocity, profile_acceleration, profile_deceleration;
	uint32_t quick_stop_deceleration, torque_slope, position_window;
	uint16_t position_window_time_ms;
	uint32_t following_error_window;
	uint16_t following_error_time_ms;
	struct ecat_identity identity;
	bool identity_configured;
	uint8_t al_state;
	uint16_t sync_type, requested_sync_type;
	bool sync_selection_configured;
	uint32_t cycle_ns, sync_missed, sync_overruns, sync_jitter_ns;
	bool sync_error;
	uint32_t error_history[8];
	uint8_t error_history_count;
	uint16_t previous_error;
	struct ecat_emergency emergencies[4];
	uint8_t emergency_head, emergency_count;
	uint32_t emergency_dropped;
	uint32_t eoe_dropped;
};

struct ecat_process_image_config {
	uint16_t rxpdo_address;
	uint16_t txpdo_address;
};

void ecat_drive_init(struct ecat_drive *drive);
bool ecat_drive_mode_supported(int8_t mode);
int ecat_drive_set_identity(struct ecat_drive *drive, const struct ecat_identity *identity);
void ecat_drive_set_actuals(struct ecat_drive *drive,
			    const struct ecat_drive_actuals *actuals);
void ecat_drive_step(struct ecat_drive *drive, bool external_fault);
void ecat_drive_step_with_fault(struct ecat_drive *drive,
				uint16_t external_error_code);

/* 通过 ESC 双端口 RAM 窗口完成一次周期过程数据交换。 */
int ecat_drive_exchange(const struct ecat_esc *esc, struct ecat_drive *drive,
			const struct ecat_process_image_config *config,
			bool external_fault);
int ecat_drive_exchange_with_fault(
		const struct ecat_esc *esc, struct ecat_drive *drive,
		const struct ecat_process_image_config *config,
		uint16_t external_error_code);
/* SAFE-OP 仍接收目标并回传实际值，但强制 CiA402 禁止运行。 */
int ecat_drive_exchange_safe(const struct ecat_esc *esc, struct ecat_drive *drive,
			     const struct ecat_process_image_config *config,
			     uint16_t external_error_code);

/* 读写本驱动实现的最小 CiA402 对象字典。 */
int ecat_drive_sdo_read(const struct ecat_drive *drive, uint16_t index,
		       uint8_t subindex, void *data, size_t *length);
int ecat_drive_sdo_write(struct ecat_drive *drive, uint16_t index,
			uint8_t subindex, const void *data, size_t length);

#endif /* APP_ETHERCAT_DRIVE_H_ */
