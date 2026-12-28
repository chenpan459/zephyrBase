/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * LAN9252 SPI 过程数据接口（PDI）。
 *
 * 当前实现将主机侧访问分为两条路径。
 *
 *  - LAN9252 系统、控制寄存器及 CSR 接口寄存器通过 SPI 指令直接读写。
 *  - 其余地址通过 ECAT_CSR_DATA / ECAT_CSR_CMD 间接访问。
 *
 * ESC 地址空间与主机系统寄存器分开：0x1000 起使用 PRAM FIFO。
 */

#include "lan9252.h"

#include <errno.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>

#if DT_NODE_EXISTS(DT_NODELABEL(lan9252))

#define LAN9252_NODE DT_NODELABEL(lan9252)
#define LAN9252_NODE_ENABLED DT_NODE_HAS_STATUS(LAN9252_NODE, okay)
#define LAN9252_SPI_OPERATION (SPI_WORD_SET(8) | SPI_TRANSFER_MSB)
#define LAN9252_SPI_MAX_DATA 4U
#define LAN9252_SPI_HEADER_SIZE 3U
#define LAN9252_CSR_BUSY (1UL << 31)
#define LAN9252_CSR_READ (1UL << 30)
#define LAN9252_CSR_ADDRESS_MASK 0x1FFFUL
#define LAN9252_CSR_SIZE_SHIFT 16U
#define LAN9252_CSR_TIMEOUT_US 10000U
#define LAN9252_READY_TIMEOUT_US 100000U

struct lan9252_instance {
	struct ecat_esc esc;
	struct spi_dt_spec spi;
	struct gpio_dt_spec reset_gpio;
	struct gpio_dt_spec irq_gpio;
	struct k_mutex lock;
	bool initialized;
	struct lan9252_status status;
};

static struct lan9252_instance lan9252 = {
	.spi = SPI_DT_SPEC_GET(LAN9252_NODE, LAN9252_SPI_OPERATION),
	.reset_gpio = GPIO_DT_SPEC_GET_OR(LAN9252_NODE, reset_gpios, {0}),
	.irq_gpio = GPIO_DT_SPEC_GET_OR(LAN9252_NODE, irq_gpios, {0}),
};

static int lan9252_read_cb(void *context, uint16_t address, void *data,
			   size_t length)
{
	ARG_UNUSED(context);
	return lan9252_read(address, data, length);
}

static int lan9252_write_cb(void *context, uint16_t address,
			    const void *data, size_t length)
{
	ARG_UNUSED(context);
	return lan9252_write(address, data, length);
}

static const struct ecat_esc_ops lan9252_esc_ops = {
	.read = lan9252_read_cb,
	.write = lan9252_write_cb,
};

