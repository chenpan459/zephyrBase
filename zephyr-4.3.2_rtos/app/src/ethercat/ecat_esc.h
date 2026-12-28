/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * EtherCAT 从站控制器（ESC）的访问接口。
 * 具体读写由选用的 ESC 驱动实现，例如 LAN9252 的 SPI 接口，
 * 或 ET1100 的并行接口。
 */

#ifndef APP_ETHERCAT_ESC_H_
#define APP_ETHERCAT_ESC_H_

#include <stddef.h>
#include <stdint.h>

struct ecat_esc_ops {
	int (*read)(void *context, uint16_t address, void *data, size_t length);
	int (*write)(void *context, uint16_t address, const void *data,
		     size_t length);
};

struct ecat_esc {
	const struct ecat_esc_ops *ops;
	void *context;
};

int ecat_esc_read(const struct ecat_esc *esc, uint16_t address, void *data,
		  size_t length);
int ecat_esc_write(const struct ecat_esc *esc, uint16_t address,
		   const void *data, size_t length);

#endif /* APP_ETHERCAT_ESC_H_ */
