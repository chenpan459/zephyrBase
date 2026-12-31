/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_MAINTENANCE_PORT_H_
#define APP_ECAT_MAINTENANCE_PORT_H_

#include <stdbool.h>

/*
 * Cross-domain port used by services such as OTA to request a fail-closed
 * maintenance lock. The implementation owns the power-stage and output
 * interlock; callers must not modify those objects directly.
 */
struct ecat_maintenance_port {
	int (*set)(void *context, bool enable);
	void *context;
};

#endif /* APP_ECAT_MAINTENANCE_PORT_H_ */
