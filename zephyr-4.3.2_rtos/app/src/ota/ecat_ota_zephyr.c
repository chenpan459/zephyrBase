/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_ota_zephyr.h"
#include <errno.h>

#if defined(CONFIG_APP_ECAT_OTA)
#include "ecat_ota.h"
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/dfu/flash_img.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/reboot.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/sha256.h>

BUILD_ASSERT(IS_ENABLED(CONFIG_MCUBOOT_BOOTLOADER_MODE_SWAP_SCRATCH),
	"OTA requires a matching deployed scratch-swap MCUboot");
BUILD_ASSERT(DT_NODE_EXISTS(DT_NODELABEL(scratch_partition)), "OTA scratch partition missing");
BUILD_ASSERT(CONFIG_APP_ECAT_OTA_TRAILER_RESERVE % CONFIG_IMG_BLOCK_BUF_SIZE == 0,
	"OTA trailer reservation must align to the image writer buffer");

K_MSGQ_DEFINE(ota_jobs, sizeof(struct ecat_ota_job), 8, 4);
K_MSGQ_DEFINE(ota_results, sizeof(struct ecat_ota_result), 16, 4);
K_THREAD_STACK_DEFINE(ota_stack, 6144);
static struct k_thread ota_thread;
static struct {
	struct ecat_ota core;
	struct ecat_ota_platform_config platform;
	struct ecat_mailbox_ops downstream;
	const struct flash_area *secondary;
	const struct flash_area *reading;
	struct flash_img_context writer;
	const struct device *watchdog;
	int watchdog_channel;
	bool initialized;
	uint64_t started_ms, progress_ms;
	uint32_t capacity;
	bool maintenance_held;
#if defined(CONFIG_APP_ECAT_OTA_PERSISTENT)
	const struct flash_area *log_area[2];
	struct ecat_ota_journal journal;
	struct ecat_ota_store store;
	bool journal_ready;
	uint32_t durable_session;
	int durable_error;
#endif
} ota;

struct ota_binding {
	struct ecat_ota_platform_config config;
	uint32_t vendor, product, serial;
};
static struct ota_binding ota_binding;

static int maintenance_set(bool enable)
{
	if (ota.platform.maintenance == NULL || ota.platform.maintenance->set == NULL) {
		return -ENODEV;
	}
	return ota.platform.maintenance->set(ota.platform.maintenance->context, enable);
}

