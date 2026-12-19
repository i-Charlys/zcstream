/*
 * zc_transfer_pacer.h - Congestion-coupled AIMD token-bucket file-transfer pacer.
 *
 * Strictly portable header-only ISO C11 (zero malloc, zero mutable globals).
 * Driven entirely by caller-supplied monotonic nanosecond timestamps so unit
 * tests can verify exact timing deterministically with a fake clock.
 *
 * Policy:
 *   - rate_bytes_per_sec == 0 means unlimited (no pacing delay).
 *   - Congestion is detected when smoothed video bitrate drops by >= 5%
 *     relative to the previous non-zero sample.
 *   - On congestion (with 500 ms cooldown):
 *       * if currently unlimited -> set cap to 2 MiB/s
 *       * else -> halve cap, clamped to a 512 KiB/s floor
 *   - Recovery: after a 2 s quiet window since the last congestion event,
 *     multiply cap by 1.5x per elapsed 1 s step until > 32 MiB/s, at which
 *     point pacing returns to unlimited (0).
 *   - Token bucket allows up to 20 ms of burst slack.
 *   - Non-zero wait slices are clamped to [1 ms, 250 ms]; callers sleeping
 *     can use zc_transfer_pacer_abort_slice_ns() for 50 ms abort-check slices.
 */

#ifndef ZC_TRANSFER_PACER_H
#define ZC_TRANSFER_PACER_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZC_TPACER_INITIAL_CAP_BPS       (2ULL * 1024ULL * 1024ULL)   /* 2 MiB/s */
#define ZC_TPACER_MIN_CAP_BPS           (512ULL * 1024ULL)           /* 512 KiB/s */
#define ZC_TPACER_MAX_CAP_BPS           (32ULL * 1024ULL * 1024ULL)  /* 32 MiB/s */

#define ZC_TPACER_CONGESTION_COOLDOWN_NS (500000000ULL)              /* 500 ms */
#define ZC_TPACER_RECOVERY_DELAY_NS      (2000000000ULL)             /* 2 s */
#define ZC_TPACER_RECOVERY_STEP_NS       (1000000000ULL)             /* 1 s */

#define ZC_TPACER_BURST_SLACK_NS         (20000000ULL)               /* 20 ms */
#define ZC_TPACER_WAIT_MIN_NS            (1000000ULL)                /* 1 ms */
#define ZC_TPACER_WAIT_MAX_NS            (250000000ULL)              /* 250 ms */
#define ZC_TPACER_ABORT_SLICE_NS         (50000000ULL)               /* 50 ms */

typedef struct {
  uint64_t last_congestion_ns;
  uint64_t last_adjust_ns;
  uint64_t next_allowed_ns;
  uint64_t rate_bytes_per_sec; /* 0 = unlimited */
  uint64_t prev_video_bps;
  bool has_prev_video;
  bool has_congestion;
} zc_transfer_pacer_t;

static inline void zc_transfer_pacer_init(zc_transfer_pacer_t *p) {
  if (!p) return;
  memset(p, 0, sizeof(*p));
}

static inline uint64_t zc_transfer_pacer_wait_slice_ns(uint64_t wait_ns) {
  if (wait_ns == 0ULL) return 0ULL;
  if (wait_ns < ZC_TPACER_WAIT_MIN_NS) return ZC_TPACER_WAIT_MIN_NS;
  if (wait_ns > ZC_TPACER_WAIT_MAX_NS) return ZC_TPACER_WAIT_MAX_NS;
  return wait_ns;
}

static inline uint64_t zc_transfer_pacer_abort_slice_ns(uint64_t wait_ns) {
  if (wait_ns == 0ULL) return 0ULL;
  return (wait_ns > ZC_TPACER_ABORT_SLICE_NS) ? ZC_TPACER_ABORT_SLICE_NS : wait_ns;
}

/* Overflow-safe check for cur <= 0.95 * prev (i.e. >= 5% drop). */
static inline bool zc_tpacer_is_drop_5pct_(uint64_t prev_bps, uint64_t cur_bps) {
  if (prev_bps == 0ULL || cur_bps >= prev_bps) return false;
  uint64_t diff = prev_bps - cur_bps;
  if (diff <= UINT64_MAX / 20ULL) {
    return (diff * 20ULL) >= prev_bps;
  }
  return (diff / 20ULL) >= (prev_bps / 20ULL);
}

/* Advance multiplicative recovery if the quiet window has elapsed.
 * Returns true if the rate cap was increased (including returning to 0). */
