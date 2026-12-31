/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_FILE_SERVICE_H_
#define APP_ECAT_FILE_SERVICE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Generic file-service contract shared by FoE and application services. */
typedef int (*ecat_file_open_fn)(void *context, const char *name, bool write,
					uint32_t password);
typedef int (*ecat_file_read_fn)(void *context, uint32_t offset, uint8_t *data,
					 size_t capacity, size_t *length);
typedef int (*ecat_file_write_fn)(void *context, uint32_t offset,
					  const uint8_t *data, size_t length);
typedef int (*ecat_file_finish_fn)(void *context, bool commit);
typedef void (*ecat_file_acknowledged_fn)(void *context);

struct ecat_file_service {
	const char *name;
	ecat_file_open_fn open;
	ecat_file_read_fn read;
	ecat_file_write_fn write;
	ecat_file_finish_fn finish;
	ecat_file_acknowledged_fn acknowledged;
	void *context;
};

#endif /* APP_ECAT_FILE_SERVICE_H_ */