static int submit(void *context, const struct ecat_ota_job *job)
{
	ARG_UNUSED(context);
	return k_msgq_put(&ota_jobs, job, K_NO_WAIT) == 0 ? 0 : -EAGAIN;
}
static int read_image(void *context, uint32_t offset, void *data, size_t length)
{
	ARG_UNUSED(context);
	if (offset > ota.capacity || length > ota.capacity - offset) {
		return -EFBIG;
	}
	return flash_area_read(ota.reading, offset, data, length);
}
static int hash_image(void *context, uint32_t length, uint8_t digest[32])
{
	uint8_t data[256];
	mbedtls_sha256_context hash;
	int ret;

	ARG_UNUSED(context);
	mbedtls_sha256_init(&hash);
	ret = mbedtls_sha256_starts(&hash, 0);
	for (uint32_t offset = 0; ret == 0 && offset < length;) {
		size_t count = MIN(sizeof(data), length - offset);

		ret = read_image(NULL, offset, data, count);
		if (ret == 0) {
			ret = mbedtls_sha256_update(&hash, data, count);
		}
		offset += (uint32_t)count;
	}
	if (ret == 0) {
		ret = mbedtls_sha256_finish(&hash, digest);
	}
	mbedtls_sha256_free(&hash);
	return ret == 0 ? 0 : -EIO;
}
static int verify_signature(void *context, const uint8_t digest[32],
			    const uint8_t *signature, size_t length)
{
	mbedtls_ecdsa_context ec;
	int ret;

	ARG_UNUSED(context);
	mbedtls_ecdsa_init(&ec);
	ret = mbedtls_ecp_group_load(&ec.MBEDTLS_PRIVATE(grp), MBEDTLS_ECP_DP_SECP256R1);
	if (ret == 0) {
		ret = mbedtls_ecp_point_read_binary(&ec.MBEDTLS_PRIVATE(grp),
			&ec.MBEDTLS_PRIVATE(Q), ota.platform.policy.public_key, 65);
	}
	if (ret == 0) {
		ret = mbedtls_ecp_check_pubkey(&ec.MBEDTLS_PRIVATE(grp), &ec.MBEDTLS_PRIVATE(Q));
	}
	if (ret == 0) {
		ret = mbedtls_ecdsa_read_signature(&ec, digest, 32, signature, length);
	}
	mbedtls_ecdsa_free(&ec);
	return ret == 0 ? 0 : -EACCES;
}
static const struct ecat_ota_image_ops image_ops = {
	.read = read_image, .hash = hash_image, .verify = verify_signature,
};
static uint32_t get32(const uint8_t *p)
{
	return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int probe_primary(struct ecat_ota_image_info *info)
{
	const struct flash_area *primary;
	int ret = flash_area_open(FIXED_PARTITION_ID(slot0_partition), &primary);

	if (ret != 0) {
		return ret;
	}
	ota.reading = primary;
	uint32_t length;

	ret = ecat_ota_image_extent(&image_ops, ota.capacity, &length);
	if (ret == 0) {
		ret = ecat_ota_image_validate(&image_ops, &ota.platform.policy, length, info);
	}
	flash_area_close(primary);
	ota.reading = ota.secondary;
	return ret;
}
static int erase_secondary(void)
{
	const struct device *flash = flash_area_get_device(ota.secondary);

	for (uint32_t offset = 0; offset < ota.secondary->fa_size;) {
		struct flash_pages_info page;
		int ret = flash_get_page_info_by_offs(flash, ota.secondary->fa_off + offset, &page);

		if (ret != 0 || page.size == 0 || page.start_offset != ota.secondary->fa_off + offset ||
		    page.size > ota.secondary->fa_size - offset) {
			return ret != 0 ? ret : -EINVAL;
		}
		(void)wdt_feed(ota.watchdog, ota.watchdog_channel);
		ret = flash_area_erase(ota.secondary, offset, page.size);
		if (ret != 0) {
			return ret;
		}
		offset += (uint32_t)page.size;
	}
	return 0;
}

#if defined(CONFIG_APP_ECAT_OTA_PERSISTENT)
BUILD_ASSERT(DT_NODE_EXISTS(DT_NODELABEL(ota_journal0)) &&
	DT_NODE_EXISTS(DT_NODELABEL(ota_journal1)), "Persistent OTA requires two journal areas");

static int log_read(void *context, unsigned int bank, uint32_t offset, void *data, size_t length)
{
	ARG_UNUSED(context);
	if (bank > 1) {
		return -EINVAL;
	}
	if (offset % 16384 == 0) {
		(void)wdt_feed(ota.watchdog, ota.watchdog_channel);
	}
	return flash_area_read(ota.log_area[bank], offset, data, length);
}
static int log_write(void *context, unsigned int bank, uint32_t offset, const void *data, size_t length)
{
	ARG_UNUSED(context);
	return bank > 1 ? -EINVAL : flash_area_write(ota.log_area[bank], offset, data, length);
}
static int log_erase(void *context, unsigned int bank)
{
	ARG_UNUSED(context);
	if (bank > 1) {
		return -EINVAL;
	}
	(void)wdt_feed(ota.watchdog, ota.watchdog_channel);
	int ret = flash_area_erase(ota.log_area[bank], 0, ota.log_area[bank]->fa_size);

	(void)wdt_feed(ota.watchdog, ota.watchdog_channel);
	return ret;
}
static int slot_write(void *context, uint32_t offset, const void *data, size_t length)
{
	ARG_UNUSED(context);
	if (offset > ota.capacity || length > ota.capacity - offset) {
		return -EFBIG;
	}
	return flash_area_write(ota.secondary, offset, data, length);
}
static int slot_erase(void *context, uint32_t offset, uint32_t length)
{
	ARG_UNUSED(context);
	if (offset % (128U * 1024U) != 0 || length % (128U * 1024U) != 0 ||
	    offset > ota.secondary->fa_size || length > ota.secondary->fa_size - offset) {
		return -EINVAL;
	}
	for (uint32_t cursor = offset; cursor < offset + length; cursor += 128U * 1024U) {
		(void)wdt_feed(ota.watchdog, ota.watchdog_channel);
		int ret = flash_area_erase(ota.secondary, cursor, 128U * 1024U);

		if (ret != 0) {
			return ret;
		}
	}
	return 0;
}
static int validate_slot(void *context, uint32_t length, struct ecat_ota_image_info *info)
{
	ARG_UNUSED(context);
	return ecat_ota_image_validate(&image_ops, &ota.platform.policy, length, info);
}
static uint64_t time_ms(void *context)
{
	ARG_UNUSED(context);
	return (uint64_t)k_uptime_get();
}
static int audit_read(void *context, uint32_t offset, void *data, size_t capacity, size_t *length)
{
	ARG_UNUSED(context);
	return ota.journal_ready ?
		ecat_ota_journal_export(&ota.journal, offset, data, capacity, length) : -ENODEV;
}
static int recover_store(uint32_t session, struct ecat_ota_image_info *primary)
{
	const struct ecat_ota_journal_io log_io = {.read = log_read, .write = log_write, .erase = log_erase};
	int ret = ecat_ota_journal_open(&ota.journal, &log_io, ota.log_area[0]->fa_size);

	if (ret != 0) {
		return ret;
	}
	struct ecat_ota_log_record identity = {.vendor = ota.platform.policy.vendor,
		.product = ota.platform.policy.product, .hardware = ota.platform.policy.hardware,
		.serial = ota.core.config.serial, .session = session,
		.transfer = {.layout = ECAT_OTA_LAYOUT_DURABLE}};
	const struct ecat_ota_store_io io = {.read = read_image, .write = slot_write,
		.erase = slot_erase, .hash = hash_image, .validate = validate_slot, .time_ms = time_ms,
		.reserve_records = 16};

	ret = ecat_ota_store_init(&ota.store, &ota.journal, &io, ota.capacity,
		ota.secondary->fa_size, 128U * 1024U, &identity);
	if (ret != 0) {
		return ret;
	}
	ota.journal_ready = true;
	ret = probe_primary(primary);
	if (ret != 0) {
		return ret;
	}
	return ecat_ota_store_boot(&ota.store, primary, boot_is_img_confirmed(),
		mcuboot_swap_type() != BOOT_SWAP_TYPE_NONE, session);
}
static void durable_work(const struct ecat_ota_job *job, struct ecat_ota_result *r)
{
	if (job->type == ECAT_OTA_RECOVER) {
		r->error = recover_store(job->session, &r->image);
	} else if (!ota.journal_ready || ota.journal.faulted) {
		r->error = -EIO;
	} else if (job->type == ECAT_OTA_BEGIN) {
		if (!boot_is_img_confirmed() || mcuboot_swap_type() != BOOT_SWAP_TYPE_NONE) {
			r->error = -EBUSY;
		} else {
			struct ecat_ota_transfer transfer = {.length = get32(job->data + 28),
				.layout = get32(job->data + 64)};

			memcpy(transfer.hash, job->data + 32, 32);
			struct ecat_ota_image_info primary;

			r->error = probe_primary(&primary);
			if (r->error == 0) {
				memcpy(ota.store.record.previous_digest, primary.digest, 32);
				r->error = ecat_ota_store_begin(&ota.store, &transfer, job->session,
					get32(job->data + 68) != 0, get32(job->data + 72), job->data + 76);
			}
		}
		ota.durable_session = job->session;
		ota.durable_error = r->error;
	} else if (job->type == ECAT_OTA_CANCEL || job->type == ECAT_OTA_UNLOCK) {
		ota.store.opened = false;
		ota.store.buffered = 0;
		ota.store.record.flags = job->type == ECAT_OTA_UNLOCK ? ECAT_OTA_LOG_RELEASED : 0;
		r->error = ecat_ota_store_event(&ota.store,
			job->type == ECAT_OTA_UNLOCK ? ECAT_OTA_LOG_RELEASE : ECAT_OTA_LOG_ABORT,
			job->type == ECAT_OTA_UNLOCK && ota.store.record.phase == ECAT_OTA_LOG_DONE ?
				ECAT_OTA_LOG_DONE : ECAT_OTA_LOG_CLOSED, 0, job->session);
		ota.durable_session = job->session;
		ota.durable_error = r->error;
	} else if (job->type == ECAT_OTA_PAUSE) {
		r->error = ota.durable_error != 0 ? ota.durable_error :
			ecat_ota_store_pause(&ota.store, job->session);
		ota.durable_session = job->session;
	} else if (job->type == ECAT_OTA_CONFIRM) {
		r->error = ecat_ota_store_event(&ota.store, ECAT_OTA_LOG_CONFIRM_INTENT,
			ECAT_OTA_LOG_TESTING, 0, job->session);
		if (r->error == 0) {
			r->error = boot_write_img_confirmed();
		}
		if (r->error == 0) {
			r->error = ecat_ota_store_event(&ota.store, ECAT_OTA_LOG_CONFIRMED,
				ECAT_OTA_LOG_DONE, 0, job->session);
		}
	} else if (job->session != ota.durable_session || ota.durable_error != 0) {
		r->error = ota.durable_error != 0 ? ota.durable_error : -ESTALE;
	} else if (job->type == ECAT_OTA_WRITE) {
		r->error = ecat_ota_store_write(&ota.store, job->offset, job->data, job->length);
		r->written = ota.store.programmed;
	} else if (job->type == ECAT_OTA_VERIFY) {
		r->error = ecat_ota_store_finish(&ota.store);
		r->written = ota.store.accepted;
		r->image = ota.store.record.image;
	} else if (job->type == ECAT_OTA_ACTIVATE) {
		r->error = ota.store.record.phase != ECAT_OTA_LOG_VALID ? -EACCES :
			ecat_ota_store_event(&ota.store, ECAT_OTA_LOG_ACTIVATE_INTENT,
				ECAT_OTA_LOG_ACTIVATING, 0, job->session);
		if (r->error == 0) {
			r->error = boot_request_upgrade(BOOT_UPGRADE_TEST);
		}
		if (r->error == 0) {
			r->error = ecat_ota_store_event(&ota.store, ECAT_OTA_LOG_PENDING,
				ECAT_OTA_LOG_ACTIVATING, 0, job->session);
		}
	} else {
		r->error = -ENOTSUP;
	}
	if (r->error != 0 && ota.journal_ready && !ota.journal.faulted &&
	    (job->type == ECAT_OTA_WRITE || job->type == ECAT_OTA_VERIFY)) {
		bool first = ota.durable_error == 0;

		ota.durable_error = r->error;
		if (first) {
			(void)ecat_ota_store_event(&ota.store, ECAT_OTA_LOG_FAILURE,
				job->type == ECAT_OTA_VERIFY ? ECAT_OTA_LOG_CLOSED : ota.store.record.phase,
				r->error, job->session);
		}
	}
	if (ota.journal_ready && ota.journal.present) {
		r->durable = ota.journal.latest;
	}
}
#endif
static void worker(void *a, void *b, void *c)
{
	struct ecat_ota_job job;
	uint32_t session = 0, written = 0;
	int session_error = -EACCES;

	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	while (true) {
		(void)k_msgq_get(&ota_jobs, &job, K_FOREVER);
		struct ecat_ota_result result = {.type = job.type, .session = job.session};

#if defined(CONFIG_APP_ECAT_OTA_PERSISTENT)
		durable_work(&job, &result);
		(void)k_msgq_put(&ota_results, &result, K_FOREVER);
		continue;
#endif

		if (job.type == ECAT_OTA_ERASE) {
			session = job.session;
			written = 0;
			session_error = boot_is_img_confirmed() ? 0 : -EBUSY;
			if (session_error == 0) {
				session_error = erase_secondary();
			}
			if (session_error == 0) {
				session_error = flash_img_init_id(&ota.writer, FIXED_PARTITION_ID(slot1_partition));
			}
			result.error = session_error;
		} else if (job.type == ECAT_OTA_PROBE) {
			result.error = probe_primary(&result.image);
		} else if (job.type == ECAT_OTA_CONFIRM) {
			result.error = boot_write_img_confirmed();
		} else if (job.session != session || session_error != 0) {
			result.error = session_error != 0 ? session_error : -ESTALE;
		} else if (job.type == ECAT_OTA_WRITE) {
			if (job.offset != written || job.length > ota.capacity - written) {
				session_error = -EFBIG;
			} else {
				session_error = flash_img_buffered_write(&ota.writer, job.data, job.length, false);
				if (session_error == 0) {
					written += job.length;
				}
			}
			result.error = session_error;
			/* 不把仍在块缓冲中的字节报告为已落盘。 */
			result.written = (uint32_t)flash_img_bytes_written(&ota.writer);
		} else if (job.type == ECAT_OTA_VERIFY) {
			session_error = job.length == written ?
				flash_img_buffered_write(&ota.writer, NULL, 0, true) : -EBADMSG;
			if (session_error == 0) {
				session_error = ecat_ota_image_validate(&image_ops,
					&ota.platform.policy, written, &result.image);
			}
			result.error = session_error;
			result.written = written;
		} else if (job.type == ECAT_OTA_ACTIVATE) {
			/* 只有验证任务成功，通信侧又收到最终 ACK 读取事件后才到这里。 */
			result.error = boot_request_upgrade(BOOT_UPGRADE_TEST);
		}
		(void)k_msgq_put(&ota_results, &result, K_FOREVER);
	}
}
static int file_open(void *context, const char *name, bool write, uint32_t password)
{
	ARG_UNUSED(context);
#if defined(CONFIG_APP_ECAT_OTA_PERSISTENT)
	if (write && name != NULL && strcmp(name, "download.req") == 0) {
		if (password != ota.core.config.password) {
			return -EACCES;
		}
		int ret = maintenance_set(true);

		if (ret != 0) {
			return ret;
		}
		ota.core.locked = ota.maintenance_held = true;
	}
#endif
	return ecat_ota_file_open(&ota.core, name, write, password);
}
static int file_write(void *context, uint32_t offset, const uint8_t *data, size_t length)
{
	ARG_UNUSED(context);
	return ecat_ota_file_write(&ota.core, offset, data, length);
}
static int file_read(void *context, uint32_t offset, uint8_t *data, size_t capacity, size_t *length)
{
	ARG_UNUSED(context);
	return ecat_ota_file_read(&ota.core, offset, data, capacity, length);
}
static int file_finish(void *context, bool commit)
{
	ARG_UNUSED(context);
	return ecat_ota_file_finish(&ota.core, commit);
}
static void file_acknowledged(void *context)
{
	ARG_UNUSED(context);
	ecat_ota_file_acknowledged(&ota.core);
}
static void put32(uint8_t *p, uint32_t value)
{
	for (size_t i = 0; i < 4; i++) {
		p[i] = (uint8_t)(value >> (i * 8));
	}
}
static int sdo_read(void *context, uint16_t index, uint8_t sub, void *data, size_t *length)
{
	ARG_UNUSED(context);
	if (index != 0x2002) {
		return ota.downstream.sdo_read != NULL ? ota.downstream.sdo_read(
			ota.downstream.context, index, sub, data, length) : -ENOENT;
	}
	if (sub == 0 && *length >= 1) {
		*(uint8_t *)data = 12;
		*length = 1;
		return 0;
	}
	uint32_t values[] = {0, 0, ota.core.state, ota.core.session, ota.core.received,
		ota.core.written, (uint32_t)ota.core.error, ota.core.locked, ota.capacity,
		ota.core.durable.checkpoint, ota.core.durable.transfer.length,
		(uint32_t)ota.core.durable.sequence, (uint32_t)(ota.core.durable.sequence >> 32)};

	if (sub > 12 || sub == 1 || *length < 4) {
		return -EINVAL;
	}
	put32(data, values[sub]);
	*length = 4;
	return 0;
}
static int sdo_write(void *context, uint16_t index, uint8_t sub, const void *data, size_t length)
{
	ARG_UNUSED(context);
	if (index != 0x2002) {
		return ota.downstream.sdo_write != NULL ? ota.downstream.sdo_write(
			ota.downstream.context, index, sub, data, length) : -ENOENT;
	}
	if (sub != 1 || length != 4 || ota.core.al_state != 2) {
		return -EACCES;
	}
	uint32_t command = get32(data);

	if (command == 1) {
		int ret = maintenance_set(true);

		if (ret != 0) {
			return ret;
		}
		/* 即使准备失败，保持禁用输出，直到显式 release。 */
		ota.core.locked = true;
		ota.maintenance_held = true;
		return ecat_ota_prepare(&ota.core);
	}
	if (command == 2) {
		return ecat_ota_abort(&ota.core);
	}
	if (command == 3) {
		int ret = ecat_ota_release(&ota.core);

		if (ret == 0 && !ota.core.locked) {
			ret = maintenance_set(false);
			ota.maintenance_held = false;
		}
		return ret;
	}
	return -ERANGE;
}
static int ethernet_receive(void *context, const uint8_t *data, size_t length)
{
	ARG_UNUSED(context);
	return ota.downstream.ethernet_receive != NULL ? ota.downstream.ethernet_receive(
		ota.downstream.context, data, length) : -ENOTSUP;
}
int ecat_ota_zephyr_init(const struct ecat_ota_platform_config *config,
	uint32_t vendor, uint32_t product, uint32_t serial, struct ecat_mailbox_ops *mailbox)
{
	if (ota.initialized || config == NULL || mailbox == NULL ||
	    !config->boot_configuration_verified || config->health_check == NULL ||
	    config->policy.vendor != vendor || config->policy.product != product ||
	    config->policy.public_key[0] != 4 ||
	    mailbox->file_open != NULL || mailbox->file_write != NULL) {
		return -EINVAL;
	}
#if defined(CONFIG_APP_ECAT_OTA_PERSISTENT)
	if (!config->persistent_layout_verified || config->policy.layout != ECAT_OTA_LAYOUT_DURABLE) {
		return -EINVAL;
	}
#else
	if (config->policy.layout != 0) {
		return -EXDEV;
	}
#endif
	int ret = flash_area_open(FIXED_PARTITION_ID(slot1_partition), &ota.secondary);

	if (ret != 0) {
		return ret;
	}
	if (ota.secondary->fa_size <= CONFIG_APP_ECAT_OTA_TRAILER_RESERVE ||
	    FIXED_PARTITION_SIZE(slot0_partition) != ota.secondary->fa_size ||
	    FIXED_PARTITION_SIZE(scratch_partition) < 128U * 1024U) {
		flash_area_close(ota.secondary);
		return -EINVAL;
	}
	ota.capacity = ota.secondary->fa_size - CONFIG_APP_ECAT_OTA_TRAILER_RESERVE;
	ota.reading = ota.secondary;
	ota.platform = *config;
	ota.downstream = *mailbox;
#if defined(CONFIG_APP_ECAT_OTA_PERSISTENT)
	BUILD_ASSERT(FIXED_PARTITION_OFFSET(slot0_partition) == 0x20000 &&
		FIXED_PARTITION_SIZE(slot0_partition) == 0x40000 &&
		FIXED_PARTITION_OFFSET(slot1_partition) == 0x60000 &&
		FIXED_PARTITION_SIZE(slot1_partition) == 0x40000 &&
		FIXED_PARTITION_OFFSET(scratch_partition) == 0xa0000 &&
		FIXED_PARTITION_OFFSET(ota_journal0) == 0xc0000 &&
		FIXED_PARTITION_OFFSET(ota_journal1) == 0xe0000,
		"Signed durable layout ID does not match the actual flash map");
	int log_ids[] = {FIXED_PARTITION_ID(ota_journal0), FIXED_PARTITION_ID(ota_journal1)};

	for (unsigned int bank = 0; bank < 2; bank++) {
		ret = flash_area_open(log_ids[bank], &ota.log_area[bank]);
		if (ret != 0) {
			return ret;
		}
		struct flash_pages_info page;

		ret = flash_get_page_info_by_offs(flash_area_get_device(ota.log_area[bank]),
			ota.log_area[bank]->fa_off, &page);
		if (ret != 0 || page.start_offset != ota.log_area[bank]->fa_off ||
		    page.size != 128U * 1024U || ota.log_area[bank]->fa_size != page.size ||
		    flash_area_align(ota.log_area[bank]) > 8) {
			return -EINVAL;
		}
	}
#endif
#if DT_HAS_CHOSEN(zephyr_watchdog)
	ota.watchdog = DEVICE_DT_GET(DT_CHOSEN(zephyr_watchdog));
#else
	ota.watchdog = NULL;
#endif
	if (ota.watchdog == NULL || !device_is_ready(ota.watchdog)) {
		flash_area_close(ota.secondary);
		return -ENODEV;
	}
	struct wdt_timeout_cfg timeout = {.window = {.min = 0, .max = CONFIG_APP_ECAT_OTA_WATCHDOG_MS},
		.flags = WDT_FLAG_RESET_SOC};

	ota.watchdog_channel = wdt_install_timeout(ota.watchdog, &timeout);
	if (ota.watchdog_channel < 0 || (ret = wdt_setup(ota.watchdog, 0)) != 0) {
		flash_area_close(ota.secondary);
		return ota.watchdog_channel < 0 ? ota.watchdog_channel : ret;
	}
	ota.started_ms = ota.progress_ms = (uint64_t)k_uptime_get();
	struct ecat_ota_config core = {.capacity = ota.capacity, .vendor = vendor,
		.product = product, .serial = serial, .password = config->password,
		.session_seed = ((uint32_t)k_cycle_get_32() & 0x7fffffffU) | 1U, .submit = submit};
#if defined(CONFIG_APP_ECAT_OTA_PERSISTENT)
	core.persistent = true;
	core.hardware = config->policy.hardware;
	core.layout = ECAT_OTA_LAYOUT_DURABLE;
	core.audit_read = audit_read;
#endif

	ret = ecat_ota_init(&ota.core, &core, !boot_is_img_confirmed());
	if (ret != 0) {
		return ret;
	}
	ota.initialized = true;
	*mailbox = (struct ecat_mailbox_ops){.sdo_read = sdo_read, .sdo_write = sdo_write,
		.file_open = file_open, .file_read = file_read, .file_write = file_write,
		.file_finish = file_finish, .file_acknowledged = file_acknowledged,
		.ethernet_receive = ethernet_receive};
	k_thread_create(&ota_thread, ota_stack, K_THREAD_STACK_SIZEOF(ota_stack), worker,
		NULL, NULL, NULL, K_PRIO_PREEMPT(4), 0, K_NO_WAIT);
	k_thread_name_set(&ota_thread, "ecat_ota_flash");
	if (ota.core.locked) {
		(void)maintenance_set(true);
		ota.maintenance_held = true;
	}
	return 0;
}
void ecat_ota_zephyr_poll(uint8_t al, bool power, bool stopped)
{
	if (!ota.initialized) {
		return;
	}
	uint64_t now = (uint64_t)k_uptime_get();
	struct ecat_ota_result result;

	while (k_msgq_get(&ota_results, &result, K_NO_WAIT) == 0) {
		ecat_ota_complete(&ota.core, &result);
		ota.progress_ms = now;
	}
	if (!ota.core.locked && ota.maintenance_held) {
		(void)maintenance_set(false);
		ota.maintenance_held = false;
	}
	int health = ota.platform.health_check(ota.platform.context);

	ecat_ota_environment(&ota.core, al, power, stopped, health == 0);
	(void)ecat_ota_tick(&ota.core);
	if (ota.core.state == ECAT_OTA_PENDING_REBOOT ||
	    (ota.core.activation_started && ota.core.state == ECAT_OTA_FAILED) ||
	    (ota.core.trial && now - ota.started_ms > CONFIG_APP_ECAT_OTA_TRIAL_TIMEOUT_MS) ||
	    (ota.core.outstanding != 0 && now - ota.progress_ms > CONFIG_APP_ECAT_OTA_WORK_TIMEOUT_MS)) {
		sys_reboot(SYS_REBOOT_COLD);
		return;
	}
	(void)wdt_feed(ota.watchdog, ota.watchdog_channel);
	if (ota.core.outstanding == 0) {
		ota.progress_ms = now;
	}
}
static int bind_mailbox(void *context, struct ecat_mailbox_ops *mailbox,
			const struct ecat_maintenance_port *maintenance)
{
	struct ota_binding *binding = context;

	if (binding == NULL) {
		return -EINVAL;
	}
	binding->config.maintenance = maintenance;
	return ecat_ota_zephyr_init(&binding->config, binding->vendor,
			binding->product, binding->serial, mailbox);
}

static void poll_service(void *context, uint8_t al_state, bool power_enabled,
			 bool stopped)
{
	ARG_UNUSED(context);
	ecat_ota_zephyr_poll(al_state, power_enabled, stopped);
}

int ecat_ota_zephyr_bind(const struct ecat_ota_platform_config *config,
			uint32_t vendor, uint32_t product, uint32_t serial,
			struct ecat_runtime_hooks *hooks)
{
	if (config == NULL || hooks == NULL) {
		return -EINVAL;
	}
	ota_binding = (struct ota_binding){.config = *config, .vendor = vendor,
		.product = product, .serial = serial};
	*hooks = (struct ecat_runtime_hooks){.bind_mailbox = bind_mailbox,
		.poll = poll_service, .context = &ota_binding};
	return 0;
}
#else
int ecat_ota_zephyr_init(const struct ecat_ota_platform_config *config,
	uint32_t vendor, uint32_t product, uint32_t serial, struct ecat_mailbox_ops *mailbox)
{
	(void)config; (void)vendor; (void)product; (void)serial; (void)mailbox;
	return -ENOTSUP;
}
void ecat_ota_zephyr_poll(uint8_t al, bool power, bool stopped)
{
	(void)al; (void)power; (void)stopped;
}
int ecat_ota_zephyr_bind(const struct ecat_ota_platform_config *config,
			uint32_t vendor, uint32_t product, uint32_t serial,
			struct ecat_runtime_hooks *hooks)
{
	(void)config; (void)vendor; (void)product; (void)serial; (void)hooks;
	return -ENOTSUP;
}
#endif
