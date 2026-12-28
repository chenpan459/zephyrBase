/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_od.h"
#include <errno.h>

#define RO 0x0007U
#define RW 0x003fU
#define RX 0x0040U
#define TX 0x0080U
#define VAR(i, t, b, a, n) {i, t, b, a, 0, 7, n}
#define REC(i, max, code_, n) {i, 0, 0, RO, max, code_, n}
#define ARR(i, t, b, max, n) {i, t, b, RO, max, 8, n}

static const struct ecat_od_object objects[] = {
	VAR(0x1000, 7, 32, RO, "Device type"),
	VAR(0x1001, 5, 8, RO, "Error register"),
	ARR(0x1003, 7, 32, 8, "Error history"),
	VAR(0x1008, 9, 208, RO, "Device name"),
	VAR(0x1009, 9, 104, RO, "Hardware version"),
	VAR(0x100a, 9, 88, RO, "Software version"),
	REC(0x1018, 4, 9, "Identity"),
	REC(0x1600, 7, 9, "RxPDO mapping"),
	REC(0x1a00, 7, 9, "TxPDO mapping"),
	ARR(0x1c00, 5, 8, 4, "SyncManager types"),
	ARR(0x1c12, 6, 16, 1, "RxPDO assignment"),
	ARR(0x1c13, 6, 16, 1, "TxPDO assignment"),
	REC(0x1c32, 32, 9, "Output synchronization"),
	REC(0x1c33, 32, 9, "Input synchronization"),
	REC(0x2001, 5, 9, "Communication diagnostics"),
#if defined(CONFIG_APP_ECAT_OTA)
	REC(0x2002, 12, 9, "Firmware update"),
#endif
	VAR(0x603f, 6, 16, RO | TX, "Error code"),
	VAR(0x6040, 6, 16, RW | RX, "Controlword"),
	VAR(0x6041, 6, 16, RO | TX, "Statusword"),
	VAR(0x605a, 3, 16, RW, "Quick stop option"),
	VAR(0x6060, 2, 8, RW | RX, "Mode request"),
	VAR(0x6061, 2, 8, RO | TX, "Mode display"),
	VAR(0x6064, 4, 32, RO | TX, "Position actual"),
	VAR(0x6065, 7, 32, RW, "Following error window"),
	VAR(0x6066, 6, 16, RW, "Following error timeout"),
	VAR(0x6067, 7, 32, RW, "Position window"),
	VAR(0x6068, 6, 16, RW, "Position window time"),
	VAR(0x606c, 4, 32, RO | TX, "Velocity actual"),
	VAR(0x6071, 3, 16, RW | RX, "Target torque"),
	VAR(0x6072, 6, 16, RW | RX, "Max torque"),
	VAR(0x6077, 3, 16, RO | TX, "Torque actual"),
	VAR(0x607a, 4, 32, RW | RX, "Target position"),
	VAR(0x6081, 7, 32, RW, "Profile velocity"),
	VAR(0x6083, 7, 32, RW, "Profile acceleration"),
	VAR(0x6084, 7, 32, RW, "Profile deceleration"),
	VAR(0x6085, 7, 32, RW, "Quick stop deceleration"),
	VAR(0x6087, 7, 32, RW, "Torque slope"),
	VAR(0x60ff, 4, 32, RW | RX, "Target velocity"),
	VAR(0x6502, 7, 32, RO, "Supported modes"),
};

const struct ecat_od_object *ecat_od_objects(size_t *count)
{
	*count = sizeof(objects) / sizeof(objects[0]);
	return objects;
}

const struct ecat_od_object *ecat_od_find(uint16_t index)
{
	for (size_t i = 0; i < sizeof(objects) / sizeof(objects[0]); i++) {
		if (objects[i].index == index) {
			return &objects[i];
		}
	}
	return NULL;
}

int ecat_od_entry(uint16_t index, uint8_t sub, uint16_t *type,
		  uint16_t *bits, uint16_t *access, const char **name)
{
	const struct ecat_od_object *object = ecat_od_find(index);

	if (object == NULL) {
		return -ENOENT;
	}
	if (sub > object->max_subindex) {
		return -EINVAL;
	}
	*name = object->name;
	*access = object->access;
	*type = object->type;
	*bits = object->bits;
	if (object->code == 7) {
		return 0;
	}
	if (sub == 0) {
		*type = 5;
		*bits = 8;
		*access = index == 0x1003 ? RW : RO;
		return 0;
	}
	*type = 7;
	*bits = 32;
	if (index == 0x2002) {
		/* 1：PRE-OP 命令写入；2～8：状态只读。 */
		*access = sub == 1 ? 0x0008U : RO;
		*type = sub == 6 ? 4 : 7;
	} else if (index == 0x1c00) {
		*type = 5;
		*bits = 8;
	} else if (index == 0x1c12 || index == 0x1c13) {
		*type = 6;
		*bits = 16;
	} else if (index == 0x1c32 || index == 0x1c33) {
		if (sub == 1 || sub == 12) {
			*type = 6;
			*bits = 16;
			*access = sub == 1 ? RO | 0x0008U : RO;
		} else if (sub == 32) {
			*type = 1;
			*bits = 1;
		} else if (sub != 2 && sub != 4) {
			return -EINVAL;
		}
	}
	return 0;
}
