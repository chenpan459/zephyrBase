/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_OTA_JOURNAL_H_
#define APP_ECAT_OTA_JOURNAL_H_
#include "ecat_ota_image.h"
#include <stdbool.h>

#define ECAT_OTA_LOG_RECORD_SIZE 256U
#define ECAT_OTA_LOG_HEADER_SIZE 32U

enum ecat_ota_log_event {
	ECAT_OTA_LOG_BEGIN = 1, ECAT_OTA_LOG_CHECKPOINT, ECAT_OTA_LOG_RESUME,
	ECAT_OTA_LOG_VALIDATED, ECAT_OTA_LOG_ACTIVATE_INTENT, ECAT_OTA_LOG_PENDING,
	ECAT_OTA_LOG_TEST_BOOT, ECAT_OTA_LOG_CONFIRMED, ECAT_OTA_LOG_ABORT,
	ECAT_OTA_LOG_FAILURE, ECAT_OTA_LOG_BOOT_OLD, ECAT_OTA_LOG_RELEASE,
	ECAT_OTA_LOG_BOOT, ECAT_OTA_LOG_CONFIRM_INTENT,
};
#define ECAT_OTA_LOG_RELEASED 1U
#define ECAT_OTA_LOG_TRIAL_OBSERVED 2U
#define ECAT_OTA_LOG_OUTCOME_UNKNOWN 4U
enum ecat_ota_log_phase {
	ECAT_OTA_LOG_EMPTY, ECAT_OTA_LOG_DOWNLOADING, ECAT_OTA_LOG_VALID,
	ECAT_OTA_LOG_ACTIVATING, ECAT_OTA_LOG_TESTING, ECAT_OTA_LOG_DONE,
	ECAT_OTA_LOG_CLOSED,
};
struct ecat_ota_transfer {
	uint32_t length, layout;
	uint8_t hash[32]; /* 完整 signed.bin 的 SHA-256，与 MCUboot 内层摘要分开。 */
};
struct ecat_ota_log_record {
	uint64_t sequence, uptime_ms;
	uint32_t event, phase, vendor, product, hardware, serial, session, checkpoint, flags;
	struct ecat_ota_transfer transfer;
	uint8_t prefix_hash[32], previous_digest[32];
	struct ecat_ota_image_info image;
	int32_t error;
};
struct ecat_ota_journal_io {
	int (*read)(void *context, unsigned int bank, uint32_t offset, void *data, size_t length);
	int (*write)(void *context, unsigned int bank, uint32_t offset, const void *data, size_t length);
	int (*erase)(void *context, unsigned int bank);
	void *context;
};
struct ecat_ota_journal {
	struct ecat_ota_journal_io io;
	struct ecat_ota_log_record latest;
	uint32_t bank_size, next, torn, corrupt;
	unsigned int active;
	bool present, faulted;
};
uint32_t ecat_ota_crc32(const void *data, size_t length);
/* 两个 bank 必须是独立可擦除的专用区域；未知/损坏内容不会自动格式化。 */
int ecat_ota_journal_open(struct ecat_ota_journal *journal,
	const struct ecat_ota_journal_io *io, uint32_t bank_size);
int ecat_ota_journal_append(struct ecat_ota_journal *journal,
			  const struct ecat_ota_log_record *record);
/* 下载开始前预留记录，避免在 DATA 传输中触发长擦除；可能执行一次安全 GC。 */
int ecat_ota_journal_reserve(struct ecat_ota_journal *journal, uint32_t records);
/* 导出期间调用者须禁止写入/GC。包含完整原始槽位，解码器报告损坏及重复锚点。 */
int ecat_ota_journal_export(struct ecat_ota_journal *journal,
			  uint32_t offset, void *data, size_t capacity, size_t *length);
#endif
