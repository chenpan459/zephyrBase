/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_OTA_H_
#define APP_ECAT_OTA_H_
#include "ecat_ota_image.h"
#include "ecat_ota_store.h"
#include <stdbool.h>

#define ECAT_OTA_CHUNK_MAX 244U
#define ECAT_OTA_CONTROL_SIZE 52U
#define ECAT_OTA_STATUS_SIZE 1024U

enum ecat_ota_state {
	ECAT_OTA_IDLE, ECAT_OTA_PREPARING, ECAT_OTA_READY, ECAT_OTA_RECEIVING,
	ECAT_OTA_VERIFYING, ECAT_OTA_VALIDATED, ECAT_OTA_ACTIVATION_REQUESTED,
	ECAT_OTA_ACTIVATING, ECAT_OTA_PENDING_REBOOT, ECAT_OTA_TEST_BOOT,
	ECAT_OTA_CONFIRMING, ECAT_OTA_CONFIRMED, ECAT_OTA_FAILED, ECAT_OTA_ABORTED,
	ECAT_OTA_RECOVERING, ECAT_OTA_RESUMABLE, ECAT_OTA_SUSPENDING,
	ECAT_OTA_ABORTING, ECAT_OTA_RELEASING,
};
enum ecat_ota_job_type {
	ECAT_OTA_ERASE, ECAT_OTA_WRITE, ECAT_OTA_VERIFY, ECAT_OTA_ACTIVATE,
	ECAT_OTA_PROBE, ECAT_OTA_CONFIRM,
	ECAT_OTA_RECOVER, ECAT_OTA_BEGIN, ECAT_OTA_PAUSE, ECAT_OTA_CANCEL, ECAT_OTA_UNLOCK,
};
struct ecat_ota_job {
	enum ecat_ota_job_type type;
	uint32_t session, offset, length;
	uint8_t data[ECAT_OTA_CHUNK_MAX];
};
struct ecat_ota_result {
	enum ecat_ota_job_type type;
	uint32_t session, written;
	int error;
	struct ecat_ota_image_info image;
	struct ecat_ota_log_record durable;
};
struct ecat_ota_config {
	uint32_t capacity, vendor, product, serial, password, session_seed;
	/* submit 必须复制 job；队列满返回 -EAGAIN，不得接纳后丢弃。 */
	int (*submit)(void *context, const struct ecat_ota_job *job);
	void *context;
	bool persistent;
	uint32_t hardware, layout;
	int (*audit_read)(void *context, uint32_t offset, void *data, size_t capacity, size_t *length);
};
struct ecat_ota {
	struct ecat_ota_config config;
	enum ecat_ota_state state;
	struct ecat_ota_image_info image;
	uint32_t session, received, written;
	uint32_t outstanding;
	struct ecat_ota_log_record durable;
	uint32_t file_base;
	int error;
	uint8_t al_state, file, control[ECAT_OTA_DOWNLOAD_SIZE];
	size_t file_offset, snapshot_length;
	char snapshot[ECAT_OTA_STATUS_SIZE];
	bool locked, stopped, power_enabled, trial, health_ok, ack_seen, probed;
	bool pause_pending, activation_started;
};
/* 所有核心操作由同一通信线程串行调用；工作线程只返回 result。 */
int ecat_ota_init(struct ecat_ota *ota, const struct ecat_ota_config *config, bool trial);
void ecat_ota_environment(struct ecat_ota *ota, uint8_t al_state,
			  bool power_enabled, bool stopped, bool health_ok);
int ecat_ota_prepare(struct ecat_ota *ota);
int ecat_ota_abort(struct ecat_ota *ota);
int ecat_ota_release(struct ecat_ota *ota);
void ecat_ota_complete(struct ecat_ota *ota, const struct ecat_ota_result *result);
/* 仅在相应 FoE 最后 ACK 真正从 SM1 被读取后调用；不是固定延时。 */
void ecat_ota_file_acknowledged(struct ecat_ota *ota);
int ecat_ota_tick(struct ecat_ota *ota);
int ecat_ota_file_open(struct ecat_ota *ota, const char *name, bool write, uint32_t password);
int ecat_ota_file_write(struct ecat_ota *ota, uint32_t offset, const uint8_t *data, size_t length);
int ecat_ota_file_read(struct ecat_ota *ota, uint32_t offset, uint8_t *data,
		       size_t capacity, size_t *length);
int ecat_ota_file_finish(struct ecat_ota *ota, bool commit);
const char *ecat_ota_state_name(enum ecat_ota_state state);
#endif
