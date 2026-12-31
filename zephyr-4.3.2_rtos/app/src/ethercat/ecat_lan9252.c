/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * 基于 LAN9252 的 EtherCAT 周期通信服务。
 *
 * 本文件负责调用 LAN9252 PDI 驱动。过程数据读写调用链如下。
 *
 *   ecat_lan9252_thread()
 *       -> ecat_drive_exchange()
 *       -> ecat_esc_read()/ecat_esc_write()
 *       -> lan9252_read()/lan9252_write()
 *       -> GD32 SPI2 -> LAN9252 双端口 RAM
 *
 * ecat_drive_exchange() 读取 RxPDO 后调用 ecat_rxpdo_unpack() 解析字段，
 * 再更新 CiA402 状态并写回 TxPDO。交换成功且 FOC 已配置时，
 * ecat_lan9252_process_foc_command() 将目标值转换为电流环参考值。
 */

#include "ecat_lan9252.h"

#include <errno.h>
#include <string.h>
#include <math.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>

#include "lan9252.h"
#include "ecat_dc.h"
#include "ecat_al.h"
#include "ecat_sync.h"
#include "ecat_eoe_net.h"

#if DT_NODE_EXISTS(DT_NODELABEL(lan9252))

#define LAN9252_NODE DT_NODELABEL(lan9252)
#define ECAT_DEFAULT_RXPDO \
	DT_PROP_OR(LAN9252_NODE, rxpdo_address, 0x1000)
#define ECAT_DEFAULT_TXPDO \
	DT_PROP_OR(LAN9252_NODE, txpdo_address, 0x1030)
#define ECAT_DEFAULT_CYCLE_US \
	DT_PROP_OR(LAN9252_NODE, cycle_us, 1000)

#if defined(CONFIG_APP_ECAT_OTA_PERSISTENT)
#define ECAT_THREAD_STACK_SIZE 4096U
#else
#define ECAT_THREAD_STACK_SIZE 2048U
#endif
#define ECAT_THREAD_PRIORITY 2

static int maintenance_request(void *context, bool enable)
{
	ARG_UNUSED(context);
	return ecat_lan9252_set_maintenance(enable);
}

struct ecat_lan9252_service {
	struct ecat_drive drive;
	struct ecat_al al;
	bool outputs_valid;
	struct ecat_mailbox mailbox;
	struct ecat_mailbox_ops mailbox_ops;
	uint8_t ethernet_tx[ECAT_EOE_MAX_FRAME];
	size_t ethernet_tx_length;
	struct ecat_process_image_config process_image;
	struct ecat_foc_bridge foc_bridge;
	struct ecat_foc_bridge_config foc_config;
	struct ecat_motor_command_store command_store;
	struct ecat_drive_actuals actuals;
	uint32_t cycle_us;
	struct ecat_output_guard output_guard;
	struct ecat_sync sync;
	struct ecat_identity identity;
	struct ecat_runtime_hooks services;
	struct ecat_maintenance_port maintenance;
	bool identity_configured;
	uint64_t reference_timeout_ns;
	struct ecat_lan9252_status public_status;
	bool use_zephyr_eoe;
	uint32_t loop_overruns, free_run_jitter_ns;
	bool started;
	bool foc_ready;
	bool foc_configured;
	int last_error;
};

static struct ecat_lan9252_service service = {
	.process_image = {
		.rxpdo_address = ECAT_DEFAULT_RXPDO,
		.txpdo_address = ECAT_DEFAULT_TXPDO,
	},
	.cycle_us = ECAT_DEFAULT_CYCLE_US,
};

/* EtherCAT 线程发布控制命令，FOC 中断或任务读取命令。 */
static struct k_spinlock ecat_lan9252_state_lock;
K_SEM_DEFINE(ecat_sync0_sem, 0, 1);
K_MUTEX_DEFINE(ecat_ethernet_lock);
static const struct gpio_dt_spec sync0_gpio =
	GPIO_DT_SPEC_GET_OR(LAN9252_NODE, sync0_gpios, {0});
static struct gpio_callback sync0_callback;

static uint64_t monotonic_ns(void)
{
	return k_cyc_to_ns_floor64(k_cycle_get_64());
}

