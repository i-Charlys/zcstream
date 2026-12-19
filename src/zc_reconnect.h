/*
 * zc_reconnect.h - Zero-malloc C11 auto-reconnect state machine with
 * exponential backoff and transient-blip grace window.
 *
 * Clean-room implementation matching `tailremote_cleanroom_spec.md` Priority 2 #6:
 *   - Default total reconnect window: 120 s (configurable).
 *   - Backoff schedule (ms): [250, 500, 1000, 2000, 3500, 5000] (5 s steady).
 *   - Grace window before signalling UI/display teardown on transient blips.
 *   - Strictly ISO C11, header-only, zero heap allocation, fake-clock testable.
 */

#ifndef ZC_RECONNECT_H
#define ZC_RECONNECT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZC_RECONNECT_DEFAULT_WINDOW_MS 120000ULL
#define ZC_RECONNECT_DEFAULT_GRACE_MS  1500ULL
#define ZC_RECONNECT_SCHEDULE_LEN      6u

typedef enum zc_reconnect_action {
    ZC_RECONNECT_NONE = 0,       /* Connected or idle */
    ZC_RECONNECT_WAIT = 1,       /* Waiting for next backoff deadline */
    ZC_RECONNECT_ATTEMPT = 2,    /* Due to attempt reconnect now */
    ZC_RECONNECT_EXHAUSTED = 3   /* Total window elapsed; give up */
} zc_reconnect_action_t;

typedef struct zc_reconnect_state {
    uint64_t window_ms;
    uint64_t grace_ms;
    uint64_t disconnect_start_ms;
    uint64_t next_attempt_ms;
    uint32_t attempt_count;
    bool     active;
    bool     grace_expired;
} zc_reconnect_state_t;

static inline uint64_t zc_reconnect_backoff_ms(uint32_t attempt_index) {
    static const uint64_t k_schedule[ZC_RECONNECT_SCHEDULE_LEN] = {
        250ULL, 500ULL, 1000ULL, 2000ULL, 3500ULL, 5000ULL
    };
    if (attempt_index >= ZC_RECONNECT_SCHEDULE_LEN) {
        return k_schedule[ZC_RECONNECT_SCHEDULE_LEN - 1u];
    }
    return k_schedule[attempt_index];
}

static inline void zc_reconnect_init(
    zc_reconnect_state_t *st,
    uint64_t window_ms,
    uint64_t grace_ms
) {
    if (!st) {
        return;
    }
    st->window_ms = (window_ms > 0ULL) ? window_ms : ZC_RECONNECT_DEFAULT_WINDOW_MS;
    st->grace_ms = grace_ms;
    st->disconnect_start_ms = 0ULL;
    st->next_attempt_ms = 0ULL;
    st->attempt_count = 0u;
    st->active = false;
    st->grace_expired = false;
}

static inline void zc_reconnect_on_disconnect(zc_reconnect_state_t *st, uint64_t now_ms) {
    if (!st) {
        return;
    }
    if (st->active) {
        return;
    }
    st->active = true;
    st->grace_expired = (st->grace_ms == 0ULL);
    st->disconnect_start_ms = now_ms;
    st->attempt_count = 0u;
    st->next_attempt_ms = now_ms + zc_reconnect_backoff_ms(0u);
}

static inline void zc_reconnect_on_connected(zc_reconnect_state_t *st) {
    if (!st) {
        return;
    }
    st->active = false;
    st->grace_expired = false;
    st->disconnect_start_ms = 0ULL;
    st->next_attempt_ms = 0ULL;
    st->attempt_count = 0u;
}

static inline zc_reconnect_action_t zc_reconnect_poll(
    zc_reconnect_state_t *st,
    uint64_t now_ms
) {
    uint64_t elapsed;
    if (!st || !st->active) {
        return ZC_RECONNECT_NONE;
    }
    elapsed = (now_ms >= st->disconnect_start_ms) ? (now_ms - st->disconnect_start_ms) : 0ULL;
    if (elapsed >= st->grace_ms) {
        st->grace_expired = true;
    }
    if (elapsed >= st->window_ms) {
        st->active = false;
        return ZC_RECONNECT_EXHAUSTED;
    }
    if (now_ms >= st->next_attempt_ms) {
        uint64_t delay;
        st->attempt_count++;
        delay = zc_reconnect_backoff_ms(st->attempt_count);
        st->next_attempt_ms = now_ms + delay;
        return ZC_RECONNECT_ATTEMPT;
    }
    return ZC_RECONNECT_WAIT;
}

#ifdef __cplusplus
}
#endif

#endif /* ZC_RECONNECT_H */
