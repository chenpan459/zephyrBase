/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_ota_journal.h"
#include <errno.h>
#include <string.h>

static uint32_t get32(const uint8_t *p)
{
	return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put32(uint8_t *p, uint32_t value)
{
	for (size_t i = 0; i < 4; i++) {
		p[i] = (uint8_t)(value >> (8 * i));
	}
}
static uint64_t get64(const uint8_t *p)
{
	return get32(p) | ((uint64_t)get32(p + 4) << 32);
}
static void put64(uint8_t *p, uint64_t value)
{
	put32(p, (uint32_t)value);
	put32(p + 4, (uint32_t)(value >> 32));
}
uint32_t ecat_ota_crc32(const void *data, size_t length)
{
	const uint8_t *p = data;
	uint32_t crc = UINT32_MAX;

	for (size_t i = 0; i < length; i++) {
		crc ^= p[i];
		for (unsigned int bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
		}
	}
	return ~crc;
}
static bool erased(const uint8_t *data)
{
	for (size_t i = 0; i < ECAT_OTA_LOG_RECORD_SIZE; i++) {
		if (data[i] != 0xff) {
			return false;
		}
	}
	return true;
}
static void encode(const struct ecat_ota_log_record *r, uint8_t *b)
{
	memset(b, 0, ECAT_OTA_LOG_RECORD_SIZE);
	memcpy(b, "OTAJ", 4);
	b[4] = 1;
	b[7] = 1; /* 小端 uint16 记录长度为 256 字节。 */
	put64(b + 8, r->sequence);
	const uint32_t words[] = {r->event, r->phase, r->vendor, r->product, r->hardware,
		r->serial, r->transfer.layout, r->session, r->transfer.length, r->checkpoint};

	for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
		put32(b + 16 + 4 * i, words[i]);
	}
	memcpy(b + 56, r->transfer.hash, 32);
	memcpy(b + 88, r->prefix_hash, 32);
	memcpy(b + 120, r->image.digest, 32);
	memcpy(b + 152, r->previous_digest, 32);
	put32(b + 184, r->image.version_major);
	put32(b + 188, r->image.version_minor);
	put32(b + 192, r->image.version_revision);
	put32(b + 196, r->image.version_build);
	put32(b + 200, r->image.security_counter);
	put32(b + 204, (uint32_t)r->error);
	put64(b + 208, r->uptime_ms);
	put32(b + 216, r->flags);
	put32(b + 244, ecat_ota_crc32(b, 244));
	memcpy(b + 248, "OTACOMM1", 8);
}
static int decode(const uint8_t *b, struct ecat_ota_log_record *r)
{
	if (memcmp(b + 248, "OTACOMM1", 8) != 0) {
		return -EINPROGRESS;
	}
	if (get32(b + 244) != ecat_ota_crc32(b, 244) || get64(b + 8) == 0) {
		return -EBADMSG;
	}
	/* 旧 bank 擦除中断时可能留下提交标记和被擦坏的头，先验 CRC 才能识别。 */
	if (memcmp(b, "OTAJ", 4) != 0 || b[4] != 1 || b[5] != 0 || b[6] != 0 || b[7] != 1) {
		return -EPROTONOSUPPORT;
	}
	*r = (struct ecat_ota_log_record){.sequence = get64(b + 8),
		.event = get32(b + 16), .phase = get32(b + 20), .vendor = get32(b + 24),
		.product = get32(b + 28), .hardware = get32(b + 32), .serial = get32(b + 36),
		.session = get32(b + 44), .checkpoint = get32(b + 52),
		.error = (int32_t)get32(b + 204), .uptime_ms = get64(b + 208), .flags = get32(b + 216),
		.transfer = {.layout = get32(b + 40), .length = get32(b + 48)},
		.image = {.version_major = get32(b + 184), .version_minor = get32(b + 188),
			.version_revision = get32(b + 192), .version_build = get32(b + 196),
			.security_counter = get32(b + 200)}};
	memcpy(r->transfer.hash, b + 56, 32);
	memcpy(r->prefix_hash, b + 88, 32);
	memcpy(r->image.digest, b + 120, 32);
	memcpy(r->previous_digest, b + 152, 32);
	return 0;
}
int ecat_ota_journal_open(struct ecat_ota_journal *j,
	const struct ecat_ota_journal_io *io, uint32_t size)
{
	uint8_t data[ECAT_OTA_LOG_RECORD_SIZE];
	uint32_t used[2] = {0, 0};
	bool nonempty = false;

	if (j == NULL || io == NULL || io->read == NULL || io->write == NULL || io->erase == NULL ||
	    size < 2 * ECAT_OTA_LOG_RECORD_SIZE || size % ECAT_OTA_LOG_RECORD_SIZE != 0 ||
	    size > (UINT32_MAX - ECAT_OTA_LOG_HEADER_SIZE) / 2) {
		return -EINVAL;
	}
	*j = (struct ecat_ota_journal){.io = *io, .bank_size = size};
	/* 先确定占用边界；半写入槽位永不重复编程。 */
	for (unsigned int bank = 0; bank < 2; bank++) {
		for (uint32_t offset = 0; offset < size; offset += sizeof(data)) {
			int ret = io->read(io->context, bank, offset, data, sizeof(data));

			if (ret != 0) {
				return ret;
			}
			if (!erased(data)) {
				used[bank] = offset + sizeof(data);
				nonempty = true;
			}
		}
	}
	for (unsigned int bank = 0; bank < 2; bank++) {
		for (uint32_t offset = 0; offset < used[bank]; offset += sizeof(data)) {
			struct ecat_ota_log_record record;
			int ret = io->read(io->context, bank, offset, data, sizeof(data));

			if (ret != 0) {
				return ret;
			}
			if (erased(data)) {
				continue;
			}
			ret = decode(data, &record);
			if (ret == -EPROTONOSUPPORT) {
				return ret;
			}
			if (ret != 0) {
				j->torn += ret == -EINPROGRESS;
				j->corrupt += ret != -EINPROGRESS;
				continue;
			}
			if (!j->present || record.sequence > j->latest.sequence ||
			    (record.sequence == j->latest.sequence && used[bank] < used[j->active])) {
				j->latest = record;
				j->active = bank;
				j->present = true;
			}
		}
	}
	j->next = used[j->active];
	if (nonempty && !j->present) {
		return -EBADMSG;
	}
	return 0;
}
static int write_record(struct ecat_ota_journal *j, unsigned int bank,
	uint32_t offset, const struct ecat_ota_log_record *r)
{
	uint8_t data[256], readback[256];

	encode(r, data);
	int ret = j->io.write(j->io.context, bank, offset, data, 248);

	if (ret == 0) {
		ret = j->io.read(j->io.context, bank, offset, readback, 248);
	}
	if (ret == 0 && memcmp(data, readback, 248) != 0) {
		ret = -EIO;
	}
	/* CRC 和正文均完成后才写独立提交标记。 */
	if (ret == 0) {
		ret = j->io.write(j->io.context, bank, offset + 248, data + 248, 8);
	}
	if (ret == 0) {
		ret = j->io.read(j->io.context, bank, offset, readback, 256);
	}
	if (ret == 0 && memcmp(data, readback, 256) != 0) {
		ret = -EIO;
	}
	return ret;
}
int ecat_ota_journal_reserve(struct ecat_ota_journal *j, uint32_t records)
{
	if (j == NULL || j->faulted) {
		return -EIO;
	}
	if (records == 0 || records > j->bank_size / ECAT_OTA_LOG_RECORD_SIZE - 1) {
		return -EINVAL;
	}
	if ((j->bank_size - j->next) / ECAT_OTA_LOG_RECORD_SIZE < records) {
		unsigned int target = j->active ^ 1U;
		int ret = j->io.erase(j->io.context, target);

		if (ret == 0 && j->present) {
			ret = write_record(j, target, 0, &j->latest);
		}
		if (ret != 0) {
			j->faulted = true;
			return ret;
		}
		/* 锚点已完整提交，此时才切换，旧 bank 仍保留原记录。 */
		j->active = target;
		j->next = j->present ? ECAT_OTA_LOG_RECORD_SIZE : 0;
	}
	return 0;
}
int ecat_ota_journal_append(struct ecat_ota_journal *j, const struct ecat_ota_log_record *record)
{
	if (j == NULL || record == NULL || j->faulted) {
		return -EIO;
	}
	if (j->present && j->latest.sequence == UINT64_MAX) {
		return -EOVERFLOW;
	}
	int ret = ecat_ota_journal_reserve(j, 1);

	if (ret != 0) {
		return ret;
	}
	struct ecat_ota_log_record next = *record;

	next.sequence = j->present ? j->latest.sequence + 1 : 1;
	ret = write_record(j, j->active, j->next, &next);

	if (ret != 0) {
		j->faulted = true;
		return ret;
	}
	j->latest = next;
	j->present = true;
	j->next += ECAT_OTA_LOG_RECORD_SIZE;
	return 0;
}
int ecat_ota_journal_export(struct ecat_ota_journal *j,
	uint32_t offset, void *data, size_t capacity, size_t *length)
{
	uint8_t header[32] = {0};
	uint8_t *out = data;
	uint32_t total = 32 + 2 * j->bank_size;

	if (data == NULL || length == NULL || offset > total) {
		return -EINVAL;
	}
	memcpy(header, "OTAAUD1", 7);
	put32(header + 8, ECAT_OTA_LOG_RECORD_SIZE);
	put32(header + 12, j->bank_size);
	put64(header + 16, j->present ? j->latest.sequence : 0);
	put32(header + 24, j->torn);
	put32(header + 28, j->corrupt);
	*length = total - offset < capacity ? total - offset : capacity;
	size_t remaining = *length;

	while (remaining != 0) {
		size_t count;
		if (offset < 32) {
			count = 32 - offset < remaining ? 32 - offset : remaining;
			memcpy(out, header + offset, count);
		} else {
			uint32_t relative = offset - 32;
			unsigned int bank = relative / j->bank_size;
			uint32_t bank_offset = relative % j->bank_size;

			count = j->bank_size - bank_offset < remaining ? j->bank_size - bank_offset : remaining;
			int ret = j->io.read(j->io.context, bank, bank_offset, out, count);

			if (ret != 0) {
				return ret;
			}
		}
		offset += (uint32_t)count;
		out += count;
		remaining -= count;
	}
	return 0;
}
