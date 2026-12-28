/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <errno.h>

#include "ethercat/ecat_lan9252.h"

int main(void)
{
	struct ecat_lan9252_config config;
	int ethercat_ret = ecat_board_get_configuration(&config);

	if (ethercat_ret == 0) {
		ethercat_ret = ecat_lan9252_initialize(&config);
	}

	printf("Hello World! %s\n", CONFIG_BOARD_TARGET);
	if (ethercat_ret == 0) {
		printf("EtherCAT LAN9252 cyclic service: started\n");
		printf("EtherCAT identity, motion limits and power callbacks: configured\n");
	} else if (ethercat_ret == -ENOSYS) {
		printf("EtherCAT: board configuration missing; outputs remain disabled\n");
	} else {
		printf("EtherCAT LAN9252 cyclic service: start failed (%d)\n",
		       ethercat_ret);
	}
	return 0;
}
