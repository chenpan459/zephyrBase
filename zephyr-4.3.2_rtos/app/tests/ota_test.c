/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include "ecat_ota.h"
#include "ecat_mailbox.h"

static uint8_t storage[8192], image[8192], registers[8192];
static size_t image_length;
static struct ecat_ota_policy policy = {.vendor = 0x1234, .product = 0x5678,
	.hardware = 1, .boot_version = 1, .parameter_abi = 1};
static EVP_PKEY *key;
static struct ecat_ota ota;
static struct ecat_ota_job jobs[128];
static size_t job_count, job_next;
static unsigned int activations, confirmations, flash_writes;
static bool backpressure;
static bool finish_backpressure;

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v)
{
	put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16));
}
static void digest(const void *data, size_t length, uint8_t out[32])
{
	unsigned int n;

	assert(EVP_Digest(data, length, out, &n, EVP_sha256(), NULL) == 1 && n == 32);
}
static int read_image(void *context, uint32_t offset, void *data, size_t length)
{
	(void)context;
	if (offset > sizeof(storage) || length > sizeof(storage) - offset) {
		return -EFBIG;
	}
	memcpy(data, storage + offset, length);
	return 0;
}
static int hash_image(void *context, uint32_t length, uint8_t out[32])
{
	(void)context;
	assert(length <= sizeof(storage));
	digest(storage, length, out);
	return 0;
}
static int verify(void *context, const uint8_t hash[32], const uint8_t *sig, size_t length)
{
	(void)context;
	EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(key, NULL);

	assert(ctx != NULL && EVP_PKEY_verify_init(ctx) == 1);
	assert(EVP_PKEY_CTX_set_signature_md(ctx, EVP_sha256()) == 1);
	int ret = EVP_PKEY_verify(ctx, sig, length, hash, 32);

	EVP_PKEY_CTX_free(ctx);
	return ret == 1 ? 0 : -EACCES;
}
static const struct ecat_ota_image_ops image_ops = {.read = read_image,
	.hash = hash_image, .verify = verify};