void ecat_lan9252_sync0_notify(void)
{
	uint64_t now = monotonic_ns();
	k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

	ecat_sync_edge(&service.sync, now);
	k_spin_unlock(&ecat_lan9252_state_lock, key);
	k_sem_give(&ecat_sync0_sem);
}

static void sync0_interrupt(const struct device *port,
			   struct gpio_callback *callback, gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(callback);
	ARG_UNUSED(pins);
	ecat_lan9252_sync0_notify();
}

K_THREAD_STACK_DEFINE(ecat_lan9252_stack, ECAT_THREAD_STACK_SIZE);
static struct k_thread ecat_lan9252_thread_data;

static void ecat_lan9252_notify_power_stage(bool enabled)
{
	k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

	/* 该入口只撤销许可；使能只能由最终 PWM 提交临界区执行。 */
	ARG_UNUSED(enabled);
	ecat_output_guard_revoke(&service.output_guard);
	k_spin_unlock(&ecat_lan9252_state_lock, key);
}

static uint16_t ecat_lan9252_error_from_adc(uint32_t faults)
{
	if ((faults & FOC_ADC_FAULT_INVALID) != 0U) {
		return ECAT_ERROR_CONTROL;
	}
	if ((faults & FOC_ADC_FAULT_OVERCURRENT) != 0U) {
		return ECAT_CIA402_ERR_OVERCURRENT;
	}
	if ((faults & FOC_ADC_FAULT_BUS_UNDERVOLTAGE) != 0U) {
		return ECAT_CIA402_ERR_UNDERVOLTAGE;
	}
	if ((faults & FOC_ADC_FAULT_BUS_OVERVOLTAGE) != 0U) {
		return ECAT_CIA402_ERR_OVERVOLTAGE;
	}
	return ECAT_CIA402_ERR_EXTERNAL_FAULT;
}

static void ecat_lan9252_disable_foc_command(void)
{
	struct ecat_motor_command command = {
		.mode = service.drive.rxpdo.mode_of_operation,
		.supported = false,
		.power_stage_enabled = false,
	};
	k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

	ecat_motor_command_store_publish(&service.command_store, &command, false);
	ecat_output_guard_revoke(&service.output_guard);
	k_spin_unlock(&ecat_lan9252_state_lock, key);
}

static int ecat_lan9252_process_foc_command(void)
{
	struct ecat_motor_command command;
	int ret;

	ret = ecat_foc_bridge_update(
		&service.foc_bridge, &service.drive,
		service.drive.actuals.position,
		service.drive.actuals.velocity,
		&command);
	if (ret != 0) {
		ecat_lan9252_disable_foc_command();
		return ret;
	}

	{
		k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

		ecat_motor_command_store_publish(&service.command_store, &command,
			command.supported && command.power_stage_enabled);
		uint64_t now = monotonic_ns();

		(void)ecat_output_guard_check_time(&service.output_guard, now);
		ecat_output_guard_publish(&service.output_guard,
			command.supported && command.power_stage_enabled);
		service.output_guard.deadline_ns = now + service.reference_timeout_ns;
		k_spin_unlock(&ecat_lan9252_state_lock, key);
	}
	return 0;
}

