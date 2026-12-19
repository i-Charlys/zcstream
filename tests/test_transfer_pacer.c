#include "zc_transfer_pacer.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define MS(x) ((uint64_t)(x) * 1000000ULL)
#define SEC(x) ((uint64_t)(x) * 1000000000ULL)

static void test_initial_unlimited_and_drop_threshold(void) {
  zc_transfer_pacer_t p;
  zc_transfer_pacer_init(&p);
  assert(p.rate_bytes_per_sec == 0ULL);

  /* First sample seeds baseline, never triggers congestion. */
  assert(!zc_transfer_pacer_on_video_sample(&p, 10000000ULL, SEC(1)));
  assert(p.rate_bytes_per_sec == 0ULL);

  /* 4.9% drop -> below 5% threshold, no congestion. */
  assert(!zc_transfer_pacer_on_video_sample(&p, 9510000ULL, SEC(2)));
  assert(p.rate_bytes_per_sec == 0ULL);

  /* Seed baseline again to test exact 5% boundary. */
  zc_transfer_pacer_init(&p);
  assert(!zc_transfer_pacer_on_video_sample(&p, 10000000ULL, SEC(1)));
  assert(zc_transfer_pacer_on_video_sample(&p, 9500000ULL, SEC(2)));
  assert(p.rate_bytes_per_sec == ZC_TPACER_INITIAL_CAP_BPS);
  assert(p.last_congestion_ns == SEC(2));
  assert(p.last_adjust_ns == SEC(2));
}

static void test_cooldown_halving_and_floor(void) {
  zc_transfer_pacer_t p;
  zc_transfer_pacer_init(&p);

  assert(!zc_transfer_pacer_on_video_sample(&p, 20000000ULL, SEC(1)));
  /* First congestion: unlimited -> 2 MiB/s */
  assert(zc_transfer_pacer_on_video_sample(&p, 18000000ULL, SEC(2)));
  assert(p.rate_bytes_per_sec == ZC_TPACER_INITIAL_CAP_BPS);

  /* Another drop within 500 ms cooldown -> suppressed. */
  assert(!zc_transfer_pacer_on_video_sample(&p, 15000000ULL, SEC(2) + MS(499)));
  assert(p.rate_bytes_per_sec == ZC_TPACER_INITIAL_CAP_BPS);

  /* After 500 ms cooldown -> halve to 1 MiB/s. */
  assert(zc_transfer_pacer_on_video_sample(&p, 12000000ULL, SEC(2) + MS(500)));
  assert(p.rate_bytes_per_sec == ZC_TPACER_INITIAL_CAP_BPS / 2ULL);

  /* After another 500 ms -> halve to 512 KiB/s floor. */
  assert(zc_transfer_pacer_on_video_sample(&p, 10000000ULL, SEC(3)));
  assert(p.rate_bytes_per_sec == ZC_TPACER_MIN_CAP_BPS);

  /* Further congestion stays clamped at 512 KiB/s floor. */
  assert(zc_transfer_pacer_on_video_sample(&p, 8000000ULL, SEC(4)));
  assert(p.rate_bytes_per_sec == ZC_TPACER_MIN_CAP_BPS);
}

static void test_step_recovery_to_unlimited(void) {
  zc_transfer_pacer_t p;
  zc_transfer_pacer_init(&p);

  assert(!zc_transfer_pacer_on_video_sample(&p, 10000000ULL, SEC(1)));
  assert(zc_transfer_pacer_on_video_sample(&p, 9000000ULL, SEC(1) + MS(100)));
  uint64_t t0 = SEC(1) + MS(100);
  assert(p.rate_bytes_per_sec == ZC_TPACER_INITIAL_CAP_BPS); /* 2 MiB/s */

  /* Before 2 s quiet window completes -> no recovery. */
  assert(!zc_transfer_pacer_maybe_recover(&p, t0 + MS(1999)));
  assert(p.rate_bytes_per_sec == ZC_TPACER_INITIAL_CAP_BPS);

  /* At 2 s -> first 1.5x step (3 MiB/s). */
  assert(zc_transfer_pacer_maybe_recover(&p, t0 + SEC(2)));
  assert(p.rate_bytes_per_sec == (ZC_TPACER_INITIAL_CAP_BPS * 3ULL) / 2ULL);

  /* Only 0.9 s later -> no step yet. */
  assert(!zc_transfer_pacer_maybe_recover(&p, t0 + SEC(2) + MS(900)));

  /* Step up 1 s at a time until > 32 MiB/s -> returns to unlimited (0). */
  uint64_t t = t0 + SEC(2);
  int steps = 1;
  while (p.rate_bytes_per_sec != 0ULL && steps < 20) {
    t += SEC(1);
    assert(zc_transfer_pacer_maybe_recover(&p, t));
    ++steps;
  }
  assert(p.rate_bytes_per_sec == 0ULL);
  assert(steps == 7); /* 2 -> 3 -> 4.5 -> 6.75 -> 10.125 -> 15.1875 -> 22.78 -> 34.17 (>32) -> 0 */
}

static void test_burst_window_and_slice_clamps(void) {
  zc_transfer_pacer_t p;
  zc_transfer_pacer_init(&p);

  /* Unlimited returns 0 immediately. */
  assert(zc_transfer_pacer_reserve_ns(&p, 4096U, SEC(10)) == 0ULL);

  /* Force 1 MiB/s cap directly to test token bucket burst slack (20 ms = ~20 KiB). */
  p.rate_bytes_per_sec = 1024ULL * 1024ULL;
  p.last_congestion_ns = SEC(10);
  p.last_adjust_ns = SEC(10);
  p.has_congestion = true;

  /* First 10 KiB consumes part of the 20 ms burst slack -> 0 wait. */
  assert(zc_transfer_pacer_reserve_ns(&p, 10240U, SEC(10)) == 0ULL);
  /* Second 20 KiB exceeds burst slack; next send sees a wait clamped >= 1 ms. */
  assert(zc_transfer_pacer_reserve_ns(&p, 20480U, SEC(10)) == 0ULL);
  uint64_t w = zc_transfer_pacer_reserve_ns(&p, 1024U, SEC(10));
  assert(w >= ZC_TPACER_WAIT_MIN_NS && w <= ZC_TPACER_WAIT_MAX_NS);

  /* Very small non-zero wait clamps up to 1 ms; huge wait clamps down to 250 ms. */
  assert(zc_transfer_pacer_wait_slice_ns(0ULL) == 0ULL);
  assert(zc_transfer_pacer_wait_slice_ns(123ULL) == ZC_TPACER_WAIT_MIN_NS);
  assert(zc_transfer_pacer_wait_slice_ns(SEC(5)) == ZC_TPACER_WAIT_MAX_NS);

  /* Abort-check slice helper caps at 50 ms. */
  assert(zc_transfer_pacer_abort_slice_ns(0ULL) == 0ULL);
  assert(zc_transfer_pacer_abort_slice_ns(MS(20)) == MS(20));
  assert(zc_transfer_pacer_abort_slice_ns(MS(250)) == ZC_TPACER_ABORT_SLICE_NS);
}

int main(void) {
  test_initial_unlimited_and_drop_threshold();
  test_cooldown_halving_and_floor();
  test_step_recovery_to_unlimited();
  test_burst_window_and_slice_clamps();
  printf("test_transfer_pacer passed.\n");
  return 0;
}
