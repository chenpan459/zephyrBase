/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * USART1 (PD5 TX / PD6 RX, alias uart-reserved) communication interface.
 * RX bytes are stored in a ring buffer for the application to read.
 *
 *   uart1 send  <text...>
 *   uart1 write <byte> [byte ...]
 *   uart1 recv  [len] [timeout_ms]
 *   uart1 flush
 *   uart1 status
 */

#include "uart1.h"

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/init.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/ring_buffer.h>

#define UART1_NODE DT_ALIAS(uart_reserved)

#define UART1_RX_BUF_SIZE 256
#define UART1_MAX_WRITE   64
#define UART1_MAX_READ    64

static const struct device *const uart1_dev = DEVICE_DT_GET(UART1_NODE);

static uint8_t uart1_rx_mem[UART1_RX_BUF_SIZE];
static struct ring_buf uart1_rx_rb;
static struct k_sem uart1_rx_sem;
static atomic_t uart1_rx_overflow;
static bool uart1_ready;

static void uart1_isr(const struct device *dev, void *user_data)
{
	uint8_t tmp[32];
	int n;

	ARG_UNUSED(user_data);

	if (!uart_irq_update(dev)) {
		return;
	}

	while (uart_irq_rx_ready(dev)) {
		n = uart_fifo_read(dev, tmp, sizeof(tmp));
		if (n <= 0) {
			break;
		}

		if (ring_buf_put(&uart1_rx_rb, tmp, n) < (uint32_t)n) {
			atomic_inc(&uart1_rx_overflow);
		}

		k_sem_give(&uart1_rx_sem);
	}
}

bool uart1_is_ready(void)
{
	return uart1_ready;
}

int uart1_write(const uint8_t *buf, size_t len)
{
	if (!uart1_ready) {
		return -ENODEV;
	}

	if (buf == NULL && len > 0U) {
		return -EINVAL;
	}

	for (size_t i = 0; i < len; i++) {
		uart_poll_out(uart1_dev, buf[i]);
	}

	return (int)len;
}

int uart1_read(uint8_t *buf, size_t maxlen, k_timeout_t timeout)
{
	size_t got = 0;

	if (!uart1_ready) {
		return -ENODEV;
	}

	if (buf == NULL || maxlen == 0U) {
		return -EINVAL;
	}

	while (got < maxlen) {
		uint32_t n = ring_buf_get(&uart1_rx_rb, &buf[got], maxlen - got);

		if (n > 0U) {
			got += n;
			continue;
		}

		if (got > 0U) {
			break;
		}

		if (k_sem_take(&uart1_rx_sem, timeout) != 0) {
			break;
		}
	}

	return (int)got;
}

size_t uart1_rx_avail(void)
{
	if (!uart1_ready) {
		return 0;
	}

	return ring_buf_size_get(&uart1_rx_rb);
}

void uart1_rx_flush(void)
{
	uint8_t dump[32];

	if (!uart1_ready) {
		return;
	}

	while (ring_buf_get(&uart1_rx_rb, dump, sizeof(dump)) > 0U) {
	}

	while (k_sem_take(&uart1_rx_sem, K_NO_WAIT) == 0) {
	}

	atomic_set(&uart1_rx_overflow, 0);
}

uint32_t uart1_rx_overflow_get(void)
{
	return (uint32_t)atomic_get(&uart1_rx_overflow);
}

static int uart1_setup(void)
{
	uint8_t c;
	int err;

	if (!device_is_ready(uart1_dev)) {
		printk("UART1: device not ready\n");
		return -ENODEV;
	}

	ring_buf_init(&uart1_rx_rb, sizeof(uart1_rx_mem), uart1_rx_mem);
	k_sem_init(&uart1_rx_sem, 0, 1);
	atomic_set(&uart1_rx_overflow, 0);

	err = uart_irq_callback_user_data_set(uart1_dev, uart1_isr, NULL);
	if (err < 0) {
		printk("UART1: callback set failed: %d\n", err);
		return err;
	}

	while (uart_fifo_read(uart1_dev, &c, 1) > 0) {
	}

	uart_irq_rx_enable(uart1_dev);
	uart1_ready = true;
	return 0;
}