static void make_image(void)
{
	key = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "prime256v1");
	assert(key != NULL);
	uint8_t *der = NULL;
	int der_length = i2d_PUBKEY(key, &der);

	assert(der_length > 0);
	digest(der, (size_t)der_length, policy.key_hash);
	OPENSSL_free(der);
	memset(image, 0, sizeof(image));
	put32(image, 0x96f3b83d);
	put16(image + 8, 32);
	put16(image + 10, 48);
	put32(image + 12, 512);
	image[20] = 1;
	for (size_t i = 32; i < 544; i++) {
		image[i] = (uint8_t)i;
	}
	uint8_t *prot = image + 544;

	put16(prot, 0x6908); put16(prot + 2, 48);
	put16(prot + 4, 0x50); put16(prot + 6, 4); put32(prot + 8, 1);
	put16(prot + 12, ECAT_OTA_POLICY_TLV); put16(prot + 14, 32);
	memcpy(prot + 16, "ECAT", 4); put16(prot + 20, 1); put16(prot + 22, 32);
	put32(prot + 24, policy.vendor); put32(prot + 28, policy.product);
	put32(prot + 32, 1); put32(prot + 36, 1); put32(prot + 40, 1); put32(prot + 44, 1);
	uint8_t *tlv = image + 592;
	uint8_t hash[32], signature[80];
	size_t sig_length = sizeof(signature);
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();

	assert(ctx != NULL && EVP_DigestSignInit(ctx, NULL, EVP_sha256(), NULL, key) == 1);
	assert(EVP_DigestSign(ctx, signature, &sig_length, image, 592) == 1);
	EVP_MD_CTX_free(ctx);
	digest(image, 592, hash);
	put16(tlv, 0x6907);
	put16(tlv + 4, 0x10); put16(tlv + 6, 32); memcpy(tlv + 8, hash, 32);
	put16(tlv + 40, 1); put16(tlv + 42, 32); memcpy(tlv + 44, policy.key_hash, 32);
	put16(tlv + 76, 0x22); put16(tlv + 78, (uint16_t)sig_length);
	memcpy(tlv + 80, signature, sig_length);
	put16(tlv + 2, (uint16_t)(80 + sig_length));
	image_length = 592 + 80 + sig_length;
}
static void image_tests(void)
{
	struct ecat_ota_image_info info;

	memcpy(storage, image, image_length);
	assert(ecat_ota_image_validate(&image_ops, &policy, (uint32_t)image_length, &info) == 0);
	assert(info.version_major == 1 && info.security_counter == 1);
	storage[100] ^= 1;
	assert(ecat_ota_image_validate(&image_ops, &policy, (uint32_t)image_length, &info) == -EBADMSG);
	memcpy(storage, image, image_length);
	storage[image_length - 1] ^= 1;
	assert(ecat_ota_image_validate(&image_ops, &policy, (uint32_t)image_length, &info) == -EACCES);
	memcpy(storage, image, image_length);
	policy.hardware = 2;
	assert(ecat_ota_image_validate(&image_ops, &policy, (uint32_t)image_length, &info) == -EXDEV);
	policy.hardware = 1;
	policy.security_floor = 2;
	assert(ecat_ota_image_validate(&image_ops, &policy, (uint32_t)image_length, &info) == -EACCES);
	policy.security_floor = 0;
	for (size_t n = 0; n < image_length; n++) {
		assert(ecat_ota_image_validate(&image_ops, &policy, (uint32_t)n, &info) != 0);
	}
	/* 单字节破坏遍历镜像头、策略、摘要、签名，每种都必须拒绝。 */
	size_t positions[] = {0, 8, 10, 12, 16, 548, 550, 556, 568, 572, 576, 580, 584,
		588, 592, 594, 600, 636, 668, 670, image_length - 1};
	for (size_t i = 0; i < sizeof(positions) / sizeof(positions[0]); i++) {
		memcpy(storage, image, image_length);
		storage[positions[i]] ^= 0x80;
		assert(ecat_ota_image_validate(&image_ops, &policy, (uint32_t)image_length, &info) != 0);
	}
}
static int queue(void *context, const struct ecat_ota_job *job)
{
	(void)context;
	if (backpressure) {
		return -EAGAIN;
	}
	assert(job_count < 128);
	jobs[job_count++] = *job;
	return 0;
}
static void run_jobs(void)
{
	while (job_next < job_count) {
		struct ecat_ota_job *j = &jobs[job_next++];
		struct ecat_ota_result r = {.type = j->type, .session = j->session};

		switch (j->type) {
		case ECAT_OTA_ERASE:
			memset(storage, 0xff, sizeof(storage));
			break;
		case ECAT_OTA_WRITE:
			memcpy(storage + j->offset, j->data, j->length);
			flash_writes++;
			r.written = j->offset + j->length;
			break;
		case ECAT_OTA_VERIFY:
			r.error = ecat_ota_image_validate(&image_ops, &policy, j->length, &r.image);
			r.written = j->length;
			break;
		case ECAT_OTA_ACTIVATE:
			activations++;
			break;
		case ECAT_OTA_CONFIRM:
			confirmations++;
			break;
		case ECAT_OTA_PROBE:
			memcpy(storage, image, image_length);
			r.error = ecat_ota_image_validate(&image_ops, &policy, (uint32_t)image_length, &r.image);
			break;
		default:
			assert(!"legacy fixture received a persistent job");
			break;
		}
		ecat_ota_complete(&ota, &r);
	}
}
static void init(bool trial)
{
	struct ecat_ota_config config = {.capacity = sizeof(storage), .vendor = policy.vendor,
		.product = policy.product, .serial = 99, .session_seed = 1, .submit = queue};

	job_count = job_next = 0;
	assert(ecat_ota_init(&ota, &config, trial) == 0);
	ecat_ota_environment(&ota, 2, false, true, true);
}
static void control(uint8_t record[52], bool confirm)
{
	memcpy(record, confirm ? "OTC1" : "OTA1", 4);
	put32(record + 4, ota.session); put32(record + 8, policy.vendor);
	put32(record + 12, policy.product); put32(record + 16, 99);
	memcpy(record + 20, ota.image.digest, 32);
}
static void state_tests(void)
{
	init(false);
	ecat_ota_environment(&ota, 8, false, true, true);
	assert(ecat_ota_prepare(&ota) == -EBUSY);
	ecat_ota_environment(&ota, 2, true, true, true);
	assert(ecat_ota_prepare(&ota) == -EBUSY);
	ecat_ota_environment(&ota, 2, false, false, true);
	assert(ecat_ota_prepare(&ota) == -EBUSY);
	ecat_ota_environment(&ota, 2, false, true, true);
	assert(ecat_ota_file_open(&ota, "app.signed.bin", true, 0) == -EACCES);
	assert(ecat_ota_prepare(&ota) == 0 && ota.locked);
	assert(ecat_ota_release(&ota) == -EBUSY);
	assert(ecat_ota_abort(&ota) == 0);
	assert(ecat_ota_release(&ota) == -EBUSY); /* 旧 Flash 工作仍在执行。 */
	run_jobs();
	assert(ota.state == ECAT_OTA_ABORTED);
	assert(ecat_ota_release(&ota) == 0);
	assert(ecat_ota_prepare(&ota) == 0);
	run_jobs();
	assert(ota.state == ECAT_OTA_READY);
	assert(ecat_ota_file_open(&ota, "app.signed.bin", true, 0) == 0);
	assert(ecat_ota_file_write(&ota, 1, image, 1) == -EINVAL);
	backpressure = true;
	assert(ecat_ota_file_write(&ota, 0, image, 10) == -EAGAIN && ota.received == 0);
	backpressure = false;
	for (size_t offset = 0; offset < image_length;) {
		size_t count = image_length - offset > 116 ? 116 : image_length - offset;

		assert(ecat_ota_file_write(&ota, (uint32_t)offset, image + offset, count) == 0);
		offset += count;
	}
	assert(ecat_ota_file_finish(&ota, true) == 0 && ota.state == ECAT_OTA_VERIFYING);
	assert(ecat_ota_file_open(&ota, "activate.req", true, 0) == -EACCES);
	assert(ecat_ota_file_open(&ota, "update-status.json", false, 0) == 0);
	run_jobs();
	assert(ota.state == ECAT_OTA_VALIDATED && ota.written == image_length);
	uint8_t snapshot[ECAT_OTA_STATUS_SIZE];
	size_t snapshot_length;

	assert(ecat_ota_file_read(&ota, 0, snapshot, sizeof(snapshot) - 1, &snapshot_length) == 0);
	snapshot[snapshot_length] = 0;
	assert(strstr((char *)snapshot, "VERIFYING") != NULL); /* 打开时的快照不随状态变化。 */
	assert(ecat_ota_file_finish(&ota, true) == 0);
	uint8_t record[52];

	control(record, false);
	assert(ecat_ota_file_open(&ota, "activate.req", true, 0) == 0);
	record[4] ^= 1;
	assert(ecat_ota_file_write(&ota, 0, record, sizeof(record)) == 0);
	assert(ecat_ota_file_finish(&ota, true) == -EACCES);
	assert(ecat_ota_file_finish(&ota, false) == 0);
	control(record, false);
	assert(ecat_ota_file_open(&ota, "activate.req", true, 0) == 0);
	assert(ecat_ota_file_write(&ota, 0, record, sizeof(record)) == 0);
	assert(ecat_ota_file_finish(&ota, true) == 0);
	assert(ecat_ota_tick(&ota) == 0 && activations == 0);
	ecat_ota_file_acknowledged(&ota);
	assert(ecat_ota_tick(&ota) == 0);
	run_jobs();
	assert(ota.state == ECAT_OTA_PENDING_REBOOT && activations == 1);
	assert(ecat_ota_abort(&ota) == -EBUSY && ecat_ota_release(&ota) == -EBUSY);

	init(true);
	assert(ota.locked && ecat_ota_prepare(&ota) == -EBUSY);
	assert(ecat_ota_file_open(&ota, "confirm.req", true, 0) == -EACCES);
	run_jobs();
	ecat_ota_environment(&ota, 2, false, true, false);
	assert(ecat_ota_file_open(&ota, "confirm.req", true, 0) == -EACCES);
	ecat_ota_environment(&ota, 2, false, true, true);
	control(record, true);
	assert(ecat_ota_file_open(&ota, "confirm.req", true, 0) == 0);
	assert(ecat_ota_file_write(&ota, 0, record, sizeof(record)) == 0);
	assert(ecat_ota_file_finish(&ota, true) == 0);
	run_jobs();
	assert(ota.state == ECAT_OTA_CONFIRMED && !ota.trial && ota.locked && confirmations == 1);
	assert(ecat_ota_release(&ota) == 0 && !ota.locked);
}

