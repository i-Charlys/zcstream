/*
 * test_hardware_agnostic.c - Hardware-agnostic GPU vendor, Vulkan probe, and
 *                            SIMD/scalar portable Zcvid parity tests.
 */
#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "gpu_pipeline_win32.h"
#include "gpu_vulkan_probe.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_env_var(const char *name, const char *val) {
#ifdef _WIN32
  _putenv_s(name, val ? val : "");
#else
  if (val && val[0] != '\0') {
    setenv(name, val, 1);
  } else {
    unsetenv(name);
  }
#endif
}

static void test_vendor_names(void) {
  assert(strcmp(zc_gpu_vendor_name(0x10DEU), "NVIDIA") == 0);
  assert(strcmp(zc_gpu_vendor_name(0x1002U), "AMD") == 0);
  assert(strcmp(zc_gpu_vendor_name(0x8086U), "Intel") == 0);
  assert(strcmp(zc_gpu_vendor_name(0x5143U), "Qualcomm") == 0);
  assert(strcmp(zc_gpu_vendor_name(0x4D4F4351U), "Qualcomm") == 0);
  assert(strcmp(zc_gpu_vendor_name(0x13B5U), "ARM") == 0);
  assert(strcmp(zc_gpu_vendor_name(0x106BU), "Apple") == 0);
  assert(strcmp(zc_gpu_vendor_name(0x1414U), "Microsoft WARP") == 0);
  assert(strcmp(zc_gpu_vendor_name(0xDEADU), "Unknown") == 0);
  assert(strcmp(zc_gpu_vendor_name(0x0000U), "Unknown") == 0);
  printf("  [OK] zc_gpu_vendor_name() verified across all vendors + Unknown\n");
}

static void test_vulkan_probe(void) {
  zc_vk_device_info_t devs[8];
  memset(devs, 0, sizeof(devs));
  uint32_t count = zc_vk_probe_devices(devs, 8U);
  assert(count <= 8U);
  printf("  [OK] zc_vk_probe_devices() discovered %u Vulkan device(s)\n", count);
  for (uint32_t i = 0U; i < count; ++i) {
    assert(devs[i].vendor_name[0] != '\0');
    assert(devs[i].device_name[0] != '\0');
    printf("       dev[%u]: %s (0x%04X) %s | type=%u compute_queues=%u api=%u.%u.%u\n",
           i, devs[i].vendor_name, (unsigned)devs[i].vendor_id,
           devs[i].device_name, devs[i].device_type,
           devs[i].compute_queue_families,
           (devs[i].api_version >> 22) & 0x7FU,
           (devs[i].api_version >> 12) & 0x3FFU,
           devs[i].api_version & 0xFFFU);
  }
}

static void run_parity_pass(const char *label, const char *disable_simd_val) {
  set_env_var("ZCVID_DISABLE_SIMD", disable_simd_val);

  gpu_pipeline_t *p = NULL;
  gpu_pipeline_info_t info;
  int rc = gpu_pipeline_create_zcvid(&p, 320U, 240U, 60U, 6U, 4U, 256U, 128U, false, &info);
  assert(rc == 0 && p != NULL);
  assert(info.adapter_name[0] != '\0');
  printf("  [INFO] %s adapter_name: %s\n", label, info.adapter_name);

  gpu_pipeline_set_bitrate(p, 15000000U);
  gpu_pipeline_force_synth(p, true);
  gpu_pipeline_zcvid_set_packed(p, true);
  gpu_pipeline_zcvid_set_entropy(p, true);
  gpu_pipeline_zcvid_set_transform(p, true);
  gpu_pipeline_zcvid_set_transform_inter(p, true);
  gpu_pipeline_zcvid_set_dct8(p, true);
  gpu_pipeline_zcvid_set_qpel(p, true);

  double min_psnr = 999.0;
  for (uint32_t f = 0U; f < 8U; ++f) {
    const uint8_t *bs = NULL;
    size_t len = 0U;
    bool kf = false;
    double cap_us = 0.0, enc_us = 0.0, dec_us = 0.0, prs_us = 0.0;
    rc = gpu_pipeline_capture_and_encode(p, f, &bs, &len, &kf, &cap_us, &enc_us);
    assert(rc == 0 && bs != NULL && len >= 8U);

    rc = gpu_pipeline_decode_and_present(p, bs, len, &dec_us, &prs_us);
    assert(rc == 0);

    uint64_t mismatch = UINT64_MAX;
    assert(gpu_pipeline_zcvid_ref_mismatch(p, &mismatch) == 0);
    assert(mismatch == 0ULL);

    double psnr = 0.0;
    assert(gpu_pipeline_zcvid_compute_psnr(p, &psnr) == 0);
    if (psnr < min_psnr) min_psnr = psnr;
  }
  assert(min_psnr >= 35.0);
  printf("  [OK] %s | 8 frames | ref_mismatch=0 | min_psnr=%.2f dB\n", label, min_psnr);
  gpu_pipeline_destroy(p);
}

int main(void) {
  printf("Running test_hardware_agnostic...\n");
  test_vendor_names();
  test_vulkan_probe();
  run_parity_pass("default-simd", "");
  run_parity_pass("ZCVID_DISABLE_SIMD=1", "1");
  set_env_var("ZCVID_DISABLE_SIMD", "");
  printf("All test_hardware_agnostic checks passed!\n");
  return 0;
}
