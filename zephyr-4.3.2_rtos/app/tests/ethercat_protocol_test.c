/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "ecat_mailbox.h"
#include "ecat_dc.h"
#include "ecat_al.h"
#include "ecat_od.h"

static uint8_t ram[0x2000], input[ECAT_MBX_MAX], output[ECAT_MBX_MAX];
static struct ecat_mailbox mailbox;
static struct ecat_drive drive;
static unsigned int writes, commits, aborts, received;
static uint8_t file[600];
static size_t file_length;
static uint8_t application_data[80];
static unsigned int application_writes;
static uint16_t fail_address;
static unsigned int fail_count;
static bool reject_commit, reject_write;
static void request(uint8_t type, uint16_t length, uint8_t counter);
static int handle(uint64_t now);

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	put16(p, (uint16_t)v);
	put16(p + 2, (uint16_t)(v >> 16));
}

static int esc_read(void *ctx, uint16_t address, void *data, size_t length)
{
	(void)ctx;
	assert(address + length <= sizeof(ram));
	memcpy(data, ram + address, length);
	if (address == 0x1200) {
		ram[0x805] &= (uint8_t)~8U;
	}
	if (address == 0x120) {
		ram[0x220] &= (uint8_t)~1U;
	}
	return 0;
}

static int esc_write(void *ctx, uint16_t address, const void *data, size_t length)
{
	(void)ctx;
	if (address == fail_address && fail_count != 0) {
		fail_count--;
		return -EIO;
	}
	assert(address + length <= sizeof(ram));
	memcpy(ram + address, data, length);
	if (address == 0x1300) {
		ram[0x80d] |= 8;
	}
	if (address == 0x80f && (*(const uint8_t *)data & 1U) != 0) {
		ram[0x80d] = 0;
	}
	return 0;
}

static int application_read(void *ctx, uint16_t index, uint8_t sub,
			    void *data, size_t *length)
{
	(void)ctx;
	if (index != 0x2000) {
		return -ENOENT;
	}
	if (sub != 0 || *length < sizeof(application_data)) {
		return -EINVAL;
	}
	memcpy(data, application_data, sizeof(application_data));
	*length = sizeof(application_data);
	return 0;
}

static int application_write(void *ctx, uint16_t index, uint8_t sub,
			     const void *data, size_t length)
{
	(void)ctx;
	if (index != 0x2000) {
		return -ENOENT;
	}
	if (sub != 0 || length != sizeof(application_data)) {
		return -EINVAL;
	}
	memcpy(application_data, data, length);
	application_writes++;
	return 0;
}

