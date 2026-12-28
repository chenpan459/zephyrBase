/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * USART1 (PD5 TX / PD6 RX) ring-buffer RX / poll TX API for the application.
 */

#ifndef APP_UART1_H_
#define APP_UART1_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Return true when USART1 is initialized and receiving into the ring buffer. */
bool uart1_is_ready(void);

/**
 * Write @p len bytes to USART1.
 *
 * @return number of bytes written, or a negative errno on failure.
 */
int uart1_write(const uint8_t *buf, size_t len);

/**
 * Read up to @p maxlen bytes from the RX ring buffer.
 *
 * Waits up to @p timeout for the first byte. After any data arrives, returns
 * whatever is currently buffered (may be less than @p maxlen) without further
 * waiting.
 *
 * @return number of bytes read (0 on timeout / empty), or a negative errno.
 */
int uart1_read(uint8_t *buf, size_t maxlen, k_timeout_t timeout);

/** Number of bytes currently waiting in the RX ring buffer. */
size_t uart1_rx_avail(void);

/** Discard all buffered RX data and clear the overflow counter. */
void uart1_rx_flush(void);

/** How many times the RX ring buffer overflowed (bytes were dropped). */
uint32_t uart1_rx_overflow_get(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_UART1_H_ */
