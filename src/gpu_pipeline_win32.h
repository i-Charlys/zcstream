#ifndef GPU_PIPELINE_WIN32_H
#define GPU_PIPELINE_WIN32_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "zc_periph.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gpu_pipeline_s gpu_pipeline_t;

typedef struct {
  double capture_us;
  double encode_us;
  double net_tx_us;
  double net_rx_us;
  double decode_us;
  double present_us;
  double total_us;
  size_t encoded_bytes;
  bool keyframe;
  bool fec_used;
} frame_timing_t;

typedef struct {
  char adapter_name[128];
  char encoder_name[128];
  char decoder_name[128];
  bool using_desktop_dup;
  bool tearing_supported;
  uint32_t width;
  uint32_t height;
} gpu_pipeline_info_t;

int gpu_pipeline_create(gpu_pipeline_t **out_pipe, uint32_t width,
                        uint32_t height, uint32_t fps, uint32_t bitrate_bps,
                        bool show_window, gpu_pipeline_info_t *out_info);

/**
 * Creates a GPU pipeline backed by zcvid HLSL compute shaders (cs_5_0)
 * for zero-copy VRAM zcvid encoding/decoding.
 */
int gpu_pipeline_create_zcvid(gpu_pipeline_t **out_pipe, uint32_t width,
                                uint32_t height, uint32_t fps,
                                uint32_t threshold, uint32_t delta_step,
                                uint32_t gamma_q8, uint32_t neutral_y,
                                bool show_window, gpu_pipeline_info_t *out_info);

/**
 * Creates a GPU pipeline backed by Pyrowave (Vulkan Wavelet GPU codec) with
 * D3D11 shared texture + fence interop on encode and BT.709 GPU presentation
 * on decode.
 */
int gpu_pipeline_create_pyrowave(gpu_pipeline_t **out_pipe, uint32_t width,
                                 uint32_t height, uint32_t fps,
                                 uint32_t bitrate_bps, bool show_window,
                                 gpu_pipeline_info_t *out_info);

/** Optional PSNR (luma Y) check between captured VRAM texture and decoded VRAM texture. */
int gpu_pipeline_zcvid_compute_psnr(gpu_pipeline_t *pipe, double *out_psnr_db);

/**
 * Counts pixels whose encoder reference word (Y/Cb/Cr/step) differs from the
 * decoder reconstruction of the last decoded frame. Always 0 on a lossless
 * link; anything else means the two HLSL closed loops have diverged.
 */
int gpu_pipeline_zcvid_ref_mismatch(gpu_pipeline_t *pipe, uint64_t *out_mismatch_px);

void gpu_pipeline_set_bitrate(gpu_pipeline_t *pipe, uint32_t bitrate_bps);

void gpu_pipeline_force_synth(gpu_pipeline_t *pipe, bool enable);

void gpu_pipeline_zcvid_request_keyframe(gpu_pipeline_t *pipe);

/**
 * Makes the zcvid encoder emit its compact bitstream: records sorted and
 * gap-coded, vectors run-length coded. Lossless, roughly half the bytes, and
 * the rate control spends the saving on more records. The decoder recognises
 * either format on its own. Off by default: the raw layout
 * [u32 record_words][u32 mv_bytes][mvs][records] is what the benches slice.
 */
void gpu_pipeline_zcvid_set_packed(gpu_pipeline_t *pipe, bool enable);

/**
 * With the compact bitstream on, also range-codes the records (adaptive
 * contexts, see zcvid_ec_pack_records): still lossless, and a record then
 * costs what its trits are worth, so the same bitrate carries about twice as
 * many. The coder takes a bounded share of the frame period: records it has
 * no time for follow in the plain compact layout, in the same frame.
 */
void gpu_pipeline_zcvid_set_entropy(gpu_pipeline_t *pipe, bool enable);

/**
 * Codes intra (rolling refresh, disocclusion) with a 4x4 integer transform
 * instead of raw samples. Needs a decoder built with CSITrans: streams that
 * use it are marked in the frame header (packed layouts gain a 9th class).
 */
void gpu_pipeline_zcvid_set_transform(gpu_pipeline_t *pipe, bool enable);

/**
 * With the transform on, also transform-codes blocks whose motion-compensated
 * residual is large (zoom, rotation, motion inside a tile) instead of leaving
 * them to converge over several frames of zcvid deltas.
 */
void gpu_pipeline_zcvid_set_transform_inter(gpu_pipeline_t *pipe, bool enable);

/**
 * Enables the exact 12-mul factored HEVC 8x8 DCT8 superblock transform
 * (pred = 4 intra / 5 inter, CABAC v4 CSBF/ESR) instead of legacy 8x8
 * bilinear-upsampled 4x4 (pred = 2 / 3). Negotiated via ZCEC caps bit 3.
 */
