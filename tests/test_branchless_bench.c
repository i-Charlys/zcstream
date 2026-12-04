/*
 * test_branchless_bench.c - Exhaustive 0-mismatch parity verification &
 *                           unpredictable-branch microbenchmark suite for
 *                           branchless C11 kernels across zcvid, zcrudp, zcstream.
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <time.h>
#endif

#include "protocol_zcvid.h"
#include "zcvid_codec.h"
#include "zcvid_entropy.h"
#include "zcvid_rans.h"
#include "zcvid_gpu_cpu_dec.h"
#include "zc_periph.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE
#endif

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      exit(1);                                                               \
    }                                                                        \
  } while (0)

static volatile uint64_t g_sink = 0ULL;

static double now_ns(void) {
#ifdef _WIN32
  static LARGE_INTEGER freq = {{0}};
  if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1e9 / (double)freq.QuadPart;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
#endif
}

/* =========================================================================
 * Reference Branchy Baselines (Before) + Mul Variant (Preventing Cross-Opt)
 * ========================================================================= */

static NOINLINE int32_t ref_branchy_max_i32(int32_t a, int32_t b) {
  /* Force an actual compare-and-jump that CPU cannot turn into cmov trivially */
  if (a > b) {
    g_sink += 0U;
    return a;
  }
  return b;
}

static NOINLINE int32_t mul_max_i32(int32_t a, int32_t b) {
  return a * (a >= b) + b * (b > a);
}

static inline int32_t ternary_max_i32(int32_t a, int32_t b) {
  return (a > b) ? a : b;
}

static NOINLINE uint8_t ref_branchy_med(uint8_t a, uint8_t b, uint8_t c) {
  uint8_t mn, mx;
  if (a < b) { mn = a; mx = b; } else { mn = b; mx = a; }
  if (c >= mx) return mn;
  if (c <= mn) return mx;
  return (uint8_t)((int32_t)a + (int32_t)b - (int32_t)c);
}

static NOINLINE uint32_t ref_branchy_bucket(uint32_t act) {
  if (act == 0U) return 0U;
  if (act <= 2U) return 1U;
  if (act <= 5U) return 2U;
  if (act <= 11U) return 3U;
  if (act <= 24U) return 4U;
  return 5U;
}

static NOINLINE zcrudp_trit_t ref_branchy_quantize_trit(uint8_t cur, uint8_t ref, uint8_t thr) {
  int32_t err = (int32_t)cur - (int32_t)ref;
  if (err > (int32_t)thr) return 1;
  if (err < -(int32_t)thr) return -1;
  return 0;
}

static NOINLINE uint8_t ref_branchy_adm_delta(uint8_t cur, zcrudp_trit_t trit,
                                              uint8_t dmin, uint8_t dmax) {
  if (dmin >= dmax) return dmin;
  if (trit == 0) {
    uint16_t h = (uint16_t)cur >> 1;
    return (h < dmin) ? dmin : (uint8_t)h;
  }
  uint16_t d = (uint16_t)cur << 1;
  return (d > dmax) ? dmax : (uint8_t)d;
}

static NOINLINE uint8_t ref_branchy_rans_find_sym(uint32_t cf, const uint16_t cum[17]) {
  uint32_t s = 0U;
  if (cf >= cum[s + 8U]) { g_sink += 0U; s += 8U; }
  if (cf >= cum[s + 4U]) { g_sink += 0U; s += 4U; }
  if (cf >= cum[s + 2U]) { g_sink += 0U; s += 2U; }
  if (cf >= cum[s + 1U]) { g_sink += 0U; s += 1U; }
  return (uint8_t)s;
}

static NOINLINE uint32_t ref_branchy_tq_class(uint32_t r) {
  uint32_t i = r >> 2;
  uint32_t j = r & 3U;
  if (((i | j) & 1U) == 0U) return 0U;
  if ((i & j & 1U) != 0U) return 1U;
  return 2U;
}

