/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ecat_esc.h"

#include <errno.h>

int ecat_esc_read(const struct ecat_esc *esc, uint16_t address, void *data,
		  size_t length)
{
	if (esc == NULL || esc->ops == NULL || esc->ops->read == NULL ||
	    data == NULL || length == 0U) {
		return -EINVAL;
	}

	return esc->ops->read(esc->context, address, data, length);
}

int ecat_esc_write(const struct ecat_esc *esc, uint16_t address,
		   const void *data, size_t length)
{
	if (esc == NULL || esc->ops == NULL || esc->ops->write == NULL ||
	    data == NULL || length == 0U) {
		return -EINVAL;
	}

	return esc->ops->write(esc->context, address, data, length);
}
