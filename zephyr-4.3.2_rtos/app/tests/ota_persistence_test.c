/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <openssl/evp.h>
#include "ecat_ota_store.h"
#include "ecat_ota.h"

#define SLOT_SIZE 8192U
#define BANK_SIZE 1024U
#define SECTOR_SIZE 1024U
#define CAPACITY 7680U
static struct {
	uint8_t slot[SLOT_SIZE], bank[2][BANK_SIZE];
} flash, saved;
static struct ecat_ota_journal journal;
static struct ecat_ota_store store;
static uint8_t firmware[5000];
static long budget = -1;
static bool power_lost;
static unsigned int mutations, validations;
static int validation_error;
static struct ecat_ota_transfer transfer = {.length = sizeof(firmware), .layout = 0x20001};

static int program(uint8_t *target, const uint8_t *data, size_t length, bool erase)
{
	if (power_lost) {
		return -EIO;
	}
	mutations++;
	size_t n = budget >= 0 && (size_t)budget < length ? (size_t)budget : length;

	for (size_t i = 0; i < n; i++) {
		if (erase) {
			target[i] = 0xff;
		} else {
			assert((target[i] & data[i]) == data[i]); /* 禁止在脏槽或未擦除尾部直接覆盖。 */
			target[i] &= data[i];
		}
	}
	if (budget >= 0) {
		budget -= (long)n;
	}
	if (n != length) {
		power_lost = true;
		return -EIO;
	}
	return 0;
}
static int log_read(void *ctx, unsigned int bank, uint32_t off, void *data, size_t n)
{
	(void)ctx;
	assert(bank < 2 && off <= BANK_SIZE && n <= BANK_SIZE - off);
	if (power_lost) {
		return -EIO;
	}
	memcpy(data, flash.bank[bank] + off, n);
	return 0;
}
static int log_write(void *ctx, unsigned int bank, uint32_t off, const void *data, size_t n)
{
	(void)ctx;
	assert(bank < 2 && off <= BANK_SIZE && n <= BANK_SIZE - off && off % 8 == 0 && n % 8 == 0);
	return program(flash.bank[bank] + off, data, n, false);
}
static int log_erase(void *ctx, unsigned int bank)
{
	(void)ctx;
	assert(bank < 2);
	return program(flash.bank[bank], NULL, BANK_SIZE, true);
}
static int slot_read(void *ctx, uint32_t off, void *data, size_t n)
{
	(void)ctx;
	assert(off <= SLOT_SIZE && n <= SLOT_SIZE - off);
	if (power_lost) {
		return -EIO;
	}
	memcpy(data, flash.slot + off, n);
	return 0;
}
static int slot_write(void *ctx, uint32_t off, const void *data, size_t n)
{
	(void)ctx;
	assert(off <= CAPACITY && n <= CAPACITY - off && off % 512 == 0 && n == 512);
	return program(flash.slot + off, data, n, false);
}
static int slot_erase(void *ctx, uint32_t off, uint32_t length)
{
	(void)ctx;
	assert(off % SECTOR_SIZE == 0 && length % SECTOR_SIZE == 0 &&
	       off <= SLOT_SIZE && length <= SLOT_SIZE - off);
	return program(flash.slot + off, NULL, length, true);
}
static int hash_slot(void *ctx, uint32_t n, uint8_t out[32])
{
	(void)ctx;
	assert(n <= CAPACITY);
	if (power_lost) {
		return -EIO;
	}
	unsigned int length;

	assert(EVP_Digest(flash.slot, n, out, &length, EVP_sha256(), NULL) == 1 && length == 32);
	return 0;
}
static int validate(void *ctx, uint32_t n, struct ecat_ota_image_info *image)
{
	(void)ctx;
	validations++;
	if (validation_error != 0) {
		return validation_error;
	}
	*image = (struct ecat_ota_image_info){.version_major = 3, .security_counter = 9};
	return hash_slot(NULL, n, image->digest);
}
static uint64_t time_ms(void *ctx)
{
	(void)ctx;
	return mutations;
}
static const struct ecat_ota_journal_io log_io = {.read = log_read, .write = log_write, .erase = log_erase};
static const struct ecat_ota_store_io store_io = {.read = slot_read, .write = slot_write,
	.erase = slot_erase, .hash = hash_slot, .validate = validate, .time_ms = time_ms};
static const struct ecat_ota_log_record identity = {.vendor = 1, .product = 2,
	.hardware = 3, .serial = 4, .transfer = {.layout = 0x20001}};