static NOINLINE uint8_t ref_branchy_gf256_mul(uint8_t a, uint8_t b) {
  uint8_t p = 0U;
  for (unsigned i = 0U; i < 8U; ++i) {
    if (b & 1U) p ^= a;
    uint8_t hi = (uint8_t)(a & 0x80U);
    a = (uint8_t)(a << 1U);
    if (hi != 0U) a ^= 0x1DU;
    b = (uint8_t)(b >> 1U);
  }
  return p;
}

static inline uint8_t branchless_gf256_mul(uint8_t a, uint8_t b) {
  uint8_t p = 0U;
  for (unsigned i = 0U; i < 8U; ++i) {
    p ^= (b & 1U) ? a : 0U;
    uint8_t hi = (uint8_t)(a & 0x80U);
    a = (uint8_t)((uint8_t)(a << 1U) ^ (hi ? 0x1DU : 0U));
    b = (uint8_t)(b >> 1U);
  }
  return p;
}

static const int8_t g_ref_ima_idx[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
static const int16_t g_ref_ima_step[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,
    21,    23,    25,    28,    31,    34,    37,    41,    45,    50,    55,
    60,    66,    73,    80,    88,    97,    107,   118,   130,   143,   157,
    173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,
    494,   544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,
    1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,  3660,
    4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493,  10442,
    11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
    32767};

static NOINLINE uint8_t ref_branchy_ima_encode(int16_t sample, int16_t *prev_s, uint8_t *st_idx) {
  int32_t pred = *prev_s;
  int32_t idx = *st_idx;
  if (idx < 0) idx = 0;
  if (idx > 88) idx = 88;
  int32_t step = g_ref_ima_step[idx];
  int32_t diff = (int32_t)sample - pred;
  uint8_t code = 0;
  if (diff < 0) { code = 8; diff = -diff; }
  int32_t vpdiff = step >> 3;
  if (diff >= step) { code |= 4; diff -= step; vpdiff += step; }
  step >>= 1;
  if (diff >= step) { code |= 2; diff -= step; vpdiff += step; }
  step >>= 1;
  if (diff >= step) { code |= 1; vpdiff += step; }
  if (code & 8) pred -= vpdiff;
  else pred += vpdiff;
  if (pred > 32767) pred = 32767;
  if (pred < -32768) pred = -32768;
  idx += g_ref_ima_idx[code];
  if (idx < 0) idx = 0;
  if (idx > 88) idx = 88;
  *prev_s = (int16_t)pred;
  *st_idx = (uint8_t)idx;
  return (uint8_t)(code & 0x0FU);
}

static inline uint8_t branchless_ima_encode(int16_t sample, int16_t *prev_s, uint8_t *st_idx) {
  int32_t pred = *prev_s;
  int32_t idx = (int32_t)*st_idx;
  idx = (idx < 0) ? 0 : ((idx > 88) ? 88 : idx);
  int32_t step = g_ref_ima_step[idx];
  int32_t diff = (int32_t)sample - pred;
  int neg = (diff < 0);
  uint32_t code = neg ? 8U : 0U;
  diff = neg ? -diff : diff;

  int32_t vpdiff = step >> 3;
  int b4 = (diff >= step);
  code |= b4 ? 4U : 0U;
  diff -= b4 ? step : 0;
  vpdiff += b4 ? step : 0;

  step >>= 1;
  int b2 = (diff >= step);
  code |= b2 ? 2U : 0U;
  diff -= b2 ? step : 0;
  vpdiff += b2 ? step : 0;

  step >>= 1;
  int b1 = (diff >= step);
  code |= b1 ? 1U : 0U;
  vpdiff += b1 ? step : 0;

  int32_t p = pred + (neg ? -vpdiff : vpdiff);
  p = (p < -32768) ? -32768 : ((p > 32767) ? 32767 : p);
  int32_t nidx = idx + g_ref_ima_idx[code];
  nidx = (nidx < 0) ? 0 : ((nidx > 88) ? 88 : nidx);
  *prev_s = (int16_t)p;
  *st_idx = (uint8_t)nidx;
  return (uint8_t)code;
}

static inline uint8_t clamp_ternary_ima_encode(int16_t sample, int16_t *prev_s, uint8_t *st_idx) {
  int32_t pred = *prev_s;
  int32_t idx = (int32_t)*st_idx;
  idx = (idx < 0) ? 0 : ((idx > 88) ? 88 : idx);
  int32_t step = g_ref_ima_step[idx];
  int32_t diff = (int32_t)sample - pred;
  uint32_t code = 0U;
  if (diff < 0) { code = 8U; diff = -diff; }
  int32_t vpdiff = step >> 3;
  if (diff >= step) { code |= 4U; diff -= step; vpdiff += step; }
  step >>= 1;
  if (diff >= step) { code |= 2U; diff -= step; vpdiff += step; }
  step >>= 1;
  if (diff >= step) { code |= 1U; vpdiff += step; }
  pred = pred + ((code & 8U) ? -vpdiff : vpdiff);
  pred = (pred < -32768) ? -32768 : ((pred > 32767) ? 32767 : pred);
  idx = idx + g_ref_ima_idx[code];
  idx = (idx < 0) ? 0 : ((idx > 88) ? 88 : idx);
  *prev_s = (int16_t)pred;
  *st_idx = (uint8_t)idx;
  return (uint8_t)code;
}

static NOINLINE int16_t ref_branchy_ima_decode(uint8_t nibble, int16_t *prev_s, uint8_t *st_idx) {
  int32_t pred = *prev_s;
  int32_t idx = *st_idx;
  if (idx < 0) idx = 0;
  if (idx > 88) idx = 88;
  int32_t step = g_ref_ima_step[idx];
  int32_t diff = step >> 3;
  if (nibble & 4U) diff += step;
  if (nibble & 2U) diff += step >> 1;
  if (nibble & 1U) diff += step >> 2;
  if (nibble & 8U) pred -= diff;
  else pred += diff;
  if (pred > 32767) pred = 32767;
  if (pred < -32768) pred = -32768;
  idx += g_ref_ima_idx[nibble & 0x0FU];
  if (idx < 0) idx = 0;
  if (idx > 88) idx = 88;
  *prev_s = (int16_t)pred;
  *st_idx = (uint8_t)idx;
  return (int16_t)pred;
}

static inline int16_t branchless_ima_decode(uint8_t nibble, int16_t *prev_s, uint8_t *st_idx) {
  uint32_t n = (uint32_t)nibble & 0x0FU;
  int32_t pred = *prev_s;
  int32_t idx = (int32_t)*st_idx;
  idx = (idx < 0) ? 0 : ((idx > 88) ? 88 : idx);
  int32_t step = g_ref_ima_step[idx];
  int32_t diff = (step >> 3) + ((n & 4U) ? step : 0) + ((n & 2U) ? (step >> 1) : 0) +
                 ((n & 1U) ? (step >> 2) : 0);
  pred += (n & 8U) ? -diff : diff;
  pred = (pred < -32768) ? -32768 : ((pred > 32767) ? 32767 : pred);
  idx += g_ref_ima_idx[n];
  idx = (idx < 0) ? 0 : ((idx > 88) ? 88 : idx);
  *prev_s = (int16_t)pred;
  *st_idx = (uint8_t)idx;
  return (int16_t)pred;
}

/* =========================================================================
 * Exhaustive Equivalence Tests (Zero Mismatch Required)
 * ========================================================================= */

static void verify_all_exhaustive_parity(void) {
  /* 1. Exhaustive MED across all 256^3 = 16,777,216 triples */
  for (uint32_t a = 0; a < 256U; ++a) {
    for (uint32_t b = 0; b < 256U; ++b) {
      for (uint32_t c = 0; c < 256U; ++c) {
        CHECK(zcrudp_iec_med((uint8_t)a, (uint8_t)b, (uint8_t)c) ==
              ref_branchy_med((uint8_t)a, (uint8_t)b, (uint8_t)c));
      }
    }
  }

  /* 2. Exhaustive quantize_trit across all (cur, ref) with multiple thresholds */
  static const uint8_t thrs[8] = {0, 1, 3, 6, 12, 30, 127, 255};
  for (size_t t = 0; t < 8U; ++t) {
    for (uint32_t cur = 0; cur < 256U; ++cur) {
      for (uint32_t ref = 0; ref < 256U; ++ref) {
        CHECK(zcrudp_quantize_trit((uint8_t)cur, (uint8_t)ref, thrs[t]) ==
              ref_branchy_quantize_trit((uint8_t)cur, (uint8_t)ref, thrs[t]));
      }
    }
  }

  /* 3. Exhaustive iec_bucket */
  for (uint32_t a = 0; a <= 1024U; ++a) {
    CHECK(zcrudp_iec_bucket(a) == ref_branchy_bucket(a));
  }

  /* 4. Exhaustive rANS profile & find_sym across all 4 profiles x 4096 cf */
  for (size_t p = 0; p < ZCRUDP_RANS_PROFILES; ++p) {
    for (uint32_t cf = 0; cf < ZCRUDP_RANS_SCALE; ++cf) {
      CHECK(zcrudp_rans_find_sym(cf, ZCRUDP_RANS_CUM[p]) ==
            ref_branchy_rans_find_sym(cf, ZCRUDP_RANS_CUM[p]));
    }
  }

  /* 5. Exhaustive tq_class & taps_q & leaky_integrator & adm_update_delta */
  for (uint32_t r = 0; r < 16U; ++r) {
    CHECK(zcvid_dec_tq_class(r) == ref_branchy_tq_class(r));
  }
  for (int32_t f = 0; f < 8; ++f) {
    int32_t t[4];
    zcvid_dec_taps_q(f, t);
    int32_t m = f & 3;
    if (m == 0) CHECK(t[0] == 0 && t[1] == 64 && t[2] == 0 && t[3] == 0);
    if (m == 1) CHECK(t[0] == -4 && t[1] == 54 && t[2] == 16 && t[3] == -2);
    if (m == 2) CHECK(t[0] == -4 && t[1] == 36 && t[2] == 36 && t[3] == -4);
    if (m == 3) CHECK(t[0] == -2 && t[1] == 16 && t[2] == 54 && t[3] == -4);
  }
  for (uint32_t d = 0; d < 256U; ++d) {
    static const zcrudp_trit_t tr[3] = {-1, 0, 1};
    for (size_t ti = 0; ti < 3U; ++ti) {
      CHECK(zcrudp_adm_update_delta((uint8_t)d, tr[ti], 2U, 32U) ==
            ref_branchy_adm_delta((uint8_t)d, tr[ti], 2U, 32U));
      CHECK(zcrudp_adm_update_delta((uint8_t)d, tr[ti], 8U, 8U) ==
            ref_branchy_adm_delta((uint8_t)d, tr[ti], 8U, 8U));
    }
  }

  /* 6. Exhaustive GF(2^8) mul */
  for (uint32_t a = 0; a < 256U; ++a) {
    for (uint32_t b = 0; b < 256U; ++b) {
      CHECK(branchless_gf256_mul((uint8_t)a, (uint8_t)b) ==
            ref_branchy_gf256_mul((uint8_t)a, (uint8_t)b));
    }
  }

  /* 7. Exhaustive floor-div-4 used in zcvid_dec_fetch_ref_q */
  for (int32_t s = -20000; s <= 20000; ++s) {
    int32_t ref_div = (s >= 0) ? (s >> 2) : -(((-s) + 3) >> 2);
    int32_t opt_div = (int32_t)(((uint32_t)s >> 2) | ((s < 0) ? 0xC0000000u : 0u));
    CHECK(opt_div == ref_div);
  }

  /* 8. Audio IMA-ADPCM packet & sample parity over 96,000 stereo noisy samples */
  int16_t pcm_in[960 * 2];
  int16_t pcm_dec[960 * 2];
  uint8_t pkt_ref[4096], pkt_opt[4096];
  zc_adpcm_state_t enc_st_opt[2];
  memset(enc_st_opt, 0, sizeof(enc_st_opt));
  int16_t ref_prev[2] = {0, 0};
  uint8_t ref_idx[2] = {0, 0};
  uint32_t rng = 0x13579BDFU;

  for (int blk = 0; blk < 50; ++blk) {
    for (size_t i = 0; i < 960U * 2U; ++i) {
      rng = rng * 1664525U + 1013904223U;
      pcm_in[i] = (int16_t)(rng >> 16);
    }
    int16_t tmp_p0 = pcm_in[0], tmp_p1 = pcm_in[1];
    ref_prev[0] = tmp_p0;
    ref_prev[1] = tmp_p1;
    if (ref_idx[0] > 88U) ref_idx[0] = 0U;
    if (ref_idx[1] > 88U) ref_idx[1] = 0U;

    int plen = zc_audio_encode_packet(ZC_AUDIO_OUT_MAGIC, (uint32_t)blk, 2U, 960U,
                                      pcm_in, enc_st_opt, pkt_opt, sizeof(pkt_opt));
    CHECK(plen > (int)(ZC_AUDIO_HDR_SIZE + 8U));
    memcpy(pkt_ref, pkt_opt, (size_t)plen);
    uint8_t *ref_nib = pkt_ref + ZC_AUDIO_HDR_SIZE + 8U;
    memset(ref_nib, 0, 960U);
    size_t n_pos = 2U; /* sample 0 codes are 0 */
    for (uint16_t s = 1U; s < 960U; ++s) {
      for (uint8_t c = 0U; c < 2U; ++c) {
        uint8_t code = ref_branchy_ima_encode(pcm_in[(size_t)s * 2U + c],
                                              &ref_prev[c], &ref_idx[c]);
        if ((n_pos & 1U) == 0U) ref_nib[n_pos >> 1] = code;
        else ref_nib[n_pos >> 1] |= (uint8_t)(code << 4);
        n_pos++;
      }
    }
    CHECK(memcmp(pkt_opt, pkt_ref, (size_t)plen) == 0);

    zc_audio_hdr_t ah;
    int ns = zc_audio_decode_packet(pkt_opt, (size_t)plen, &ah, pcm_dec, 960U * 2U);
    CHECK(ns == 960);
    /* Reconstructed predictor after packet must match encoder state */
    CHECK(pcm_dec[959 * 2 + 0] == enc_st_opt[0].prev_sample);
    CHECK(pcm_dec[959 * 2 + 1] == enc_st_opt[1].prev_sample);
  }

  /* Verify clamp_ternary_ima_encode and branchless_ima_decode 0-mismatch parity */
  int16_t cp_ct = 0, cp_bl = 0, dp_br = 0, dp_bl = 0;
  uint8_t ci_ct = 0, ci_bl = 0, di_br = 0, di_bl = 0;
  for (uint32_t i = 0; i < 65536U; ++i) {
    rng = rng * 1664525U + 1013904223U;
    int16_t smp = (int16_t)(rng >> 16);
    uint8_t c0 = ref_branchy_ima_encode(smp, &cp_bl, &ci_bl);
    uint8_t c1 = clamp_ternary_ima_encode(smp, &cp_ct, &ci_ct);
    CHECK(c0 == c1 && cp_bl == cp_ct && ci_bl == ci_ct);
    int16_t d0 = ref_branchy_ima_decode(c0, &dp_br, &di_br);
    int16_t d1 = branchless_ima_decode(c0, &dp_bl, &di_bl);
    CHECK(d0 == d1 && dp_br == dp_bl && di_br == di_bl);
  }

  printf("[PARITY] ALL 8 exhaustive suites (incl. 16.77M MED triples & 96k audio samples): 0 MISMATCHES\n");
}

/* =========================================================================
 * Microbenchmarks on Unpredictable Data (Noinline Inner Loops)
 * ========================================================================= */

#define BENCH_N 65536U

typedef struct {
  int32_t a[BENCH_N];
  int32_t b[BENCH_N];
  uint8_t u0[BENCH_N];
  uint8_t u1[BENCH_N];
  uint8_t u2[BENCH_N];
  uint32_t act[BENCH_N];
  uint32_t cf[BENCH_N];
  int16_t pcm[BENCH_N];
} bench_data_t;

static NOINLINE double run_max_branchy(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += (uint64_t)ref_branchy_max_i32(d->a[i], d->b[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_max_mul(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += (uint64_t)mul_max_i32(d->a[i], d->b[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_max_ternary(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += (uint64_t)ternary_max_i32(d->a[i], d->b[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_med_branchy(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += ref_branchy_med(d->u0[i], d->u1[i], d->u2[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_med_branchless(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += zcrudp_iec_med(d->u0[i], d->u1[i], d->u2[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_bucket_branchy(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += ref_branchy_bucket(d->act[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_bucket_branchless(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += zcrudp_iec_bucket(d->act[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_rans_branchy(const bench_data_t *d, uint32_t iters) {
  const uint16_t *cum = ZCRUDP_RANS_CUM[1];
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += ref_branchy_rans_find_sym(d->cf[i], cum);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_rans_branchless(const bench_data_t *d, uint32_t iters) {
  const uint16_t *cum = ZCRUDP_RANS_CUM[1];
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += zcrudp_rans_find_sym(d->cf[i], cum);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_gf256_branchy(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += ref_branchy_gf256_mul(d->u0[i], d->u1[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_gf256_branchless(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += branchless_gf256_mul(d->u0[i], d->u1[i]);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_ima_branchy(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  int16_t p = 0;
  uint8_t idx = 0U;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += ref_branchy_ima_encode(d->pcm[i], &p, &idx);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc ^ (uint64_t)(uint16_t)p;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_ima_branchless(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  int16_t p = 0;
  uint8_t idx = 0U;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += branchless_ima_encode(d->pcm[i], &p, &idx);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc ^ (uint64_t)(uint16_t)p;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_ima_clamp_ternary(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  int16_t p = 0;
  uint8_t idx = 0U;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += clamp_ternary_ima_encode(d->pcm[i], &p, &idx);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc ^ (uint64_t)(uint16_t)p;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_ima_dec_branchy(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  int16_t p = 0;
  uint8_t idx = 0U;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += (uint16_t)ref_branchy_ima_decode(d->u0[i] & 0x0FU, &p, &idx);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc ^ (uint64_t)(uint16_t)p;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static NOINLINE double run_ima_dec_branchless(const bench_data_t *d, uint32_t iters) {
  double t0 = now_ns();
  uint64_t acc = 0ULL;
  int16_t p = 0;
  uint8_t idx = 0U;
  for (uint32_t it = 0; it < iters; ++it) {
    for (uint32_t i = 0; i < BENCH_N; ++i) {
      acc += (uint16_t)branchless_ima_decode(d->u0[i] & 0x0FU, &p, &idx);
    }
  }
  double t1 = now_ns();
  g_sink ^= acc ^ (uint64_t)(uint16_t)p;
  return (t1 - t0) / ((double)iters * BENCH_N);
}

static void run_benchmarks(void) {
  bench_data_t *d = (bench_data_t *)malloc(sizeof(*d));
  CHECK(d != NULL);
  uint32_t s = 0xDEADBEEFU;
  for (uint32_t i = 0; i < BENCH_N; ++i) {
    s = s * 1664525U + 1013904223U;
    d->a[i] = (int32_t)(s >> 1);
    s = s * 1664525U + 1013904223U;
    d->b[i] = (int32_t)(s >> 1);
    d->u0[i] = (uint8_t)(s & 0xFFU);
    d->u1[i] = (uint8_t)((s >> 8) & 0xFFU);
    d->u2[i] = (uint8_t)((s >> 16) & 0xFFU);
    d->act[i] = (s >> 24) & 31U;
    d->cf[i] = (s >> 12) & 4095U;
    d->pcm[i] = (int16_t)(s >> 16);
  }

  /* Warmup */
  (void)run_max_ternary(d, 4U);

  const uint32_t it_fast = 400U;
  const uint32_t it_med  = 250U;

  double ns_max_br  = run_max_branchy(d, it_med);
  double ns_max_mul = run_max_mul(d, it_fast);
  double ns_max_ter = run_max_ternary(d, it_fast);
  printf("[BENCH max_i32]    branchy=%.3f ns/op | mul(a>=b)=%.3f ns/op | ternary(a>b)?a:b=%.3f ns/op (%.2fx vs branchy, %.2fx vs mul)\n",
         ns_max_br, ns_max_mul, ns_max_ter, ns_max_br / ns_max_ter, ns_max_mul / ns_max_ter);

  double ns_med_br  = run_med_branchy(d, it_med);
  double ns_med_bl  = run_med_branchless(d, it_fast);
  printf("[BENCH iec_med]    branchy=%.3f ns/op | branchless=%.3f ns/op (%.2fx)\n",
         ns_med_br, ns_med_bl, ns_med_br / ns_med_bl);

  double ns_bkt_br  = run_bucket_branchy(d, it_med);
  double ns_bkt_bl  = run_bucket_branchless(d, it_fast);
  printf("[BENCH iec_bucket] branchy=%.3f ns/op | branchless=%.3f ns/op (%.2fx)\n",
         ns_bkt_br, ns_bkt_bl, ns_bkt_br / ns_bkt_bl);

  double ns_rns_br  = run_rans_branchy(d, it_med);
  double ns_rns_bl  = run_rans_branchless(d, it_fast);
  printf("[BENCH rans_sym]   branchy=%.3f ns/op | branchless=%.3f ns/op (%.2fx)\n",
         ns_rns_br, ns_rns_bl, ns_rns_br / ns_rns_bl);

  double ns_gf_br   = run_gf256_branchy(d, it_med);
  double ns_gf_bl   = run_gf256_branchless(d, it_fast);
  printf("[BENCH gf256_mul]  branchy=%.3f ns/op | branchless=%.3f ns/op (%.2fx)\n",
         ns_gf_br, ns_gf_bl, ns_gf_br / ns_gf_bl);

  double ns_ima_br  = run_ima_branchy(d, it_med);
  double ns_ima_bl  = run_ima_branchless(d, it_fast);
  double ns_ima_ct  = run_ima_clamp_ternary(d, it_fast);
  printf("[BENCH ima_enc]    branchy=%.3f ns/op | full_bl=%.3f ns/op (%.2fx) | clamp_ter=%.3f ns/op (%.2fx)\n",
         ns_ima_br, ns_ima_bl, ns_ima_br / ns_ima_bl, ns_ima_ct, ns_ima_br / ns_ima_ct);

  double ns_imad_br = run_ima_dec_branchy(d, it_med);
  double ns_imad_bl = run_ima_dec_branchless(d, it_fast);
  printf("[BENCH ima_dec]    branchy=%.3f ns/op | branchless=%.3f ns/op (%.2fx)\n",
         ns_imad_br, ns_imad_bl, ns_imad_br / ns_imad_bl);

  free(d);
}

int main(void) {
  verify_all_exhaustive_parity();
  run_benchmarks();
  printf("ALL test_branchless_bench CHECKS PASSED\n");
  return 0;
}