void gpu_pipeline_zcvid_set_dct8(gpu_pipeline_t *pipe, bool enable);

/**
 * Tile vectors in quarter pels (bilinear motion compensation, integer and
 * bit-exact on both sides). Marked in the stream by a byte after the
 * vectors; a decoder built before it would apply them as whole pels.
 */
void gpu_pipeline_zcvid_set_qpel(gpu_pipeline_t *pipe, bool enable);

/**
 * Enables 16x16 sub-tile merge motion vectors (Hahn-Weil Rupture 1 +
 * Axiome A1 RDO split gate) on top of the 32x32 smooth MV field.
 * Negotiated via ZCEC caps bit 4.
 */
void gpu_pipeline_zcvid_set_mv16(gpu_pipeline_t *pipe, bool enable);

/**
 * Enables ZCRB 2-pass Red-Black 4-direction edge-weighted harmonic intra
 * (pred = 6, Wavefront-free GPU intra). Off by default unless enabled/negotiated.
 */
void gpu_pipeline_zcvid_set_zcrb(gpu_pipeline_t *pipe, bool enable);

/**
 * Ordered (Bayer 4x4) dither instead of rounding when the rolling refresh
 * falls back to 6-bit samples: no banding on gradients, at the price of fine
 * noise (about 2.6 dB of PSNR on the bench pattern). Encoder only, off by
 * default.
 */
void gpu_pipeline_zcvid_set_dither(gpu_pipeline_t *pipe, bool enable);

/** Capture hint counters since creation: desktop frames that carried move /
 *  dirty rectangles, move rectangles, tiles hinted as moved, tiles hinted as
 *  unchanged. */
void gpu_pipeline_zcvid_hint_stats(gpu_pipeline_t *pipe, uint64_t *frames, uint64_t *move_rects,
                                     uint64_t *moved_tiles, uint64_t *static_tiles);

/**
 * Enables experimental Hahn-Weil causal rate/importance allocation (coupled
 * Brualdi-Lyapunov tile-band budget solver + U_G spectral projection +
 * TreeSurg Z_2 CTU pass) on non-keyframes while preserving 100% wire
 * compatibility and bit-exact closed-loop parity. Defaults to OFF (opt-in;
 * may raise BD-Rate by ~16-21% on synthetic/homogeneous scenes).
 */
void gpu_pipeline_zcvid_set_hahn_weil_rc(gpu_pipeline_t *p, bool enable);

/**
 * Retrieves cumulative Hahn-Weil rate-control telemetry since pipeline creation:
 * processed non-keyframes, Brualdi-Lyapunov iterations, monotone Lyapunov
 * violations (must be 0 on PSD matroids), TreeSurg parallel contraction rounds,
 * and Tool 8 U_G inversion-free fixed-point certificates.
 */
void gpu_pipeline_zcvid_hahn_weil_stats(const gpu_pipeline_t *p,
                                        uint64_t *out_frames,
                                        uint64_t *out_brualdi_iters,
                                        uint64_t *out_monotone_viol,
                                        uint64_t *out_treesurg_rounds,
                                        uint64_t *out_ug_certs);

/**
 * Record words per frame this pipeline can range-decode within its share of
 * the frame period, from what decoding has cost it so far. A receiver sends
 * it to the sender, which passes it to gpu_pipeline_zcvid_set_entropy_limit
 * so that it never range-codes more than the receiver can follow (0 = no
 * limit). Records past the limit still travel, in the plain compact layout.
 */
uint32_t gpu_pipeline_zcvid_entropy_budget(gpu_pipeline_t *pipe);
void gpu_pipeline_zcvid_set_entropy_limit(gpu_pipeline_t *pipe, uint32_t record_words);

void gpu_pipeline_destroy(gpu_pipeline_t *pipe);

/** Captures (or GPU-renders) one frame in VRAM and encodes it to H.264. */
int gpu_pipeline_capture_and_encode(gpu_pipeline_t *pipe, uint32_t frame_idx,
                                    const uint8_t **out_bitstream,
                                    size_t *out_len, bool *out_keyframe,
                                    double *out_cap_us, double *out_enc_us);

/** Decodes H.264 bitstream in VRAM (D3D11VA) and presents via FLIP_DISCARD. */
int gpu_pipeline_decode_and_present(gpu_pipeline_t *pipe,
                                    const uint8_t *bitstream, size_t len,
                                    double *out_dec_us,
                                    double *out_present_us);

/** Pumps Win32 window messages; returns false if user closed the window. */
bool gpu_pipeline_pump_events(gpu_pipeline_t *pipe);

