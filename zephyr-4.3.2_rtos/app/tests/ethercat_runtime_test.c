/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "ecat_output_guard.h"
#include "ecat_sync.h"
#include "ecat_foc_bridge.h"
#include "ecat_od.h"
#include "ecat_foe_store.h"

static struct ecat_output_guard guard;
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t fault_barrier;
static bool gate_on;
static unsigned int pwm_calls, enables;
static int pwm_error;

static void power(bool enabled, void *context)
{
	(void)context;
	gate_on = enabled;
	if (enabled) {
		assert(pwm_calls > 0);
		enables++;
	}
}

static int pwm(const struct foc_duty_cycle *duty, void *context)
{
	(void)context;
	assert(isfinite(duty->a));
	pwm_calls++;
	return pwm_error;
}

static const struct foc_duty_cycle duty = {.a = 0.2f, .b = 0.3f, .c = 0.4f};

static void *interrupted_current_loop(void *context)
{
	(void)context;
	assert(pthread_mutex_lock(&gate_lock) == 0);
	uint32_t generation = guard.generation;
	assert(pthread_mutex_unlock(&gate_lock) == 0);
	/* 暂停在“参考值已经读取、PWM 尚未提交”的真实竞态窗口。 */
	(void)pthread_barrier_wait(&fault_barrier);
	(void)pthread_barrier_wait(&fault_barrier);
	assert(pthread_mutex_lock(&gate_lock) == 0);
	assert(ecat_output_guard_apply(&guard, generation, &duty, 10) == -EACCES);
	assert(!gate_on);
	assert(pthread_mutex_unlock(&gate_lock) == 0);
	return NULL;
}

static void guard_test(void)
{
	guard = (struct ecat_output_guard){.power = power, .pwm = pwm};
	ecat_output_guard_publish(&guard, true);
	uint32_t generation = guard.generation;

	assert(ecat_output_guard_apply(&guard, generation, &duty, 1) == 0 && gate_on);
	assert(pthread_barrier_init(&fault_barrier, NULL, 2) == 0);
	pthread_t thread;

	assert(pthread_create(&thread, NULL, interrupted_current_loop, NULL) == 0);
	(void)pthread_barrier_wait(&fault_barrier);
	assert(pthread_mutex_lock(&gate_lock) == 0);
	ecat_output_guard_fault(&guard, 0x2310);
	assert(!gate_on);
	assert(pthread_mutex_unlock(&gate_lock) == 0);
	(void)pthread_barrier_wait(&fault_barrier);
	assert(pthread_join(thread, NULL) == 0);
	assert(pthread_barrier_destroy(&fault_barrier) == 0);
	assert(enables == 1);
	ecat_output_guard_fault(&guard, 0);
	assert(ecat_output_guard_apply(&guard, guard.generation, &duty, 11) == -EACCES);
	ecat_output_guard_publish(&guard, true);
	generation = guard.generation;
	ecat_output_guard_publish(&guard, true);
	assert(ecat_output_guard_apply(&guard, generation, &duty, 12) == -EAGAIN);
	assert(!gate_on);
	assert(ecat_output_guard_apply(&guard, guard.generation, &duty, 12) == 0);
	pwm_error = -EIO;
	assert(ecat_output_guard_apply(&guard, guard.generation, &duty, 13) == -EIO);
	assert(!gate_on && guard.fault_code == ECAT_ERROR_POWER_STAGE);
	pwm_error = 0;
	ecat_output_guard_fault(&guard, 0);
	ecat_output_guard_publish(&guard, true);
	guard.deadline_ns = 20;
	assert(ecat_output_guard_apply(&guard, guard.generation, &duty, 21) == -EACCES);
	assert(guard.fault_code == ECAT_ERROR_REFERENCE_TIMEOUT && !gate_on);
	ecat_output_guard_fault(&guard, 0);
	ecat_output_guard_publish(&guard, true);
	struct foc_duty_cycle invalid = duty;

	invalid.a = NAN;
	guard.deadline_ns = 0;
	assert(ecat_output_guard_apply(&guard, guard.generation, &invalid, 22) == -EINVAL);
	assert(!gate_on && guard.fault_code == ECAT_ERROR_CONTROL);
	ecat_output_guard_fault(&guard, 0);
	ecat_output_guard_publish(&guard, true);
	guard.current_loop_timeout_ns = 10;
	assert(ecat_output_guard_apply(&guard, guard.generation, &duty, 100) == 0);
	assert(!ecat_output_guard_check_time(&guard, 111));
	assert(!gate_on && guard.fault_code == ECAT_ERROR_CURRENT_TIMEOUT);
	ecat_output_guard_fault(&guard, 0);
	guard.maintenance = true;
	ecat_output_guard_publish(&guard, true);
	assert(!guard.permitted);
	assert(ecat_output_guard_apply(&guard, guard.generation, &duty, 112) == -EACCES);
	ecat_output_guard_fault(&guard, 0); /* 故障复位不能清除维护锁。 */
	assert(guard.maintenance && !gate_on);
	guard.maintenance = false;
	assert(ecat_output_guard_apply(&guard, guard.generation, &duty, 113) == -EACCES);
}

