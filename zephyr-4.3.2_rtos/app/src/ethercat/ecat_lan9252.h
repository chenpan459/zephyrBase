/*
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef APP_ETHERCAT_LAN9252_SERVICE_H_
#define APP_ETHERCAT_LAN9252_SERVICE_H_

#include <stdbool.h>
#include <stdint.h>

#include "ecat_drive.h"
#include "ecat_foc_bridge.h"
#include "ecat_mailbox.h"
#include "ecat_output_guard.h"
#include "../foc/foc_adc.h"
#include "../interfaces/ecat_runtime_hooks.h"
#include "../interfaces/ecat_motor_snapshot.h"

typedef ecat_power_callback_t ecat_lan9252_power_stage_callback_t;
typedef ecat_pwm_callback_t ecat_lan9252_pwm_callback_t;

struct ecat_lan9252_config {
	struct ecat_identity identity;
	struct ecat_foc_bridge_config foc;
	struct ecat_mailbox_ops mailbox;
	ecat_power_callback_t power;
	ecat_pwm_callback_t pwm;
	void *power_context, *pwm_context;
	bool use_zephyr_eoe;
	uint8_t eoe_mac[6];
	uint16_t rxpdo_address, txpdo_address; /* 两者为 0 时使用设备树值。 */
	/* 由应用组合层注入；EtherCAT 不依赖具体 OTA/诊断服务。 */
	const struct ecat_runtime_hooks *services;
};

struct ecat_lan9252_status {
	uint8_t al_state;
	uint16_t al_error, fault_code;
	bool configured, power_enabled;
	uint32_t missed_cycles, overruns, max_jitter_ns;
	int last_error;
};

/* 板级提供实际配置；默认弱实现返回 -ENOSYS，不编造参数或接线。 */
int ecat_board_get_configuration(struct ecat_lan9252_config *config);
int ecat_lan9252_initialize(const struct ecat_lan9252_config *config);
int ecat_lan9252_configure_identity(const struct ecat_identity *identity);
int ecat_lan9252_get_status(struct ecat_lan9252_status *status);
/* 通信线程的维护接口；加锁撤销旧 PWM 许可，解除时不恢复旧命令。 */
int ecat_lan9252_set_maintenance(bool enable);

/*
 * 启动基于 LAN9252 的 EtherCAT 周期通信线程。
 * 启动前调用 ecat_lan9252_configure_foc() 配置电机单位换算和控制参数，
 * 以启用 FOC 参考值转换。未配置时，服务保持 FOC 命令无效。
 */
int ecat_lan9252_start(void);

/* 启动前注册 FoE 文件后端和 EoE 接收函数，回调运行在通信线程。 */
int ecat_lan9252_configure_mailbox(const struct ecat_mailbox_ops *ops);
/* 从任务调用；忙时返回 -EBUSY，由调用者稍后重试。 */
int ecat_lan9252_send_ethernet(const uint8_t *frame, size_t length);
/* 无 sync0-gpios 时可由板级 SYNC0 ISR 调用。禁止在 ISR 内执行 SPI。 */
void ecat_lan9252_sync0_notify(void);

/*
 * 设置周期 PDO 交换使用的本地 ESC 双端口 RAM 地址。
 * 地址需要与 EtherCAT 主站配置的 SyncManager/PDO 布局以及
 * SII/ESI 描述一致。
 */
int ecat_lan9252_set_process_image(uint16_t rxpdo_address,
				   uint16_t txpdo_address);

/* 更新 CSP/CSV/CST 目标转换所需的实际反馈数据。 */
void ecat_lan9252_set_actuals(const struct ecat_drive_actuals *actuals);

/* 将 ADC 或栅极驱动器故障传递给 CiA402 状态机。 */
void ecat_lan9252_set_external_fault(bool fault);

/* 传递具体 CiA402 错误码；传入 0 表示外部故障已解除。 */
void ecat_lan9252_set_external_fault_code(uint16_t error_code);

/* 回调位于 IRQ/SMP 临界区内，必须非阻塞、有界，且不能重入 EtherCAT API。 */
int ecat_lan9252_set_power_stage_callback(
		ecat_lan9252_power_stage_callback_t callback, void *context);
int ecat_lan9252_set_pwm_callback(ecat_lan9252_pwm_callback_t callback,
					  void *context);

/* 获取最新解析并转换的 EtherCAT 控制命令，供 FOC 电流环使用。 */
int ecat_lan9252_get_foc_command(struct ecat_motor_command *command);

/*
 * 使用最新的 EtherCAT 参考值执行一次 FOC 电流环计算。
 * 注册 PWM 回调时由回调提交占空比，否则仅返回结果供调用方使用。
 * 返回错误时，调用方必须关闭栅极驱动器。
 */
int ecat_lan9252_foc_current_update(
	struct foc_current_controller *controller,
	const struct foc_adc_sample *sample,
	float electrical_angle_rad,
	struct foc_current_control_output *output);

/* 在启动服务前配置电机单位换算系数和速度环参数。 */
int ecat_lan9252_configure_foc(
	const struct ecat_foc_bridge_config *config);

/* 调试用内部对象，不是并发快照；其他任务查询诊断请使用 get_status()。 */
const struct ecat_drive *ecat_lan9252_get_drive(void);

#endif /* APP_ETHERCAT_LAN9252_SERVICE_H_ */
