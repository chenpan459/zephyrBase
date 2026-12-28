/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_MAILBOX_H_
#define APP_ECAT_MAILBOX_H_

#include "ecat_drive.h"

#define ECAT_MBX_MAX 256U
#define ECAT_EOE_MAX_FRAME 1536U
#define ECAT_MBX_TIMEOUT_MS 3000U

/* 文件后端必须暂存写入；finish(true) 才提交，finish(false) 丢弃。 */
struct ecat_mailbox_ops {
	/* 可选应用字典扩展；-ENOENT 表示继续查询内置 CiA402 字典。 */
	int (*sdo_read)(void *context, uint16_t index, uint8_t subindex,
			void *data, size_t *length);
	int (*sdo_write)(void *context, uint16_t index, uint8_t subindex,
			 const void *data, size_t length);
	int (*file_open)(void *context, const char *name, bool write,
			 uint32_t password);
	int (*file_read)(void *context, uint32_t offset, uint8_t *data,
			 size_t capacity, size_t *length);
	int (*file_write)(void *context, uint32_t offset, const uint8_t *data,
			  size_t length);
	int (*file_finish)(void *context, bool commit);
	/* 最后一个成功 DATA 的 ACK 已被主站读取；仅在 poll 路径通知。 */
	void (*file_acknowledged)(void *context);
	int (*ethernet_receive)(void *context, const uint8_t *frame, size_t length);
	void *context;
};

struct ecat_mailbox {
	struct ecat_mailbox_ops ops;
	struct ecat_drive *drive;
	uint8_t request[ECAT_MBX_MAX];
	uint8_t response[ECAT_MBX_MAX];
	uint8_t previous_request[ECAT_MBX_MAX];
	uint8_t previous_response[ECAT_MBX_MAX];
	size_t previous_request_length, previous_response_length;
	size_t pending;
	uint8_t sent[ECAT_MBX_MAX], last_read[ECAT_MBX_MAX];
	bool sent_valid, last_read_valid, repeat_active, repeat_disabled, repeat_preparing;
	bool boot_mode;
	uint8_t sdo_data[ECAT_MBX_MAX];
	size_t sdo_length, sdo_offset;
	uint16_t sdo_index;
	uint8_t sdo_subindex, sdo_toggle;
	bool sdo_active, sdo_upload, sdo_expired;
	uint64_t sdo_activity_ms;
	uint8_t info_data[ECAT_MBX_MAX], info_opcode;
	size_t info_length, info_offset;
	bool info_pending;
	uint16_t rx_address, tx_address, rx_size, tx_size;
	uint64_t now_ms, foe_activity_ms, eoe_activity_ms;
	bool foe_open, foe_write, foe_last;
	bool foe_deferred, foe_data_written, foe_commit_pending, sent_file_commit;
	bool last_read_file_commit;
	uint32_t foe_packet, foe_offset;
	size_t foe_chunk;
	uint8_t foe_reply[ECAT_MBX_MAX];
	size_t foe_reply_length;
	uint8_t foe_request[ECAT_MBX_MAX];
	size_t foe_request_length;
	uint8_t eoe_rx[ECAT_EOE_MAX_FRAME], eoe_tx[ECAT_EOE_MAX_FRAME];
	size_t eoe_rx_length, eoe_rx_capacity, eoe_tx_length, eoe_tx_offset;
	uint8_t eoe_rx_fragment, eoe_rx_frame, eoe_rx_port;
	uint8_t eoe_tx_fragment, eoe_tx_frame, tx_counter;
	bool eoe_receiving;
};

void ecat_mailbox_init(struct ecat_mailbox *mailbox, struct ecat_drive *drive,
			const struct ecat_mailbox_ops *ops);
void ecat_mailbox_reset(struct ecat_mailbox *mailbox);
/* 纯字节处理接口，返回响应长度；EoE 接收成功无回复时返回 0。 */
int ecat_mailbox_handle(struct ecat_mailbox *mailbox, const uint8_t *request,
			size_t length, uint8_t *response, size_t capacity,
			uint64_t now_ms);
/* 在 PRE-OP/SAFE-OP/OP 周期调用，自动读取 SM0/SM1 配置和邮箱满标志。 */
int ecat_mailbox_poll(struct ecat_mailbox *mailbox, const struct ecat_esc *esc,
		      uint64_t now_ms);
/* 与 poll() 在同一个线程调用；只接收无 FCS 的完整以太网帧。 */
int ecat_mailbox_queue_ethernet(struct ecat_mailbox *mailbox,
			       const uint8_t *frame, size_t length);
#endif