static int file_open(void *ctx, const char *name, bool write, uint32_t password)
{
	(void)ctx; return ecat_ota_file_open(&ota, name, write, password);
}
static int file_write(void *ctx, uint32_t off, const uint8_t *data, size_t n)
{
	(void)ctx; return ecat_ota_file_write(&ota, off, data, n);
}
static int file_finish(void *ctx, bool commit)
{
	(void)ctx;
	return commit && finish_backpressure ? -EAGAIN : ecat_ota_file_finish(&ota, commit);
}
static void ack(void *ctx)
{
	(void)ctx; ecat_ota_file_acknowledged(&ota);
}
static int esc_read(void *ctx, uint16_t address, void *data, size_t n)
{
	(void)ctx;
	assert(address + n <= sizeof(registers));
	memcpy(data, registers + address, n);
	if (address == 0x1200) {
		registers[0x805] &= (uint8_t)~8U;
	}
	return 0;
}
static int esc_write(void *ctx, uint16_t address, const void *data, size_t n)
{
	(void)ctx;
	assert(address + n <= sizeof(registers));
	memcpy(registers + address, data, n);
	if (address == 0x1300) {
		registers[0x80d] |= 8;
	}
	return 0;
}
static void send(struct ecat_mailbox *m, const struct ecat_esc *esc, uint16_t op,
	uint32_t number, const void *data, size_t n, uint64_t now)
{
	static uint8_t counter;
	uint8_t *request = registers + 0x1200;

	memset(request, 0, 128);
	put16(request, (uint16_t)(n + 6));
	counter = counter % 7 + 1;
	request[5] = (uint8_t)((counter << 4) | 4);
	put16(request + 6, op); put32(request + 8, number);
	memcpy(request + 12, data, n);
	registers[0x805] |= 8;
	assert(ecat_mailbox_poll(m, esc, now) == 0);
}
static void drain(struct ecat_mailbox *m, const struct ecat_esc *esc, uint64_t now)
{
	assert(registers[0x80d] & 8);
	registers[0x80d] &= (uint8_t)~8U;
	assert(ecat_mailbox_poll(m, esc, now) == 0);
}
static void mailbox_tests(void)
{
	init(false);
	assert(ecat_ota_prepare(&ota) == 0);
	run_jobs();
	memset(registers, 0, sizeof(registers));
	put16(registers + 0x800, 0x1200); put16(registers + 0x802, 128);
	registers[0x804] = 0x26; registers[0x806] = 1;
	put16(registers + 0x808, 0x1300); put16(registers + 0x80a, 128);
	registers[0x80c] = 0x22; registers[0x80e] = 1;
	struct ecat_mailbox_ops ops = {.file_open = file_open, .file_write = file_write,
		.file_finish = file_finish, .file_acknowledged = ack};
	struct ecat_drive drive;
	struct ecat_mailbox mailbox;
	static const struct ecat_esc_ops esc_ops = {.read = esc_read, .write = esc_write};
	struct ecat_esc esc = {.ops = &esc_ops};

	ecat_drive_init(&drive);
	ecat_mailbox_init(&mailbox, &drive, &ops);
	send(&mailbox, &esc, 2, 0, "app.signed.bin", 14, 1);
	drain(&mailbox, &esc, 2);
	unsigned int before = flash_writes;
	backpressure = true;
	send(&mailbox, &esc, 3, 1, image, 116, 3);
	assert(mailbox.foe_deferred && !(registers[0x80d] & 8) && ota.received == 0);
	backpressure = false;
	assert(ecat_mailbox_poll(&mailbox, &esc, 4) == 0);
	drain(&mailbox, &esc, 5);
	run_jobs();
	assert(ota.received == 116 && flash_writes == before + 1);
	uint32_t packet = 2;
	for (size_t offset = 116; offset < image_length; packet++) {
		size_t count = image_length - offset > 116 ? 116 : image_length - offset;

		finish_backpressure = count < 116;
		send(&mailbox, &esc, 3, packet, image + offset, count, packet * 10);
		if (finish_backpressure) {
			size_t queued = job_count;

			assert(mailbox.foe_deferred && mailbox.foe_data_written);
			assert(ecat_mailbox_poll(&mailbox, &esc, packet * 10 + 1) == 0);
			assert(job_count == queued); /* finish 重试不能再次接纳最后一个 DATA。 */
			finish_backpressure = false;
			assert(ecat_mailbox_poll(&mailbox, &esc, packet * 10 + 2) == 0);
			assert(job_count == queued + 1);
		}
		drain(&mailbox, &esc, packet * 10 + 1);
		offset += count;
		run_jobs();
	}
	assert(ota.state == ECAT_OTA_VALIDATED);
	uint8_t record[52];

	control(record, false);
	send(&mailbox, &esc, 2, 0, "activate.req", 12, 500);
	drain(&mailbox, &esc, 501);
	send(&mailbox, &esc, 3, 1, record, sizeof(record), 502);
	assert(ota.state == ECAT_OTA_ACTIVATION_REQUESTED && !ota.ack_seen);
	assert(ecat_ota_tick(&ota) == 0 && job_next == job_count);
	/* 最后 ACK 前插入邮箱 Repeat：重放 WRQ 的旧 ACK 不能触发激活。 */
	registers[0x80e] ^= 2;
	assert(ecat_mailbox_poll(&mailbox, &esc, 503) == 0);
	assert(mailbox.repeat_active && !ota.ack_seen);
	drain(&mailbox, &esc, 504);
	assert(!ota.ack_seen && !mailbox.repeat_active);
	drain(&mailbox, &esc, 505);
	assert(ota.ack_seen);
	assert(ecat_ota_tick(&ota) == 0);
	run_jobs();
	assert(ota.state == ECAT_OTA_PENDING_REBOOT);

	/* 恰好完整 DATA 必须等待零长度结束包；无效固件即使收完也不激活。 */
	init(false);
	assert(ecat_ota_prepare(&ota) == 0);
	run_jobs();
	ecat_mailbox_reset(&mailbox);
	send(&mailbox, &esc, 2, 0, "app.signed.bin", 14, 600);
	drain(&mailbox, &esc, 601);
	send(&mailbox, &esc, 3, 1, image, 116, 602);
	drain(&mailbox, &esc, 603);
	run_jobs();
	assert(ota.state == ECAT_OTA_RECEIVING);
	send(&mailbox, &esc, 3, 2, image, 0, 604);
	drain(&mailbox, &esc, 605);
	run_jobs();
	assert(ota.state == ECAT_OTA_FAILED && ota.locked);
}

int main(int argc, char **argv)
{
	make_image();
	if (argc == 3 || argc == 4) {
		if (argc == 4) {
			policy.layout = (uint32_t)strtoul(argv[3], NULL, 0);
		}
		FILE *f = fopen(argv[1], "rb");

		assert(f != NULL);
		size_t length = fread(storage, 1, sizeof(storage), f);

		assert(!ferror(f) && feof(f)); fclose(f);
		f = fopen(argv[2], "rb");
		assert(f != NULL);
		EVP_PKEY *public_key = d2i_PUBKEY_fp(f, NULL);

		fclose(f);
		assert(public_key != NULL);
		EVP_PKEY_free(key); key = public_key;
		uint8_t *der = NULL;
		int n = i2d_PUBKEY(key, &der);

		assert(n > 0); digest(der, (size_t)n, policy.key_hash); OPENSSL_free(der);
		struct ecat_ota_image_info info;

		assert(ecat_ota_image_validate(&image_ops, &policy, (uint32_t)length, &info) == 0);
	} else {
		image_tests();
		state_tests();
		mailbox_tests();
	}
	EVP_PKEY_free(key);
	puts("OTA signed image, state machine, backpressure and ACK lifecycle: PASS");
	return 0;
}
