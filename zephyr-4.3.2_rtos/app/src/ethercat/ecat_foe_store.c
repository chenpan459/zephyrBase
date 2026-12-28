/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_foe_store.h"
#include <errno.h>
#include <string.h>

int ecat_foe_store_init(struct ecat_foe_store *s, const char *name,
	uint8_t *committed, uint8_t *staging, size_t capacity, size_t initial_length,
	uint32_t password)
{
	uintptr_t a = (uintptr_t)committed, b = (uintptr_t)staging;

	if (s == NULL || name == NULL || name[0] == '\0' || committed == NULL ||
	    staging == NULL || capacity == 0 || initial_length > capacity ||
	    capacity > UINTPTR_MAX - a || capacity > UINTPTR_MAX - b ||
	    (a < b + capacity && b < a + capacity)) {
		return -EINVAL;
	}
	*s = (struct ecat_foe_store){.name = name, .committed = committed,
		.staging = staging, .capacity = capacity, .length = initial_length,
		.password = password};
	return 0;
}

int ecat_foe_store_open(void *context, const char *name, bool write, uint32_t password)
{
	struct ecat_foe_store *s = context;

	if (s == NULL || name == NULL) {
		return -EINVAL;
	}
	if (s->opened) {
		return -EBUSY;
	}
	if (strcmp(name, s->name) != 0) {
		return -ENOENT;
	}
	if (password != s->password) {
		return -EACCES;
	}
	s->opened = true;
	s->writing = write;
	s->staged_length = 0;
	return 0;
}

int ecat_foe_store_read(void *context, uint32_t offset, uint8_t *data,
		       size_t capacity, size_t *length)
{
	struct ecat_foe_store *s = context;

	if (s == NULL || data == NULL || length == NULL || !s->opened ||
	    s->writing || offset > s->length) {
		return -EINVAL;
	}
	*length = s->length - offset < capacity ? s->length - offset : capacity;
	memcpy(data, s->committed + offset, *length);
	return 0;
}

int ecat_foe_store_write(void *context, uint32_t offset, const uint8_t *data, size_t length)
{
	struct ecat_foe_store *s = context;

	if (s == NULL || data == NULL || !s->opened || !s->writing ||
	    offset != s->staged_length || offset > s->capacity ||
	    length > s->capacity - offset) {
		return -EINVAL;
	}
	memcpy(s->staging + offset, data, length);
	s->staged_length += length;
	return 0;
}

int ecat_foe_store_finish(void *context, bool commit)
{
	struct ecat_foe_store *s = context;

	if (s == NULL) {
		return -EINVAL;
	}
	if (s->opened && s->writing && commit) {
		memcpy(s->committed, s->staging, s->staged_length);
		s->length = s->staged_length;
	}
	s->opened = false;
	s->staged_length = 0;
	return 0;
}