static void reopen(void)
{
	budget = -1;
	power_lost = false;
	assert(ecat_ota_journal_open(&journal, &log_io, BANK_SIZE) == 0);
	assert(ecat_ota_store_init(&store, &journal, &store_io, CAPACITY,
		SLOT_SIZE, SECTOR_SIZE, &identity) == 0);
}
static void fresh(void)
{
	memset(&flash, 0xff, sizeof(flash));
	reopen();
	/* 工厂初始化锚点完成后才开放 OTA，后续任一写入断电都有旧记录可恢复。 */
	assert(ecat_ota_store_event(&store, ECAT_OTA_LOG_BOOT, ECAT_OTA_LOG_EMPTY, 0, 1) == 0);
}
static void begin(void)
{
	uint8_t empty[32];

	assert(hash_slot(NULL, 0, empty) == 0);
	assert(ecat_ota_store_begin(&store, &transfer, 2, false, 0, empty) == 0);
}
static void send_remaining(void)
{
	while (store.accepted < sizeof(firmware)) {
		uint32_t off = store.accepted;
		size_t n = sizeof(firmware) - off > 116 ? 116 : sizeof(firmware) - off;

		assert(ecat_ota_store_write(&store, off, firmware + off, n) == 0);
	}
	assert(ecat_ota_store_finish(&store) == 0);
	assert(memcmp(flash.slot, firmware, sizeof(firmware)) == 0);
	assert(journal.latest.phase == ECAT_OTA_LOG_VALID &&
	       journal.latest.checkpoint == sizeof(firmware));
}
static void resume(void)
{
	assert(ecat_ota_store_recover(&store) == 0);
	uint32_t checkpoint = store.record.checkpoint;
	uint8_t prefix[32];

	memcpy(prefix, store.record.prefix_hash, 32);
	assert(ecat_ota_store_begin(&store, &transfer, 7, true, checkpoint, prefix) == 0);
	assert(memcmp(flash.slot, firmware, checkpoint) == 0);
}
static void journal_faults(void)
{
	fresh();
	for (unsigned int n = 0; n < 3; n++) {
		assert(ecat_ota_store_event(&store, ECAT_OTA_LOG_BOOT, ECAT_OTA_LOG_EMPTY, 0, n + 2) == 0);
	}
	assert(journal.latest.sequence == 4 && journal.next == BANK_SIZE);
	saved = flash;
	for (long cut = 0; cut <= BANK_SIZE + 512; cut++) {
		flash = saved;
		reopen();
		budget = cut;
		int ret = ecat_ota_store_event(&store, ECAT_OTA_LOG_BEGIN, ECAT_OTA_LOG_DOWNLOADING, 0, 10);

		assert(ret == 0 || ret == -EIO);
		reopen();
		assert(journal.latest.sequence == 4 || journal.latest.sequence == 5);
		assert(ecat_ota_store_event(&store, ECAT_OTA_LOG_BOOT, ECAT_OTA_LOG_EMPTY, 0, 11) == 0);
		assert(journal.latest.sequence == 5 || journal.latest.sequence == 6);
	}
	/* 第二次回收的目标含旧有效记录，部分擦头且旧提交字仍在时也必须恢复。 */
	flash = saved;
	reopen();
	for (unsigned int n = 0; n < 3; n++) {
		assert(ecat_ota_store_event(&store, ECAT_OTA_LOG_BOOT, ECAT_OTA_LOG_EMPTY, 0, 20+n) == 0);
	}
	assert(journal.latest.sequence == 7 && journal.active == 1);
	saved = flash;
	for (long cut = 0; cut <= BANK_SIZE + 512; cut++) {
		flash = saved;
		reopen();
		budget = cut;
		int ret = ecat_ota_store_event(&store, ECAT_OTA_LOG_BEGIN, ECAT_OTA_LOG_DOWNLOADING, 0, 30);

		assert(ret == 0 || ret == -EIO);
		reopen();
		assert(journal.latest.sequence == 7 || journal.latest.sequence == 8);
	}
	fresh();
	for (unsigned int n = 0; n < 3; n++) {
		assert(ecat_ota_store_event(&store, ECAT_OTA_LOG_BOOT, ECAT_OTA_LOG_EMPTY, 0, 40+n) == 0);
	}
	saved = flash;
	flash = saved;
	flash.bank[0][3 * 256 + 100] ^= 1;
	reopen();
	assert(journal.corrupt == 1 && journal.latest.sequence == 3);
	assert(ecat_ota_crc32("123456789", 9) == 0xcbf43926U);
}
static void resume_faults(void)
{
	fresh(); begin();
	assert(ecat_ota_store_write(&store, 0, firmware, 1200) == 0);
	assert(store.record.checkpoint == 1024 && store.buffered == 176);
	reopen(); resume();
	saved = flash;
	/* 每个字节位置切断：数据块、GC 擦除、锚点和检查点提交。 */
	for (long cut = 0; cut <= 2560; cut++) {
		flash = saved;
		reopen();
		assert(ecat_ota_store_recover(&store) == 0);
		store.opened = true; /* 已完成恢复擦尾的同一基线，丢弃全部 RAM。 */
		budget = cut;
		int ret = ecat_ota_store_write(&store, 1024, firmware + 1024, 1024);

		assert(ret == 0 || ret == -EIO);
		reopen();
		assert(journal.latest.checkpoint == 1024 || journal.latest.checkpoint == 2048);
		resume();
		send_remaining();
	}
}
static void bounds_and_recovery(void)
{
	fresh(); begin();
	assert(ecat_ota_store_write(&store, 0, firmware, 2700) == 0);
	assert(store.record.checkpoint == 2048 && store.programmed == 2560);
	reopen();
	assert(ecat_ota_store_recover(&store) == 0);
	unsigned int before = mutations;
	struct ecat_ota_transfer wrong = transfer;

	wrong.hash[0] ^= 1;
	assert(ecat_ota_store_begin(&store, &wrong, 8, true, 2048, store.record.prefix_hash) == -ESTALE);
	assert(ecat_ota_store_begin(&store, &transfer, 8, true, 1024, store.record.prefix_hash) == -ESTALE);
	assert(mutations == before);
	resume(); send_remaining();
	unsigned int checked = validations;

	reopen();
	assert(ecat_ota_store_recover(&store) == 0 && validations == checked + 1);
	flash.slot[2000] ^= 1;
	assert(ecat_ota_store_recover(&store) == -EBADMSG);
	fresh(); begin();
	assert(ecat_ota_store_write(&store, 0, firmware, sizeof(firmware)) == 0);
	validation_error = -EACCES;
	assert(ecat_ota_store_finish(&store) == -EACCES);
	validation_error = 0;
	assert(journal.latest.phase == ECAT_OTA_LOG_DOWNLOADING);
	uint8_t export[32 + 2 * BANK_SIZE];
	size_t n;

	assert(ecat_ota_journal_export(&journal, 0, export, sizeof(export), &n) == 0 && n == sizeof(export));
	assert(memcmp(export, "OTAAUD1", 7) == 0);
	assert(ecat_ota_store_event(&store, ECAT_OTA_LOG_ABORT, ECAT_OTA_LOG_CLOSED, 0, 9) == 0);
	reopen();
	assert(ecat_ota_store_recover(&store) == -ENOENT);
}

