/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_OTA_ZEPHYR_H_
#define APP_ECAT_OTA_ZEPHYR_H_
#include "ecat_ota_image.h"
#include "../ethercat/ecat_mailbox.h"
#include "../interfaces/ecat_runtime_hooks.h"

struct ecat_ota_platform_config {
	struct ecat_ota_policy policy;
	uint32_t password;
	/* 由部署流程核实：实际 MCUboot 为 scratch 交换且使用同一可信公钥。
	 * 这不是软件自动探测结果；未核实必须为 false。
	 */
	bool boot_configuration_verified;
	bool persistent_layout_verified; /* 启用持久化时确认应用/MCUboot 分区已经一起迁移。 */
	int (*health_check)(void *context);
	const struct ecat_maintenance_port *maintenance;
	void *context;
};
/* 启动前调用；保留原 SDO/EoE 回调，替换 FoE 文件后端。 */
int ecat_ota_zephyr_init(const struct ecat_ota_platform_config *config,
			 uint32_t vendor, uint32_t product, uint32_t serial,
			 struct ecat_mailbox_ops *mailbox);
/* 将 OTA 作为通用运行时服务绑定到 EtherCAT 组合层。 */
int ecat_ota_zephyr_bind(const struct ecat_ota_platform_config *config,
			uint32_t vendor, uint32_t product, uint32_t serial,
			struct ecat_runtime_hooks *hooks);
/* 仅通信线程调用；读取工作结果、更新维护许可和看门狗。 */
void ecat_ota_zephyr_poll(uint8_t al, bool power, bool stopped);
#endif
