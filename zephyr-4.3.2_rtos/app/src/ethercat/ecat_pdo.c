/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ecat_pdo.h"

#include <stddef.h>

static uint16_t get_u16(const uint8_t *data)
{
	return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t get_u32(const uint8_t *data)
{
	return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
	       ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static void put_u16(uint8_t *data, uint16_t value)
{
	data[0] = (uint8_t)value;
	data[1] = (uint8_t)(value >> 8);
}

static void put_u32(uint8_t *data, uint32_t value)
{
	data[0] = (uint8_t)value;
	data[1] = (uint8_t)(value >> 8);
	data[2] = (uint8_t)(value >> 16);
	data[3] = (uint8_t)(value >> 24);
}

void ecat_rxpdo_unpack(struct ecat_rxpdo *pdo, const uint8_t data[ECAT_RXPDO_SIZE])
{
	if (pdo == NULL || data == NULL) {
		return;
	}

	/*
	 * 按小端字节序解析项目固定 RxPDO 布局，主站映射需与此一致。
	 * 偏移 0–1 为控制字，2 为运行模式，3 为预留字节，
	 * 4–7 为目标位置，8–11 为目标速度，12–13 为目标转矩，
	 * 14–15 为最大转矩。调用方需提供完整的 ECAT_RXPDO_SIZE 字节。
	 */
	pdo->control_word = get_u16(&data[0]);
	pdo->mode_of_operation = (int8_t)data[2];
	pdo->target_position = (int32_t)get_u32(&data[4]);
	pdo->target_velocity = (int32_t)get_u32(&data[8]);
	pdo->target_torque = (int16_t)get_u16(&data[12]);
	pdo->max_torque = get_u16(&data[14]);
}

void ecat_txpdo_pack(const struct ecat_txpdo *pdo,
		     uint8_t data[ECAT_TXPDO_SIZE])
{
	if (pdo == NULL || data == NULL) {
		return;
	}

	/* 按小端字节序打包状态、模式和实际反馈，预留字节清零。 */
	put_u16(&data[0], pdo->status_word);
	data[2] = (uint8_t)pdo->mode_display;
	data[3] = 0U;
	put_u32(&data[4], (uint32_t)pdo->actual_position);
	put_u32(&data[8], (uint32_t)pdo->actual_velocity);
	put_u16(&data[12], (uint16_t)pdo->actual_torque);
	put_u16(&data[14], pdo->error_code);
}
