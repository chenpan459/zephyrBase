/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_OD_H_
#define APP_ECAT_OD_H_
#include <stddef.h>
#include <stdint.h>

struct ecat_od_object {
	uint16_t index, type, bits, access;
	uint8_t max_subindex, code;
	const char *name;
};
const struct ecat_od_object *ecat_od_objects(size_t *count);
const struct ecat_od_object *ecat_od_find(uint16_t index);
int ecat_od_entry(uint16_t index, uint8_t subindex, uint16_t *type,
		  uint16_t *bits, uint16_t *access, const char **name);
#endif