static void segmented_sdo_test(void)
{
	mailbox.ops.sdo_read = application_read;
	mailbox.ops.sdo_write = application_write;
	mailbox.tx_size = mailbox.rx_size = 64;
	request(3, 26, 1);
	put16(input + 6, 0x2000);
	input[8] = 0x21;
	put16(input + 9, 0x2000);
	put32(input + 12, 80);
	for (size_t i = 0; i < 16; i++) {
		input[16 + i] = (uint8_t)i;
	}
	assert(handle(100) == 16 && mailbox.sdo_active);
	request(3, 23, 2);
	put16(input + 6, 0x2000);
	for (size_t i = 0; i < 20; i++) {
		input[9 + i] = (uint8_t)(16 + i);
	}
	assert(handle(101) == 16 && output[8] == 0x20 && application_writes == 0);
	assert(handle(102) == 16 && mailbox.sdo_offset == 36);
	request(3, 47, 3);
	put16(input + 6, 0x2000);
	input[8] = 0x11;
	for (size_t i = 0; i < 44; i++) {
		input[9 + i] = (uint8_t)(36 + i);
	}
	assert(handle(103) == 16 && output[8] == 0x30 && application_writes == 1);
	for (size_t i = 0; i < 80; i++) {
		assert(application_data[i] == (uint8_t)i);
	}
	mailbox.tx_size = 42;
	request(3, 10, 4);
	put16(input + 6, 0x2000);
	input[8] = 0x40;
	put16(input + 9, 0x2000);
	assert(handle(104) == 42 && output[8] == 0x41 && output[16] == 0);
	assert(mailbox.sdo_offset == 26);
	request(3, 10, 5);
	put16(input + 6, 0x2000);
	input[8] = 0x60;
	assert(handle(105) == 42 && output[8] == 0 && output[9] == 26);
	assert(handle(106) == 42 && mailbox.sdo_offset == 59);
	input[5] = 0x63;
	input[8] = 0x70;
	assert(handle(107) == 30 && output[8] == 0x11 && output[9] == 59);
	assert(!mailbox.sdo_active);
	/* Toggle 错误必须中止，不得提交尚未收完的数据。 */
	request(3, 10, 1);
	put16(input + 6, 0x2000);
	input[8] = 0x21;
	put16(input + 9, 0x6040);
	put32(input + 12, 2);
	assert(handle(110) == 16 && mailbox.sdo_active);
	request(3, 10, 2);
	put16(input + 6, 0x2000);
	input[8] = 0x1b; /* 2 字节末段，错误的 Toggle=1。 */
	assert(handle(111) == 16 && output[8] == 0x80 && output[14] == 3);
	assert(!mailbox.sdo_active && application_writes == 1);
	request(3, 10, 3);
	put16(input + 6, 0x2000);
	input[8] = 0x21;
	put16(input + 9, 0x6040);
	put32(input + 12, 2);
	assert(handle(120) == 16);
	request(3, 10, 4);
	put16(input + 6, 0x2000);
	input[8] = 0x0b;
	assert(handle(4000) == 16 && output[8] == 0x80 && output[14] == 4);
	mailbox.ops.sdo_read = NULL;
	mailbox.ops.sdo_write = NULL;
	ecat_mailbox_reset(&mailbox);
}

static const struct ecat_esc_ops esc_ops = {esc_read, esc_write};
static const struct ecat_esc esc = {&esc_ops, NULL};

static int file_open(void *ctx, const char *name, bool write, uint32_t password)
{
	(void)ctx;
	(void)password;
	if (strcmp(name, "demo.bin") != 0) {
		return -ENOENT;
	}
	if (write) {
		file_length = 0;
	}
	return 0;
}

static int file_write(void *ctx, uint32_t offset, const uint8_t *data, size_t n)
{
	(void)ctx;
	if (reject_write) {
		return -EIO;
	}
	assert(offset + n <= sizeof(file));
	memcpy(file + offset, data, n);
	file_length = offset + n;
	writes++;
	return 0;
}

static int file_read(void *ctx, uint32_t offset, uint8_t *data, size_t cap, size_t *n)
{
	(void)ctx;
	assert(offset <= file_length);
	*n = file_length - offset < cap ? file_length - offset : cap;
	memcpy(data, file + offset, *n);
	return 0;
}

static int finish(void *ctx, bool commit)
{
	(void)ctx;
	if (commit) {
		if (reject_commit) {
			return -EIO;
		}
		commits++;
	} else {
		aborts++;
	}
	return 0;
}

static int receive(void *ctx, const uint8_t *frame, size_t n)
{
	(void)ctx;
	assert(n == 60);
	for (size_t i = 0; i < n; i++) {
		assert(frame[i] == (uint8_t)i);
	}
	received++;
	return 0;
}

static void request(uint8_t type, uint16_t length, uint8_t counter)
{
	memset(input, 0, sizeof(input));
	put16(input, length);
	input[5] = type | (counter << 4);
}

static int handle(uint64_t now)
{
	return ecat_mailbox_handle(&mailbox, input, sizeof(input), output,
				   sizeof(output), now);
}

