/*
 * zc_capture_fit.h - H.264 / HEVC decoder level-limit capture-fit helper.
 *
 * Strictly portable header-only ISO C11 (zero malloc, zero mutable globals).
 * Provides table lookups for:
 *   - H.264 level_idc (0x1E / 3.0 through 0x34 / 5.2): max 16x16 macroblocks/frame,
 *     max macroblocks/s, and max single dimension in pixels.
 *   - HEVC level_id / max-recv-level-id (90, 93, 120, 123, 150, 153, 156, 180, 183, 186):
 *     max luma samples/frame, max luma samples/s, and max single dimension in pixels.
 * Computes aspect-preserving even-aligned (out_w, out_h) clamped to both the
 * frame budget and the target FPS throughput budget.
 */

#ifndef ZC_CAPTURE_FIT_H
#define ZC_CAPTURE_FIT_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  ZC_FIT_CODEC_H264 = 1,
  ZC_FIT_CODEC_HEVC = 2
} zc_fit_codec_t;

typedef struct {
  uint32_t level;               /* H.264 level_idc (e.g. 0x1E..0x34) or HEVC level_id (90..186) */
  uint64_t max_units_per_frame; /* H.264: 16x16 macroblocks/frame; HEVC: luma samples/frame */
  uint64_t max_units_per_sec;   /* H.264: macroblocks/sec; HEVC: luma samples/sec */
  uint32_t max_dim;             /* Max single dimension in pixels */
} zc_codec_level_limit_t;

static inline const zc_codec_level_limit_t *zc_capture_fit_h264_table(size_t *out_count) {
  static const zc_codec_level_limit_t k_h264_levels[] = {
      /* level_idc, max_mbs_frame, max_mbs_sec, max_dim (px) */
      {0x1EU, 1620ULL,  40500ULL,   1808U}, /* 3.0 */
      {0x1FU, 3600ULL,  108000ULL,  2048U}, /* 3.1 */
      {0x20U, 5120ULL,  216000ULL,  2048U}, /* 3.2 */
      {0x28U, 8192ULL,  245760ULL,  2048U}, /* 4.0 */
      {0x29U, 8192ULL,  245760ULL,  2048U}, /* 4.1 */
      {0x2AU, 8704ULL,  522240ULL,  2048U}, /* 4.2 */
      {0x32U, 22080ULL, 589824ULL,  4096U}, /* 5.0 */
      {0x33U, 36864ULL, 983040ULL,  4096U}, /* 5.1 */
      {0x34U, 36864ULL, 2073600ULL, 4096U}, /* 5.2 */
  };
  if (out_count) *out_count = sizeof(k_h264_levels) / sizeof(k_h264_levels[0]);
  return k_h264_levels;
}

static inline const zc_codec_level_limit_t *zc_capture_fit_hevc_table(size_t *out_count) {
  static const zc_codec_level_limit_t k_hevc_levels[] = {
      /* level_id, max_luma_ps, max_luma_sr, max_dim (px) */
      {90U,  552960ULL,   16588800ULL,   1920U}, /* 3.0 */
      {93U,  983040ULL,   33177600ULL,   2048U}, /* 3.1 */
      {120U, 2228224ULL,  66846720ULL,   2048U}, /* 4.0 */
      {123U, 2228224ULL,  133693440ULL,  2048U}, /* 4.1 */
      {150U, 8912896ULL,  267386880ULL,  4096U}, /* 5.0 */
      {153U, 8912896ULL,  534773760ULL,  4096U}, /* 5.1 */
      {156U, 8912896ULL,  1069547520ULL, 4096U}, /* 5.2 */
      {180U, 35651584ULL, 1069547520ULL, 8192U}, /* 6.0 */
      {183U, 35651584ULL, 2139095040ULL, 8192U}, /* 6.1 */
      {186U, 35651584ULL, 4278190080ULL, 8192U}, /* 6.2 */
  };
  if (out_count) *out_count = sizeof(k_hevc_levels) / sizeof(k_hevc_levels[0]);
  return k_hevc_levels;
}

static inline const zc_codec_level_limit_t *zc_capture_fit_h264_limit(uint32_t level_idc) {
  size_t count = 0U;
  const zc_codec_level_limit_t *tbl = zc_capture_fit_h264_table(&count);
  for (size_t i = 0U; i < count; ++i) {
    if (tbl[i].level == level_idc) return &tbl[i];
  }
  return NULL;
}

static inline const zc_codec_level_limit_t *zc_capture_fit_hevc_limit(uint32_t level_id) {
  size_t count = 0U;
  const zc_codec_level_limit_t *tbl = zc_capture_fit_hevc_table(&count);
  for (size_t i = 0U; i < count; ++i) {
    if (tbl[i].level == level_id) return &tbl[i];
  }
  return NULL;
}

static inline const zc_codec_level_limit_t *zc_capture_fit_lookup(zc_fit_codec_t codec,
                                                                  uint32_t level) {
  if (codec == ZC_FIT_CODEC_H264) return zc_capture_fit_h264_limit(level);
  if (codec == ZC_FIT_CODEC_HEVC) return zc_capture_fit_hevc_limit(level);
  return NULL;
}