static void synchronization_test(void)
{
	struct ecat_sync sync = {0};

	ecat_sync_configure(&sync, 1000000);
	assert(!ecat_sync_healthy(&sync, 0));
	ecat_sync_edge(&sync, 1000000);
	assert(ecat_sync_consume(&sync) && ecat_sync_healthy(&sync, 1100000));
	ecat_sync_edge(&sync, 2000000);
	ecat_sync_edge(&sync, 3000000);
	assert(ecat_sync_consume(&sync) && sync.overruns == 1);
	assert(!ecat_sync_healthy(&sync, 3100000));
	ecat_sync_edge(&sync, 4000000);
	assert(ecat_sync_consume(&sync) && ecat_sync_healthy(&sync, 4100000));
	ecat_sync_edge(&sync, 7000000);
	assert(sync.missed == 2 && sync.max_jitter_ns == 2000000);
	assert(!ecat_sync_healthy(&sync, 7000001));
	ecat_sync_edge(&sync, 8000000);
	(void)ecat_sync_consume(&sync);
	assert(!ecat_sync_healthy(&sync, 12000000));
	ecat_sync_configure(&sync, 2000000);
	assert(!sync.seen && sync.missed == 0);
	uint32_t overruns = 0;
	uint64_t deadline = ecat_sync_next_deadline(0, 1000, 1000, &overruns);

	assert(deadline == 2000 && overruns == 0);
	deadline = ecat_sync_next_deadline(deadline, 2400, 1000, &overruns);
	assert(deadline == 3000 && overruns == 0);
	deadline = ecat_sync_next_deadline(deadline, 6400, 1000, &overruns);
	assert(deadline == 7400 && overruns == 3);
}

static const struct ecat_foc_bridge_config config = {
	.dt_s = 0.01f, .torque_unit_to_iq_a = 0.1f, .velocity_unit_to_rad_s = 0.1f,
	.position_unit_to_rad = 0.01f, .position_kp = 2, .max_speed_rad_s = 10,
	.max_iq_a = 10, .profile_acceleration_rad_s2 = 20,
	.quick_stop_deceleration_rad_s2 = 40, .torque_slope_a_s = 5,
	.stopped_speed_rad_s = 0.05f,
	.speed_pi = {.kp = 1, .ki = 0, .output_min = -10, .output_max = 10},
};

static void enable(struct ecat_drive *d, int8_t mode)
{
	d->rxpdo.mode_of_operation = mode;
	d->rxpdo.control_word = 15;
	d->cia402.state = ECAT_CIA402_OPERATION_ENABLED;
	ecat_drive_step(d, false);
}