static void coe_test(void)
{
	for (uint16_t map = 0x1600; map <= 0x1a00; map += 0x400) {
		unsigned int bits = 0;

		for (uint8_t sub = 1; sub <= 7; sub++) {
			uint8_t value[4];
			size_t length = sizeof(value);

			assert(ecat_drive_sdo_read(&drive, map, sub, value, &length) == 0);
			bits += value[0];
		}
		assert(bits == ECAT_RXPDO_SIZE * 8);
	}
	request(3, 10, 1);
	put16(input + 6, 0x2000);
	input[8] = 0x2b;
	put16(input + 9, 0x6040);
	put16(input + 12, 6);
	assert(handle(1) == 16 && output[8] == 0x60);
	assert(drive.rxpdo.control_word == 6);
	/* 相同请求重放响应，不能再次修改字典。 */
	drive.rxpdo.control_word = 7;
	assert(handle(2) == 16 && drive.rxpdo.control_word == 7);
	input[5] = 0x23;
	input[8] = 0x40;
	assert(handle(3) == 16 && output[8] == 0x4b && output[12] == 7);
	put16(input + 9, 0xffff);
	assert(handle(4) == 16 && output[8] == 0x80 && output[15] == 6);
	put16(input + 9, 0x6041);
	input[8] = 0x2b;
	assert(handle(5) == 16 && output[12] == 2 && output[14] == 1);
	put16(input + 9, 0x6040);
	input[8] = 0x2f;
	assert(handle(6) == 16 && output[8] == 0x80 && output[14] == 7);
	/* normal download 的声明长度必须与实际数据相符。 */
	request(3, 12, 3);
	put16(input + 6, 0x2000);
	input[8] = 0x21;
	put16(input + 9, 0x6040);
	put32(input + 12, 2);
	put16(input + 16, 15);
	assert(handle(7) == 16 && drive.rxpdo.control_word == 15);
	put16(input, 255);
	assert(handle(8) == -EMSGSIZE);
}

static void foe_test(void)
{
	mailbox.rx_size = mailbox.tx_size = 64;
	request(4, 14, 1);
	put16(input + 6, 2);
	memcpy(input + 12, "demo.bin", 8);
	assert(handle(10) == 12 && output[6] == 4);
	request(4, 58, 2);
	put16(input + 6, 3);
	put32(input + 8, 1);
	memset(input + 12, 0xab, 52);
	assert(handle(11) == 12 && writes == 1);
	input[5] = 0x34; /* FoE 包号重传，使用不同邮箱计数器。 */
	assert(handle(12) == 12 && writes == 1);
	request(4, 7, 4);
	put16(input + 6, 3);
	put32(input + 8, 2);
	input[12] = 0xcd;
	assert(handle(13) == 12 && commits == 1 && file_length == 53);
	assert(handle(14) == 12 && commits == 1);
	input[5] = 0x54;
	assert(handle(14) == 12 && commits == 1 && writes == 2);
	request(4, 14, 5);
	put16(input + 6, 1);
	memcpy(input + 12, "demo.bin", 8);
	assert(handle(15) == 64 && output[6] == 3 && output[12] == 0xab);
	request(4, 6, 6);
	put16(input + 6, 4);
	put32(input + 8, 1);
	assert(handle(16) == 13 && output[12] == 0xcd);
	put32(input + 8, 2);
	input[5] = 0x74;
	assert(handle(17) == 0 && !mailbox.foe_open);
	assert(commits == 2);
}

static void eoe_test(void)
{
	request(2, 36, 1);
	put16(input + 8, (uint16_t)((2U << 6) | (1U << 12)));
	for (size_t i = 0; i < 32; i++) {
		input[10 + i] = (uint8_t)i;
	}
	assert(handle(20) == 0 && received == 0);
	request(2, 32, 2);
	put16(input + 6, 0x100);
	put16(input + 8, (uint16_t)(1U | (1U << 6) | (1U << 12)));
	for (size_t i = 0; i < 28; i++) {
		input[10 + i] = (uint8_t)(32 + i);
	}
	assert(handle(21) == 0 && received == 1);
	assert(handle(22) == 0 && received == 1);
	input[5] = 0x32;
	assert(handle(23) == 10 && (output[5] & 15U) == 0);
}

