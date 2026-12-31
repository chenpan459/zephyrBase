/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_RUNTIME_HOOKS_H_
#define APP_ECAT_RUNTIME_HOOKS_H_

#include "ecat_maintenance_port.h"
#include <stdbool.h>
#include <stdint.h>

struct ecat_mailbox_ops;

/*
 * Optional application services bound by the composition root. EtherCAT
 * transport owns the mailbox and only calls these generic hooks; it does not
 * include or know any concrete OTA implementation.
 */
struct ecat_runtime_hooks {
	int (*bind_mailbox)(void *context, struct ecat_mailbox_ops *mailbox,
			    const struct ecat_maintenance_port *maintenance);
	void (*poll)(void *context, uint8_t al_state, bool power_enabled,
		     bool stopped);
	void *context;
};

#endif /* APP_ECAT_RUNTIME_HOOKS_H_ */