static void motion_test(void)
{
	struct ecat_drive drive;
	struct ecat_foc_bridge bridge;
	struct ecat_motor_command command;

	ecat_drive_init(&drive);
	assert(ecat_foc_bridge_init(&bridge, &config) == 0);
	struct ecat_foc_bridge_config invalid_config = config;

	invalid_config.position_unit_to_rad = INFINITY;
	assert(ecat_foc_bridge_init(&bridge, &invalid_config) == -EINVAL);
	invalid_config = config;
	invalid_config.position_unit_to_rad = 1e35f;
	assert(ecat_foc_bridge_init(&bridge, &invalid_config) == -ERANGE);
	assert(ecat_foc_bridge_init(&bridge, &config) == 0);
	assert(ecat_foc_bridge_configure_drive(&drive, &config) == 0);
	enable(&drive, ECAT_MODE_PROFILE_VELOCITY);
	drive.rxpdo.target_velocity = 100;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(command.velocity_reference_rad_s > 0 && command.velocity_reference_rad_s <= 0.201f);
	drive.rxpdo.control_word |= 0x100;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(fabsf(command.velocity_reference_rad_s) < 0.001f);
	enable(&drive, ECAT_MODE_PROFILE_TORQUE);
	drive.rxpdo.target_torque = 100;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(command.iq_reference_a > 0 && command.iq_reference_a <= 0.051f);
	enable(&drive, ECAT_MODE_PROFILE_POSITION);
	drive.position_window = 1;
	drive.position_window_time_ms = 20;
	drive.rxpdo.target_position = 100;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(command.position_reference_rad == 0);
	drive.rxpdo.control_word = 0x3f;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert((drive.motion_status & 0x1000) != 0 && command.position_reference_rad > 0);
	drive.rxpdo.target_position = 200;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(fabsf(bridge.target_position - 1) < 0.001f);
	drive.rxpdo.control_word = 0x2f;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert((drive.motion_status & 0x1000) == 0);
	drive.rxpdo.control_word = 0x7f;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(fabsf(bridge.target_position - 3) < 0.001f);
	drive.rxpdo.control_word = 15;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	drive.rxpdo.control_word = 0x1f;
	drive.rxpdo.target_position = -100;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(bridge.pp_pending && fabsf(bridge.target_position - 3) < 0.001f);

	ecat_foc_bridge_reset(&bridge);
	enable(&drive, ECAT_MODE_PROFILE_POSITION);
	drive.rxpdo.target_position = 20;
	drive.rxpdo.control_word = 0x3f;
	int32_t position = 0;
	bool reached = false;
	float previous_velocity = 0;

	for (unsigned int i = 0; i < 2000; i++) {
		assert(ecat_foc_bridge_update(&bridge, &drive, position, 0, &command) == 0);
		assert(fabsf(bridge.ramp_velocity - previous_velocity) <= 0.202f);
		previous_velocity = bridge.ramp_velocity;
		position = (int32_t)lroundf(command.position_reference_rad / config.position_unit_to_rad);
		if ((drive.motion_status & 0x0400U) != 0) {
			reached = true;
			break;
		}
	}
	assert(reached && position == 20);

	enable(&drive, ECAT_MODE_CSV);
	drive.rxpdo.control_word = 2;
	ecat_drive_step(&drive, false);
	float reference = 10;

	for (unsigned int i = 0; i < 100; i++) {
		assert(ecat_foc_bridge_update(&bridge, &drive, 0,
			(int32_t)lroundf(reference / config.velocity_unit_to_rad_s), &command) == 0);
		assert(command.velocity_reference_rad_s <= reference);
		assert(reference - command.velocity_reference_rad_s <= 0.401f);
		reference = command.velocity_reference_rad_s;
		if (reference == 0) {
			break;
		}
	}
	assert(reference == 0);
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(drive.cia402.quick_stop_completed);
	ecat_drive_step(&drive, false);
	assert(drive.cia402.state == ECAT_CIA402_SWITCH_ON_DISABLED);
	/* option 6 到零后保持快停态，主站重新 Enable Operation 才恢复。 */
	drive.cia402.quick_stop_option_code = 6;
	drive.cia402.state = ECAT_CIA402_QUICK_STOP_ACTIVE;
	drive.cia402.quick_stop_completed = true;
	drive.rxpdo.control_word = 2;
	ecat_drive_step(&drive, false);
	assert(drive.cia402.state == ECAT_CIA402_QUICK_STOP_ACTIVE);
	drive.rxpdo.control_word = 15;
	ecat_drive_step(&drive, false);
	assert(drive.cia402.state == ECAT_CIA402_OPERATION_ENABLED);
	/* 6072=0 必须限制为零转矩，不能被解释成“无限制”。 */
	enable(&drive, ECAT_MODE_CST);
	drive.rxpdo.max_torque = 0;
	drive.rxpdo.target_torque = 100;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(command.iq_reference_a == 0);
	/* 位置跟随误差持续超过配置时间后关闭命令并进入故障。 */
	enable(&drive, ECAT_MODE_CSP);
	drive.following_error_window = 1;
	drive.following_error_time_ms = 20;
	drive.rxpdo.target_position = 1000;
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == 0);
	assert(ecat_foc_bridge_update(&bridge, &drive, 0, 0, &command) == -ERANGE);
	assert(!command.power_stage_enabled && drive.cia402.error_code == ECAT_ERROR_FOLLOWING);
}

