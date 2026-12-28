/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_ota.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

enum { FILE_NONE, FILE_IMAGE, FILE_STATUS, FILE_ACTIVATE, FILE_CONFIRM, FILE_DOWNLOAD, FILE_AUDIT };

static uint32_t u32(const uint8_t *p)
{
	return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
const char *ecat_ota_state_name(enum ecat_ota_state state)
{
	static const char *const names[] = {"IDLE", "PREPARING", "READY", "RECEIVING",
		"VERIFYING", "VALIDATED", "ACTIVATION_REQUESTED", "ACTIVATING",
		"PENDING_REBOOT", "TEST_BOOT", "CONFIRMING", "CONFIRMED", "FAILED", "ABORTED",
		"RECOVERING", "RESUMABLE", "SUSPENDING", "ABORTING", "RELEASING"};

	return (unsigned int)state < sizeof(names) / sizeof(names[0]) ? names[state] : "INVALID";
}
static int enqueue(struct ecat_ota *o, const struct ecat_ota_job *job)
{
	int ret = o->config.submit(o->config.context, job);

	if (ret == 0) {
		o->outstanding++;
	}
	return ret;
}
static int submit(struct ecat_ota *o, enum ecat_ota_job_type type)
{
	struct ecat_ota_job job = {.type = type, .session = o->session, .length = o->received};

	return enqueue(o, &job);
}
static int fail(struct ecat_ota *o, int error)
{
	o->error = error;
	o->state = ECAT_OTA_FAILED;
	return error;
}
int ecat_ota_init(struct ecat_ota *o, const struct ecat_ota_config *c, bool trial)
{
	if (o == NULL || c == NULL || c->submit == NULL || c->capacity < 256 ||
	    c->vendor == 0 || c->product == 0 || c->session_seed == 0 ||
	    (c->persistent && (c->audit_read == NULL || c->layout == 0))) {
		return -EINVAL;
	}
	*o = (struct ecat_ota){.config = *c, .session = c->session_seed,
		.state = trial ? ECAT_OTA_TEST_BOOT : ECAT_OTA_IDLE,
		.locked = trial || c->persistent, .trial = trial};
	if (c->persistent) {
		o->state = ECAT_OTA_RECOVERING;
		return submit(o, ECAT_OTA_RECOVER);
	}
	if (trial) {
		return submit(o, ECAT_OTA_PROBE);
	}
	return 0;
}
void ecat_ota_environment(struct ecat_ota *o, uint8_t al, bool power, bool stopped, bool health)
{
	o->al_state = al;
	o->power_enabled = power;
	o->stopped = stopped;
	o->health_ok = health;
}
int ecat_ota_prepare(struct ecat_ota *o)
{
	/* 持久化模式先通过 download.req 绑定完整文件标识，不能先无条件擦槽。 */
	if (o->config.persistent) {
		return -ENOTSUP;
	}
	if (o->trial || o->file != FILE_NONE || o->al_state != 2 || o->power_enabled ||
	    !o->stopped || !o->health_ok || (o->state != ECAT_OTA_IDLE && o->state != ECAT_OTA_FAILED &&
	    o->state != ECAT_OTA_ABORTED && o->state != ECAT_OTA_CONFIRMED)) {
		return -EBUSY;
	}
	if (o->session == UINT32_MAX) {
		return -EOVERFLOW;
	}
	o->locked = true;
	o->session++;
	int ret = submit(o, ECAT_OTA_ERASE);

	if (ret != 0) {
		return fail(o, ret);
	}
	o->state = ECAT_OTA_PREPARING;
	o->received = o->written = 0;
	o->error = 0;
	o->ack_seen = false;
	memset(&o->image, 0, sizeof(o->image));
	return 0;
}
int ecat_ota_abort(struct ecat_ota *o)
{
	if (o->trial || o->activation_started || (o->state >= ECAT_OTA_ACTIVATING &&
	    o->state <= ECAT_OTA_CONFIRMING)) {
		return -EBUSY;
	}
	/* 改变会话使仍在队列中的旧结果失效；工作线程不允许写主槽。 */
	if (o->session == UINT32_MAX) {
		return -EOVERFLOW;
	}
	if (o->config.persistent) {
		if (o->state == ECAT_OTA_RECOVERING || o->state == ECAT_OTA_ABORTING ||
		    o->state == ECAT_OTA_RELEASING || o->file == FILE_AUDIT) {
			return -EBUSY;
		}
		struct ecat_ota_job job = {.type = ECAT_OTA_CANCEL, .session = o->session + 1};
		int ret = enqueue(o, &job);

		if (ret != 0) {
			return ret;
		}
		o->session++;
		o->state = ECAT_OTA_ABORTING;
		o->file = FILE_NONE;
		o->pause_pending = false;
		o->ack_seen = false;
		return 0;
	}
	o->session++;
	o->file = FILE_NONE;
	o->ack_seen = false;
	o->state = ECAT_OTA_ABORTED;
	return 0;
}
int ecat_ota_release(struct ecat_ota *o)
{
	if (!o->locked && o->state == ECAT_OTA_IDLE && o->file == FILE_NONE && o->outstanding == 0) {
		return 0;
	}
	if (o->trial || o->activation_started || o->outstanding != 0 || o->file != FILE_NONE || (o->state != ECAT_OTA_IDLE &&
	    o->state != ECAT_OTA_ABORTED && o->state != ECAT_OTA_FAILED &&
	    o->state != ECAT_OTA_CONFIRMED)) {
		return -EBUSY;
	}
	if (o->config.persistent) {
		int ret = submit(o, ECAT_OTA_UNLOCK);

		if (ret == 0) {
			o->state = ECAT_OTA_RELEASING;
		}
		return ret;
	}
	o->locked = false;
	return 0;
}
void ecat_ota_complete(struct ecat_ota *o, const struct ecat_ota_result *r)
{
	if (o->outstanding != 0) {
		o->outstanding--;
	}
	if (r->session != o->session || o->state == ECAT_OTA_ABORTED ||
	    o->state == ECAT_OTA_FAILED) {
		return;
	}
	if (r->error != 0) {
		if (o->config.persistent) {
			o->durable = r->durable;
		}
		(void)fail(o, r->error);
		return;
	}
	if (o->config.persistent) {
		o->durable = r->durable;
	}
	switch (r->type) {
	case ECAT_OTA_ERASE:
		if (o->state == ECAT_OTA_PREPARING) {
			o->state = ECAT_OTA_READY;
		}
		break;
	case ECAT_OTA_WRITE:
		if (r->written <= o->received && r->written >= o->written) {
			o->written = r->written;
		} else {
			(void)fail(o, -EIO);
		}
		break;
	case ECAT_OTA_VERIFY:
		if (o->state == ECAT_OTA_VERIFYING && r->written == o->received) {
			o->written = r->written;
			o->image = r->image;
			o->state = ECAT_OTA_VALIDATED;
		} else {
			(void)fail(o, -EIO);
		}
		break;
	case ECAT_OTA_ACTIVATE:
		if (o->state == ECAT_OTA_ACTIVATING) {
			o->state = ECAT_OTA_PENDING_REBOOT;
		}
		break;
	case ECAT_OTA_PROBE:
		if (o->trial) {
			o->image = r->image;
			o->probed = true;
		}
		break;
	case ECAT_OTA_CONFIRM:
		if (o->state == ECAT_OTA_CONFIRMING) {
			o->state = ECAT_OTA_CONFIRMED;
			o->trial = false;
			/* 确认不恢复电机；主站仍需显式解除维护锁。 */
		}
		break;
	case ECAT_OTA_RECOVER:
		o->image = r->image;
		o->received = o->written = r->durable.checkpoint;
		if (o->trial) {
			o->state = ECAT_OTA_TEST_BOOT;
			o->probed = true;
		} else if (r->durable.phase == ECAT_OTA_LOG_VALID) {
			o->state = ECAT_OTA_VALIDATED;
			o->image = r->durable.image;
		} else if (r->durable.phase == ECAT_OTA_LOG_DOWNLOADING) {
			o->state = ECAT_OTA_RESUMABLE;
		} else if (r->durable.phase == ECAT_OTA_LOG_DONE) {
			o->state = ECAT_OTA_CONFIRMED;
			o->locked = (r->durable.flags & ECAT_OTA_LOG_RELEASED) == 0;
		} else {
			o->state = ECAT_OTA_IDLE;
			o->locked = r->durable.event != ECAT_OTA_LOG_BOOT ||
				(r->durable.flags & ECAT_OTA_LOG_RELEASED) == 0;
		}
		break;
	case ECAT_OTA_BEGIN:
		o->received = o->written = r->durable.checkpoint;
		o->state = r->durable.phase == ECAT_OTA_LOG_VALID ? ECAT_OTA_VALIDATED : ECAT_OTA_READY;
		o->image = r->durable.image;
		break;
	case ECAT_OTA_PAUSE:
		o->received = o->written = r->durable.checkpoint;
		o->state = ECAT_OTA_RESUMABLE;
		break;
	case ECAT_OTA_CANCEL:
		o->state = ECAT_OTA_ABORTED;
		break;
	case ECAT_OTA_UNLOCK:
		o->state = ECAT_OTA_IDLE;
		o->locked = false;
		break;
	}
}
void ecat_ota_file_acknowledged(struct ecat_ota *o)
{
	if (o->state == ECAT_OTA_ACTIVATION_REQUESTED) {
		o->ack_seen = true;
	}
}
int ecat_ota_tick(struct ecat_ota *o)
{
	if (o->pause_pending) {
		int ret = submit(o, ECAT_OTA_PAUSE);

		if (ret == 0) {
			o->pause_pending = false;
		} else if (ret != -EAGAIN) {
			o->pause_pending = false;
			return fail(o, ret);
		}
	}
	if (o->state == ECAT_OTA_ACTIVATION_REQUESTED && o->ack_seen) {
		if (!o->locked || o->power_enabled || !o->stopped || !o->health_ok ||
		    (o->al_state != 2 && o->al_state != 3)) {
			return fail(o, -EACCES);
		}
		int ret = submit(o, ECAT_OTA_ACTIVATE);

		if (ret == 0) {
			o->state = ECAT_OTA_ACTIVATING;
			o->activation_started = true;
		} else if (ret != -EAGAIN) {
			return fail(o, ret);
		}
	}
	return 0;
}
int ecat_ota_file_open(struct ecat_ota *o, const char *name, bool write, uint32_t password)
{
	if (name == NULL || o->file != FILE_NONE) {
		return -EBUSY;
	}
	if (password != o->config.password) {
		return -EACCES;
	}
	if (!write && strcmp(name, "update-status.json") == 0) {
		char digest[65], file_hash[65], prefix_hash[65];
		static const char hex[] = "0123456789abcdef";

		for (size_t i = 0; i < 32; i++) {
			digest[2 * i] = hex[o->image.digest[i] >> 4];
			digest[2 * i + 1] = hex[o->image.digest[i] & 15];
			file_hash[2 * i] = hex[o->durable.transfer.hash[i] >> 4];
			file_hash[2 * i + 1] = hex[o->durable.transfer.hash[i] & 15];
			prefix_hash[2 * i] = hex[o->durable.prefix_hash[i] >> 4];
			prefix_hash[2 * i + 1] = hex[o->durable.prefix_hash[i] & 15];
		}
		digest[64] = 0;
		file_hash[64] = prefix_hash[64] = 0;
		int n = snprintf(o->snapshot, sizeof(o->snapshot),
			"{\"state\":\"%s\",\"session\":%u,\"vendor\":%u,\"product\":%u,"
			"\"serial\":%u,\"received\":%u,\"written\":%u,\"capacity\":%u,"
			"\"error\":%d,\"locked\":%s,\"trial\":%s,\"digest\":\"%s\","
			"\"version\":\"%u.%u.%u+%u\",\"persistent\":%s,\"hardware\":%u,"
			"\"layout\":%u,\"total\":%u,\"checkpoint\":%u,\"sequence\":%llu,"
			"\"file_hash\":\"%s\",\"prefix_hash\":\"%s\",\"busy\":%s,"
			"\"resume_available\":%s}\n",
			ecat_ota_state_name(o->state), o->session, o->config.vendor, o->config.product,
			o->config.serial, o->received, o->written, o->config.capacity, o->error,
			o->locked ? "true" : "false", o->trial ? "true" : "false", digest,
			o->image.version_major, o->image.version_minor, o->image.version_revision,
			o->image.version_build, o->config.persistent ? "true" : "false",
			o->config.hardware, o->config.layout, o->durable.transfer.length,
			o->durable.checkpoint, (unsigned long long)o->durable.sequence, file_hash, prefix_hash,
			o->outstanding != 0 || o->pause_pending ? "true" : "false",
			o->config.persistent && !o->trial && !o->activation_started &&
			(o->durable.phase == ECAT_OTA_LOG_DOWNLOADING || o->durable.phase == ECAT_OTA_LOG_VALID) ?
				"true" : "false");

		if (n < 0 || (size_t)n >= sizeof(o->snapshot)) {
			return -ENOSPC;
		}
		o->snapshot_length = (size_t)n;
		o->file = FILE_STATUS;
	} else if (!write && strcmp(name, "update-audit.bin") == 0 && o->config.persistent &&
		   o->config.audit_read != NULL && o->outstanding == 0 && !o->pause_pending &&
		   o->state != ECAT_OTA_ACTIVATION_REQUESTED && !o->activation_started) {
		/* 单一文件会话锁住会改变日志的命令，保证原始两 bank 导出一致。 */
		o->file = FILE_AUDIT;
	} else if (!write || !o->locked || o->power_enabled || !o->stopped ||
		   (o->al_state != 2 && o->al_state != 3)) {
		return -EACCES;
	} else if (strcmp(name, "app.signed.bin") == 0 && o->state == ECAT_OTA_READY) {
		o->file = FILE_IMAGE;
		o->state = ECAT_OTA_RECEIVING;
		o->file_base = o->received;
	} else if (strcmp(name, "download.req") == 0 && o->config.persistent &&
		   !o->trial && !o->activation_started && o->health_ok && o->outstanding == 0 &&
		   (o->state == ECAT_OTA_IDLE || o->state == ECAT_OTA_RESUMABLE ||
		    o->state == ECAT_OTA_FAILED || o->state == ECAT_OTA_ABORTED ||
		    o->state == ECAT_OTA_CONFIRMED || o->state == ECAT_OTA_VALIDATED)) {
		o->file = FILE_DOWNLOAD;
	} else if (strcmp(name, "activate.req") == 0 && o->state == ECAT_OTA_VALIDATED) {
		o->file = FILE_ACTIVATE;
	} else if (strcmp(name, "confirm.req") == 0 && o->state == ECAT_OTA_TEST_BOOT &&
		   o->probed && o->health_ok && o->al_state == 2) {
		o->file = FILE_CONFIRM;
	} else {
		return -EACCES;
	}
	o->file_offset = 0;
	return 0;
}
int ecat_ota_file_write(struct ecat_ota *o, uint32_t offset, const uint8_t *data, size_t length)
{
	if (data == NULL || length > ECAT_OTA_CHUNK_MAX || offset != o->file_offset) {
		return -EINVAL;
	}
	if (o->file == FILE_IMAGE && o->state == ECAT_OTA_RECEIVING) {
		uint32_t limit = o->config.persistent ? o->durable.transfer.length : o->config.capacity;

		if (o->file_base > limit || offset > limit - o->file_base ||
		    length > limit - o->file_base - offset) {
			return fail(o, -EFBIG);
		}
		if (length != 0) {
			struct ecat_ota_job job = {.type = ECAT_OTA_WRITE, .session = o->session,
				.offset = o->file_base + offset, .length = (uint32_t)length};

			memcpy(job.data, data, length);
			int ret = enqueue(o, &job);

			if (ret != 0) {
				return ret == -EAGAIN ? ret : fail(o, ret);
			}
		}
		o->received += (uint32_t)length;
	} else if (o->file == FILE_ACTIVATE || o->file == FILE_CONFIRM || o->file == FILE_DOWNLOAD) {
		size_t size = o->file == FILE_DOWNLOAD ? ECAT_OTA_DOWNLOAD_SIZE : ECAT_OTA_CONTROL_SIZE;

		if (offset > size || length > size - offset) {
			return -EFBIG;
		}
		memcpy(o->control + offset, data, length);
	} else {
		return -EACCES;
	}
	o->file_offset += length;
	return 0;
}
int ecat_ota_file_read(struct ecat_ota *o, uint32_t offset, uint8_t *data,
		       size_t capacity, size_t *length)
{
	if (o->file == FILE_AUDIT) {
		return o->config.audit_read(o->config.context, offset, data, capacity, length);
	}
	if (o->file != FILE_STATUS || data == NULL || length == NULL ||
	    offset > o->snapshot_length) {
		return -EINVAL;
	}
	*length = o->snapshot_length - offset;
	if (*length > capacity) {
		*length = capacity;
	}
	memcpy(data, o->snapshot + offset, *length);
	return 0;
}
int ecat_ota_file_finish(struct ecat_ota *o, bool commit)
{
	int ret = 0;

	if (!commit) {
		if (o->file == FILE_IMAGE && o->state != ECAT_OTA_FAILED) {
			if (o->config.persistent && o->session != UINT32_MAX) {
				/* 断网是暂停，不是用户取消；即使队列暂满也保留重试请求。 */
				o->session++;
				o->state = ECAT_OTA_SUSPENDING;
				o->pause_pending = true;
			} else {
				(void)ecat_ota_abort(o);
			}
		}
		o->file = FILE_NONE;
		return 0;
	}
	if (o->file == FILE_IMAGE) {
		if (o->state != ECAT_OTA_RECEIVING || o->received == 0 ||
		    (o->config.persistent && o->received != o->durable.transfer.length)) {
			return fail(o, -EBADMSG);
		}
		ret = submit(o, ECAT_OTA_VERIFY);
		if (ret == 0) {
			o->state = ECAT_OTA_VERIFYING;
		}
	} else if (o->file == FILE_DOWNLOAD) {
		const uint8_t *b = o->control;

		if (o->file_offset != ECAT_OTA_DOWNLOAD_SIZE || memcmp(b, "OTD1", 4) != 0 ||
		    u32(b + 4) != 1 || u32(b + 8) != o->session ||
		    u32(b + 12) != o->config.vendor || u32(b + 16) != o->config.product ||
		    u32(b + 20) != o->config.hardware || u32(b + 24) != o->config.serial ||
		    u32(b + 28) == 0 || u32(b + 28) > o->config.capacity ||
		    u32(b + 64) != o->config.layout || u32(b + 68) > 1 || o->session == UINT32_MAX) {
			return -EACCES;
		}
		struct ecat_ota_job job = {.type = ECAT_OTA_BEGIN, .session = o->session + 1,
			.length = ECAT_OTA_DOWNLOAD_SIZE};

		memcpy(job.data, b, ECAT_OTA_DOWNLOAD_SIZE);
		ret = enqueue(o, &job);
		if (ret == 0) {
			o->session++;
			o->state = ECAT_OTA_PREPARING;
			o->error = 0;
			o->ack_seen = false;
		}
	} else if (o->file == FILE_ACTIVATE || o->file == FILE_CONFIRM) {
		if (o->file_offset != ECAT_OTA_CONTROL_SIZE ||
		    memcmp(o->control, o->file == FILE_ACTIVATE ? "OTA1" : "OTC1", 4) != 0 ||
		    u32(o->control + 4) != o->session || u32(o->control + 8) != o->config.vendor ||
		    u32(o->control + 12) != o->config.product || u32(o->control + 16) != o->config.serial ||
		    memcmp(o->control + 20, o->image.digest, 32) != 0) {
			return -EACCES;
		}
		if (o->file == FILE_ACTIVATE && o->state == ECAT_OTA_VALIDATED) {
			o->state = ECAT_OTA_ACTIVATION_REQUESTED;
			o->ack_seen = false;
		} else if (o->file == FILE_CONFIRM && o->state == ECAT_OTA_TEST_BOOT && o->health_ok) {
			ret = submit(o, ECAT_OTA_CONFIRM);
			if (ret == 0) {
				o->state = ECAT_OTA_CONFIRMING;
			}
		} else {
			return -EBUSY;
		}
	} else if (o->file != FILE_STATUS && o->file != FILE_AUDIT) {
		return -EINVAL;
	}
	if (ret == 0) {
		o->file = FILE_NONE;
	}
	return ret;
}