static inline int zc_fit_hex_nibble_(char c) {
  if (c >= '0' && c <= '9') return (int)(c - '0');
  if (c >= 'a' && c <= 'f') return (int)(c - 'a') + 10;
  if (c >= 'A' && c <= 'F') return (int)(c - 'A') + 10;
  return -1;
}

/* Parse the trailing 2 hex digits (level_idc) of a 6-char H.264 profile-level-id
 * such as "42e01f" -> 0x1F. Returns false on malformed input. */
static inline bool zc_capture_fit_parse_h264_profile_level_id(const char *s,
                                                              uint32_t *out_level_idc) {
  if (!s || !out_level_idc) return false;
  for (size_t i = 0U; i < 6U; ++i) {
    if (s[i] == '\0' || zc_fit_hex_nibble_(s[i]) < 0) return false;
  }
  if (s[6] != '\0') return false;
  int hi = zc_fit_hex_nibble_(s[4]);
  int lo = zc_fit_hex_nibble_(s[5]);
  *out_level_idc = (uint32_t)((hi << 4) | lo);
  return true;
}

static inline uint32_t zc_fit_align_even_floor_(uint32_t v) {
  if (v < 2U) return 2U;
  return v & ~1U;
}

static inline uint64_t zc_fit_units_for_size_(zc_fit_codec_t codec, uint32_t w, uint32_t h) {
  if (codec == ZC_FIT_CODEC_H264) {
    uint64_t mb_w = ((uint64_t)w + 15ULL) / 16ULL;
    uint64_t mb_h = ((uint64_t)h + 15ULL) / 16ULL;
    return mb_w * mb_h;
  }
  return (uint64_t)w * (uint64_t)h;
}

/* Compute aspect-preserving even-aligned (out_w, out_h) that fits inside both
 * the frame budget and the target_fps throughput budget for the given level.
 * Returns true if the level was recognized and inputs were valid; on unknown
 * level or invalid fps, falls back to even-aligned (in_w, in_h) and returns false. */
static inline bool zc_capture_fit_dimensions(zc_fit_codec_t codec,
                                             uint32_t level,
                                             uint32_t in_w,
                                             uint32_t in_h,
                                             uint32_t target_fps,
                                             uint32_t *out_w,
                                             uint32_t *out_h) {
  if (!out_w || !out_h) return false;
  if (in_w == 0U || in_h == 0U) {
    *out_w = 0U;
    *out_h = 0U;
    return false;
  }

  uint32_t safe_w = zc_fit_align_even_floor_(in_w);
  uint32_t safe_h = zc_fit_align_even_floor_(in_h);
  const zc_codec_level_limit_t *lim = zc_capture_fit_lookup(codec, level);
  if (!lim || target_fps == 0U) {
    *out_w = safe_w;
    *out_h = safe_h;
    return false;
  }

  uint64_t fps_budget = lim->max_units_per_sec / (uint64_t)target_fps;
  uint64_t budget = (lim->max_units_per_frame < fps_budget)
                        ? lim->max_units_per_frame
                        : fps_budget;
  if (budget == 0ULL) {
    *out_w = 2U;
    *out_h = 2U;
    return false;
  }

  double w = (double)safe_w;
  double h = (double)safe_h;
  double scale = 1.0;

  if (w > (double)lim->max_dim) {
    double s = (double)lim->max_dim / w;
    if (s < scale) scale = s;
  }
  if (h > (double)lim->max_dim) {
    double s = (double)lim->max_dim / h;
    if (s < scale) scale = s;
  }

  uint32_t cand_w = zc_fit_align_even_floor_((uint32_t)floor(w * scale));
  uint32_t cand_h = zc_fit_align_even_floor_((uint32_t)floor(h * scale));

  uint64_t cur_units = zc_fit_units_for_size_(codec, cand_w, cand_h);
  if (cur_units > budget) {
    double area_scale = sqrt((double)budget / (double)cur_units);
    scale *= area_scale;
    cand_w = zc_fit_align_even_floor_((uint32_t)floor(w * scale));
    cand_h = zc_fit_align_even_floor_((uint32_t)floor(h * scale));
  }

  if (cand_w > lim->max_dim) cand_w = zc_fit_align_even_floor_(lim->max_dim);
  if (cand_h > lim->max_dim) cand_h = zc_fit_align_even_floor_(lim->max_dim);

  /* Rounding guard: ensure final even-aligned dimensions never exceed budget. */
  while (zc_fit_units_for_size_(codec, cand_w, cand_h) > budget &&
         (cand_w > 2U || cand_h > 2U)) {
    if (cand_w >= cand_h && cand_w > 2U) {
      cand_w -= 2U;
    } else if (cand_h > 2U) {
      cand_h -= 2U;
    } else {
      break;
    }
  }

  *out_w = cand_w;
  *out_h = cand_h;
  return true;
}

#ifdef __cplusplus
}
#endif

#endif /* ZC_CAPTURE_FIT_H */