static void dictionary_test(void)
{
	struct ecat_drive drive;
	uint8_t data[256];
	size_t length;

	ecat_drive_init(&drive);
	enable(&drive, ECAT_MODE_CSV);
	drive.rxpdo.mode_of_operation = 99;
	ecat_drive_step(&drive, false);
	assert(drive.mode_display == ECAT_MODE_CSV && !drive.mode_valid);
	assert(drive.cia402.state == ECAT_CIA402_FAULT_REACTION_ACTIVE);
	assert(drive.txpdo.error_code == ECAT_ERROR_MODE);
	int8_t invalid = 99;

	assert(ecat_drive_sdo_write(&drive, 0x6060, 0, &invalid, 1) == -ERANGE);
	struct ecat_identity identity = {0};

	assert(ecat_drive_set_identity(&drive, &identity) == -EINVAL);
	identity = (struct ecat_identity){.vendor_id = 0x1234, .product_code = 0x5678,
		.revision = 2, .serial_number = 3}; /* 仅测试夹具，不是出厂身份。 */
	assert(ecat_drive_set_identity(&drive, &identity) == 0);
	length = sizeof(data);
	assert(ecat_drive_sdo_read(&drive, 0x1018, 1, data, &length) == 0);
	assert(length == 4 && data[0] == 0x34 && data[1] == 0x12);
	size_t count;
	const struct ecat_od_object *objects = ecat_od_objects(&count);

	for (size_t i = 0; i < count; i++) {
		uint16_t type, bits, access;
		const char *name;

		assert(ecat_od_entry(objects[i].index, 0, &type, &bits, &access, &name) == 0);
		length = sizeof(data);
		assert(ecat_drive_sdo_read(&drive, objects[i].index, 0, data, &length) == 0);
		assert(type != 9 || length * 8 == bits);
	}
}

static void file_backend_test(void)
{
	uint8_t committed[16] = {'o', 'l', 'd'}, staging[16] = {0}, readback[16];
	struct ecat_foe_store store;
	size_t length;

	assert(ecat_foe_store_init(&store, "parameters.bin", committed, committed,
		16, 3, 7) == -EINVAL);
	assert(ecat_foe_store_init(&store, "parameters.bin", committed, staging,
		16, 3, 7) == 0);
	assert(ecat_foe_store_open(&store, "other.bin", true, 7) == -ENOENT);
	assert(ecat_foe_store_open(&store, "parameters.bin", true, 0) == -EACCES);
	assert(ecat_foe_store_open(&store, "parameters.bin", true, 7) == 0);
	assert(ecat_foe_store_write(&store, 0, (const uint8_t *)"new", 3) == 0);
	assert(memcmp(committed, "old", 3) == 0);
	assert(ecat_foe_store_write(&store, 4, (const uint8_t *)"x", 1) == -EINVAL);
	assert(ecat_foe_store_finish(&store, false) == 0);
	assert(memcmp(committed, "old", 3) == 0 && store.length == 3);
	assert(ecat_foe_store_open(&store, "parameters.bin", true, 7) == 0);
	assert(ecat_foe_store_write(&store, 0, (const uint8_t *)"hello", 5) == 0);
	assert(ecat_foe_store_finish(&store, true) == 0);
	assert(store.length == 5 && memcmp(committed, "hello", 5) == 0);
	assert(ecat_foe_store_open(&store, "parameters.bin", false, 7) == 0);
	assert(ecat_foe_store_read(&store, 0, readback, sizeof(readback), &length) == 0);
	assert(length == 5 && memcmp(readback, "hello", 5) == 0);
	assert(ecat_foe_store_read(&store, 5, readback, sizeof(readback), &length) == 0);
	assert(length == 0);
	assert(ecat_foe_store_finish(&store, true) == 0);
}

int main(void)
{
	guard_test();
	synchronization_test();
	motion_test();
	dictionary_test();
	file_backend_test();
	puts("PASS: output arbitration/concurrent fault, SYNC0 diagnostics, profiles, quick stop, OD");
	return 0;
}
