/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_sync.h"

static uint32_t saturating_add(uint32_t a, uint64_t b)
{
	return b > UINT32_MAX - a ? UINT32_MAX : a + (uint32_t)b;
}

void ecat_sync_configure(struct ecat_sync *s, uint64_t period)
{
	if (s->period_ns != period) {
		*s = (struct ecat_sync){.period_ns = period};
	}
}

void ecat_sync_edge(struct ecat_sync *s, uint64_t now)
{
	if (s->period_ns == 0) {
		return;
	}
	s->cycle_error = false;
	if (s->seen) {
		uint64_t delta = now - s->last_edge_ns;
		uint64_t periods = (delta + s->period_ns / 2) / s->period_ns;
		uint64_t jitter = delta > s->period_ns ?
			delta - s->period_ns : s->period_ns - delta;

		if (periods > 1) {
			s->missed = saturating_add(s->missed, periods - 1);
		}
		if (jitter > s->max_jitter_ns) {
			s->max_jitter_ns = jitter > UINT32_MAX ? UINT32_MAX : (uint32_t)jitter;
		}
		/* 偏离一个周期超过 25% 记为本周期同步异常，不把迟到沿当成准时沿。 */
		s->cycle_error = jitter > s->period_ns / 4;
	}
	s->last_edge_ns = now;
	s->sequence++;
	s->seen = true;
}

bool ecat_sync_consume(struct ecat_sync *s)
{
	uint32_t pending = s->sequence - s->consumed;

	if (pending > 1) {
		s->overruns = saturating_add(s->overruns, pending - 1U);
		s->cycle_error = true;
	}
	s->consumed = s->sequence;
	return pending != 0;
}

bool ecat_sync_healthy(const struct ecat_sync *s, uint64_t now)
{
	return s->seen && !s->cycle_error && now >= s->last_edge_ns &&
	       now - s->last_edge_ns <= 3 * s->period_ns;
}

uint64_t ecat_sync_next_deadline(uint64_t previous, uint64_t now,
				uint64_t period, uint32_t *overruns)
{
	if (period == 0) {
		return now;
	}
	uint64_t next = previous == 0 ? now + period : previous + period;

	if (next <= now) {
		*overruns = saturating_add(*overruns, (now - next) / period + 1);
		next = now + period; /* 丢弃落后的调度点，禁止突发追赶旧周期。 */
	}
	return next;
}