static uint32_t lan9252_get_u32(const uint8_t data[4])
{
	return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
	       ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static void lan9252_put_u32(uint8_t data[4], uint32_t value)
{
	data[0] = (uint8_t)value;
	data[1] = (uint8_t)(value >> 8);
	data[2] = (uint8_t)(value >> 16);
	data[3] = (uint8_t)(value >> 24);
}

static int lan9252_spi_read_raw(uint16_t address, void *data, size_t length)
{
	uint8_t tx[LAN9252_SPI_HEADER_SIZE + LAN9252_SPI_MAX_DATA] = {0};
	uint8_t rx[LAN9252_SPI_HEADER_SIZE + LAN9252_SPI_MAX_DATA] = {0};
	struct spi_buf tx_buf;
	struct spi_buf rx_buf;
	struct spi_buf_set tx_set;
	struct spi_buf_set rx_set;
	int ret;

	if (data == NULL || length == 0U || length > LAN9252_SPI_MAX_DATA) {
		return -EINVAL;
	}
	if (!spi_is_ready_dt(&lan9252.spi)) {
		return -ENODEV;
	}

	/* SPI 地址高字节先发送，寄存器数据仍为小端。 */
	tx[0] = 0x03U;
	tx[1] = (uint8_t)(address >> 8);
	tx[2] = (uint8_t)address;

	tx_buf = (struct spi_buf){
		.buf = tx,
		.len = LAN9252_SPI_HEADER_SIZE + length,
	};
	rx_buf = (struct spi_buf){
		.buf = rx,
		.len = LAN9252_SPI_HEADER_SIZE + length,
	};
	tx_set = (struct spi_buf_set){
		.buffers = &tx_buf,
		.count = 1U,
	};
	rx_set = (struct spi_buf_set){
		.buffers = &rx_buf,
		.count = 1U,
	};

	ret = spi_transceive_dt(&lan9252.spi, &tx_set, &rx_set);
	if (ret != 0) {
		return ret;
	}

	memcpy(data, &rx[LAN9252_SPI_HEADER_SIZE], length);
	return 0;
}

static int lan9252_spi_write_raw(uint16_t address, const void *data,
				 size_t length)
{
	uint8_t tx[LAN9252_SPI_HEADER_SIZE + LAN9252_SPI_MAX_DATA];
	struct spi_buf tx_buf;
	struct spi_buf_set tx_set;

	if (data == NULL || length == 0U || length > LAN9252_SPI_MAX_DATA) {
		return -EINVAL;
	}
	if (!spi_is_ready_dt(&lan9252.spi)) {
		return -ENODEV;
	}

	/* 地址按 MSB、LSB 顺序发送。 */
	tx[0] = 0x02U;
	tx[1] = (uint8_t)(address >> 8);
	tx[2] = (uint8_t)address;
	memcpy(&tx[LAN9252_SPI_HEADER_SIZE], data, length);

	tx_buf = (struct spi_buf){
		.buf = tx,
		.len = LAN9252_SPI_HEADER_SIZE + length,
	};
	tx_set = (struct spi_buf_set){
		.buffers = &tx_buf,
		.count = 1U,
	};

	return spi_write_dt(&lan9252.spi, &tx_set);
}

static size_t lan9252_access_chunk(uint16_t address, size_t remaining)
{
	size_t length = remaining > LAN9252_SPI_MAX_DATA ?
		LAN9252_SPI_MAX_DATA : remaining;

	/* CSR 接口支持单次访问 1、2 或 4 字节。 */
	if ((address & 0x01U) != 0U) {
		return 1U;
	}
	if ((address & 0x02U) != 0U) {
		return length >= 2U ? 2U : 1U;
	}
	if (length >= 4U) {
		return 4U;
	}
	return length >= 2U ? 2U : 1U;
}

static int lan9252_wait_csr_idle(void)
{
	uint8_t data[4];
	uint32_t command;
	uint32_t elapsed = 0U;
	int ret;

	while (elapsed < LAN9252_CSR_TIMEOUT_US) {
		ret = lan9252_spi_read_raw(LAN9252_CSR_CMD_REG, data, sizeof(data));
		if (ret != 0) {
			return ret;
		}
		command = lan9252_get_u32(data);
		if ((command & LAN9252_CSR_BUSY) == 0U) {
			return 0;
		}
		k_busy_wait(5U);
		elapsed += 5U;
	}

	return -ETIMEDOUT;
}

static int lan9252_csr_read(uint16_t address, void *data, size_t length)
{
	uint8_t command[4];
	uint8_t value[4] = {0};
	int ret;

	if (length != 1U && length != 2U && length != 4U) {
		return -EINVAL;
	}

	lan9252_put_u32(command,
		((uint32_t)length << LAN9252_CSR_SIZE_SHIFT) |
		LAN9252_CSR_BUSY | LAN9252_CSR_READ |
		((uint32_t)address & LAN9252_CSR_ADDRESS_MASK));
	ret = lan9252_spi_write_raw(LAN9252_CSR_CMD_REG, command,
				    sizeof(command));
	if (ret != 0) {
		return ret;
	}
	ret = lan9252_wait_csr_idle();
	if (ret != 0) {
		return ret;
	}
	ret = lan9252_spi_read_raw(LAN9252_CSR_DATA_REG, value, sizeof(value));
	if (ret != 0) {
		return ret;
	}

	memcpy(data, value, length);
	return 0;
}

static int lan9252_csr_write(uint16_t address, const void *data, size_t length)
{
	uint8_t command[4];
	uint8_t value[4] = {0};
	int ret;

	if (length != 1U && length != 2U && length != 4U) {
		return -EINVAL;
	}

	memcpy(value, data, length);
	ret = lan9252_spi_write_raw(LAN9252_CSR_DATA_REG, value, sizeof(value));
	if (ret != 0) {
		return ret;
	}

	lan9252_put_u32(command,
		((uint32_t)length << LAN9252_CSR_SIZE_SHIFT) |
		LAN9252_CSR_BUSY | ((uint32_t)address & LAN9252_CSR_ADDRESS_MASK));
	ret = lan9252_spi_write_raw(LAN9252_CSR_CMD_REG, command,
				    sizeof(command));
	if (ret != 0) {
		return ret;
	}

	return lan9252_wait_csr_idle();
}

/* 每次 FIFO 访问四字节；首尾字节由地址和长度限定，不能越界 memcpy。 */
static int lan9252_pram_transfer(uint16_t address, void *data, size_t length,
				bool write)
{
	uint16_t command_reg = write ? 0x0314U : 0x030CU;
	uint16_t address_reg = write ? 0x0310U : 0x0308U;
	uint16_t fifo = write ? 0x0020U : 0x0000U;
	uint8_t value[4];
	uint8_t *bytes = data;
	unsigned int offset = address & 3U;
	int ret;

	if ((uint32_t)address + length > 0x2000U) {
		return -EINVAL;
	}
	/* 中止之前未完成的事务，再启动本次 PRAM 访问。 */
	lan9252_put_u32(value, 1UL << 30);
	ret = lan9252_spi_write_raw(command_reg, value, 4);
	if (ret != 0) {
		return ret;
	}
	for (unsigned int elapsed = 0;; elapsed += 5U) {
		ret = lan9252_spi_read_raw(command_reg, value, 4);
		if (ret != 0 || elapsed >= LAN9252_CSR_TIMEOUT_US) {
			return ret != 0 ? ret : -ETIMEDOUT;
		}
		if ((lan9252_get_u32(value) & (1UL << 31)) == 0U) {
			break;
		}
		k_busy_wait(5);
	}
	lan9252_put_u32(value, (uint32_t)address | ((uint32_t)length << 16));
	ret = lan9252_spi_write_raw(address_reg, value, 4);
	if (ret != 0) {
		return ret;
	}
	lan9252_put_u32(value, 1UL << 31);
	ret = lan9252_spi_write_raw(command_reg, value, 4);
	if (ret != 0) {
		return ret;
	}
	while (length != 0U) {
		for (unsigned int elapsed = 0;; elapsed += 5U) {
			ret = lan9252_spi_read_raw(command_reg, value, 4);
			if (ret != 0 || elapsed >= LAN9252_CSR_TIMEOUT_US) {
				return ret != 0 ? ret : -ETIMEDOUT;
			}
			if ((lan9252_get_u32(value) & 1U) != 0U &&
			    ((lan9252_get_u32(value) >> 8) & 0x1fU) != 0U) {
				break;
			}
			k_busy_wait(5);
		}
		size_t count = length < 4U - offset ? length : 4U - offset;

		if (write) {
			memset(value, 0, sizeof(value));
			memcpy(value + offset, bytes, count);
			ret = lan9252_spi_write_raw(fifo, value, 4);
		} else {
			ret = lan9252_spi_read_raw(fifo, value, 4);
			if (ret == 0) {
				memcpy(bytes, value + offset, count);
			}
		}
		if (ret != 0) {
			return ret;
		}
		bytes += count;
		length -= count;
		offset = 0;
	}
	for (unsigned int elapsed = 0;; elapsed += 5U) {
		ret = lan9252_spi_read_raw(command_reg, value, 4);
		if (ret != 0 || elapsed >= LAN9252_CSR_TIMEOUT_US) {
			return ret != 0 ? ret : -ETIMEDOUT;
		}
		if ((lan9252_get_u32(value) & (1UL << 31)) == 0U) {
			return 0;
		}
		k_busy_wait(5);
	}
}

static int lan9252_read_unlocked(uint16_t address, void *data, size_t length)
{
	uint8_t *bytes = data;

	if (address >= 0x1000U) {
		return lan9252_pram_transfer(address, data, length, false);
	}
	if ((uint32_t)address + length > 0x1000U) {
		return -EINVAL;
	}

	while (length > 0U) {
		size_t chunk = lan9252_access_chunk(address, length);
		int ret;

		ret = lan9252_csr_read(address, bytes, chunk);
		if (ret != 0) {
			return ret;
		}

		address = (uint16_t)(address + chunk);
		bytes += chunk;
		length -= chunk;
	}

	return 0;
}

static int lan9252_write_unlocked(uint16_t address, const void *data,
				  size_t length)
{
	const uint8_t *bytes = data;

	if (address >= 0x1000U) {
		return lan9252_pram_transfer(address, (void *)data, length, true);
	}
	if ((uint32_t)address + length > 0x1000U) {
		return -EINVAL;
	}

	while (length > 0U) {
		size_t chunk;
		int ret;

		chunk = lan9252_access_chunk(address, length);
		ret = lan9252_csr_write(address, bytes, chunk);
		if (ret != 0) {
			return ret;
		}

		address = (uint16_t)(address + chunk);
		bytes += chunk;
		length -= chunk;
	}

	return 0;
}

static int lan9252_reset(void)
{
	int ret;

	if (lan9252.reset_gpio.port == NULL) {
		return 0;
	}
	if (!gpio_is_ready_dt(&lan9252.reset_gpio)) {
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&lan9252.reset_gpio, GPIO_OUTPUT_INACTIVE);
	if (ret != 0) {
		return ret;
	}
	ret = gpio_pin_set_dt(&lan9252.reset_gpio, 1);
	if (ret != 0) {
		return ret;
	}
	k_msleep(2);
	ret = gpio_pin_set_dt(&lan9252.reset_gpio, 0);
	if (ret != 0) {
		return ret;
	}
	k_msleep(5);

	return 0;
}

int lan9252_init(void)
{
	uint8_t data[4];
	uint32_t elapsed = 0U;
	int ret;

	if (!LAN9252_NODE_ENABLED) {
		return -ENODEV;
	}
	if (lan9252.initialized) {
		return 0;
	}
	if (!spi_is_ready_dt(&lan9252.spi)) {
		return -ENODEV;
	}

	k_mutex_init(&lan9252.lock);
	ret = lan9252_reset();
	if (ret != 0) {
		return ret;
	}

	/* 复位后首先读取 BYTE_TEST，检查主机接口是否可访问。 */
	while (elapsed < LAN9252_READY_TIMEOUT_US) {
		ret = lan9252_spi_read_raw(LAN9252_BYTE_TEST_REG, data,
					   sizeof(data));
		if (ret != 0) {
			return ret;
		}
		lan9252.status.byte_test = lan9252_get_u32(data);
		if (lan9252.status.byte_test == LAN9252_BYTE_TEST_VALUE) {
			break;
		}
		k_busy_wait(100U);
		elapsed += 100U;
	}
	if (lan9252.status.byte_test != LAN9252_BYTE_TEST_VALUE) {
		return -ETIMEDOUT;
	}

	elapsed = 0U;
	while (elapsed < LAN9252_READY_TIMEOUT_US) {
		ret = lan9252_spi_read_raw(LAN9252_HW_CFG_REG, data, sizeof(data));
		if (ret != 0) {
			return ret;
		}
		lan9252.status.hardware_config = lan9252_get_u32(data);
		if ((lan9252.status.hardware_config & LAN9252_HW_CFG_READY) != 0U) {
			break;
		}
		k_busy_wait(100U);
		elapsed += 100U;
	}
	if ((lan9252.status.hardware_config & LAN9252_HW_CFG_READY) == 0U) {
		return -ETIMEDOUT;
	}

	ret = lan9252_spi_read_raw(LAN9252_ID_REV_REG, data, sizeof(data));
	if (ret != 0) {
		return ret;
	}
	lan9252.status.id_revision = lan9252_get_u32(data);
	lan9252.esc = (struct ecat_esc){
		.ops = &lan9252_esc_ops,
		.context = &lan9252,
	};
	lan9252.initialized = true;

	return 0;
}

bool lan9252_is_ready(void)
{
	return lan9252.initialized;
}

const struct ecat_esc *lan9252_get_esc(void)
{
	return lan9252.initialized ? &lan9252.esc : NULL;
}

int lan9252_read(uint16_t address, void *data, size_t length)
{
	int ret;

	if (!lan9252.initialized || data == NULL || length == 0U ||
	    length > 0x2000U || address > 0x2000U - length) {
		return -EINVAL;
	}

	k_mutex_lock(&lan9252.lock, K_FOREVER);
	ret = lan9252_read_unlocked(address, data, length);
	k_mutex_unlock(&lan9252.lock);
	return ret;
}

int lan9252_write(uint16_t address, const void *data, size_t length)
{
	int ret;

	if (!lan9252.initialized || data == NULL || length == 0U ||
	    length > 0x2000U || address > 0x2000U - length) {
		return -EINVAL;
	}

	k_mutex_lock(&lan9252.lock, K_FOREVER);
	ret = lan9252_write_unlocked(address, data, length);
	k_mutex_unlock(&lan9252.lock);
	return ret;
}

int lan9252_get_status(struct lan9252_status *status)
{
	uint8_t data[4];
	int ret;

	if (status == NULL || !lan9252.initialized) {
		return -EINVAL;
	}

	ret = lan9252_read(LAN9252_AL_EVENT_REG, data, sizeof(uint16_t));
	if (ret != 0) {
		return ret;
	}
	lan9252.status.al_event = (uint16_t)data[0] | ((uint16_t)data[1] << 8);

	ret = lan9252_read(LAN9252_AL_STATUS_REG, data, sizeof(uint8_t));
	if (ret != 0) {
		return ret;
	}
	lan9252.status.al_status = data[0];

	ret = lan9252_read(LAN9252_AL_STATUS_CODE_REG, data, sizeof(uint16_t));
	if (ret != 0) {
		return ret;
	}
	lan9252.status.al_status_code = (uint16_t)data[0] |
		((uint16_t)data[1] << 8);

	*status = lan9252.status;
	return 0;
}

#else

int lan9252_init(void)
{
	return -ENODEV;
}

bool lan9252_is_ready(void)
{
	return false;
}

const struct ecat_esc *lan9252_get_esc(void)
{
	return NULL;
}

int lan9252_read(uint16_t address, void *data, size_t length)
{
	ARG_UNUSED(address);
	ARG_UNUSED(data);
	ARG_UNUSED(length);
	return -ENODEV;
}

int lan9252_write(uint16_t address, const void *data, size_t length)
{
	ARG_UNUSED(address);
	ARG_UNUSED(data);
	ARG_UNUSED(length);
	return -ENODEV;
}

int lan9252_get_status(struct lan9252_status *status)
{
	ARG_UNUSED(status);
	return -ENODEV;
}

#endif