static void ecat_lan9252_thread(void *arg1, void *arg2, void *arg3)
{
	struct ecat_lan9252_service *ctx = arg1;
	struct ecat_drive_actuals actuals;
	uint16_t external_error_code;
	struct ecat_dc_status dc;
	bool was_operational = false;
	uint64_t free_deadline_ns = 0, previous_reference_ns = 0;
	int foc_ret;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		const struct ecat_esc *esc = lan9252_get_esc();
		int64_t now = k_uptime_get();
		bool cycle_ready = true;
		int dc_ret = ecat_dc_read_status(esc, &dc);
		bool dc_ready = dc_ret == 0;
		uint64_t now_ns = monotonic_ns();
		uint64_t period_ns = dc_ret == 0 && dc.sync0_enabled ?
			dc.cycle_ns : (uint64_t)ctx->cycle_us * 1000;
		k_spinlock_key_t sync_key = k_spin_lock(&ecat_lan9252_state_lock);

		ecat_sync_configure(&ctx->sync, dc_ret == 0 && dc.sync0_enabled ? period_ns : 0);
		ctx->reference_timeout_ns = 3 * period_ns;

		if (dc_ret == 0 && dc.sync0_enabled) {
			cycle_ready = ecat_sync_consume(&ctx->sync);
			dc_ready = ecat_sync_healthy(&ctx->sync, now_ns);
		} else {
			k_sem_reset(&ecat_sync0_sem);
		}
		ctx->drive.sync_missed = ctx->sync.missed;
		ctx->drive.sync_overruns = ctx->sync.overruns > UINT32_MAX - ctx->loop_overruns ?
			UINT32_MAX : ctx->sync.overruns + ctx->loop_overruns;
		ctx->drive.sync_jitter_ns = dc_ret == 0 && dc.sync0_enabled ?
			ctx->sync.max_jitter_ns : ctx->free_run_jitter_ns;
		ctx->drive.sync_error = !dc_ready;
		k_spin_unlock(&ecat_lan9252_state_lock, sync_key);
		ctx->drive.sync_type = dc_ret == 0 && dc.sync0_enabled ? 2 : 0;
		ctx->drive.cycle_ns = (uint32_t)period_ns;
		ctx->foc_bridge.config.dt_s = (float)period_ns * 1e-9f;
		struct ecat_al_inputs al_inputs = {
			.application_ready = ctx->foc_ready && ctx->drive.identity_configured &&
				ctx->output_guard.power != NULL && ctx->output_guard.pwm != NULL &&
				!ctx->output_guard.maintenance,
			.outputs_valid = ctx->outputs_valid,
			.dc_ready = dc_ready,
			.sync_selected = ctx->drive.sync_selection_configured,
			.requested_sync_type = ctx->drive.requested_sync_type,
			.now_ms = (uint64_t)now,
			.boot_supported = ctx->mailbox_ops.file_open != NULL &&
				ctx->mailbox_ops.file_write != NULL &&
				ctx->mailbox_ops.file_finish != NULL,
		};
		int al_ret = ecat_al_poll(&ctx->al, esc, &ctx->process_image, &al_inputs);
		uint8_t al = al_ret == 0 ? ctx->al.state : 0;
		ctx->last_error = al_ret != 0 ? al_ret : dc_ret;
		ctx->drive.al_state = al;

		if (al_ret != 0 || dc_ret != 0 || !dc_ready ||
		    !ecat_al_outputs_allowed(&ctx->al)) {
			cycle_ready = false;
			ecat_lan9252_disable_foc_command();
		}
		ctx->mailbox.boot_mode = al == ECAT_AL_BOOT;
		k_spinlock_key_t ota_key = k_spin_lock(&ecat_lan9252_state_lock);
		bool ota_power = ctx->output_guard.enabled;
		float ota_speed = (float)ctx->actuals.velocity * ctx->foc_config.velocity_unit_to_rad_s;
		bool ota_stopped = isfinite(ota_speed) &&
			fabsf(ota_speed) <= ctx->foc_config.stopped_speed_rad_s;

		k_spin_unlock(&ecat_lan9252_state_lock, ota_key);
		if (ctx->services.poll != NULL) {
			ctx->services.poll(ctx->services.context, al, ota_power, ota_stopped);
		}
		if (ctx->use_zephyr_eoe) {
			ecat_eoe_net_set_link((al == 2 || al == 4 || al == 8) &&
				ctx->al.error_code == 0);
		}

		/* 邮箱在 PRE-OP 就工作，不能放进 OP 专用分支。 */
		if (al == 2 || al == 4 || al == 8 || al == 3) {
			int mbx_ret = ecat_mailbox_poll(&ctx->mailbox, esc, (uint64_t)now);

			if (mbx_ret != 0 && mbx_ret != -EAGAIN) {
				ctx->last_error = mbx_ret;
			}
		} else {
			ecat_mailbox_reset(&ctx->mailbox);
		}
		if (k_mutex_lock(&ecat_ethernet_lock, K_NO_WAIT) == 0) {
			if (ctx->ethernet_tx_length != 0 &&
			    ecat_mailbox_queue_ethernet(&ctx->mailbox, ctx->ethernet_tx,
						 ctx->ethernet_tx_length) == 0) {
				ctx->ethernet_tx_length = 0;
			}
			k_mutex_unlock(&ecat_ethernet_lock);
		}
		/* 在自旋锁保护下复制反馈，避免 ADC 或编码器中断同时修改数据。 */
		{
			k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

			actuals = ctx->actuals;
			external_error_code = ctx->output_guard.fault_code;
			ctx->drive.voltage_enabled = ctx->output_guard.enabled;
			k_spin_unlock(&ecat_lan9252_state_lock, key);
		}
		ecat_drive_set_actuals(&ctx->drive, &actuals);

		if (ecat_al_outputs_allowed(&ctx->al) && al_ret == 0 && cycle_ready) {
			ctx->last_error = ecat_drive_exchange_with_fault(
				lan9252_get_esc(), &ctx->drive,
				&ctx->process_image,
				external_error_code);
			if (ctx->last_error == 0 && ctx->foc_ready) {
				uint64_t reference_ns = monotonic_ns();

				if (!dc.sync0_enabled && previous_reference_ns != 0) {
					uint64_t elapsed = reference_ns - previous_reference_ns;
					uint64_t jitter = elapsed > period_ns ? elapsed - period_ns :
						period_ns - elapsed;

					if (jitter > ctx->free_run_jitter_ns) {
						ctx->free_run_jitter_ns = jitter > UINT32_MAX ?
							UINT32_MAX : (uint32_t)jitter;
					}
					ctx->foc_bridge.config.dt_s = (float)elapsed * 1e-9f;
				}
				previous_reference_ns = reference_ns;
				/*
				 * ecat_drive_exchange() 已完成 RxPDO 字节解析和状态更新。
				 * 此处根据驱动状态、运行模式和目标值计算 Id/Iq 参考值，
				 * 并发布给 FOC 电流环中断或任务。
				 */
				foc_ret = ecat_lan9252_process_foc_command();
				if (foc_ret != 0) {
					ctx->last_error = foc_ret;
				}
			} else {
				ctx->outputs_valid = false;
				ecat_lan9252_disable_foc_command();
			}
		} else if (al != ECAT_AL_OP || ctx->al.error_code != 0) {
			if (was_operational) {
				/* 离开 OP 后不保留旧的运行使能，重新走 CiA402 启动序列。 */
				ctx->drive.rxpdo.control_word = 0;
				ecat_drive_step_with_fault(&ctx->drive, external_error_code);
			}
			ecat_lan9252_notify_power_stage(false);
			ecat_foc_bridge_reset(&ctx->foc_bridge);
			ecat_lan9252_disable_foc_command();
			if (al == ECAT_AL_SAFEOP && ctx->al.error_code == 0) {
				uint8_t events[4];
				int ret = ecat_esc_read(esc, 0x0220, events, sizeof(events));

				if (ret == 0) {
					ret = ecat_drive_exchange_safe(esc, &ctx->drive,
						&ctx->process_image, external_error_code);
				}
				if (ret != 0) {
					ctx->outputs_valid = false;
					ctx->last_error = ret;
				} else if ((events[1] & 4U) != 0) {
					ctx->outputs_valid = true;
				}
			} else {
				ctx->outputs_valid = false;
			}
		}
		was_operational = al_ret == 0 && ecat_al_outputs_allowed(&ctx->al);
		if (!was_operational) {
			previous_reference_ns = 0;
		}
		k_spinlock_key_t status_key = k_spin_lock(&ecat_lan9252_state_lock);

		ctx->public_status = (struct ecat_lan9252_status){
			.al_state = al, .al_error = ctx->al.error_code,
			.fault_code = ctx->drive.txpdo.error_code,
			.last_error = ctx->last_error,
			.configured = ctx->foc_ready && ctx->drive.identity_configured &&
				ctx->output_guard.power != NULL && ctx->output_guard.pwm != NULL,
			.missed_cycles = ctx->sync.missed, .overruns = ctx->drive.sync_overruns,
			.max_jitter_ns = ctx->drive.sync_jitter_ns,
		};
		k_spin_unlock(&ecat_lan9252_state_lock, status_key);
		if (dc_ret == 0 && dc.sync0_enabled) {
			free_deadline_ns = 0;
			/* 给邮箱保留周期服务机会；真正 PDO 交换由 SYNC0 信号触发。 */
			(void)k_sem_take(&ecat_sync0_sem, K_USEC(ctx->cycle_us));
		} else {
			uint64_t sleep_from = monotonic_ns();

			free_deadline_ns = ecat_sync_next_deadline(free_deadline_ns, sleep_from,
				period_ns, &ctx->loop_overruns);
			k_sleep(K_NSEC(free_deadline_ns - sleep_from));
		}
	}
}