static void transport_test(void)
{
	unsigned int aborts_before = aborts;

	drive.emergency_count = 0;
	ecat_mailbox_reset(&mailbox);
	memset(ram, 0, sizeof(ram));
	put16(ram + 0x800, 0x1200);
	put16(ram + 0x802, 64);
	ram[0x804] = 0x26;
	ram[0x806] = 1;
	put16(ram + 0x808, 0x1300);
	put16(ram + 0x80a, 64);
	ram[0x80c] = 0x22;
	ram[0x80e] = 1;
	request(3, 10, 1);
	put16(input + 6, 0x2000);
	input[8] = 0x40;
	put16(input + 9, 0x6040);
	memcpy(ram + 0x1200, input, 64);
	ram[0x805] = ram[0x80d] = 8;
	assert(ecat_mailbox_poll(&mailbox, &esc, 100) == 0);
	assert(mailbox.pending == 16 && ram[0x805] == 0);
	ram[0x80d] = 0;
	assert(ecat_mailbox_poll(&mailbox, &esc, 101) == 0);
	assert(mailbox.pending == 0 && ram[0x1308] == 0x4b);
	/* 完整以太网帧按 32 字节边界分片，接收邮箱满时保留待发片。 */
	uint8_t frame[60];
	for (size_t i = 0; i < sizeof(frame); i++) {
		frame[i] = (uint8_t)i;
	}
	assert(ecat_mailbox_queue_ethernet(&mailbox, frame, sizeof(frame)) == 0);
	assert(ecat_mailbox_poll(&mailbox, &esc, 102) == 0 && mailbox.pending == 42);
	ram[0x80d] = 0;
	assert(ecat_mailbox_poll(&mailbox, &esc, 103) == 0);
	assert(ram[0x1300] == 36 && ram[0x130a] == 0);
	ram[0x80d] = 0;
	assert(ecat_mailbox_poll(&mailbox, &esc, 104) == 0);
	assert(ram[0x1307] == 1 && ram[0x130a] == 32);
	/* 未完成 FoE 写入超时，后端必须收到中止。 */
	request(4, 14, 2);
	put16(input + 6, 2);
	memcpy(input + 12, "demo.bin", 8);
	assert(handle(200) == 12);
	assert(ecat_mailbox_poll(&mailbox, &esc, 4000) == 0);
	assert(aborts == aborts_before + 1 && !mailbox.foe_open);
}

static void foe_failure_test(void)
{
	for (unsigned int fail = 0; fail < 2; fail++) {
		ecat_mailbox_reset(&mailbox);
		mailbox.rx_size = mailbox.tx_size = 64;
		request(4, 14, 1);
		put16(input + 6, 2);
		memcpy(input + 12, "demo.bin", 8);
		assert(handle(100) == 12);
		reject_commit = fail == 0;
		reject_write = fail == 1;
		request(4, 7, 2);
		put16(input + 6, 3);
		put32(input + 8, 1);
		input[12] = 0x42;
		assert(handle(101) == 12 && output[6] == 5);
		assert(output[8] == 3 && output[9] == 0x80);
		assert(!mailbox.foe_open);
		input[5] = 0x34;
		assert(handle(102) == 12 && output[6] == 5);
		assert(output[8] == 3 && output[9] == 0x80);
		reject_commit = reject_write = false;
	}
}

static void dc_test(void)
{
	struct ecat_dc_status status;
	ram[8] = 12;
	ram[0x981] = 3;
	put32(ram + 0x9a0, 1000000);
	put32(ram + 0x910, 0x12345678);
	put32(ram + 0x914, 2);
	put32(ram + 0x990, 100);
	assert(ecat_dc_read_status(&esc, &status) == 0);
	assert(status.sync0_enabled && status.cycle_ns == 1000000);
	assert(status.system_time_ns == 0x212345678ULL);
	put32(ram + 0x9a0, 0);
	assert(ecat_dc_read_status(&esc, &status) == -EINVAL);
	ram[8] = 0;
	assert(ecat_dc_read_status(&esc, &status) == 0 && !status.supported);
}

