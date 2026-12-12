#ifndef OCTANS_POLL_SCHEDULE_H
#define OCTANS_POLL_SCHEDULE_H

#include <stdint.h>

#include "octans_core.h"

/* Pure scheduling state shared by the backend worker and unit tests. */
typedef struct octans_poll_schedule {
    uint64_t next_poll_ms;
    uint32_t interval_ms;
} octans_poll_schedule_t;

static inline void octans_poll_schedule_init(octans_poll_schedule_t *sched,
                                             uint64_t now_ms,
                                             uint32_t interval_ms) {
    sched->interval_ms = octans_normalize_poll_interval_ms(interval_ms);
    sched->next_poll_ms = now_ms + sched->interval_ms;
}

/* Returns 1 when the interval changed; the next deadline restarts from now. */
static inline int octans_poll_schedule_set_interval(octans_poll_schedule_t *sched,
                                                    uint64_t now_ms,
                                                    uint32_t interval_ms) {
    uint32_t normalized = octans_normalize_poll_interval_ms(interval_ms);
    if (normalized == sched->interval_ms) return 0;
    sched->interval_ms = normalized;
    sched->next_poll_ms = now_ms + normalized;
    return 1;
}

static inline uint32_t octans_poll_schedule_wait_ms(const octans_poll_schedule_t *sched,
                                                    uint64_t now_ms) {
    return now_ms < sched->next_poll_ms ? (uint32_t)(sched->next_poll_ms - now_ms) : 0u;
}

static inline void octans_poll_schedule_mark_polled(octans_poll_schedule_t *sched,
                                                    uint64_t now_ms) {
    sched->next_poll_ms = now_ms + sched->interval_ms;
}

#endif /* OCTANS_POLL_SCHEDULE_H */