int ecat_lan9252_start(void)
{
	int ret;

	if (service.started) {
		return 0;
	}
	if (service.cycle_us == 0 || service.cycle_us > UINT32_MAX / 1000U) {
		return -EINVAL;
	}

	ret = lan9252_init();
	if (ret != 0) {
		return ret;
	}

	ecat_motor_command_store_init(&service.command_store);
	ecat_drive_init(&service.drive);
	if (service.identity_configured) {
		(void)ecat_drive_set_identity(&service.drive, &service.identity);
	}
	ecat_al_init(&service.al);
	ecat_mailbox_init(&service.mailbox, &service.drive, &service.mailbox_ops);
	if (sync0_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&sync0_gpio)) {
			return -ENODEV;
		}
		ret = gpio_pin_configure_dt(&sync0_gpio, GPIO_INPUT);
		if (ret != 0) {
			return ret;
		}
		gpio_init_callback(&sync0_callback, sync0_interrupt, BIT(sync0_gpio.pin));
		ret = gpio_add_callback(sync0_gpio.port, &sync0_callback);
		if (ret != 0) {
			return ret;
		}
		ret = gpio_pin_interrupt_configure_dt(&sync0_gpio, GPIO_INT_EDGE_TO_ACTIVE);
		if (ret != 0) {
			return ret;
		}
	}
	if (service.foc_configured) {
		ret = ecat_foc_bridge_init(&service.foc_bridge,
					   &service.foc_config);
		if (ret != 0) {
			return ret;
		}
		service.foc_ready = true;
		ret = ecat_foc_bridge_configure_drive(&service.drive, &service.foc_config);
		if (ret != 0) {
			return ret;
		}
	}
	ecat_lan9252_disable_foc_command();
	service.last_error = 0;
	service.started = true;

	k_thread_create(&ecat_lan9252_thread_data, ecat_lan9252_stack,
				K_THREAD_STACK_SIZEOF(ecat_lan9252_stack),
				ecat_lan9252_thread, &service, NULL, NULL,
				ECAT_THREAD_PRIORITY, 0, K_NO_WAIT);

	return 0;
}