static void repeat_test(void)
{
	ecat_mailbox_reset(&mailbox);
	ram[0x80d] = ram[0x80f] = 0;
	ram[0x80e] = 1;
	request(3, 10, 1);
	put16(input + 6, 0x2000);
	input[8] = 0x40;
	put16(input + 9, 0x6040);
	memcpy(ram + 0x1200, input, 64);
	ram[0x805] = 8;
	assert(ecat_mailbox_poll(&mailbox, &esc, 10) == 0);
	assert(mailbox.sent_valid && ram[0x1309] == 0x40);
	/* A 被读出但回包丢失，B 已提前写入 SM1。 */
	ram[0x80d] = 0;
	input[5] = 0x23;
	put16(input + 9, 0x6041);
	memcpy(ram + 0x1200, input, 64);
	ram[0x805] = 8;
	assert(ecat_mailbox_poll(&mailbox, &esc, 11) == 0);
	assert(mailbox.last_read_valid && ram[0x1309] == 0x41);
	ram[0x80e] ^= 2;
	/* 注入回写失败，不能提前确认 Repeat，也不能丢失 B。 */
	fail_address = 0x1300;
	fail_count = 1;
	assert(ecat_mailbox_poll(&mailbox, &esc, 12) == -EIO);
	assert((ram[0x80f] & 2U) == 0 && mailbox.sent_valid);
	assert(ecat_mailbox_poll(&mailbox, &esc, 13) == 0);
	assert((ram[0x80f] & 2U) != 0 && ram[0x1309] == 0x40);
	assert(ecat_mailbox_poll(&mailbox, &esc, 14) == 0);
	assert(ram[0x1309] == 0x40); /* A 未读取前不能恢复 B。 */
	ram[0x80d] = 0;
	fail_count = 1;
	assert(ecat_mailbox_poll(&mailbox, &esc, 15) == -EIO);
	assert(mailbox.repeat_active);
	assert(ecat_mailbox_poll(&mailbox, &esc, 16) == 0);
	assert(ram[0x1309] == 0x41 && !mailbox.repeat_active);
	ram[0x80d] = 0;
	assert(ecat_mailbox_poll(&mailbox, &esc, 17) == 0);
	/* 主站再次反转 Repeat 位，应重发 B，并清除 Ack 位。 */
	ram[0x80e] ^= 2;
	assert(ecat_mailbox_poll(&mailbox, &esc, 18) == 0);
	assert((ram[0x80f] & 2U) == 0 && ram[0x1309] == 0x41);
	fail_count = 0;
	ecat_mailbox_reset(&mailbox);
}