static inline bool zc_transfer_pacer_maybe_recover(zc_transfer_pacer_t *p, uint64_t now_ns) {
  if (!p || !p->has_congestion || p->rate_bytes_per_sec == 0ULL) return false;
  if (now_ns < p->last_congestion_ns) return false;

  uint64_t quiet_ns = now_ns - p->last_congestion_ns;
  if (quiet_ns < ZC_TPACER_RECOVERY_DELAY_NS) return false;

  uint64_t steps = 0ULL;
  if (p->last_adjust_ns == p->last_congestion_ns) {
    /* First step fires once the 2 s quiet window completes; additional steps
     * fire for each extra full 1 s elapsed beyond the quiet window. */
    steps = 1ULL + (quiet_ns - ZC_TPACER_RECOVERY_DELAY_NS) / ZC_TPACER_RECOVERY_STEP_NS;
  } else if (now_ns > p->last_adjust_ns) {
    steps = (now_ns - p->last_adjust_ns) / ZC_TPACER_RECOVERY_STEP_NS;
  }
  if (steps == 0ULL) return false;

  uint64_t rate = p->rate_bytes_per_sec;
  for (uint64_t i = 0ULL; i < steps; ++i) {
    if (rate > (UINT64_MAX / 3ULL)) {
      rate = 0ULL;
      break;
    }
    rate = (rate * 3ULL) / 2ULL;
    if (rate > ZC_TPACER_MAX_CAP_BPS) {
      rate = 0ULL;
      break;
    }
  }

  p->rate_bytes_per_sec = rate;
  p->last_adjust_ns = now_ns;
  if (rate == 0ULL) {
    p->next_allowed_ns = 0ULL;
  }
  return true;
}

/* Feed a new smoothed video bitrate sample (bits/sec).
 * Returns true if congestion throttling was newly applied. */
static inline bool zc_transfer_pacer_on_video_sample(zc_transfer_pacer_t *p,
                                                     uint64_t smoothed_video_bps,
                                                     uint64_t now_ns) {
  if (!p || smoothed_video_bps == 0ULL) return false;

  if (!p->has_prev_video) {
    p->prev_video_bps = smoothed_video_bps;
    p->has_prev_video = true;
    return false;
  }

  bool drop = zc_tpacer_is_drop_5pct_(p->prev_video_bps, smoothed_video_bps);
  p->prev_video_bps = smoothed_video_bps;

  if (drop) {
    if (p->has_congestion && now_ns >= p->last_congestion_ns &&
        (now_ns - p->last_congestion_ns) < ZC_TPACER_CONGESTION_COOLDOWN_NS) {
      return false;
    }
    if (p->rate_bytes_per_sec == 0ULL) {
      p->rate_bytes_per_sec = ZC_TPACER_INITIAL_CAP_BPS;
    } else {
      uint64_t next = p->rate_bytes_per_sec / 2ULL;
      p->rate_bytes_per_sec = (next < ZC_TPACER_MIN_CAP_BPS) ? ZC_TPACER_MIN_CAP_BPS : next;
    }
    p->last_congestion_ns = now_ns;
    p->last_adjust_ns = now_ns;
    p->has_congestion = true;
    return true;
  }

  (void)zc_transfer_pacer_maybe_recover(p, now_ns);
  return false;
}

/* Overflow-safe bytes * 1e9 / rate_bytes_per_sec. */
static inline uint64_t zc_tpacer_bytes_to_ns_(size_t bytes, uint64_t rate_bps) {
  if (bytes == 0U || rate_bps == 0ULL) return 0ULL;
  uint64_t b = (uint64_t)bytes;
  if (b <= UINT64_MAX / 1000000000ULL) {
    return (b * 1000000000ULL) / rate_bps;
  }
  double ns = ((double)b * 1000000000.0) / (double)rate_bps;
  return (ns >= (double)UINT64_MAX) ? UINT64_MAX : (uint64_t)ns;
}

/* Reserve tokens for sending `bytes` at `now_ns`.
 * Returns 0 if the caller may send immediately, or a wait slice clamped to
 * [1 ms, 250 ms]. Callers waiting longer than 50 ms should sleep in
 * zc_transfer_pacer_abort_slice_ns() increments to poll abort flags. */
static inline uint64_t zc_transfer_pacer_reserve_ns(zc_transfer_pacer_t *p,
                                                    size_t bytes,
                                                    uint64_t now_ns) {
  if (!p || bytes == 0U) return 0ULL;
  (void)zc_transfer_pacer_maybe_recover(p, now_ns);
  if (p->rate_bytes_per_sec == 0ULL) return 0ULL;

  uint64_t earliest = (now_ns > ZC_TPACER_BURST_SLACK_NS)
                          ? (now_ns - ZC_TPACER_BURST_SLACK_NS)
                          : 0ULL;
  if (p->next_allowed_ns < earliest) {
    p->next_allowed_ns = earliest;
  }

  uint64_t wait_ns = (p->next_allowed_ns > now_ns) ? (p->next_allowed_ns - now_ns) : 0ULL;
  uint64_t dur_ns = zc_tpacer_bytes_to_ns_(bytes, p->rate_bytes_per_sec);
  if (p->next_allowed_ns <= UINT64_MAX - dur_ns) {
    p->next_allowed_ns += dur_ns;
  } else {
    p->next_allowed_ns = UINT64_MAX;
  }

  return zc_transfer_pacer_wait_slice_ns(wait_ns);
}

#ifdef __cplusplus
}
#endif

#endif /* ZC_TRANSFER_PACER_H */
