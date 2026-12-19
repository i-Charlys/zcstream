#include "zc_reconnect.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    zc_reconnect_state_t st;
    uint64_t t = 10000ULL;

    zc_reconnect_init(&st, 0ULL, 1500ULL);
    assert(st.window_ms == ZC_RECONNECT_DEFAULT_WINDOW_MS);
    assert(zc_reconnect_poll(&st, t) == ZC_RECONNECT_NONE);

    /* Disconnect schedules first attempt at +250 ms */
    zc_reconnect_on_disconnect(&st, t);
    assert(st.active && !st.grace_expired);
    assert(zc_reconnect_poll(&st, t + 249ULL) == ZC_RECONNECT_WAIT);
    assert(zc_reconnect_poll(&st, t + 250ULL) == ZC_RECONNECT_ATTEMPT);
    assert(st.attempt_count == 1u);
    assert(!st.grace_expired);

    /* Schedule progression: 250 -> 500 -> 1000 -> 2000 -> 3500 -> 5000 (steady) */
    assert(zc_reconnect_backoff_ms(0u) == 250ULL);
    assert(zc_reconnect_backoff_ms(1u) == 500ULL);
    assert(zc_reconnect_backoff_ms(2u) == 1000ULL);
    assert(zc_reconnect_backoff_ms(3u) == 2000ULL);
    assert(zc_reconnect_backoff_ms(4u) == 3500ULL);
    assert(zc_reconnect_backoff_ms(5u) == 5000ULL);
    assert(zc_reconnect_backoff_ms(42u) == 5000ULL);

    /* Next attempt at +500 ms -> t + 750 */
    assert(zc_reconnect_poll(&st, t + 749ULL) == ZC_RECONNECT_WAIT);
    assert(zc_reconnect_poll(&st, t + 750ULL) == ZC_RECONNECT_ATTEMPT);
    assert(st.attempt_count == 2u);

    /* Grace expires at +1500 ms */
    assert(zc_reconnect_poll(&st, t + 1500ULL) == ZC_RECONNECT_WAIT);
    assert(st.grace_expired);

    /* Reconnect resets state cleanly */
    zc_reconnect_on_connected(&st);
    assert(!st.active && !st.grace_expired && st.attempt_count == 0u);
    assert(zc_reconnect_poll(&st, t + 2000ULL) == ZC_RECONNECT_NONE);

    /* Window exhaustion at 120 s */
    zc_reconnect_on_disconnect(&st, t);
    assert(zc_reconnect_poll(&st, t + ZC_RECONNECT_DEFAULT_WINDOW_MS) == ZC_RECONNECT_EXHAUSTED);
    assert(!st.active);

    printf("[PASS] test_reconnect: all backoff, grace, reset, and exhaustion checks passed!\n");
    return 0;
}
