/*
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ETHERCAT_LAN9252_H_
#define APP_ETHERCAT_LAN9252_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ecat_esc.h"

/* LAN9252 系统及控制寄存器。 */
#define LAN9252_ID_REV_REG              0x0050U
#define LAN9252_INT_CFG_REG             0x0054U
#define LAN9252_INT_STATUS_REG          0x0058U
#define LAN9252_INT_ENABLE_REG          0x005CU
#define LAN9252_BYTE_TEST_REG           0x0064U
#define LAN9252_HW_CFG_REG              0x0074U
#define LAN9252_RESET_CTL_REG           0x01F8U

/* LAN9252 EtherCAT CSR 接口寄存器。 */
#define LAN9252_CSR_DATA_REG            0x0300U
#define LAN9252_CSR_CMD_REG             0x0304U

/* 通过 CSR 接口访问的 EtherCAT 核心寄存器。 */
#define LAN9252_AL_EVENT_REG            0x0220U
#define LAN9252_AL_EVENT_MASK_REG       0x0204U
#define LAN9252_AL_STATUS_REG           0x0130U
#define LAN9252_AL_STATUS_CODE_REG      0x0134U

#define LAN9252_BYTE_TEST_VALUE         0x87654321UL
#define LAN9252_HW_CFG_READY            (1UL << 27)

struct lan9252_status {
	uint32_t byte_test;
	uint32_t id_revision;
	uint32_t hardware_config;
	uint16_t al_event;
	uint8_t al_status;
	uint16_t al_status_code;
};

/*
 * 初始化板级设备树描述的默认 LAN9252 实例。
 * 板级节点默认禁用，确认实际 SPI、IRQ 和 RESET 接线后再启用。
 */
int lan9252_init(void);

bool lan9252_is_ready(void);
const struct ecat_esc *lan9252_get_esc(void);

/* 地址是 ESC 地址：寄存器 < 0x1000，过程 RAM 为 0x1000～0x1FFF。
 * LAN9252 主机侧系统寄存器由驱动内部 SPI raw 接口访问，不能混用地址空间。
 */
int lan9252_read(uint16_t address, void *data, size_t length);
int lan9252_write(uint16_t address, const void *data, size_t length);

int lan9252_get_status(struct lan9252_status *status);

#endif /* APP_ETHERCAT_LAN9252_H_ */
