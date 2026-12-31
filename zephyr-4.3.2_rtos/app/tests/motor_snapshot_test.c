/* SPDX-License-Identifier: Apache-2.0 */
#include "../src/interfaces/ecat_motor_snapshot.h"

#include <assert.h>
#include <errno.h>
#include <stddef.h>

int main(void)
{
	struct ecat_motor_command_store store;
	struct ecat_motor_command input = {
		.mode = 9,
		.id_reference_a = 0.25f,
		.iq_reference_a = -1.5f,
		.velocity_reference_rad_s = 3.0f,
		.position_reference_rad = 0.5f,
		.power_stage_enabled = true,
		.supported = true,
	};
	struct ecat_motor_command output;
	bool valid;

	ecat_motor_command_store_init(&store);
	assert(ecat_motor_command_store_read(&store, &output, &valid) == 0);
	assert(!valid && !output.supported);
	ecat_motor_command_store_publish(&store, &input, true);
	assert(ecat_motor_command_store_read(&store, &output, &valid) == 0);
	assert(valid && output.mode == input.mode);
	assert(output.iq_reference_a == input.iq_reference_a);
	assert(ecat_motor_command_store_read(NULL, &output, &valid) == -EINVAL);
	return 0;
}