int ecat_lan9252_configure_identity(const struct ecat_identity *identity)
{
	struct ecat_drive check;

	if (service.started) {
		return -EBUSY;
	}
	if (identity == NULL || ecat_drive_set_identity(&check, identity) != 0) {
		return -EINVAL;
	}
	service.identity = *identity;
	service.identity_configured = true;
	return 0;
}

int ecat_lan9252_initialize(const struct ecat_lan9252_config *config)
{
	struct ecat_drive check;
	int ret;

	if (config == NULL || config->power == NULL || config->pwm == NULL) {
		return -EINVAL;
	}
#if defined(CONFIG_APP_ECAT_OTA)
	if (config->services == NULL || config->services->bind_mailbox == NULL ||
	    config->services->poll == NULL) {
		return -EINVAL;
	}
#endif
	if (service.started) {
		return -EBUSY;
	}
	ecat_drive_init(&check);
	if (ecat_drive_set_identity(&check, &config->identity) != 0 ||
	    ecat_foc_bridge_configure_drive(&check, &config->foc) != 0) {
		return -EINVAL;
	}
	uint16_t rx = config->rxpdo_address == 0 ? ECAT_DEFAULT_RXPDO : config->rxpdo_address;
	uint16_t tx = config->txpdo_address == 0 ? ECAT_DEFAULT_TXPDO : config->txpdo_address;

	ret = ecat_lan9252_set_process_image(rx, tx);
	if (ret != 0) {
		return ret;
	}
	ret = ecat_lan9252_configure_identity(&config->identity);
	if (ret == 0) {
		ret = ecat_lan9252_configure_foc(&config->foc);
	}
	if (ret == 0) {
		ret = ecat_lan9252_set_power_stage_callback(config->power, config->power_context);
	}
	if (ret == 0) {
		ret = ecat_lan9252_set_pwm_callback(config->pwm, config->pwm_context);
	}
	if (ret == 0) {
		struct ecat_mailbox_ops mailbox = config->mailbox;
		service.services = config->services != NULL ? *config->services :
			(struct ecat_runtime_hooks){0};
		service.maintenance = (struct ecat_maintenance_port){
			.set = maintenance_request,
			.context = NULL};

		if (config->use_zephyr_eoe) {
			ret = ecat_eoe_net_configure(config->eoe_mac);
			mailbox.ethernet_receive = ecat_eoe_net_receive;
		}
		if (ret == 0) {
			if (service.services.bind_mailbox != NULL) {
				ret = service.services.bind_mailbox(service.services.context, &mailbox,
					&service.maintenance);
			}
		}
		if (ret == 0) {
			ret = ecat_lan9252_configure_mailbox(&mailbox);
			service.use_zephyr_eoe = config->use_zephyr_eoe;
		}
	}
	return ret != 0 ? ret : ecat_lan9252_start();
}

