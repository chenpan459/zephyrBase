/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_ota_store.h"
#include <errno.h>
#include <string.h>

int ecat_ota_store_init(struct ecat_ota_store *s, struct ecat_ota_journal *j,
	const struct ecat_ota_store_io *io, uint32_t capacity, uint32_t slot_size,
	uint32_t erase_size, const struct ecat_ota_log_record *identity)
{
	if (s == NULL || j == NULL || io == NULL || identity == NULL ||
	    io->read == NULL || io->write == NULL || io->erase == NULL ||
	    io->hash == NULL || io->validate == NULL || io->time_ms == NULL ||
	    capacity == 0 || capacity > slot_size || capacity % ECAT_OTA_STORE_BLOCK != 0 ||
	    erase_size == 0 || erase_size % ECAT_OTA_STORE_BLOCK != 0 || slot_size % erase_size != 0) {
		return -EINVAL;
	}
	*s = (struct ecat_ota_store){.io = *io, .journal = j, .record = *identity,
		.capacity = capacity, .slot_size = slot_size, .erase_size = erase_size};
	if (j->present) {
		const struct ecat_ota_log_record *r = &j->latest;

		if (r->vendor != identity->vendor || r->product != identity->product ||
		    r->hardware != identity->hardware || r->serial != identity->serial ||
		    r->transfer.layout != identity->transfer.layout || r->phase > ECAT_OTA_LOG_CLOSED ||
		    (r->flags & ~(ECAT_OTA_LOG_RELEASED | ECAT_OTA_LOG_TRIAL_OBSERVED |
			ECAT_OTA_LOG_OUTCOME_UNKNOWN)) != 0) {
			return -EXDEV;
		}
		s->record = *r;
	}
	return 0;
}
int ecat_ota_store_event(struct ecat_ota_store *s,
	uint32_t event, uint32_t phase, int error, uint32_t session)
{
	struct ecat_ota_log_record next = s->record;

	next.event = event;
	next.phase = phase;
	next.session = session;
	next.error = error;
	next.uptime_ms = s->io.time_ms(s->io.context);
	int ret = ecat_ota_journal_append(s->journal, &next);

	if (ret == 0) {
		s->record = s->journal->latest;
	}
	return ret;
}
int ecat_ota_store_recover(struct ecat_ota_store *s)
{
	struct ecat_ota_log_record *r = &s->record;
	uint8_t digest[32];

	if (r->phase != ECAT_OTA_LOG_DOWNLOADING && r->phase != ECAT_OTA_LOG_VALID) {
		return -ENOENT;
	}
	if (r->transfer.length == 0 || r->transfer.length > s->capacity ||
	    r->checkpoint > r->transfer.length ||
	    (r->phase == ECAT_OTA_LOG_DOWNLOADING && r->checkpoint % s->erase_size != 0) ||
	    (r->phase == ECAT_OTA_LOG_VALID && r->checkpoint != r->transfer.length)) {
		return -EBADMSG;
	}
	int ret = s->io.hash(s->io.context, r->checkpoint, digest);

	if (ret != 0 || memcmp(digest, r->prefix_hash, 32) != 0) {
		return ret != 0 ? ret : -EBADMSG;
	}
	if (r->phase == ECAT_OTA_LOG_VALID) {
		if (memcmp(digest, r->transfer.hash, 32) != 0) {
			return -EBADMSG;
		}
		struct ecat_ota_image_info image;

		ret = s->io.validate(s->io.context, r->transfer.length, &image);
		if (ret != 0 || memcmp(image.digest, r->image.digest, 32) != 0) {
			return ret != 0 ? ret : -EBADMSG;
		}
		r->image = image;
	}
	s->accepted = s->programmed = r->checkpoint;
	s->buffered = 0;
	s->opened = false;
	return 0;
}
int ecat_ota_store_begin(struct ecat_ota_store *s,
	const struct ecat_ota_transfer *transfer, uint32_t session, bool resume,
	uint32_t expected_offset, const uint8_t prefix_hash[32])
{
	if (transfer == NULL || prefix_hash == NULL || transfer->length == 0 ||
	    transfer->length > s->capacity || transfer->layout != s->record.transfer.layout) {
		return -EINVAL;
	}
	if (resume) {
		if ((s->record.phase != ECAT_OTA_LOG_DOWNLOADING && s->record.phase != ECAT_OTA_LOG_VALID) ||
		    transfer->length != s->record.transfer.length ||
		    memcmp(transfer->hash, s->record.transfer.hash, 32) != 0 ||
		    expected_offset != s->record.checkpoint ||
		    memcmp(prefix_hash, s->record.prefix_hash, 32) != 0) {
			return -ESTALE;
		}
		int ret = ecat_ota_store_recover(s);

		if (ret != 0) {
			return ret;
		}
		if (s->record.phase == ECAT_OTA_LOG_VALID) {
			return ecat_ota_store_event(s, ECAT_OTA_LOG_RESUME, ECAT_OTA_LOG_VALID, 0, session);
		}
	} else {
		if (expected_offset != 0) {
			return -EINVAL;
		}
		s->record.transfer = *transfer;
		s->record.checkpoint = 0;
		s->record.flags = 0;
		memset(&s->record.image, 0, sizeof(s->record.image));
		int ret = s->io.hash(s->io.context, 0, s->record.prefix_hash);

		if (ret != 0) {
			return ret;
		}
	}
	if (s->io.reserve_records != 0) {
		int ret = ecat_ota_journal_reserve(s->journal, s->io.reserve_records);

		if (ret != 0) {
			return ret;
		}
	}
	int ret = ecat_ota_store_event(s, resume ? ECAT_OTA_LOG_RESUME : ECAT_OTA_LOG_BEGIN,
		ECAT_OTA_LOG_DOWNLOADING, 0, session);

	if (ret != 0) {
		return ret;
	}
	/* 日志先于擦除提交；恢复点只能是完整擦除单元边界，未提交尾部全部丢弃。 */
	ret = s->io.erase(s->io.context, s->record.checkpoint, s->slot_size - s->record.checkpoint);
	if (ret != 0) {
		return ret;
	}
	s->accepted = s->programmed = s->record.checkpoint;
	s->buffered = 0;
	s->opened = true;
	return 0;
}
int ecat_ota_store_boot(struct ecat_ota_store *s,
	const struct ecat_ota_image_info *primary, bool confirmed, bool pending, uint32_t session)
{
	struct ecat_ota_log_record *r = &s->record;

	if (primary == NULL) {
		return -EINVAL;
	}
	if (!confirmed) {
		if ((r->phase == ECAT_OTA_LOG_ACTIVATING || r->phase == ECAT_OTA_LOG_TESTING) &&
		    memcmp(primary->digest, r->image.digest, 32) != 0) {
			return -EXDEV;
		}
		r->image = *primary;
		r->flags |= ECAT_OTA_LOG_TRIAL_OBSERVED;
		r->flags &= ~ECAT_OTA_LOG_RELEASED;
		return ecat_ota_store_event(s, ECAT_OTA_LOG_TEST_BOOT, ECAT_OTA_LOG_TESTING, 0, session);
	}
	if (pending) {
		return -EBUSY;
	}
	if (r->phase == ECAT_OTA_LOG_ACTIVATING || r->phase == ECAT_OTA_LOG_TESTING ||
	    r->phase == ECAT_OTA_LOG_DONE) {
		if (memcmp(primary->digest, r->image.digest, 32) == 0) {
			return ecat_ota_store_event(s,
				r->phase == ECAT_OTA_LOG_DONE ? ECAT_OTA_LOG_BOOT : ECAT_OTA_LOG_CONFIRMED,
				ECAT_OTA_LOG_DONE, 0, session);
		}
		if ((r->flags & ECAT_OTA_LOG_TRIAL_OBSERVED) == 0) {
			r->flags |= ECAT_OTA_LOG_OUTCOME_UNKNOWN;
		}
		r->flags &= ~ECAT_OTA_LOG_RELEASED;
		return ecat_ota_store_event(s, ECAT_OTA_LOG_BOOT_OLD, ECAT_OTA_LOG_CLOSED, 0, session);
	}
	if (r->phase == ECAT_OTA_LOG_DOWNLOADING || r->phase == ECAT_OTA_LOG_VALID) {
		int ret = ecat_ota_store_recover(s);

		if (ret != 0) {
			(void)ecat_ota_store_event(s, ECAT_OTA_LOG_FAILURE, ECAT_OTA_LOG_CLOSED, ret, session);
			return ret;
		}
	} else if (!s->journal->present) {
		r->flags = ECAT_OTA_LOG_RELEASED;
		memcpy(r->previous_digest, primary->digest, 32);
	}
	return ecat_ota_store_event(s, ECAT_OTA_LOG_BOOT, r->phase, 0, session);
}
static int flush_block(struct ecat_ota_store *s, size_t payload)
{
	uint8_t readback[ECAT_OTA_STORE_BLOCK];

	if (s->programmed > s->capacity || sizeof(s->buffer) > s->capacity - s->programmed) {
		return -EFBIG;
	}
	memset(s->buffer + payload, 0xff, sizeof(s->buffer) - payload);
	int ret = s->io.write(s->io.context, s->programmed, s->buffer, sizeof(s->buffer));

	if (ret == 0) {
		ret = s->io.read(s->io.context, s->programmed, readback, sizeof(readback));
	}
	if (ret != 0 || memcmp(readback, s->buffer, sizeof(readback)) != 0) {
		return ret != 0 ? ret : -EIO;
	}
	s->programmed += (uint32_t)payload;
	s->buffered = 0;
	if (payload == sizeof(s->buffer) && s->programmed % s->erase_size == 0) {
		struct ecat_ota_log_record previous = s->record;

		ret = s->io.hash(s->io.context, s->programmed, s->record.prefix_hash);
		if (ret == 0) {
			s->record.checkpoint = s->programmed;
			ret = ecat_ota_store_event(s, ECAT_OTA_LOG_CHECKPOINT, ECAT_OTA_LOG_DOWNLOADING,
				0, s->record.session);
		}
		if (ret != 0) {
			s->record = previous;
			return ret;
		}
	}
	return 0;
}
int ecat_ota_store_write(struct ecat_ota_store *s, uint32_t offset, const uint8_t *data, size_t length)
{
	if (!s->opened || data == NULL || offset != s->accepted ||
	    offset > s->record.transfer.length || length > s->record.transfer.length - offset) {
		return -EINVAL;
	}
	while (length != 0) {
		size_t count = sizeof(s->buffer) - s->buffered;

		if (count > length) {
			count = length;
		}
		memcpy(s->buffer + s->buffered, data, count);
		s->buffered += count;
		s->accepted += (uint32_t)count;
		data += count;
		length -= count;
		if (s->buffered == sizeof(s->buffer)) {
			int ret = flush_block(s, sizeof(s->buffer));

			if (ret != 0) {
				s->opened = false;
				return ret;
			}
		}
	}
	return 0;
}
int ecat_ota_store_finish(struct ecat_ota_store *s)
{
	if (!s->opened || s->accepted != s->record.transfer.length) {
		return -EBADMSG;
	}
	int ret = s->buffered != 0 ? flush_block(s, s->buffered) : 0;
	struct ecat_ota_log_record previous = s->record;
	uint8_t digest[32];

	if (ret == 0) {
		ret = s->io.hash(s->io.context, s->accepted, digest);
	}
	if (ret == 0 && memcmp(digest, s->record.transfer.hash, 32) != 0) {
		ret = -EBADMSG;
	}
	if (ret == 0) {
		ret = s->io.validate(s->io.context, s->accepted, &s->record.image);
	}
	if (ret == 0) {
		s->record.checkpoint = s->accepted;
		memcpy(s->record.prefix_hash, digest, 32);
		ret = ecat_ota_store_event(s, ECAT_OTA_LOG_VALIDATED, ECAT_OTA_LOG_VALID, 0, s->record.session);
	}
	if (ret != 0) {
		s->record = previous;
	}
	s->opened = false;
	return ret;
}
int ecat_ota_store_pause(struct ecat_ota_store *s, uint32_t session)
{
	if (s->record.phase != ECAT_OTA_LOG_DOWNLOADING) {
		return -EBUSY;
	}
	s->opened = false;
	s->buffered = 0;
	s->accepted = s->programmed = s->record.checkpoint;
	return ecat_ota_store_event(s, ECAT_OTA_LOG_RESUME, s->record.phase, 0, session);
}
