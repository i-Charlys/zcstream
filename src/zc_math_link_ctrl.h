/*
 * zc_math_link_ctrl.h - Joint Link-Budget & Adaptive FEC Equilibrium Controller
 *                       using zcmath Tool 5 (Brualdi-Lyapunov) & Tool 8 (U_G).
 *
 * Strictly portable header-only C11 (zero malloc, zero mutable globals).
 * Models coupled choice of:
 *   - Group 0 (0..4): FEC parity shards k in {0, 1, 2, 3, 4} (k <= fec_max)
 *   - Group 1 (5..8): Video bitrate scale in {1.00, 0.90, 0.78, 0.64}
 *   - Group 2 (9..11): Retransmit headroom reserve in {1.00, 0.96, 0.91}
 * on a symmetric PSD nonnegative coupling matrix M (0 <= M < I).
 * Uses Tool 8 (R_2 stability chamber on U_G) to hold equilibrium inside small
 * metric fluctuations and eliminate bitrate/FEC oscillation ("flapping").
 */

#ifndef ZC_MATH_LINK_CTRL_H
#define ZC_MATH_LINK_CTRL_H

#include "zc_hahn_weil_rc.h"
#include "zcvid_kv_cert.h"
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZC_MLC_N 12U
#define ZC_MLC_GROUPS 3U

typedef struct {
  uint32_t base_link_bps;
  uint8_t fec_max;
  bool enabled;

  uint8_t cur_fec_shards;
  uint32_t cur_video_bps;

  double loss_ewma;
  double rtt_base_ms;
  double rtt_ewma_ms;
  double rtt_grad_ms;
  double wire_ratio;

  uint64_t last_loss_us;
  uint64_t last_update_us;
  uint64_t last_packets_sent;
  uint64_t win_lost_frags;
  bool pending_nack;

  double prev_b[ZC_MLC_N];
  bool has_prev_eq;
  double prev_r2_margin;

  /* Verified runtime telemetry */
  uint64_t eq_solves;
  uint64_t ug_cert_hits;
  uint64_t ug_cert_total;
  uint64_t lyap_violations;
  uint64_t brualdi_iters;
} zc_math_link_ctrl_t;

