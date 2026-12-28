/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APP_ECAT_SYNC_H_
#define APP_ECAT_SYNC_H_
#include <stdbool.h>
#include <stdint.h>

/* 由服务层用同一把自旋锁保护；信号量仅负责唤醒，不保存周期数量。 */
struct ecat_sync {
	uint64_t period_ns, last_edge_ns;
	uint32_t sequence, consumed, missed, overruns, max_jitter_ns;
	bool seen, cycle_error;
};
void ecat_sync_configure(struct ecat_sync *sync, uint64_t period_ns);
void ecat_sync_edge(struct ecat_sync *sync, uint64_t timestamp_ns);
bool ecat_sync_consume(struct ecat_sync *sync);
bool ecat_sync_healthy(const struct ecat_sync *sync, uint64_t now_ns);
uint64_t ecat_sync_next_deadline(uint64_t previous, uint64_t now,
				uint64_t period, uint32_t *overruns);
#endif
