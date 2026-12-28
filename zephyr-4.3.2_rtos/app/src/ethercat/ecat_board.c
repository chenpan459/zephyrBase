/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_lan9252.h"
#include <errno.h>
#include <zephyr/toolchain.h>

/* 板级文件用同名强符号提供实际身份、电机参数和硬件回调。 */
__weak int ecat_board_get_configuration(struct ecat_lan9252_config *config)
{
	if (config != NULL) {
		*config = (struct ecat_lan9252_config){0};
	}
	return -ENOSYS;
}
