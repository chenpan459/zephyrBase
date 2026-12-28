/*
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ETHERCAT_PDO_H_
#define APP_ETHERCAT_PDO_H_

#include <stdint.h>

#define ECAT_RXPDO_SIZE 16U
#define ECAT_TXPDO_SIZE 16U

struct ecat_rxpdo {
	uint16_t control_word;
	int8_t mode_of_operation;
	int32_t target_position;
	int32_t target_velocity;
	int16_t target_torque;
	uint16_t max_torque;
};

struct ecat_txpdo {
	uint16_t status_word;
	int8_t mode_display;
	int32_t actual_position;
	int32_t actual_velocity;
	int16_t actual_torque;
	uint16_t error_code;
};

void ecat_rxpdo_unpack(struct ecat_rxpdo *pdo, const uint8_t data[ECAT_RXPDO_SIZE]);
void ecat_txpdo_pack(const struct ecat_txpdo *pdo,
		     uint8_t data[ECAT_TXPDO_SIZE]);

#endif /* APP_ETHERCAT_PDO_H_ */