typedef void (*gpu_input_cb_t)(const zc_input_event_t *ev, void *userdata);
void gpu_pipeline_set_display_index(uint32_t display_idx);
void gpu_pipeline_set_wayland_capture(bool enable);
void gpu_pipeline_set_input_callback(gpu_pipeline_t *pipe, gpu_input_cb_t cb, void *userdata);
uint32_t gpu_pipeline_get_mod_mask(const gpu_pipeline_t *pipe);
void gpu_pipeline_flush_release_all(gpu_pipeline_t *pipe);
void gpu_pipeline_set_mouse_relative(gpu_pipeline_t *pipe, bool relative);
bool gpu_pipeline_get_mouse_relative(gpu_pipeline_t *pipe);
void gpu_pipeline_set_fullscreen(gpu_pipeline_t *pipe, bool fullscreen);

typedef enum {
  ZC_HOTKEY_TOGGLE_HUD = 1,
  ZC_HOTKEY_REQUEST_RESYNC = 2,
  ZC_HOTKEY_TOGGLE_MUTE = 3,
  ZC_HOTKEY_SWITCH_DISPLAY = 4,
  ZC_HOTKEY_TOGGLE_IMMERSIVE = 5
} gpu_hotkey_action_t;

typedef enum {
  ZC_SCALE_FIT = 0,
  ZC_SCALE_STRETCH = 1,
  ZC_SCALE_FILL = 2,
  ZC_SCALE_INTEGER = 3
} zc_scale_mode_t;

typedef enum {
  ZC_VSYNC_OFF = 0,
  ZC_VSYNC_ON = 1,
  ZC_VSYNC_ADAPTIVE = 2
} zc_vsync_mode_t;

typedef struct {
  uint32_t seq;
  int32_t x;
  int32_t y;
  uint16_t width;
  uint16_t height;
  uint8_t visible;
  uint8_t kind;
  uint16_t data_len;
  uint32_t shape_hash;
  uint8_t data[1024];
} zc_cursor_pkt_t;

typedef void (*gpu_file_drop_cb_t)(const char *path, void *userdata);

typedef void (*gpu_hotkey_cb_t)(gpu_hotkey_action_t action, uint32_t arg, void *userdata);

typedef struct {
  double fps;
  double mbps;
  double rtt_ms;
  double dec_us;
  uint64_t fec_recovered;
  uint64_t frames_dropped;
  bool e2e_encrypted;
  bool mouse_locked;
  bool audio_muted;
  uint32_t width;
  uint32_t height;
  char codec_name[16];
} gpu_hud_stats_t;

void gpu_pipeline_set_hotkey_callback(gpu_pipeline_t *pipe, gpu_hotkey_cb_t cb, void *userdata);
void gpu_pipeline_set_hud_visible(gpu_pipeline_t *pipe, bool visible);
bool gpu_pipeline_get_hud_visible(gpu_pipeline_t *pipe);
void gpu_pipeline_set_hud_stats(gpu_pipeline_t *pipe, const gpu_hud_stats_t *stats);
int gpu_pipeline_switch_display(gpu_pipeline_t *pipe, uint32_t display_idx);

/** Optional FILE* for mirroring GPU pipeline error logs to a log file. */
void gpu_pipeline_set_log_file(void *stdio_file);

int gpu_pipeline_create_hevc(gpu_pipeline_t **out_pipe, uint32_t width, uint32_t height,
                             uint32_t fps, uint32_t bitrate_bps, bool show_window,
                             gpu_pipeline_info_t *out_info);
void gpu_pipeline_set_scale_mode(gpu_pipeline_t *pipe, zc_scale_mode_t mode);
void gpu_pipeline_set_vsync_mode(gpu_pipeline_t *pipe, zc_vsync_mode_t mode);
void gpu_pipeline_set_full_range(gpu_pipeline_t *pipe, bool full_range);
void gpu_pipeline_set_input_tuning(gpu_pipeline_t *pipe, float mouse_sens,
                                   bool natural_scroll, bool swap_meta_ctrl,
                                   bool unicode_ime);
void gpu_pipeline_set_immersive(gpu_pipeline_t *pipe, bool enable);
bool gpu_pipeline_get_immersive(const gpu_pipeline_t *pipe);
void gpu_pipeline_set_separate_cursor(gpu_pipeline_t *pipe, bool enable);
bool gpu_pipeline_poll_cursor_update(gpu_pipeline_t *pipe, zc_cursor_pkt_t *out_cur);
void gpu_pipeline_apply_remote_cursor(gpu_pipeline_t *pipe, const zc_cursor_pkt_t *cur);
void gpu_pipeline_set_file_drop_callback(gpu_pipeline_t *pipe, gpu_file_drop_cb_t cb, void *userdata);

uint64_t qpc_now_us(void);

#ifdef __cplusplus
}
#endif

#endif /* GPU_PIPELINE_WIN32_H */