static void info_and_emergency_test(void)
{
	ecat_mailbox_reset(&mailbox);
	ecat_drive_init(&drive);
	ram[0x805] = ram[0x80d] = ram[0x80f] = 0;
	ram[0x80e] = 1;
	request(3, 8, 1);
	put16(input + 6, 0x8000);
	input[8] = 1;
	put16(input + 12, 1);
	memcpy(ram + 0x1200, input, 64);
	ram[0x805] = 8;
	uint8_t list[256];
	size_t length = 0;
	bool more;

	do {
		assert(ecat_mailbox_poll(&mailbox, &esc, 100) == 0);
		assert((ram[0x1305] & 15U) == 3 && ram[0x1307] == 0x80);
		assert((ram[0x1308] & 0x7fU) == 2);
		size_t payload = ram[0x1300] | ((size_t)ram[0x1301] << 8);
		size_t chunk = payload - 6;

		assert(length + chunk <= sizeof(list));
		memcpy(list + length, ram + 0x130c, chunk);
		length += chunk;
		more = (ram[0x1308] & 0x80U) != 0;
		ram[0x80d] = 0;
	} while (more);
	size_t count;
	const struct ecat_od_object *objects = ecat_od_objects(&count);

	assert(length == 2 + count * 2 && list[0] == 1 && list[1] == 0);
	for (size_t i = 0; i < count; i++) {
		assert((uint16_t)(list[2 + i * 2] | ((uint16_t)list[3 + i * 2] << 8)) ==
			objects[i].index);
	}
	request(3, 10, 2);
	put16(input + 6, 0x8000);
	input[8] = 5;
	put16(input + 12, 0x6060);
	assert(handle(110) > 16 && output[8] == 6);
	assert(output[16] == 2 && output[18] == 8); /* INT8，8 bit。 */
	put16(input + 12, 0xdead);
	input[5] = 0x33;
	assert(handle(111) == 16 && output[8] == 7 && output[15] == 6);
	request(3, 8, 4);
	put16(input + 6, 0x8000);
	input[8] = 3;
	put16(input + 12, 0x1c00);
	assert(handle(112) > 18 && output[8] == 4);
	assert(output[14] == 5 && output[16] == 4 && output[17] == 8);

	ecat_drive_step_with_fault(&drive, 0x2310);
	assert(drive.emergency_count == 1 && drive.error_history_count == 1);
	assert(ecat_mailbox_poll(&mailbox, &esc, 120) == 0);
	assert(ram[0x1300] == 10 && ram[0x1307] == 0x10);
	assert(ram[0x1308] == 0x10 && ram[0x1309] == 0x23 && ram[0x130a] == 1);
	assert(drive.emergency_count == 0);
	ecat_cia402_force_fault(&drive.cia402, 0x2310);
	drive.rxpdo.control_word = 0x80;
	ecat_drive_step(&drive, false);
	assert(drive.emergency_count == 1 && drive.txpdo.error_code == 0);
	ram[0x80d] = 0;
	assert(ecat_mailbox_poll(&mailbox, &esc, 121) == 0);
	assert(ram[0x1308] == 0 && ram[0x1309] == 0 && ram[0x130a] == 0);
	uint8_t zero = 0;

	assert(ecat_drive_sdo_write(&drive, 0x1003, 0, &zero, 1) == 0);
	assert(drive.error_history_count == 0);
}

static int receive_busy(void *context, const uint8_t *frame, size_t length)
{
	(void)context;
	(void)frame;
	(void)length;
	return -EAGAIN;
}

static void eoe_backpressure_test(void)
{
	mailbox.ops.ethernet_receive = receive_busy;
	request(2, 64, 1);
	put16(input + 6, 0x100);
	put16(input + 8, 2U << 6);
	for (size_t i = 0; i < 60; i++) {
		input[10 + i] = (uint8_t)i;
	}
	uint32_t dropped = drive.eoe_dropped;

	assert(handle(130) == 0 && drive.eoe_dropped == dropped + 1);
	assert(handle(131) == 0 && drive.eoe_dropped == dropped + 1);
	mailbox.ops.ethernet_receive = receive;
}

static void al_request(uint8_t command)
{
	ram[0x120] = command;
	ram[0x220] |= 1U;
}