static struct ecat_ota core;
static struct ecat_ota_job work[128];
static size_t work_next, work_count;
static bool boot_confirmed = true, boot_pending;
static struct ecat_ota_image_info primary;

static uint32_t get32(const uint8_t *p)
{
	return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put32(uint8_t *p, uint32_t v)
{
	for (size_t i = 0; i < 4; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}
static int queue(void *ctx, const struct ecat_ota_job *job)
{
	(void)ctx;
	assert(work_count < 128);
	work[work_count++] = *job;
	return 0;
}
static int export_read(void *ctx, uint32_t off, void *data, size_t n, size_t *length)
{
	(void)ctx;
	return ecat_ota_journal_export(&journal, off, data, n, length);
}
static void run_work(void)
{
	while (work_next < work_count) {
		struct ecat_ota_job *j = &work[work_next++];
		struct ecat_ota_result r = {.type = j->type, .session = j->session};

		switch (j->type) {
		case ECAT_OTA_RECOVER:
			reopen();
			r.image = primary;
			r.error = ecat_ota_store_boot(&store, &primary, boot_confirmed, boot_pending, j->session);
			break;
		case ECAT_OTA_BEGIN: {
			struct ecat_ota_transfer t = {.length = get32(j->data + 28), .layout = get32(j->data + 64)};

			memcpy(t.hash, j->data + 32, 32);
			r.error = ecat_ota_store_begin(&store, &t, j->session, get32(j->data + 68) != 0,
				get32(j->data + 72), j->data + 76);
			break;
		}
		case ECAT_OTA_WRITE:
			r.error = ecat_ota_store_write(&store, j->offset, j->data, j->length);
			r.written = store.programmed;
			break;
		case ECAT_OTA_VERIFY:
			r.error = ecat_ota_store_finish(&store);
			r.written = store.accepted;
			r.image = store.record.image;
			break;
		case ECAT_OTA_PAUSE:
			r.error = ecat_ota_store_pause(&store, j->session);
			break;
		case ECAT_OTA_ACTIVATE:
			r.error = ecat_ota_store_event(&store, ECAT_OTA_LOG_ACTIVATE_INTENT,
				ECAT_OTA_LOG_ACTIVATING, 0, j->session);
			assert(r.error == 0);
			boot_pending = true;
			r.error = ecat_ota_store_event(&store, ECAT_OTA_LOG_PENDING,
				ECAT_OTA_LOG_ACTIVATING, 0, j->session);
			break;
		case ECAT_OTA_CONFIRM:
			r.error = ecat_ota_store_event(&store, ECAT_OTA_LOG_CONFIRM_INTENT,
				ECAT_OTA_LOG_TESTING, 0, j->session);
			assert(r.error == 0);
			boot_confirmed = true;
			r.error = ecat_ota_store_event(&store, ECAT_OTA_LOG_CONFIRMED,
				ECAT_OTA_LOG_DONE, 0, j->session);
			break;
		case ECAT_OTA_UNLOCK:
			store.record.flags |= ECAT_OTA_LOG_RELEASED;
			r.error = ecat_ota_store_event(&store, ECAT_OTA_LOG_RELEASE,
				store.record.phase, 0, j->session);
			break;
		default:
			assert(!"unexpected persistent job");
		}
		r.durable = journal.latest;
		ecat_ota_complete(&core, &r);
	}
}
static void reboot_core(uint32_t seed)
{
	work_count = work_next = 0;
	struct ecat_ota_config c = {.capacity = CAPACITY, .vendor = 1, .product = 2,
		.serial = 4, .hardware = 3, .layout = transfer.layout, .session_seed = seed,
		.persistent = true, .submit = queue, .audit_read = export_read};

	assert(ecat_ota_init(&core, &c, !boot_confirmed) == 0);
	assert(core.locked && core.state == ECAT_OTA_RECOVERING);
	ecat_ota_environment(&core, 2, false, true, true);
	run_work();
}
static void download_request(bool resuming)
{
	uint8_t data[108] = {0};

	memcpy(data, "OTD1", 4);
	put32(data + 4, 1); put32(data + 8, core.session);
	put32(data + 12, 1); put32(data + 16, 2); put32(data + 20, 3); put32(data + 24, 4);
	put32(data + 28, sizeof(firmware)); memcpy(data + 32, transfer.hash, 32);
	put32(data + 64, transfer.layout); put32(data + 68, resuming);
	if (resuming) {
		put32(data + 72, core.durable.checkpoint);
		memcpy(data + 76, core.durable.prefix_hash, 32);
	} else {
		assert(hash_slot(NULL, 0, data + 76) == 0);
	}
	core.locked = true; /* 板级在进入回调前已原子撤销 PWM 许可。 */
	assert(ecat_ota_file_open(&core, "download.req", true, 0) == 0);
	assert(ecat_ota_file_write(&core, 0, data, sizeof(data)) == 0);
	assert(ecat_ota_file_finish(&core, true) == 0);
	assert(core.state == ECAT_OTA_PREPARING);
	run_work();
	assert(core.state == ECAT_OTA_READY);
}
static void control_request(bool confirm)
{
	uint8_t record[52];

	memcpy(record, confirm ? "OTC1" : "OTA1", 4);
	put32(record + 4, core.session); put32(record + 8, 1);
	put32(record + 12, 2); put32(record + 16, 4);
	memcpy(record + 20, core.image.digest, 32);
	assert(ecat_ota_file_open(&core, confirm ? "confirm.req" : "activate.req", true, 0) == 0);
	assert(ecat_ota_file_write(&core, 0, record, sizeof(record)) == 0);
	assert(ecat_ota_file_finish(&core, true) == 0);
}
static void lifecycle(void)
{
	fresh();
	memset(&primary, 0x11, sizeof(primary));
	boot_confirmed = true;
	boot_pending = false;
	reboot_core(10);
	download_request(false);
	assert(ecat_ota_file_open(&core, "app.signed.bin", true, 0) == 0);
	for (uint32_t off = 0; off < 2700;) {
		size_t n = 2700 - off > 116 ? 116 : 2700 - off;

		assert(ecat_ota_file_write(&core, off, firmware + off, n) == 0);
		off += (uint32_t)n;
	}
	assert(ecat_ota_file_finish(&core, false) == 0 && core.pause_pending);
	assert(ecat_ota_tick(&core) == 0);
	run_work();
	assert(core.state == ECAT_OTA_RESUMABLE && core.written == 2048 && core.locked);
	reboot_core(1000);
	assert(core.state == ECAT_OTA_RESUMABLE && core.durable.checkpoint == 2048);
	download_request(true);
	assert(core.received == 2048);
	assert(ecat_ota_file_open(&core, "app.signed.bin", true, 0) == 0);
	for (uint32_t off = 0; off < sizeof(firmware) - 2048;) {
		size_t n = sizeof(firmware) - 2048 - off > 116 ? 116 : sizeof(firmware) - 2048 - off;

		assert(ecat_ota_file_write(&core, off, firmware + 2048 + off, n) == 0);
		off += (uint32_t)n;
	}
	assert(ecat_ota_file_finish(&core, true) == 0);
	run_work();
	assert(core.state == ECAT_OTA_VALIDATED && core.written == sizeof(firmware));
	control_request(false);
	assert(ecat_ota_tick(&core) == 0 && !boot_pending);
	ecat_ota_file_acknowledged(&core);
	assert(ecat_ota_tick(&core) == 0);
	run_work();
	assert(core.state == ECAT_OTA_PENDING_REBOOT && boot_pending);
	primary = core.image; /* 模拟 MCUboot 已交换，新主槽为候选。 */
	boot_confirmed = false;
	boot_pending = false;
	memset(flash.slot, 0x55, sizeof(flash.slot)); /* slot1 现为旧镜像，绝不能当下载内容。 */
	reboot_core(2000);
	assert(core.state == ECAT_OTA_TEST_BOOT && core.probed && core.locked);
	assert(flash.slot[0] == 0x55 && flash.slot[SLOT_SIZE - 1] == 0x55);
	assert(ecat_ota_prepare(&core) == -ENOTSUP);
	control_request(true); run_work();
	assert(core.state == ECAT_OTA_CONFIRMED && core.locked);
	assert(ecat_ota_release(&core) == 0 && core.locked); /* 持久化完成前不放行。 */
	run_work();
	assert(!core.locked);
	reboot_core(3000);
	assert(core.state == ECAT_OTA_CONFIRMED && !core.locked);
	assert(ecat_ota_file_open(&core, "update-audit.bin", false, 0) == 0);
	assert(ecat_ota_abort(&core) == -EBUSY && ecat_ota_release(&core) == -EBUSY);
	assert(ecat_ota_file_finish(&core, true) == 0);
}
static void boot_outcomes(void)
{
	fresh(); begin(); send_remaining();
	struct ecat_ota_image_info candidate = store.record.image;
	struct ecat_ota_image_info old = {0};

	old.digest[0] = 99;
	assert(ecat_ota_store_event(&store, ECAT_OTA_LOG_ACTIVATE_INTENT, ECAT_OTA_LOG_ACTIVATING, 0, 5) == 0);
	assert(ecat_ota_store_boot(&store, &old, true, false, 6) == 0);
	assert(store.record.event == ECAT_OTA_LOG_BOOT_OLD &&
	       (store.record.flags & ECAT_OTA_LOG_OUTCOME_UNKNOWN));
	assert(ecat_ota_store_event(&store, ECAT_OTA_LOG_ACTIVATE_INTENT, ECAT_OTA_LOG_ACTIVATING, 0, 7) == 0);
	assert(ecat_ota_store_boot(&store, &candidate, false, false, 8) == 0);
	assert(store.record.flags & ECAT_OTA_LOG_TRIAL_OBSERVED);
	assert(ecat_ota_store_boot(&store, &old, true, false, 9) == 0);
	assert(store.record.event == ECAT_OTA_LOG_BOOT_OLD && store.record.phase == ECAT_OTA_LOG_CLOSED);
}
int main(int argc, char **argv)
{
	for (size_t i = 0; i < sizeof(firmware); i++) {
		firmware[i] = (uint8_t)(i * 7);
	}
	unsigned int n;

	assert(EVP_Digest(firmware, sizeof(firmware), transfer.hash, &n, EVP_sha256(), NULL) == 1);
	journal_faults();
	resume_faults();
	bounds_and_recovery();
	boot_outcomes();
	lifecycle();
	if (argc == 2) {
		uint8_t data[32 + 2 * BANK_SIZE];
		size_t count;

		assert(ecat_ota_journal_export(&journal, 0, data, sizeof(data), &count) == 0);
		FILE *file = fopen(argv[1], "wb");

		assert(file != NULL && fwrite(data, 1, count, file) == count && fclose(file) == 0);
	}
	puts("OTA persistent journal and sector-checkpoint power-cut tests: PASS");
	return 0;
}
