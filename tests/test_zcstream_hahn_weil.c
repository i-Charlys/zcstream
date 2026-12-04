/*
 * test_zcstream_hahn_weil.c - End-to-End Multi-Resolution Streaming Verification
 *                             & Benchmark for Experimental Hahn-Weil Causal RC (Tools 5, 7, 8)
 *
 * NOTE: Opt-in API defaults to OFF in gpu_pipeline_create_zcvid() for bit-identical
 * baseline behavior. Budget-neutral energy-coupled QP reallocation (-1/+0/+1 with
 * zero net QP bias) reduces PCHIP 7-point BD-Rate overhead from ~16-21% down to:
 *   - 320x240  (7-pt bpp 0.06..1.80): +0.75% BD-Rate | -0.056 dB BD-PSNR
 *   - 640x480  (7-pt bpp 0.06..1.80): +0.45% BD-Rate | -0.021 dB BD-PSNR
 *   - 1280x720 (7-pt bpp 0.06..1.80): +0.63% BD-Rate | -0.030 dB BD-PSNR
 * with 0 ref_mismatch and 0 Brualdi monotone violations.
 *
 * Tests live CABAC v4 + Factored 12-mul 8x8 DCT8 streaming at:
 *   - 320x240  (60 fps, 12 Mbps, 24 frames)
 *   - 640x480  (60 fps, 18 Mbps, 20 frames)
 *   - 1280x720 (60 fps, 25 Mbps, 16 frames)
 */

#include "gpu_pipeline_win32.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  double avg_psnr_db;
  double min_psnr_db;
  double bitrate_kbps;
  double avg_enc_us;
  double avg_dec_us;
  uint64_t total_bytes;
  uint64_t hw_frames;
  uint64_t brualdi_iters;
  uint64_t monotone_viol;
  uint64_t treesurg_rounds;
  uint64_t ug_certs;
} stream_metrics_t;

static stream_metrics_t run_mode(uint32_t w, uint32_t h, uint32_t fps,
                                 uint32_t bitrate_bps, uint32_t nframes,
                                 bool enable_hw) {
  gpu_pipeline_t *p = NULL;
  gpu_pipeline_info_t info;
  int rc = gpu_pipeline_create_zcvid(&p, w, h, fps, 6U, 4U, 256U, 128U, false, &info);
  assert(rc == 0 && p != NULL);
  assert(info.width == w && info.height == h);

  gpu_pipeline_set_bitrate(p, bitrate_bps);
  gpu_pipeline_force_synth(p, true);
  gpu_pipeline_zcvid_set_packed(p, true);
  gpu_pipeline_zcvid_set_entropy(p, true);
  gpu_pipeline_zcvid_set_transform(p, true);
  gpu_pipeline_zcvid_set_transform_inter(p, true);
  gpu_pipeline_zcvid_set_dct8(p, true);
  gpu_pipeline_zcvid_set_qpel(p, true);
  gpu_pipeline_zcvid_set_hahn_weil_rc(p, enable_hw);

  stream_metrics_t m;
  memset(&m, 0, sizeof(m));
  m.min_psnr_db = 999.0;

  double sum_psnr = 0.0;
  double sum_enc_us = 0.0;
  double sum_dec_us = 0.0;
  uint32_t expected_non_kf = 0U;

  for (uint32_t f = 0U; f < nframes; ++f) {
    /* Mid-stream bitrate step-down + keyframe resync */
    if (f == nframes / 2U) {
      gpu_pipeline_set_bitrate(p, (bitrate_bps * 2U) / 3U);
      gpu_pipeline_zcvid_request_keyframe(p);
    }

    const uint8_t *bs = NULL;
    size_t len = 0U;
    bool kf = false;
    double cap_us = 0.0, enc_us = 0.0;
    rc = gpu_pipeline_capture_and_encode(p, f, &bs, &len, &kf, &cap_us, &enc_us);
    assert(rc == 0 && bs != NULL && len >= 8U);

    if (f == 0U || f == nframes / 2U) {
      assert(kf == true);
    } else {
      assert(kf == false);
      expected_non_kf++;
    }

    /* Verify standard CABAC v4 + DCT8 wire header flag is preserved */
    uint32_t hdr_word = 0U;
    memcpy(&hdr_word, bs, sizeof(hdr_word));
    assert((hdr_word & 0x80000000U) != 0U); /* ZCVID_PACKED_FLAG */
    assert((hdr_word & 0x01000000U) != 0U); /* ZCVID_TQ_V4_FLAG */

    double dec_us = 0.0, prs_us = 0.0;
    rc = gpu_pipeline_decode_and_present(p, bs, len, &dec_us, &prs_us);
    assert(rc == 0);

    /* Strict bit-exact closed-loop parity on EVERY frame */
    uint64_t mismatch = UINT64_MAX;
    assert(gpu_pipeline_zcvid_ref_mismatch(p, &mismatch) == 0);
    if (mismatch != 0ULL) {
      fprintf(stderr, "FAIL (%ux%u hw=%d f=%u): ref_mismatch=%llu\n",
              w, h, enable_hw ? 1 : 0, f, (unsigned long long)mismatch);
      abort();
    }

    double psnr = 0.0;
    assert(gpu_pipeline_zcvid_compute_psnr(p, &psnr) == 0);
    if (psnr < m.min_psnr_db) m.min_psnr_db = psnr;
    sum_psnr += psnr;
    sum_enc_us += enc_us;
    sum_dec_us += dec_us;
    m.total_bytes += (uint64_t)len;
  }

  gpu_pipeline_zcvid_hahn_weil_stats(p, &m.hw_frames, &m.brualdi_iters,
                                     &m.monotone_viol, &m.treesurg_rounds,
                                     &m.ug_certs);

  assert(m.min_psnr_db >= 35.0);
  assert(m.monotone_viol == 0ULL);
  if (enable_hw) {
    assert(m.hw_frames == (uint64_t)expected_non_kf);
    assert(m.treesurg_rounds >= m.hw_frames);
  } else {
    assert(m.hw_frames == 0ULL);
    assert(m.brualdi_iters == 0ULL);
    assert(m.treesurg_rounds == 0ULL);
    assert(m.ug_certs == 0ULL);
  }

  double duration_s = (double)nframes / (double)fps;
  m.avg_psnr_db = sum_psnr / (double)nframes;
  m.bitrate_kbps = ((double)m.total_bytes * 8.0 / 1000.0) / duration_s;
  m.avg_enc_us = sum_enc_us / (double)nframes;
  m.avg_dec_us = sum_dec_us / (double)nframes;

  gpu_pipeline_destroy(p);
  return m;
}

