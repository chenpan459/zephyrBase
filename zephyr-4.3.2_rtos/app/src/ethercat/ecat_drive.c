/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ecat_drive.h"
#include "ecat_output_guard.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>

static uint16_t read_u16(const void *data)
{
	const uint8_t *bytes = data;

	return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static uint32_t read_u32(const void *data)
{
	const uint8_t *bytes = data;

	return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
	       ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void write_u16(void *data, uint16_t value)
{
	uint8_t *bytes = data;

	bytes[0] = (uint8_t)value;
	bytes[1] = (uint8_t)(value >> 8);
}

static void write_u32(void *data, uint32_t value)
{
	uint8_t *bytes = data;

	bytes[0] = (uint8_t)value;
	bytes[1] = (uint8_t)(value >> 8);
	bytes[2] = (uint8_t)(value >> 16);
	bytes[3] = (uint8_t)(value >> 24);
}

void ecat_drive_init(struct ecat_drive *drive)
{
	if (drive == NULL) {
		return;
	}

	*drive = (struct ecat_drive){
		.mode_display = 0,
		.al_state = 1,
		.following_error_window = UINT32_MAX,
	};
	ecat_cia402_init(&drive->cia402);
	/* PRE-OP 邮箱读取状态字时也应看到 SWITCH_ON_DISABLED。 */
	ecat_drive_step(drive, false);
}

bool ecat_drive_mode_supported(int8_t mode)
{
	return mode == 1 || mode == 3 || mode == 4 || mode == 8 || mode == 9 || mode == 10;
}

int ecat_drive_set_identity(struct ecat_drive *drive, const struct ecat_identity *id)
{
	if (drive == NULL || id == NULL || id->vendor_id == 0 || id->product_code == 0) {
		return -EINVAL;
	}
	drive->identity = *id;
	drive->identity_configured = true;
	return 0;
}

void ecat_drive_set_actuals(struct ecat_drive *drive,
			    const struct ecat_drive_actuals *actuals)
{
	if (drive != NULL && actuals != NULL) {
		drive->actuals = *actuals;
	}
}

void ecat_drive_step(struct ecat_drive *drive, bool external_fault)
{
	ecat_drive_step_with_fault(
		drive, external_fault ? ECAT_CIA402_ERR_EXTERNAL_FAULT : 0U);
}

void ecat_drive_step_with_fault(struct ecat_drive *drive,
				uint16_t external_error_code)
{
	struct ecat_cia402_output state_output;

	if (drive == NULL) {
		return;
	}

	drive->mode_valid = ecat_drive_mode_supported(drive->rxpdo.mode_of_operation);
	if (drive->mode_valid) {
		if (drive->mode_display != drive->rxpdo.mode_of_operation) {
			drive->motion_status = 0;
		}
		drive->mode_display = drive->rxpdo.mode_of_operation;
	} else if ((drive->rxpdo.control_word & 0x000fU) == 0x000fU ||
		   drive->cia402.state == ECAT_CIA402_OPERATION_ENABLED) {
		external_error_code = external_error_code != 0 ?
			external_error_code : ECAT_ERROR_MODE;
	}
	ecat_cia402_step_with_fault(&drive->cia402, drive->rxpdo.control_word,
				   external_error_code, &state_output);
	drive->cia402_output = state_output;
	if (state_output.error_code == 0) {
		drive->motion_status &= (uint16_t)~0x2000U;
	}
	drive->txpdo.status_word = state_output.status_word |
		(drive->voltage_enabled ? 0x0010U : 0U) |
		(drive->al_state == 8 && drive->mode_valid ? 0x0200U : 0U) |
		(state_output.operation_enabled ? drive->motion_status : drive->motion_status & 0x2000U);
	drive->txpdo.mode_display = drive->mode_display;
	drive->txpdo.actual_position = drive->actuals.position;
	drive->txpdo.actual_velocity = drive->actuals.velocity;
	drive->txpdo.actual_torque = drive->actuals.torque;
	drive->txpdo.error_code = state_output.error_code != 0U ?
		state_output.error_code : drive->actuals.error_code;
	if (drive->txpdo.error_code != drive->previous_error) {
		if (drive->txpdo.error_code != 0) {
			memmove(drive->error_history + 1, drive->error_history,
				7 * sizeof(drive->error_history[0]));
			drive->error_history[0] = drive->txpdo.error_code;
			if (drive->error_history_count < 8) {
				drive->error_history_count++;
			}
		}
		drive->previous_error = drive->txpdo.error_code;
		if (drive->emergency_count == 4) {
			drive->emergency_head = (drive->emergency_head + 1U) % 4U;
			drive->emergency_count--;
			if (drive->emergency_dropped != UINT32_MAX) {
				drive->emergency_dropped++;
			}
		}
		uint8_t slot = (drive->emergency_head + drive->emergency_count) % 4U;

		drive->emergencies[slot] = (struct ecat_emergency){
			.code = drive->txpdo.error_code,
			.error_register = drive->actuals.error_register |
				(drive->txpdo.error_code != 0 ? 1U : 0U),
		};
		drive->emergency_count++;
	}
}

int ecat_drive_exchange(const struct ecat_esc *esc, struct ecat_drive *drive,
			const struct ecat_process_image_config *config,
			bool external_fault)
{
	return ecat_drive_exchange_with_fault(
		esc, drive, config,
		external_fault ? ECAT_CIA402_ERR_EXTERNAL_FAULT : 0U);
}

static int drive_exchange(
		const struct ecat_esc *esc, struct ecat_drive *drive,
		const struct ecat_process_image_config *config,
		uint16_t external_error_code, bool safe)
{
	uint8_t rx_data[ECAT_RXPDO_SIZE];
	uint8_t tx_data[ECAT_TXPDO_SIZE];

	if (esc == NULL || drive == NULL || config == NULL) {
		return -EINVAL;
	}

	/* 通过 ESC 读接口调用底层驱动，读取主站下发的 RxPDO 字节。 */
	if (ecat_esc_read(esc, config->rxpdo_address, rx_data,
			  sizeof(rx_data)) != 0) {
		return -EIO;
	}
	/* 解析固定布局的 16 字节，提取控制字、运行模式和目标值。 */
	ecat_rxpdo_unpack(&drive->rxpdo, rx_data);
	/* 根据控制字和故障输入更新 CiA402 状态，并填充实际反馈。 */
	uint16_t control_word = drive->rxpdo.control_word;

	if (safe) {
		drive->rxpdo.control_word = 0;
	}
	ecat_drive_step_with_fault(drive, external_error_code);
	drive->rxpdo.control_word = control_word;
	/* 将状态和反馈打包为 TxPDO，写回 ESC 供主站读取。 */
	ecat_txpdo_pack(&drive->txpdo, tx_data);

	if (ecat_esc_write(esc, config->txpdo_address, tx_data,
			   sizeof(tx_data)) != 0) {
		return -EIO;
	}

	return 0;
}

int ecat_drive_exchange_with_fault(
		const struct ecat_esc *esc, struct ecat_drive *drive,
		const struct ecat_process_image_config *config,
		uint16_t external_error_code)
{
	return drive_exchange(esc, drive, config, external_error_code, false);
}

int ecat_drive_exchange_safe(const struct ecat_esc *esc, struct ecat_drive *drive,
			     const struct ecat_process_image_config *config,
			     uint16_t external_error_code)
{
	return drive_exchange(esc, drive, config, external_error_code, true);
}

int ecat_drive_sdo_read(const struct ecat_drive *drive, uint16_t index,
		       uint8_t subindex, void *data, size_t *length)
{
	if (drive == NULL || data == NULL || length == NULL) {
		return -EINVAL;
	}

	/* 固定 PDO 映射包括第三字节之后的一个预留字节。 */
	if (index == 0x1600U || index == 0x1A00U) {
		static const uint32_t rx_map[] = {
			0x60400010, 0x60600008, 0x00000008, 0x607A0020,
			0x60FF0020, 0x60710010, 0x60720010,
		};
		static const uint32_t tx_map[] = {
			0x60410010, 0x60610008, 0x00000008, 0x60640020,
			0x606C0020, 0x60770010, 0x603F0010,
		};

		if (subindex > 7 || *length < (subindex == 0 ? 1U : 4U)) {
			return -EINVAL;
		}
		if (subindex == 0) {
			*(uint8_t *)data = 7;
			*length = 1;
		} else {
			write_u32(data, index == 0x1600U ? rx_map[subindex - 1] :
				  tx_map[subindex - 1]);
			*length = 4;
		}
		return 0;
	}
	if (index == 0x1C12U || index == 0x1C13U) {
		if (subindex > 1 || *length < (subindex == 0 ? 1U : 2U)) {
			return -EINVAL;
		}
		if (subindex == 0) {
			*(uint8_t *)data = 1;
			*length = 1;
		} else {
			write_u16(data, index == 0x1C12U ? 0x1600U : 0x1A00U);
			*length = 2;
		}
		return 0;
	}

	switch (index) {
	case 0x2001U: /* 厂商诊断记录，计数器饱和而不回绕。 */
		if (subindex == 0 && *length >= 1) {
			*(uint8_t *)data = 5;
			*length = 1;
		} else if (subindex >= 1 && subindex <= 5 && *length >= 4) {
			write_u32(data, subindex == 1 ? drive->sync_missed :
				  subindex == 2 ? drive->sync_overruns :
				  subindex == 3 ? drive->sync_jitter_ns :
				  subindex == 4 ? drive->emergency_dropped : drive->eoe_dropped);
			*length = 4;
		} else {
			return -EINVAL;
		}
		return 0;
	case 0x1003U:
		if (subindex == 0 && *length >= 1) {
			*(uint8_t *)data = drive->error_history_count;
			*length = 1;
		} else if (subindex >= 1 && subindex <= drive->error_history_count && *length >= 4) {
			write_u32(data, drive->error_history[subindex - 1]);
			*length = 4;
		} else {
			return -EINVAL;
		}
		return 0;
	case 0x1000U: /* 设备规范编号：CiA402；具体驱动类别由 ESI 声明。 */
	case 0x6502U:
		if (subindex != 0 || *length < 4) {
			return -EINVAL;
		}
		write_u32(data, index == 0x1000U ? 402U : ECAT_SUPPORTED_MODES);
		*length = 4;
		return 0;
	case 0x1008U:
	case 0x1009U:
	case 0x100AU: {
		const char *name = index == 0x1008U ? "Seagull EtherCAT FOC drive" :
			index == 0x1009U ? "board-defined" : "development";
		size_t size = strlen(name);

		if (subindex != 0 || *length < size) {
			return -EINVAL;
		}
		memcpy(data, name, size);
		*length = size;
		return 0;
	}
	case 0x1018U:
		if (subindex > 4 || *length < (subindex == 0 ? 1U : 4U)) {
			return -EINVAL;
		}
		if (subindex == 0) {
			*(uint8_t *)data = 4;
			*length = 1;
		} else {
			uint32_t identity[] = {drive->identity.vendor_id, drive->identity.product_code,
				drive->identity.revision, drive->identity.serial_number};

			write_u32(data, identity[subindex - 1]);
			*length = 4;
		}
		return 0;
	case 0x1C00U:
		if (subindex > 4 || *length < 1) {
			return -EINVAL;
		}
		*(uint8_t *)data = subindex == 0 ? 4 : subindex;
		*length = 1;
		return 0;
	case 0x1C32U:
	case 0x1C33U:
		if (subindex == 0 && *length >= 1) {
			*(uint8_t *)data = 32;
			*length = 1;
		} else if (subindex == 1 && *length >= 2) {
			write_u16(data, drive->sync_selection_configured ?
				  drive->requested_sync_type : drive->sync_type);
			*length = 2;
		} else if ((subindex == 2 || subindex == 4) && *length >= 4) {
			write_u32(data, subindex == 2 ? drive->cycle_ns : 5U);
			*length = 4;
		} else if (subindex == 12 && *length >= 2) {
			write_u16(data, drive->sync_missed > UINT16_MAX ? UINT16_MAX :
				  (uint16_t)drive->sync_missed);
			*length = 2;
		} else if (subindex == 32 && *length >= 1) {
			*(uint8_t *)data = drive->sync_error;
			*length = 1;
		} else {
			return -EINVAL;
		}
		return 0;
	case 0x605AU:
	case 0x6068U:
	case 0x6066U:
		if (subindex != 0 || *length < 2) {
			return -EINVAL;
		}
		write_u16(data, index == 0x605AU ?
			  (uint16_t)drive->cia402.quick_stop_option_code :
			  index == 0x6066U ? drive->following_error_time_ms : drive->position_window_time_ms);
		*length = 2;
		return 0;
	case 0x6081U:
	case 0x6083U:
	case 0x6084U:
	case 0x6085U:
	case 0x6087U:
	case 0x6067U:
	case 0x6065U:
		if (subindex != 0 || *length < 4) {
			return -EINVAL;
		}
		write_u32(data, index == 0x6081U ? drive->profile_velocity :
			  index == 0x6083U ? drive->profile_acceleration :
			  index == 0x6084U ? drive->profile_deceleration :
			  index == 0x6085U ? drive->quick_stop_deceleration :
			  index == 0x6087U ? drive->torque_slope :
			  index == 0x6065U ? drive->following_error_window : drive->position_window);
		*length = 4;
		return 0;
	case 0x6040U:
	case 0x6071U:
	case 0x6072U:
		if (subindex != 0U || *length < 2U) {
			return -EINVAL;
		}
		write_u16(data, index == 0x6040U ? drive->rxpdo.control_word :
			  index == 0x6071U ? (uint16_t)drive->rxpdo.target_torque :
			  drive->rxpdo.max_torque);
		*length = 2;
		return 0;
	case 0x6060U:
		if (subindex != 0U || *length < 1U) {
			return -EINVAL;
		}
		*(int8_t *)data = drive->rxpdo.mode_of_operation;
		*length = 1;
		return 0;
	case 0x607AU:
	case 0x60FFU:
		if (subindex != 0U || *length < 4U) {
			return -EINVAL;
		}
		write_u32(data, (uint32_t)(index == 0x607AU ?
			  drive->rxpdo.target_position : drive->rxpdo.target_velocity));
		*length = 4;
		return 0;
	case 0x6041U: /* 状态字 */
		if (subindex != 0U || *length < sizeof(uint16_t)) {
			return -EINVAL;
		}
		write_u16(data, drive->txpdo.status_word);
		*length = sizeof(uint16_t);
		return 0;
	case 0x6061U: /* 运行模式显示 */
		if (subindex != 0U || *length < sizeof(int8_t)) {
			return -EINVAL;
		}
		*(int8_t *)data = drive->mode_display;
		*length = sizeof(int8_t);
		return 0;
	case 0x603FU: /* 错误码 */
		if (subindex != 0U || *length < sizeof(uint16_t)) {
			return -EINVAL;
		}
		write_u16(data, drive->txpdo.error_code);
		*length = sizeof(uint16_t);
		return 0;
	case 0x1001U: /* 错误寄存器 */
		if (subindex != 0U || *length < sizeof(uint8_t)) {
			return -EINVAL;
		}
		*(uint8_t *)data = drive->actuals.error_register |
			(drive->txpdo.error_code != 0 ? 1U : 0U);
		*length = sizeof(uint8_t);
		return 0;
	case 0x6064U: /* 实际位置 */
		if (subindex != 0U || *length < sizeof(int32_t)) {
			return -EINVAL;
		}
		write_u32(data, (uint32_t)drive->actuals.position);
		*length = sizeof(int32_t);
		return 0;
	case 0x606CU: /* 实际速度 */
		if (subindex != 0U || *length < sizeof(int32_t)) {
			return -EINVAL;
		}
		write_u32(data, (uint32_t)drive->actuals.velocity);
		*length = sizeof(int32_t);
		return 0;
	case 0x6077U: /* 实际转矩 */
		if (subindex != 0U || *length < sizeof(int16_t)) {
			return -EINVAL;
		}
		write_u16(data, (uint16_t)drive->actuals.torque);
		*length = sizeof(int16_t);
		return 0;
	default:
		return -ENOENT;
	}
}

int ecat_drive_sdo_write(struct ecat_drive *drive, uint16_t index,
			uint8_t subindex, const void *data, size_t length)
{
	if (drive == NULL || data == NULL) {
		return -EINVAL;
	}

	switch (index) {
	case 0x1003U:
		if (subindex != 0 || length != 1) {
			return -EINVAL;
		}
		if (*(const uint8_t *)data != 0) {
			return -ERANGE;
		}
		memset(drive->error_history, 0, sizeof(drive->error_history));
		drive->error_history_count = 0;
		return 0;
	case 0x1C32U:
	case 0x1C33U:
		if (subindex != 1 || length != 2) {
			return -EINVAL;
		}
		if (drive->al_state != 1 && drive->al_state != 2) {
			return -EBUSY;
		}
		if (read_u16(data) != 0 && read_u16(data) != 2) {
			return -ERANGE;
		}
		drive->requested_sync_type = read_u16(data);
		drive->sync_selection_configured = true;
		return 0;
	case 0x605AU:
	case 0x6068U:
	case 0x6066U:
		if (subindex != 0 || length != 2) {
			return -EINVAL;
		}
		if (index == 0x605AU) {
			if (read_u16(data) != 2 && read_u16(data) != 6) {
				return -ERANGE;
			}
			if (drive->cia402.state == ECAT_CIA402_OPERATION_ENABLED ||
			    drive->cia402.state == ECAT_CIA402_QUICK_STOP_ACTIVE) {
				return -EBUSY;
			}
			drive->cia402.quick_stop_option_code = (int16_t)read_u16(data);
		} else if (index == 0x6066U) {
			drive->following_error_time_ms = read_u16(data);
		} else {
			drive->position_window_time_ms = read_u16(data);
		}
		return 0;
	case 0x6081U:
	case 0x6083U:
	case 0x6084U:
	case 0x6085U:
	case 0x6087U:
	case 0x6067U:
	case 0x6065U: {
		if (subindex != 0 || length != 4) {
			return -EINVAL;
		}
		uint32_t value = read_u32(data);

		if (value == 0 && index != 0x6067U && index != 0x6065U) {
			return -ERANGE;
		}
		uint32_t *property = index == 0x6081U ? &drive->profile_velocity :
			index == 0x6083U ? &drive->profile_acceleration :
			index == 0x6084U ? &drive->profile_deceleration :
			index == 0x6085U ? &drive->quick_stop_deceleration :
			index == 0x6087U ? &drive->torque_slope :
			index == 0x6065U ? &drive->following_error_window : &drive->position_window;

		*property = value;
		return 0;
	}
	case 0x6072U: /* 最大转矩 */
		if (subindex != 0U || length != sizeof(uint16_t)) {
			return -EINVAL;
		}
		drive->rxpdo.max_torque = read_u16(data);
		return 0;
	case 0x6040U: /* 控制字 */
		if (subindex != 0U || length != sizeof(uint16_t)) {
			return -EINVAL;
		}
		drive->rxpdo.control_word = read_u16(data);
		return 0;
	case 0x6060U: /* 运行模式 */
		if (subindex != 0U || length != sizeof(int8_t)) {
			return -EINVAL;
		}
		if (!ecat_drive_mode_supported(*(const int8_t *)data)) {
			return -ERANGE;
		}
		drive->rxpdo.mode_of_operation = *(const int8_t *)data;
		return 0;
	case 0x607AU: /* 目标位置 */
		if (subindex != 0U || length != sizeof(int32_t)) {
			return -EINVAL;
		}
		drive->rxpdo.target_position = (int32_t)read_u32(data);
		return 0;
	case 0x60FFU: /* 目标速度 */
		if (subindex != 0U || length != sizeof(int32_t)) {
			return -EINVAL;
		}
		drive->rxpdo.target_velocity = (int32_t)read_u32(data);
		return 0;
	case 0x6071U: /* 目标转矩 */
		if (subindex != 0U || length != sizeof(int16_t)) {
			return -EINVAL;
		}
		drive->rxpdo.target_torque = (int16_t)read_u16(data);
		return 0;
	default:
		return -ENOENT;
	}
}