int ecat_lan9252_set_maintenance(bool enable)
{
	k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);
	float speed = (float)service.actuals.velocity * service.foc_config.velocity_unit_to_rad_s;

	if (enable && (service.output_guard.enabled || !isfinite(speed) ||
	    fabsf(speed) > service.foc_config.stopped_speed_rad_s)) {
		k_spin_unlock(&ecat_lan9252_state_lock, key);
		return -EBUSY;
	}
	service.output_guard.maintenance = enable;
	ecat_output_guard_revoke(&service.output_guard);
	struct ecat_motor_command command = {
		.mode = service.drive.rxpdo.mode_of_operation,
		.supported = false,
		.power_stage_enabled = false,
	};
	ecat_motor_command_store_publish(&service.command_store, &command, false);
	service.drive.rxpdo.control_word = 0;
	k_spin_unlock(&ecat_lan9252_state_lock, key);
	return 0;
}

int ecat_lan9252_get_status(struct ecat_lan9252_status *status)
{
	if (status == NULL) {
		return -EINVAL;
	}
	k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

	*status = service.public_status;
	status->power_enabled = service.output_guard.enabled;
	if (service.output_guard.fault_code != 0) {
		status->fault_code = service.output_guard.fault_code;
	}
	k_spin_unlock(&ecat_lan9252_state_lock, key);
	return service.started ? 0 : -EAGAIN;
}

int ecat_lan9252_configure_mailbox(const struct ecat_mailbox_ops *ops)
{
	if (ops == NULL) {
		return -EINVAL;
	}
	if (service.started) {
		return -EBUSY;
	}
	service.mailbox_ops = *ops;
	return 0;
}

int ecat_lan9252_send_ethernet(const uint8_t *frame, size_t length)
{
	if (frame == NULL || length < 14 || length > ECAT_EOE_MAX_FRAME) {
		return -EINVAL;
	}
	if (!service.started) {
		return -ENODEV;
	}
	if (k_mutex_lock(&ecat_ethernet_lock, K_NO_WAIT) != 0) {
		return -EBUSY;
	}
	if (service.ethernet_tx_length != 0) {
		k_mutex_unlock(&ecat_ethernet_lock);
		return -EBUSY;
	}
	memcpy(service.ethernet_tx, frame, length);
	service.ethernet_tx_length = length;
	k_mutex_unlock(&ecat_ethernet_lock);
	return 0;
}

void ecat_lan9252_set_actuals(const struct ecat_drive_actuals *actuals)
{
	if (actuals != NULL) {
		k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

		service.actuals = *actuals;
		k_spin_unlock(&ecat_lan9252_state_lock, key);
	}
}

void ecat_lan9252_set_external_fault(bool fault)
{
	ecat_lan9252_set_external_fault_code(
		fault ? ECAT_CIA402_ERR_EXTERNAL_FAULT : 0U);
}

void ecat_lan9252_set_external_fault_code(uint16_t error_code)
{
	k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

	ecat_output_guard_fault(&service.output_guard, error_code);
	k_spin_unlock(&ecat_lan9252_state_lock, key);
}

int ecat_lan9252_set_power_stage_callback(
	 ecat_lan9252_power_stage_callback_t callback, void *context)
{
	if (service.started) {
		return -EBUSY;
	}
	k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);

	service.output_guard.power = callback;
	service.output_guard.power_context = context;
	ecat_output_guard_revoke(&service.output_guard);
	k_spin_unlock(&ecat_lan9252_state_lock, key);
	return 0;
}