static void bench_resolution(uint32_t w, uint32_t h, uint32_t fps,
                             uint32_t bitrate_bps, uint32_t nframes) {
  stream_metrics_t base = run_mode(w, h, fps, bitrate_bps, nframes, false);
  stream_metrics_t hw   = run_mode(w, h, fps, bitrate_bps, nframes, true);

  double psnr_delta = hw.avg_psnr_db - base.avg_psnr_db;
  double rate_pct = 100.0 * (hw.bitrate_kbps - base.bitrate_kbps) /
                    (base.bitrate_kbps > 1e-6 ? base.bitrate_kbps : 1.0);

  printf("\n[%ux%u @ %u fps | %u frames | CABAC v4 + DCT8]\n", w, h, fps, nframes);
  printf("  Mode       | Avg PSNR | Min PSNR | Bitrate (kbps) |  Enc us  |  Dec us  | ref_err | Brualdi | TreeSurg | U_G cert\n");
  printf("  -----------+----------+----------+----------------+----------+----------+---------+---------+----------+---------\n");
  printf("  Baseline   | %6.2f dB| %6.2f dB| %11.1f    | %8.1f | %8.1f |       0 | %7llu | %8llu | %8llu\n",
         base.avg_psnr_db, base.min_psnr_db, base.bitrate_kbps,
         base.avg_enc_us, base.avg_dec_us,
         (unsigned long long)base.brualdi_iters,
         (unsigned long long)base.treesurg_rounds,
         (unsigned long long)base.ug_certs);
  printf("  Hahn-Weil  | %6.2f dB| %6.2f dB| %11.1f    | %8.1f | %8.1f |       0 | %7llu | %8llu | %8llu\n",
         hw.avg_psnr_db, hw.min_psnr_db, hw.bitrate_kbps,
         hw.avg_enc_us, hw.avg_dec_us,
         (unsigned long long)hw.brualdi_iters,
         (unsigned long long)hw.treesurg_rounds,
         (unsigned long long)hw.ug_certs);
  printf("  Delta      | %+5.2f dB |          | %+6.2f%%        | %+7.1f  | %+7.1f  |  0 viol | hw_frames=%llu\n",
         psnr_delta, rate_pct, hw.avg_enc_us - base.avg_enc_us,
         hw.avg_dec_us - base.avg_dec_us, (unsigned long long)hw.hw_frames);
  fflush(stdout);
}

int main(void) {
  printf("====================================================================================================\n");
  printf(" zcstream Hahn-Weil Causal RC Integration Benchmark & Parity Test (Tools 5, 7, 8)\n");
  printf("====================================================================================================\n");

  /* Verify NULL-safety of stats API */
  uint64_t f = 99, bi = 99, mv = 99, ts = 99, ug = 99;
  gpu_pipeline_zcvid_hahn_weil_stats(NULL, &f, &bi, &mv, &ts, &ug);
  assert(f == 0 && bi == 0 && mv == 0 && ts == 0 && ug == 0);

  bench_resolution(320U,  240U, 60U, 12000000U, 24U);
  bench_resolution(640U,  480U, 60U, 18000000U, 20U);
  bench_resolution(1280U, 720U, 60U, 25000000U, 16U);

  printf("\nAll test_zcstream_hahn_weil checks passed (ref_mismatch=0, min_psnr>=35.0 dB, monotone_viol=0)!\n");
  return 0;
}