static inline double zc_mlc_clamp(double v, double lo, double hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static inline void zc_math_link_ctrl_init(zc_math_link_ctrl_t *c,
                                          uint32_t base_link_bps,
                                          uint8_t fec_max,
                                          bool enabled,
                                          uint64_t now_us) {
  if (!c) return;
  memset(c, 0, sizeof(*c));
  c->base_link_bps = (base_link_bps > 0U) ? base_link_bps : 25000000U;
  c->fec_max = (fec_max > 4U) ? 4U : fec_max;
  c->enabled = enabled;
  c->cur_fec_shards = 0U;
  c->cur_video_bps = c->base_link_bps;
  c->wire_ratio = 1.0;
  c->last_update_us = now_us;
}

static inline void zc_math_link_ctrl_on_rtt(zc_math_link_ctrl_t *c, double rtt_ms) {
  if (!c || rtt_ms <= 0.0 || rtt_ms > 5000.0) return;
  if (c->rtt_ewma_ms <= 0.0) {
    c->rtt_base_ms = rtt_ms;
    c->rtt_ewma_ms = rtt_ms;
    c->rtt_grad_ms = 0.0;
  } else {
    if (rtt_ms < c->rtt_base_ms) {
      c->rtt_base_ms = 0.9 * c->rtt_base_ms + 0.1 * rtt_ms;
    } else {
      c->rtt_base_ms = 0.998 * c->rtt_base_ms + 0.002 * rtt_ms;
    }
    double prev = c->rtt_ewma_ms;
    c->rtt_ewma_ms = 0.80 * prev + 0.20 * rtt_ms;
    double excess = c->rtt_ewma_ms - c->rtt_base_ms;
    c->rtt_grad_ms = 0.70 * c->rtt_grad_ms + 0.30 * (excess > 0.0 ? excess : 0.0);
  }
}

static inline void zc_math_link_ctrl_on_nack(zc_math_link_ctrl_t *c,
                                           uint32_t lost_frags,
                                           uint64_t now_us) {
  if (!c) return;
  uint32_t lf = (lost_frags > 0U) ? lost_frags : 1U;
  c->win_lost_frags += (uint64_t)lf;
  c->last_loss_us = now_us;
  c->pending_nack = true;
}

static inline void zc_mlc_build_coupling(double M[ZC_MLC_N * ZC_MLC_N],
                                         uint64_t adj_grp[ZC_MLC_N],
                                         const uint8_t group_id[ZC_MLC_N]) {
  memset(M, 0, ZC_MLC_N * ZC_MLC_N * sizeof(double));
  memset(adj_grp, 0, ZC_MLC_N * sizeof(uint64_t));

  /* Positive rank-1 block intra-group competition (symmetric PSD) */
  for (size_t i = 0U; i < ZC_MLC_N; ++i) {
    for (size_t j = 0U; j < ZC_MLC_N; ++j) {
      if (group_id[i] == group_id[j]) {
        M[i * ZC_MLC_N + j] += 0.04;
        if (i != j) adj_grp[i] |= (1ULL << j);
      }
    }
  }

  /* Cross-group synergy dyadics w*(e_i+e_j)(e_i+e_j)^T -> symmetric PSD, ||M||_2 < 0.35 */
  static const uint8_t syn_pairs[][2] = {
    {1U, 6U}, {2U, 7U}, {3U, 7U}, {4U, 8U},
    {2U, 10U}, {3U, 11U}, {4U, 11U},
    {7U, 10U}, {8U, 11U}
  };
  const double w = 0.008;
  for (size_t p = 0U; p < sizeof(syn_pairs) / sizeof(syn_pairs[0]); ++p) {
    size_t u = syn_pairs[p][0];
    size_t v = syn_pairs[p][1];
    M[u * ZC_MLC_N + u] += w;
    M[v * ZC_MLC_N + v] += w;
    M[u * ZC_MLC_N + v] += w;
    M[v * ZC_MLC_N + u] += w;
  }
}

static inline uint32_t zc_math_link_ctrl_step(zc_math_link_ctrl_t *c,
                                              uint64_t now_us,
                                              uint64_t packets_sent,
                                              uint64_t wire_bytes_delta,
                                              uint64_t video_bytes_delta,
                                              uint8_t *out_fec_shards) {
  if (!c) {
    if (out_fec_shards) *out_fec_shards = 0U;
    return 0U;
  }
  if (wire_bytes_delta >= 4096ULL && video_bytes_delta > 0ULL) {
    double r = (double)video_bytes_delta / (double)wire_bytes_delta;
    r = zc_mlc_clamp(r, 0.25, 1.0);
    c->wire_ratio = 0.85 * c->wire_ratio + 0.15 * r;
  }
  if (!c->enabled) {
    if (out_fec_shards) *out_fec_shards = c->cur_fec_shards;
    return c->cur_video_bps;
  }

  bool due_timer = (now_us >= c->last_update_us + 100000ULL);
  if (!c->pending_nack && !due_timer) {
    if (out_fec_shards) *out_fec_shards = c->cur_fec_shards;
    return c->cur_video_bps;
  }

  uint64_t dp = (packets_sent >= c->last_packets_sent)
                    ? (packets_sent - c->last_packets_sent)
                    : 0ULL;
  c->last_packets_sent = packets_sent;
  c->last_update_us = now_us;

  if (c->win_lost_frags > 0ULL) {
    double denom = (double)(dp + c->win_lost_frags + 16ULL);
    double raw_loss = zc_mlc_clamp((double)c->win_lost_frags / denom, 0.0, 0.25);
    if (raw_loss > c->loss_ewma) {
      c->loss_ewma = 0.50 * c->loss_ewma + 0.50 * raw_loss;
    } else {
      c->loss_ewma = 0.80 * c->loss_ewma + 0.20 * raw_loss;
    }
    if (c->loss_ewma < 0.006) c->loss_ewma = 0.006;
    c->win_lost_frags = 0ULL;
  } else if (c->last_loss_us != 0ULL && now_us > c->last_loss_us + 1500000ULL) {
    c->loss_ewma *= 0.45;
  } else {
    c->loss_ewma *= 0.88;
  }
  if (c->loss_ewma < 1e-4) c->loss_ewma = 0.0;
  c->pending_nack = false;

  static const uint8_t group_id[ZC_MLC_N] = {
    0U, 0U, 0U, 0U, 0U,
    1U, 1U, 1U, 1U,
    2U, 2U, 2U
  };
  static const uint8_t group_cap[ZC_MLC_GROUPS] = {1U, 1U, 1U};
  static const double fec_thresh[5] = {0.0, 0.003, 0.015, 0.032, 0.055};
  static const double scale_vals[4] = {1.00, 0.90, 0.78, 0.64};
  static const double h_vals[3] = {0.0, 0.5, 1.0};
  static const double resv_factor[3] = {1.00, 0.96, 0.91};

  double b[ZC_MLC_N];
  b[0] = 2.20;
  for (uint8_t k = 1U; k < 5U; ++k) {
    if (k <= c->fec_max) {
      b[k] = b[k - 1U] + 35.0 * (c->loss_ewma - fec_thresh[k]);
    } else {
      b[k] = -5.0;
    }
  }

  double cong = zc_mlc_clamp(c->loss_ewma * 10.0 + fmax(0.0, c->rtt_grad_ms) / 25.0,
                             0.0, 1.0);
  double s_opt = 1.0 - 0.36 * cong;
  for (size_t j = 0U; j < 4U; ++j) {
    b[5U + j] = 2.20 - 3.6 * fabs(scale_vals[j] - s_opt) - 0.01 * (double)j;
  }

  double h_opt = zc_mlc_clamp(c->loss_ewma * 18.0 + fmax(0.0, c->rtt_grad_ms) / 30.0,
                              0.0, 1.0);
  for (size_t r = 0U; r < 3U; ++r) {
    b[9U + r] = 2.20 - 2.6 * fabs(h_vals[r] - h_opt) - 0.01 * (double)r;
  }

  /* Theorem XI.3 / Tool 8 R_2 stability-chamber check: skip re-solve if within
   * certified perturbation radius around prev_b to avoid threshold flapping. */
  if (c->has_prev_eq && c->prev_r2_margin > 1e-6) {
    double diff_sq = 0.0;
    for (size_t i = 0U; i < ZC_MLC_N; ++i) {
      double d = b[i] - c->prev_b[i];
      diff_sq += d * d;
    }
    if (sqrt(diff_sq) < 0.85 * c->prev_r2_margin) {
      c->ug_cert_hits++;
      if (out_fec_shards) *out_fec_shards = c->cur_fec_shards;
      return c->cur_video_bps;
    }
  }

  double M[ZC_MLC_N * ZC_MLC_N];
  uint64_t adj_grp[ZC_MLC_N];
  zc_mlc_build_coupling(M, adj_grp, group_id);

  zcvid_sxii_ug_cert_t ucert =
      zcvid_sxii_project_ug_and_certify(M, b, adj_grp, ZC_MLC_N, NULL, NULL);
  if (ucert.fixed_point_certified) {
    c->ug_cert_total++;
  }

  double x_alloc[ZC_MLC_N];
  memset(x_alloc, 0, sizeof(x_alloc));
  zcvid_sx_brualdi_res_t bres = zcvid_sx_brualdi_budget_solve(
      M, b, group_id, group_cap, ZC_MLC_GROUPS, ZC_MLC_N, 16U, x_alloc);

  c->eq_solves++;
  c->brualdi_iters += (uint64_t)bres.iterations;
  c->lyap_violations += (uint64_t)bres.monotone_violations;

  uint8_t best_fec = 0U;
  for (uint8_t k = 0U; k <= c->fec_max; ++k) {
    if ((bres.basis_mask >> k) & 1ULL) {
      best_fec = k;
      break;
    }
  }
  size_t best_scale_idx = 0U;
  for (size_t j = 0U; j < 4U; ++j) {
    if ((bres.basis_mask >> (5U + j)) & 1ULL) {
      best_scale_idx = j;
      break;
    }
  }
  size_t best_resv_idx = 0U;
  for (size_t r = 0U; r < 3U; ++r) {
    if ((bres.basis_mask >> (9U + r)) & 1ULL) {
      best_resv_idx = r;
      break;
    }
  }

  c->cur_fec_shards = best_fec;
  double vbps = (double)c->base_link_bps * c->wire_ratio *
                scale_vals[best_scale_idx] * resv_factor[best_resv_idx];
  double min_bps = (double)(c->base_link_bps / 4U);
  if (vbps < min_bps) vbps = min_bps;
  if (vbps > (double)c->base_link_bps) vbps = (double)c->base_link_bps;
  c->cur_video_bps = (uint32_t)(vbps + 0.5);

  memcpy(c->prev_b, b, sizeof(b));
  c->has_prev_eq = true;
  if (ucert.fixed_point_certified && ucert.rho_upper < 1.0 - 1e-6) {
    double gap = ucert.r_l2_ug - ucert.pert_bound_l2;
    c->prev_r2_margin = (gap > 0.0) ? ((1.0 - ucert.rho_upper) * gap) : 0.0;
  } else {
    c->prev_r2_margin = 0.0;
  }

  if (out_fec_shards) *out_fec_shards = c->cur_fec_shards;
  return c->cur_video_bps;
}

static inline bool zc_math_link_ctrl_should_tail_probe(
    const zc_math_link_ctrl_t *c,
    uint64_t now_us) {
  if (!c || !c->enabled || c->fec_max == 0U) return false;
  bool recent_loss = (c->loss_ewma > 0.0015) ||
                     (c->last_loss_us != 0ULL && now_us >= c->last_loss_us &&
                      now_us - c->last_loss_us < 4000000ULL);
  return recent_loss && (c->rtt_grad_ms < 8.0);
}

static inline zc_kv_coupled_cert_t zc_math_link_ctrl_certify_csr(
    const double *M,
    const double *b_base,
    const double *delta_b,
    double delta_b_l2_ub,
    const uint32_t *adj_off,
    const uint32_t *adj_nbr,
    size_t n,
    uint8_t *out_s_star,
    double *out_x_u) {
#if defined(__AVX2__)
  const bool use_avx2 = true;
#else
  const bool use_avx2 = false;
#endif
  return zc_kv_certify_coupled_ug(
      M, b_base, delta_b, delta_b_l2_ub, adj_off, adj_nbr, n,
      use_avx2, out_s_star, out_x_u);
}

#ifdef __cplusplus
}
#endif

#endif /* ZC_MATH_LINK_CTRL_H */