int ecat_lan9252_set_pwm_callback(ecat_lan9252_pwm_callback_t callback,
					  void *context)
{
	if (service.started) {
		return -EBUSY;
	}
	service.output_guard.pwm = callback;
	service.output_guard.pwm_context = context;
	return 0;
}

static int get_foc_snapshot(struct ecat_motor_command *command, uint32_t *generation)
{
	k_spinlock_key_t key;
	bool valid, store_valid;
	int ret;

	if (command == NULL) {
		return -EINVAL;
	}
	key = k_spin_lock(&ecat_lan9252_state_lock);
	(void)ecat_output_guard_check_time(&service.output_guard, monotonic_ns());
	ret = ecat_motor_command_store_read(&service.command_store, command,
		&store_valid);
	valid = ret == 0 && store_valid;
	valid = valid && service.output_guard.fault_code == 0 &&
		service.output_guard.permitted;
	if (generation != NULL) {
		*generation = service.output_guard.generation;
	}
	k_spin_unlock(&ecat_lan9252_state_lock, key);
	return ret != 0 ? ret : (valid ? 0 : -EAGAIN);
}

int ecat_lan9252_get_foc_command(struct ecat_motor_command *command)
{
	return get_foc_snapshot(command, NULL);
}

int ecat_lan9252_foc_current_update(
	struct foc_current_controller *controller,
	const struct foc_adc_sample *sample,
	float electrical_angle_rad,
	struct foc_current_control_output *output)
{
	struct ecat_motor_command command;
	uint32_t generation;
	int ret;

	if (controller == NULL || sample == NULL || output == NULL) {
		ecat_lan9252_set_external_fault_code(ECAT_ERROR_CONTROL);
		return -EINVAL;
	}
	if (!isfinite(controller->dt_s) || controller->dt_s <= 0 || controller->dt_s > 1 ||
	    5.0 * (double)controller->dt_s * 1e9 < 1.0) {
		ecat_lan9252_set_external_fault_code(ECAT_ERROR_CONTROL);
		return -EINVAL;
	}
	*output = (struct foc_current_control_output){0};

	/* 优先处理采样中报告的硬件故障，再使用网络下发的电流参考值。 */
	if (sample->faults != 0U) {
		ecat_lan9252_set_external_fault_code(
			ecat_lan9252_error_from_adc(sample->faults));
		foc_current_controller_reset(controller);
		ecat_lan9252_notify_power_stage(false);
		return -EFAULT;
	}

	ret = get_foc_snapshot(&command, &generation);
	if (ret != 0 || !command.power_stage_enabled || !command.supported) {
		foc_current_controller_reset(controller);
		ecat_lan9252_notify_power_stage(false);
		return ret != 0 ? ret : -EACCES;
	}

	ret = foc_current_controller_update(
		controller, sample->ia_a, sample->ib_a, sample->ic_a,
		electrical_angle_rad, command.id_reference_a,
		command.iq_reference_a, sample->bus_voltage_v, output);
	if (ret != 0) {
		ecat_lan9252_set_external_fault_code(ECAT_ERROR_CONTROL);
		return ret;
	}
	/* 故障检查、代次检查、PWM 写入和栅极使能必须不可分割。 */
	k_spinlock_key_t key = k_spin_lock(&ecat_lan9252_state_lock);
	uint64_t timeout_ns = (uint64_t)(5.0 * (double)controller->dt_s * 1e9);

	if (service.output_guard.enabled &&
	    service.output_guard.current_loop_timeout_ns != timeout_ns) {
		ecat_output_guard_fault(&service.output_guard, ECAT_ERROR_CONTROL);
		k_spin_unlock(&ecat_lan9252_state_lock, key);
		foc_current_controller_reset(controller);
		return -EINVAL;
	}
	service.output_guard.current_loop_timeout_ns = timeout_ns;

	ret = ecat_output_guard_apply(&service.output_guard, generation, &output->duty,
				      monotonic_ns());
	k_spin_unlock(&ecat_lan9252_state_lock, key);
	if (ret != 0) {
		foc_current_controller_reset(controller);
	}
	return ret;
}

