/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_FOE_STORE_H_
#define APP_ECAT_FOE_STORE_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 一个白名单文件、两个由板级提供的 RAM 缓冲区；提交前不修改原文件。 */
struct ecat_foe_store {
	const char *name;
	uint8_t *committed, *staging;
	size_t capacity, length, staged_length;
	uint32_t password;
	bool opened, writing;
};
int ecat_foe_store_init(struct ecat_foe_store *store, const char *name,
	uint8_t *committed, uint8_t *staging, size_t capacity, size_t initial_length,
	uint32_t password);
int ecat_foe_store_open(void *context, const char *name, bool write, uint32_t password);
int ecat_foe_store_read(void *context, uint32_t offset, uint8_t *data,
		       size_t capacity, size_t *length);
int ecat_foe_store_write(void *context, uint32_t offset, const uint8_t *data, size_t length);
int ecat_foe_store_finish(void *context, bool commit);
#endif
