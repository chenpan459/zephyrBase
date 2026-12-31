/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_motor_snapshot.h"

#include <errno.h>
#include <stddef.h>

void ecat_motor_command_store_init(struct ecat_motor_command_store *store)
{
	if (store != NULL) {
		*store = (struct ecat_motor_command_store){0};
	}
}

void ecat_motor_command_store_publish(struct ecat_motor_command_store *store,
					      const struct ecat_motor_command *command,
					      bool valid)
{
	if (store == NULL || command == NULL) {
		return;
	}
	store->value = *command;
	store->valid = valid;
}

int ecat_motor_command_store_read(const struct ecat_motor_command_store *store,
					  struct ecat_motor_command *command,
					  bool *valid)
{
	if (store == NULL || command == NULL || valid == NULL) {
		return -EINVAL;
	}
	*command = store->value;
	*valid = store->valid;
	return 0;
}
