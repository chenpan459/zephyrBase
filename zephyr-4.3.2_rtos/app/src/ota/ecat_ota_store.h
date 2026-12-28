/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_OTA_STORE_H_
#define APP_ECAT_OTA_STORE_H_
#include "ecat_ota_journal.h"

#define ECAT_OTA_STORE_BLOCK 512U
#define ECAT_OTA_DOWNLOAD_SIZE 108U
#define ECAT_OTA_LAYOUT_DURABLE 0x00020001U

struct ecat_ota_store_io {
	int (*read)(void *context, uint32_t offset, void *data, size_t length);
	int (*write)(void *context, uint32_t offset, const void *data, size_t length);
	int (*erase)(void *context, uint32_t offset, uint32_t length);
	int (*hash)(void *context, uint32_t length, uint8_t digest[32]);
	int (*validate)(void *context, uint32_t length, struct ecat_ota_image_info *info);
	uint64_t (*time_ms)(void *context);
	void *context;
	uint32_t reserve_records;
};
struct ecat_ota_store {
	struct ecat_ota_store_io io;
	struct ecat_ota_journal *journal;
	struct ecat_ota_log_record record;
	uint32_t capacity, slot_size, erase_size, accepted, programmed;
	size_t buffered;
	uint8_t buffer[ECAT_OTA_STORE_BLOCK];
	bool opened;
};
int ecat_ota_store_init(struct ecat_ota_store *store, struct ecat_ota_journal *journal,
	const struct ecat_ota_store_io *io, uint32_t capacity, uint32_t slot_size,
	uint32_t erase_size, const struct ecat_ota_log_record *identity);
/* 只校验恢复点，不擦除、不设置启动标记。VALID 状态必须重新完成验签。 */
int ecat_ota_store_recover(struct ecat_ota_store *store);
/* primary 必须已由当前实际主槽完成校验；未确认/有待决启动时不检查或擦除 slot1。 */
int ecat_ota_store_boot(struct ecat_ota_store *store,
	const struct ecat_ota_image_info *primary, bool confirmed, bool pending, uint32_t session);
int ecat_ota_store_begin(struct ecat_ota_store *store,
	const struct ecat_ota_transfer *transfer, uint32_t session, bool resume,
	uint32_t expected_offset, const uint8_t prefix_hash[32]);
int ecat_ota_store_write(struct ecat_ota_store *store,
			 uint32_t offset, const uint8_t *data, size_t length);
int ecat_ota_store_finish(struct ecat_ota_store *store);
int ecat_ota_store_pause(struct ecat_ota_store *store, uint32_t session);
/* 事件先持久化成功，调用方才可执行激活/确认等后续动作。 */
int ecat_ota_store_event(struct ecat_ota_store *store,
			 uint32_t event, uint32_t phase, int error, uint32_t session);
#endif