SYS_INIT(uart1_setup, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static int uart1_ensure_ready(const struct shell *sh)
{
	if (!uart1_ready) {
		shell_error(sh, "UART1 is not ready");
		return -ENODEV;
	}

	return 0;
}

static int uart1_arg_byte(const struct shell *sh, const char *str, uint8_t *out)
{
	int err = 0;
	unsigned long v = shell_strtoul(str, 0, &err);

	if (err != 0 || v > UINT8_MAX) {
		shell_error(sh, "invalid byte %s", str);
		return -EINVAL;
	}

	*out = (uint8_t)v;
	return 0;
}

static int cmd_uart1_send(const struct shell *sh, size_t argc, char **argv)
{
	int err = uart1_ensure_ready(sh);

	if (err < 0) {
		return err;
	}

	for (size_t i = 1; i < argc; i++) {
		size_t len = strlen(argv[i]);

		err = uart1_write(argv[i], len);
		if (err < 0) {
			shell_error(sh, "write failed: %d", err);
			return err;
		}

		if (i + 1 < argc) {
			err = uart1_write((const uint8_t *)" ", 1);
			if (err < 0) {
				shell_error(sh, "write failed: %d", err);
				return err;
			}
		}
	}

	shell_print(sh, "sent");
	return 0;
}

static int cmd_uart1_write(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t buf[UART1_MAX_WRITE];
	size_t len = argc - 1;
	int err = uart1_ensure_ready(sh);

	if (err < 0) {
		return err;
	}

	if (len > sizeof(buf)) {
		shell_error(sh, "too many bytes, max %u", (unsigned int)sizeof(buf));
		return -EINVAL;
	}

	for (size_t i = 0; i < len; i++) {
		if (uart1_arg_byte(sh, argv[1 + i], &buf[i]) < 0) {
			return -EINVAL;
		}
	}

	err = uart1_write(buf, len);
	if (err < 0) {
		shell_error(sh, "write failed: %d", err);
		return err;
	}

	shell_print(sh, "wrote %u byte(s)", (unsigned int)len);
	return 0;
}

static int cmd_uart1_recv(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t buf[UART1_MAX_READ];
	unsigned long len = sizeof(buf);
	unsigned long timeout_ms = 0;
	int err;
	int got;

	err = uart1_ensure_ready(sh);
	if (err < 0) {
		return err;
	}

	if (argc > 1) {
		err = 0;
		len = shell_strtoul(argv[1], 0, &err);
		if (err != 0 || len == 0 || len > sizeof(buf)) {
			shell_error(sh, "invalid length, expected 1 to %u",
				    (unsigned int)sizeof(buf));
			return -EINVAL;
		}
	}

	if (argc > 2) {
		err = 0;
		timeout_ms = shell_strtoul(argv[2], 0, &err);
		if (err != 0) {
			shell_error(sh, "invalid timeout %s", argv[2]);
			return -EINVAL;
		}
	}

	got = uart1_read(buf, (size_t)len, K_MSEC(timeout_ms));
	if (got < 0) {
		shell_error(sh, "read failed: %d", got);
		return got;
	}

	if (got == 0) {
		shell_print(sh, "no data");
		return 0;
	}

	shell_print(sh, "received %d byte(s):", got);
	shell_hexdump(sh, buf, got);
	return 0;
}

static int cmd_uart1_flush(const struct shell *sh, size_t argc, char **argv)
{
	int err = uart1_ensure_ready(sh);

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (err < 0) {
		return err;
	}

	uart1_rx_flush();
	shell_print(sh, "flushed");
	return 0;
}

static int cmd_uart1_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "ready: %s", uart1_is_ready() ? "yes" : "no");
	shell_print(sh, "dev: %s", uart1_dev->name);
	shell_print(sh, "baud: %u (from DT)",
		    (unsigned int)DT_PROP(UART1_NODE, current_speed));
	shell_print(sh, "rx available: %u", (unsigned int)uart1_rx_avail());
	shell_print(sh, "rx overflow: %u", uart1_rx_overflow_get());
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(uart1_cmds,
	SHELL_CMD_ARG(send, NULL,
		      "Send a text string on USART1.\n"
		      "Usage: uart1 send <text...>",
		      cmd_uart1_send, 2, 16),
	SHELL_CMD_ARG(write, NULL,
		      "Send raw bytes on USART1.\n"
		      "Usage: uart1 write <byte> [byte ...]",
		      cmd_uart1_write, 2, UART1_MAX_WRITE - 1),
	SHELL_CMD_ARG(recv, NULL,
		      "Read bytes from the USART1 RX ring buffer.\n"
		      "Usage: uart1 recv [len] [timeout_ms]",
		      cmd_uart1_recv, 1, 2),
	SHELL_CMD_ARG(flush, NULL,
		      "Discard buffered RX data.\n"
		      "Usage: uart1 flush",
		      cmd_uart1_flush, 1, 0),
	SHELL_CMD_ARG(status, NULL,
		      "Show USART1 status.\n"
		      "Usage: uart1 status",
		      cmd_uart1_status, 1, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(uart1, &uart1_cmds, "USART1 send/receive", NULL);
