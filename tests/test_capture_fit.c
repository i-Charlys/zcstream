#include "zc_capture_fit.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static void test_h264_table_entries(void) {
  static const uint32_t k_levels[] = {
      0x1EU, 0x1FU, 0x20U, 0x28U, 0x29U, 0x2AU, 0x32U, 0x33U, 0x34U
  };
  size_t count = 0U;
  const zc_codec_level_limit_t *tbl = zc_capture_fit_h264_table(&count);
  assert(tbl != NULL && count == sizeof(k_levels) / sizeof(k_levels[0]));

  for (size_t i = 0U; i < count; ++i) {
    const zc_codec_level_limit_t *lim = zc_capture_fit_h264_limit(k_levels[i]);
    assert(lim != NULL);
    assert(lim->level == k_levels[i]);
    assert(lim->max_units_per_frame > 0ULL);
    assert(lim->max_units_per_sec >= lim->max_units_per_frame);
    assert(lim->max_dim > 0U);
  }
  assert(zc_capture_fit_h264_limit(0x00U) == NULL);
  assert(zc_capture_fit_h264_limit(0x35U) == NULL);

  uint32_t lvl = 0U;
  assert(zc_capture_fit_parse_h264_profile_level_id("42e01f", &lvl) && lvl == 0x1FU);
  assert(zc_capture_fit_parse_h264_profile_level_id("640034", &lvl) && lvl == 0x34U);
  assert(!zc_capture_fit_parse_h264_profile_level_id("42e01", &lvl));
  assert(!zc_capture_fit_parse_h264_profile_level_id("42e01ff", &lvl));
  assert(!zc_capture_fit_parse_h264_profile_level_id("42e0zz", &lvl));
  assert(!zc_capture_fit_parse_h264_profile_level_id(NULL, &lvl));
}

static void test_hevc_table_entries(void) {
  static const uint32_t k_levels[] = {
      90U, 93U, 120U, 123U, 150U, 153U, 156U, 180U, 183U, 186U
  };
  size_t count = 0U;
  const zc_codec_level_limit_t *tbl = zc_capture_fit_hevc_table(&count);
  assert(tbl != NULL && count == sizeof(k_levels) / sizeof(k_levels[0]));

  for (size_t i = 0U; i < count; ++i) {
    const zc_codec_level_limit_t *lim = zc_capture_fit_hevc_limit(k_levels[i]);
    assert(lim != NULL);
    assert(lim->level == k_levels[i]);
    assert(lim->max_units_per_frame > 0ULL);
    assert(lim->max_units_per_sec >= lim->max_units_per_frame);
    assert(lim->max_dim > 0U);
  }
  assert(zc_capture_fit_hevc_limit(89U) == NULL);
  assert(zc_capture_fit_hevc_limit(189U) == NULL);
}

static void test_fit_clamping_and_odd_alignment(void) {
  uint32_t ow = 0U, oh = 0U;

  /* 1080p60 fits inside H.264 4.2 (max 8704 MBs/frame, 522240 MBs/s). */
  assert(zc_capture_fit_dimensions(ZC_FIT_CODEC_H264, 0x2AU, 1920U, 1080U, 60U, &ow, &oh));
  assert(ow == 1920U && oh == 1080U);

  /* Odd input dimensions round down to even. */
  assert(zc_capture_fit_dimensions(ZC_FIT_CODEC_H264, 0x2AU, 1921U, 1081U, 60U, &ow, &oh));
  assert((ow % 2U) == 0U && (oh % 2U) == 0U);
  assert(ow == 1920U && oh == 1080U);

  /* 4K60 clamped by H.264 4.1 (max_dim 2048, MaxMBPS 245760 -> ~4096 MBs/frame at 60 fps). */
  assert(zc_capture_fit_dimensions(ZC_FIT_CODEC_H264, 0x29U, 3840U, 2160U, 60U, &ow, &oh));
  assert((ow % 2U) == 0U && (oh % 2U) == 0U);
  assert(ow <= 2048U && oh <= 2048U);
  const zc_codec_level_limit_t *l41 = zc_capture_fit_h264_limit(0x29U);
  assert(zc_fit_units_for_size_(ZC_FIT_CODEC_H264, ow, oh) <= l41->max_units_per_sec / 60ULL);
  assert(zc_fit_units_for_size_(ZC_FIT_CODEC_H264, ow, oh) <= l41->max_units_per_frame);

  /* HEVC 5.1 allows 4K60 (3840x2160 @ 60 = 497664000 <= 534773760). */
  assert(zc_capture_fit_dimensions(ZC_FIT_CODEC_HEVC, 153U, 3840U, 2160U, 60U, &ow, &oh));
  assert(ow == 3840U && oh == 2160U);

  /* HEVC 5.1 at 120 fps is throughput-constrained and must downscale cleanly. */
  assert(zc_capture_fit_dimensions(ZC_FIT_CODEC_HEVC, 153U, 3840U, 2160U, 120U, &ow, &oh));
  assert((ow % 2U) == 0U && (oh % 2U) == 0U);
  assert(ow < 3840U && oh < 2160U);
  const zc_codec_level_limit_t *h51 = zc_capture_fit_hevc_limit(153U);
  assert(zc_fit_units_for_size_(ZC_FIT_CODEC_HEVC, ow, oh) <= h51->max_units_per_sec / 120ULL);

  /* Malformed / unknown level falls back safely to even-aligned input and returns false. */
  assert(!zc_capture_fit_dimensions(ZC_FIT_CODEC_H264, 0x99U, 1281U, 721U, 60U, &ow, &oh));
  assert(ow == 1280U && oh == 720U);
  assert(!zc_capture_fit_dimensions(ZC_FIT_CODEC_HEVC, 153U, 0U, 1080U, 60U, &ow, &oh));
  assert(ow == 0U && oh == 0U);
  assert(!zc_capture_fit_dimensions(ZC_FIT_CODEC_HEVC, 153U, 1280U, 720U, 0U, &ow, &oh));
  assert(ow == 1280U && oh == 720U);
}

int main(void) {
  test_h264_table_entries();
  test_hevc_table_entries();
  test_fit_clamping_and_odd_alignment();
  printf("test_capture_fit passed.\n");
  return 0;
}
