/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_MOTOR_SNAPSHOT_H_
#define APP_ECAT_MOTOR_SNAPSHOT_H_

#include <stdbool.h>
#include <stdint.h>

/* Immutable command published by the motion domain and consumed by the RT loop. */
struct ecat_motor_command {
	int8_t mode;
	float id_reference_a;
	float iq_reference_a;
	float velocity_reference_rad_s;
	float position_reference_rad;
	bool power_stage_enabled;
	bool supported;
};

/*
 * Snapshot storage. The composition owner must serialize publish/read (the
 * current EtherCAT service uses its spinlock); this type deliberately has no
 * RTOS dependency so the motion core remains host-testable.
 */
struct ecat_motor_command_store {
	struct ecat_motor_command value;
	bool valid;
};

void ecat_motor_command_store_init(struct ecat_motor_command_store *store);
void ecat_motor_command_store_publish(struct ecat_motor_command_store *store,
					      const struct ecat_motor_command *command,
					      bool valid);
int ecat_motor_command_store_read(const struct ecat_motor_command_store *store,
					  struct ecat_motor_command *command,
					  bool *valid);

#endif /* APP_ECAT_MOTOR_SNAPSHOT_H_ */