int ecat_lan9252_configure_foc(
	const struct ecat_foc_bridge_config *config)
{
	struct ecat_drive check;
	int ret;

	if (config == NULL) {
		return -EINVAL;
	}

	if (service.started) {
		return -EBUSY;
	}
	ecat_drive_init(&check);
	ret = ecat_foc_bridge_configure_drive(&check, config);
	if (ret != 0) {
		return ret;
	}
	service.foc_config = *config;
	service.foc_configured = true;
	return 0;
}

int ecat_lan9252_set_process_image(uint16_t rxpdo_address,
				   uint16_t txpdo_address)
{
	if (rxpdo_address < 0x1000U ||
	    (uint32_t)rxpdo_address + 3U * ECAT_RXPDO_SIZE > txpdo_address ||
	    (uint32_t)txpdo_address + 3U * ECAT_TXPDO_SIZE > 0x2000U) {
		return -EINVAL;
	}

	if (service.started) {
		return -EBUSY;
	}
	service.process_image = (struct ecat_process_image_config){
		.rxpdo_address = rxpdo_address,
		.txpdo_address = txpdo_address,
	};
	return 0;
}

const struct ecat_drive *ecat_lan9252_get_drive(void)
{
	return &service.drive;
}

#else

int ecat_lan9252_set_maintenance(bool enable)
{
	ARG_UNUSED(enable);
	return -ENODEV;
}

int ecat_lan9252_configure_identity(const struct ecat_identity *identity)
{
	ARG_UNUSED(identity);
	return -ENODEV;
}

int ecat_lan9252_initialize(const struct ecat_lan9252_config *config)
{
	ARG_UNUSED(config);
	return -ENODEV;
}

int ecat_lan9252_get_status(struct ecat_lan9252_status *status)
{
	if (status != NULL) {
		*status = (struct ecat_lan9252_status){0};
	}
	return -ENODEV;
}

void ecat_lan9252_sync0_notify(void)
{
}

int ecat_lan9252_configure_mailbox(const struct ecat_mailbox_ops *ops)
{
	ARG_UNUSED(ops);
	return -ENODEV;
}

int ecat_lan9252_send_ethernet(const uint8_t *frame, size_t length)
{
	ARG_UNUSED(frame);
	ARG_UNUSED(length);
	return -ENODEV;
}

int ecat_lan9252_start(void)
{
	return -ENODEV;
}

void ecat_lan9252_set_actuals(const struct ecat_drive_actuals *actuals)
{
	ARG_UNUSED(actuals);
}

void ecat_lan9252_set_external_fault(bool fault)
{
	ARG_UNUSED(fault);
}

void ecat_lan9252_set_external_fault_code(uint16_t error_code)
{
	ARG_UNUSED(error_code);
}

int ecat_lan9252_set_power_stage_callback(
	 ecat_lan9252_power_stage_callback_t callback, void *context)
{
	ARG_UNUSED(callback);
	ARG_UNUSED(context);
	return -ENODEV;
}

int ecat_lan9252_set_pwm_callback(ecat_lan9252_pwm_callback_t callback,
					  void *context)
{
	ARG_UNUSED(callback);
	ARG_UNUSED(context);
	return -ENODEV;
}

int ecat_lan9252_get_foc_command(struct ecat_motor_command *command)
{
	ARG_UNUSED(command);
	return -ENODEV;
}

int ecat_lan9252_foc_current_update(
	struct foc_current_controller *controller,
	const struct foc_adc_sample *sample,
	float electrical_angle_rad,
	struct foc_current_control_output *output)
{
	ARG_UNUSED(controller);
	ARG_UNUSED(sample);
	ARG_UNUSED(electrical_angle_rad);
	ARG_UNUSED(output);
	return -ENODEV;
}

int ecat_lan9252_configure_foc(
	const struct ecat_foc_bridge_config *config)
{
	ARG_UNUSED(config);
	return -ENODEV;
}

int ecat_lan9252_set_process_image(uint16_t rxpdo_address,
				   uint16_t txpdo_address)
{
	ARG_UNUSED(rxpdo_address);
	ARG_UNUSED(txpdo_address);
	return -ENODEV;
}

const struct ecat_drive *ecat_lan9252_get_drive(void)
{
	return NULL;
}

#endif