static void al_test(void)
{
	struct ecat_al al;
	struct ecat_al_inputs inputs = {
		.application_ready = true, .dc_ready = true,
	};
	struct ecat_process_image_config config = {0x1000, 0x1030};

	memset(ram, 0, sizeof(ram));
	ecat_al_init(&al);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && ram[0x130] == 1);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0);
	al_request(8);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0);
	assert(ram[0x130] == 0x11 && al.error_code == 0x11);
	al_request(0x11);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0);
	al_request(2);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0x16);
	put16(ram + 0x800, 0x1200);
	put16(ram + 0x802, 64);
	ram[0x804] = 0x26;
	ram[0x806] = 1;
	put16(ram + 0x808, 0x1300);
	put16(ram + 0x80a, 64);
	ram[0x80c] = 0x22;
	ram[0x80e] = 1;
	al_request(0x12);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 2);
	put16(ram + 0x810, 0x1000);
	put16(ram + 0x812, 16);
	ram[0x814] = 0x64;
	ram[0x816] = 1;
	put16(ram + 0x818, 0x1030);
	put16(ram + 0x81a, 16);
	ram[0x81c] = 0x20;
	ram[0x81e] = 1;
	/* 三缓冲区重叠必须拒绝。 */
	put16(ram + 0x818, 0x1010);
	struct ecat_process_image_config overlap = {0x1000, 0x1010};
	al_request(4);
	assert(ecat_al_poll(&al, &esc, &overlap, &inputs) == 0 && al.error_code == 0x17);
	put16(ram + 0x818, 0x1030);
	al_request(0x14);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 4);
	al_request(0x18);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 4);
	/* SAFE-OP 读取目标、写反馈，但绝不向 CiA402 提交使能命令。 */
	put16(ram + 0x1000, 15);
	drive.cia402.state = ECAT_CIA402_OPERATION_ENABLED;
	assert(ecat_drive_exchange_safe(&esc, &drive, &config, 0) == 0);
	assert(drive.rxpdo.control_word == 15 && !drive.cia402_output.power_stage_enabled);
	inputs.outputs_valid = true;
	put16(ram + 0x420, 100);
	ram[0x440] = 1;
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 8);
	assert(ecat_al_outputs_allowed(&al));
	ram[0x440] = 0;
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0x1b);
	assert(al.state == 4 && !ecat_al_outputs_allowed(&al));
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 4);
	al_request(0x14);
	ram[0x440] = 1;
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0);
	ram[8] = 4;
	ram[0x981] = 3;
	put32(ram + 0x9a0, 1000000);
	inputs.dc_ready = false;
	al_request(8);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 4);
	inputs.dc_ready = true;
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 8);
	inputs.dc_ready = false;
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0x1a);
	put32(ram + 0x9a0, 0);
	al_request(0x14);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0x30);
	al_request(0x11);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 1);
	al_request(3);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0x13);
	inputs.boot_supported = true;
	al_request(0x13);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 3);
	al_request(0x12);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0x11);
	al_request(0x11);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 1);
	fail_address = 0x130;
	fail_count = 1;
	al_request(2);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == -EIO && al.state == 1);
	assert(!ecat_al_outputs_allowed(&al));
	/* 未收到首个输出不能永远保持挂起，五秒后报告明确原因。 */
	ram[8] = 0;
	inputs.outputs_valid = false;
	inputs.now_ms = 100;
	al_request(0x12);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 2);
	al_request(4);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.state == 4);
	al_request(8);
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.waiting);
	inputs.now_ms = 5101;
	assert(ecat_al_poll(&al, &esc, &config, &inputs) == 0 && al.error_code == 0x18);
}

static void malformed_test(void)
{
	uint32_t random = 0x13579bdfU;

	ecat_mailbox_reset(&mailbox);
	memset(&mailbox.ops, 0, sizeof(mailbox.ops));
	for (unsigned int sample = 0; sample < 10000; sample++) {
		for (size_t i = 0; i < sizeof(input); i++) {
			random = random * 1664525U + 1013904223U;
			input[i] = (uint8_t)(random >> 24);
		}
		/* 保留随机协议字段，同时生成完整或截断的邮箱长度。 */
		put16(input, (uint16_t)(sample % 252));
		input[5] = (uint8_t)((sample % 3 == 0 ? 3 : sample % 3 == 1 ? 2 : 4) |
				    ((sample % 7 + 1) << 4));
		int ret = handle(5000 + sample);

		assert(ret < 0 || (size_t)ret <= sizeof(output));
	}
}

int main(void)
{
	struct ecat_mailbox_ops ops = {
		.file_open = file_open, .file_read = file_read, .file_write = file_write,
		.file_finish = finish, .ethernet_receive = receive,
	};

	ecat_drive_init(&drive);
	ecat_mailbox_init(&mailbox, &drive, &ops);
	coe_test();
	segmented_sdo_test();
	foe_test();
	foe_failure_test();
	eoe_test();
	transport_test();
	repeat_test();
	info_and_emergency_test();
	eoe_backpressure_test();
	dc_test();
	al_test();
	malformed_test();
	puts("PASS: CoE/SDO, FoE, EoE, mailbox transport, DC");
	return 0;
}
