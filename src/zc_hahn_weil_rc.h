/*
 * zc_hahn_weil_rc.h - Self-contained strictly portable C11 helpers for
 *                     zcstream experimental Hahn-Weil causal rate-control RC.
 *
 * Contains ONLY the compact C11 algorithms needed by gpu_pipeline_portable.c:
 *   - zcvid_sx_brualdi_budget_solve (Tool 5: coupled partition-matroid equilibrium)
 *   - zcvid_sxii_project_ug_and_certify (Tool 8: U_G Frobenius projection & R_2 cert)
 *   - zcvid_sxii_treesurg_z2_mis (Tool 7: Z_2-affine forest rake-and-compress)
 *
 * Portable C11 only: zero dependency on x86 intrinsics, POSIX-only headers,
 * or external math repos (works standalone under -DZCSTREAM_AUTO_FETCH=ON).
 */

#ifndef ZC_HAHN_WEIL_RC_H
#define ZC_HAHN_WEIL_RC_H

#include "zcvid_spec_tree_flat.h"
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _MSC_VER
#include <intrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

static inline unsigned zc_hw_ctz64(uint64_t x) {
  if (x == 0ULL) return 64U;
#if defined(__GNUC__) || defined(__clang__)
  return (unsigned)__builtin_ctzll(x);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
  unsigned long idx = 0;
  _BitScanForward64(&idx, x);
  return (unsigned)idx;
#else
  static const unsigned debruijn64[64] = {
    0U, 1U, 48U, 2U, 57U, 49U, 28U, 3U,
    61U, 58U, 50U, 42U, 38U, 29U, 17U, 4U,
    62U, 55U, 59U, 36U, 53U, 51U, 43U, 22U,
    45U, 39U, 33U, 30U, 24U, 18U, 12U, 5U,
    63U, 47U, 56U, 27U, 60U, 41U, 37U, 16U,
    54U, 35U, 52U, 21U, 44U, 32U, 23U, 11U,
    46U, 26U, 40U, 15U, 34U, 20U, 31U, 10U,
    25U, 14U, 19U, 9U, 13U, 8U, 7U, 6U
  };
  uint64_t lsb = x & (uint64_t)(-(int64_t)x);
  return debruijn64[(lsb * 0x03F79D71B4CB0A89ULL) >> 58];
#endif
}

static inline bool zc_hw_is_sym_pd(const double *A, size_t n, double tol) {
  if (n == 0u || n > 64u || !A) return false;
  double W[64 * 64];
  for (size_t i = 0u; i < n; ++i) {
    for (size_t j = 0u; j < n; ++j) {
      if (fabs(A[i * n + j] - A[j * n + i]) > tol) return false;
      W[i * n + j] = A[i * n + j];
    }
  }
  for (size_t k = 0u; k < n; ++k) {
    double piv = W[k * n + k];
    if (!(piv > tol)) return false;
    double inv_p = 1.0 / piv;
    for (size_t i = k + 1u; i < n; ++i) {
      double fac = W[i * n + k] * inv_p;
      for (size_t j = k + 1u; j < n; ++j) {
        W[i * n + j] -= fac * W[k * n + j];
      }
    }
  }
  return true;
}

static inline uint64_t zc_hw_greedy_mis_u64(const double *y,
                                            const uint64_t *adj_mask,
                                            size_t n) {
  uint32_t order[64];
  for (size_t i = 0u; i < n; ++i) order[i] = (uint32_t)i;
  for (size_t i = 1u; i < n; ++i) {
    uint32_t key = order[i];
    double ky = y[key];
    size_t j = i;
    while (j > 0u) {
      uint32_t prev = order[j - 1u];
      if (y[prev] > ky || (y[prev] == ky && prev < key)) break;
      order[j] = prev;
      --j;
    }
    order[j] = key;
  }
  uint64_t chosen = 0ULL;
  uint64_t blocked = 0ULL;
  for (size_t i = 0u; i < n; ++i) {
    uint32_t v = order[i];
    uint64_t bit = 1ULL << v;
    if (!(blocked & bit)) {
      chosen |= bit;
      blocked |= adj_mask[v];
    }
  }
  return chosen;
}

typedef struct {
  bool     converged;
  uint32_t iterations;
  uint32_t monotone_violations;
  double   q_init;
  double   q_final;
  uint64_t basis_mask;
} zcvid_sx_brualdi_res_t;

static inline bool zc_hw_solve_lin_sub(const double *M,
                                       const double *b,
                                       size_t n,
                                       uint64_t S_mask,
                                       double *out_x) {
  size_t idx[64];
  size_t m = 0u;
  for (size_t i = 0u; i < n; ++i) {
    out_x[i] = 0.0;
    if (S_mask & (1ULL << i)) idx[m++] = i;
  }
  if (m == 0u) return true;
  double A[64][65];
  for (size_t r = 0u; r < m; ++r) {
    for (size_t c = 0u; c < m; ++c) {
      A[r][c] = ((r == c) ? 1.0 : 0.0) - M[idx[r] * n + idx[c]];
    }
    A[r][m] = b[idx[r]];
  }
  for (size_t col = 0u; col < m; ++col) {
    size_t piv = col;
    double max_v = fabs(A[col][col]);
    for (size_t r = col + 1u; r < m; ++r) {
      double av = fabs(A[r][col]);
      if (av > max_v) { max_v = av; piv = r; }
    }
    if (max_v < 1e-14) return false;
    if (piv != col) {
      for (size_t j = col; j <= m; ++j) {
        double tmp = A[col][j]; A[col][j] = A[piv][j]; A[piv][j] = tmp;
      }
    }
    double inv_p = 1.0 / A[col][col];
    for (size_t j = col; j <= m; ++j) A[col][j] *= inv_p;
    for (size_t r = 0u; r < m; ++r) {
      if (r != col && A[r][col] != 0.0) {
        double fac = A[r][col];
        for (size_t j = col; j <= m; ++j) A[r][j] -= fac * A[col][j];
      }
    }
  }
  for (size_t r = 0u; r < m; ++r) out_x[idx[r]] = A[r][m];
  return true;
}

static inline double zc_hw_quad_Q(const double *M, const double *b, const double *x, size_t n) {
  double q = 0.0;
  for (size_t i = 0u; i < n; ++i) {
    double mx = 0.0;
    for (size_t j = 0u; j < n; ++j) mx += M[i * n + j] * x[j];
    q += 0.5 * x[i] * (x[i] - mx) - b[i] * x[i];
  }
  return q;
}

static inline uint64_t zc_hw_partition_greedy(const double *y,
                                              const uint8_t *group_id,
                                              const uint8_t *group_cap,
                                              size_t num_groups,
                                              size_t n) {
  uint32_t order[64];
  for (size_t i = 0u; i < n; ++i) order[i] = (uint32_t)i;
  for (size_t i = 1u; i < n; ++i) {
    uint32_t key = order[i];
    double ky = y[key];
    size_t j = i;
    while (j > 0u) {
      uint32_t prev = order[j - 1u];
      if (y[prev] > ky || (y[prev] == ky && prev < key)) break;
      order[j] = prev;
      --j;
    }
    order[j] = key;
  }
  uint8_t used[64];
  memset(used, 0, num_groups);
  uint64_t S = 0ULL;
  for (size_t i = 0u; i < n; ++i) {
    uint32_t e = order[i];
    if (y[e] <= 0.0) continue;
    uint8_t g = group_id[e];
    if ((size_t)g >= num_groups) continue;
    if (used[g] < group_cap[g]) {
      used[g]++;
      S |= (1ULL << e);
    }
  }
  return S;
}

static inline zcvid_sx_brualdi_res_t zcvid_sx_brualdi_budget_solve(
    const double *M,
    const double *b,
    const uint8_t *group_id,
    const uint8_t *group_cap,
    size_t num_groups,
    size_t n,
    uint32_t max_iters,
    double *out_x) {
  zcvid_sx_brualdi_res_t res;
  memset(&res, 0, sizeof(res));
  if (n == 0u || n > 64u || num_groups == 0u || num_groups > 64u ||
      !M || !b || !group_id || !group_cap) return res;
  for (size_t i = 0u; i < n; ++i) {
    if ((size_t)group_id[i] >= num_groups) return res;
  }

  uint64_t S = zc_hw_partition_greedy(b, group_id, group_cap, num_groups, n);
  double x[64], y[64];
  zc_hw_solve_lin_sub(M, b, n, S, x);
  double q_prev = zc_hw_quad_Q(M, b, x, n);
  res.q_init = q_prev;

  for (uint32_t it = 0u; it < max_iters; ++it) {
    for (size_t i = 0u; i < n; ++i) {
      double mx = 0.0;
      for (size_t j = 0u; j < n; ++j) mx += M[i * n + j] * x[j];
      y[i] = mx + b[i];
    }
    uint64_t T = zc_hw_partition_greedy(y, group_id, group_cap, num_groups, n);
    if (T == S) {
      res.converged = true;
      res.iterations = it;
      res.q_final = q_prev;
      res.basis_mask = S;
      if (out_x) memcpy(out_x, x, n * sizeof(double));
      return res;
    }
    zc_hw_solve_lin_sub(M, b, n, T, x);
    double q_cur = zc_hw_quad_Q(M, b, x, n);
    if (q_cur > q_prev + 1e-12) res.monotone_violations++;
    q_prev = q_cur;
    S = T;
  }
  res.iterations = max_iters;
  res.q_final = q_prev;
  res.basis_mask = S;
  if (out_x) memcpy(out_x, x, n * sizeof(double));
  return res;
}

typedef struct {
  uint64_t mis_mask;
  double   r_inf;
  double   r_l2;
  double   r_mc_half_delta;
  uint32_t active_blockers;
} zc_hw_radii_t;

static inline zc_hw_radii_t zc_hw_exact_stability_radii(const double *y,
                                                        const uint64_t *adj_mask,
                                                        size_t n) {
  zc_hw_radii_t out;
  memset(&out, 0, sizeof(out));
  if (n == 0u || n > 64u || !y || !adj_mask) return out;

  uint64_t S = zc_hw_greedy_mis_u64(y, adj_mask, n);
  out.mis_mask = S;

  double min_edge = 1e300;
  for (size_t u = 0u; u < n; ++u) {
    uint64_t hi_mask = (u + 1u >= 64u) ? 0ULL : (~((1ULL << (u + 1u)) - 1ULL));
    uint64_t nb = adj_mask[u] & hi_mask;
    while (nb) {
      size_t v = (size_t)zc_hw_ctz64(nb);
      nb &= nb - 1ULL;
      double d = fabs(y[u] - y[v]);
      if (d < min_edge) min_edge = d;
    }
  }
  out.r_mc_half_delta = (min_edge < 1e299) ? (0.5 * min_edge) : 0.0;

  double best_rinf = 1e300;
  double best_r2_sq = 1e300;
  uint32_t best_m = 0u;

  for (size_t v = 0u; v < n; ++v) {
    if ((S >> v) & 1ULL) continue;
    uint64_t bm = adj_mask[v] & S;
    if (!bm) continue;

    double bvals[64];
    size_t k = 0u;
    while (bm) {
      size_t w = (size_t)zc_hw_ctz64(bm);
      bm &= bm - 1ULL;
      bvals[k++] = y[w];
    }
    for (size_t i = 1u; i < k; ++i) {
      double key = bvals[i];
      size_t j = i;
      while (j > 0u && bvals[j - 1u] < key) {
        bvals[j] = bvals[j - 1u];
        --j;
      }
      bvals[j] = key;
    }

    double ri = 0.5 * (bvals[0] - y[v]);
    if (ri < best_rinf) best_rinf = ri;

    double pref = y[v];
    size_t chosen_m = 1u;
    double chosen_mean = 0.5 * (y[v] + bvals[0]);
    for (size_t m = 1u; m <= k; ++m) {
      pref += bvals[m - 1u];
      double mean_m = pref / (double)(m + 1u);
      bool ok_hi = (bvals[m - 1u] > mean_m);
      bool ok_lo = (m == k) || (mean_m >= bvals[m]);
      if (ok_hi && ok_lo) {
        chosen_m = m;
        chosen_mean = mean_m;
        break;
      }
    }
    double d2 = (y[v] - chosen_mean) * (y[v] - chosen_mean);
    for (size_t j = 0u; j < chosen_m; ++j) {
      double df = bvals[j] - chosen_mean;
      d2 += df * df;
    }
    if (d2 < best_r2_sq) {
      best_r2_sq = d2;
      best_m = (uint32_t)chosen_m;
    }
  }

  out.r_inf = (best_rinf < 1e299) ? best_rinf : 0.0;
  out.r_l2 = (best_r2_sq < 1e299) ? sqrt(best_r2_sq) : 0.0;
  out.active_blockers = best_m;
  return out;
}

typedef struct {
  uint32_t num_components;
  uint64_t s_star_mask;
  double   frob_dist_to_ug;
  double   pythag_residual;
  double   rho_upper;
  double   r_l2_ug;
  double   pert_bound_l2;
  bool     fixed_point_certified;
} zcvid_sxii_ug_cert_t;

static inline zcvid_sxii_ug_cert_t zcvid_sxii_project_ug_and_certify(
    const double *M,
    const double *b,
    const uint64_t *adj_mask,
    size_t n,
    double *out_M_U,
    double *out_x_U) {
  zcvid_sxii_ug_cert_t res;
  memset(&res, 0, sizeof(res));
  if (n == 0u || n > 64u || !M || !b || !adj_mask) return res;

  uint32_t comp_id[64], comp_sz[64];
  memset(comp_sz, 0, sizeof(comp_sz));
  uint64_t visited = 0ULL;
  uint32_t k = 0u;
  uint64_t valid_mask = (n == 64u) ? ~0ULL : ((1ULL << n) - 1ULL);
  for (size_t s = 0u; s < n; ++s) {
    if ((visited >> s) & 1ULL) continue;
    uint64_t frontier = (1ULL << s);
    uint64_t comp = 0ULL;
    while (frontier) {
      comp |= frontier;
      uint64_t nxt = 0ULL;
      uint64_t f = frontier;
      while (f) {
        size_t u = (size_t)zc_hw_ctz64(f);
        f &= f - 1ULL;
        nxt |= (adj_mask[u] & valid_mask);
      }
      frontier = nxt & ~comp;
    }
    visited |= comp;
    uint64_t c = comp;
    while (c) {
      size_t u = (size_t)zc_hw_ctz64(c);
      c &= c - 1ULL;
      comp_id[u] = k;
      comp_sz[k]++;
    }
    k++;
  }
  res.num_components = k;

  double M_bar[64 * 64];
  memset(M_bar, 0, sizeof(M_bar));
  for (size_t i = 0u; i < n; ++i) {
    for (size_t j = 0u; j < n; ++j) {
      M_bar[comp_id[i] * k + comp_id[j]] += M[i * n + j];
    }
  }
  for (uint32_t r = 0u; r < k; ++r) {
    for (uint32_t s = 0u; s < k; ++s) {
      M_bar[r * k + s] /= (double)(comp_sz[r] * comp_sz[s]);
    }
  }

  double M_U_loc[64 * 64];
  double f_m = 0.0, f_u = 0.0, f_d = 0.0;
  for (size_t i = 0u; i < n; ++i) {
    for (size_t j = 0u; j < n; ++j) {
      double mu = M_bar[comp_id[i] * k + comp_id[j]];
      M_U_loc[i * n + j] = mu;
      double d = M[i * n + j] - mu;
      f_m += M[i * n + j] * M[i * n + j];
      f_u += mu * mu;
      f_d += d * d;
    }
  }
  if (out_M_U) memcpy(out_M_U, M_U_loc, n * n * sizeof(double));
  res.frob_dist_to_ug = sqrt(f_d);
  res.pythag_residual = fabs(f_d - (f_m - f_u));

  uint64_t S = zc_hw_greedy_mis_u64(b, adj_mask, n);
  res.s_star_mask = S;
  uint32_t cnt_s[64];
  double sum_b[64];
  memset(cnt_s, 0, sizeof(cnt_s));
  memset(sum_b, 0, sizeof(sum_b));
  for (size_t i = 0u; i < n; ++i) {
    if ((S >> i) & 1ULL) {
      cnt_s[comp_id[i]]++;
      sum_b[comp_id[i]] += b[i];
    }
  }
  double A[64 * 65];
  for (uint32_t r = 0u; r < k; ++r) {
    double rhs = 0.0;
    for (uint32_t s = 0u; s < k; ++s) {
      A[r * (k + 1u) + s] = ((r == s) ? 1.0 : 0.0) - M_bar[r * k + s] * (double)cnt_s[s];
      rhs += M_bar[r * k + s] * sum_b[s];
    }
    A[r * (k + 1u) + k] = rhs;
  }
  bool singular = false;
  for (uint32_t col = 0u; col < k; ++col) {
    uint32_t piv = col;
    for (uint32_t r = col + 1u; r < k; ++r) {
      if (fabs(A[r * (k + 1u) + col]) > fabs(A[piv * (k + 1u) + col])) piv = r;
    }
    if (fabs(A[piv * (k + 1u) + col]) < 1e-14) {
      singular = true;
      break;
    }
    if (piv != col) {
      for (uint32_t j = col; j <= k; ++j) {
        double tmp = A[col * (k + 1u) + j];
        A[col * (k + 1u) + j] = A[piv * (k + 1u) + j];
        A[piv * (k + 1u) + j] = tmp;
      }
    }
    double inv_p = 1.0 / A[col * (k + 1u) + col];
    for (uint32_t j = col; j <= k; ++j) A[col * (k + 1u) + j] *= inv_p;
    for (uint32_t r = 0u; r < k; ++r) {
      if (r == col) continue;
      double fac = A[r * (k + 1u) + col];
      for (uint32_t j = col; j <= k; ++j) A[r * (k + 1u) + j] -= fac * A[col * (k + 1u) + j];
    }
  }
  double x_U[64], y_U[64];
  if (!singular) {
    for (size_t i = 0u; i < n; ++i) {
      y_U[i] = b[i] + A[comp_id[i] * (k + 1u) + k];
      x_U[i] = ((S >> i) & 1ULL) ? y_U[i] : 0.0;
    }
    if (out_x_U) memcpy(out_x_U, x_U, n * sizeof(double));
  } else {
    memset(x_U, 0, n * sizeof(double));
    memset(y_U, 0, n * sizeof(double));
    if (out_x_U) memset(out_x_U, 0, n * sizeof(double));
  }

  double gersh = 0.0;
  double frob_sq = 0.0;
  bool all_nonneg = true;
  for (size_t i = 0u; i < n; ++i) {
    double rsum = 0.0;
    const double *row = M + i * n;
    for (size_t j = 0u; j < n; ++j) {
      double val = row[j];
      if (val < 0.0) all_nonneg = false;
      rsum += fabs(val);
      frob_sq += val * val;
    }
    if (rsum > gersh) gersh = rsum;
  }
  double best = sqrt(frob_sq);
  if (gersh < best) best = gersh;

  if (all_nonneg && n > 0u) {
    double v[64], mv[64];
    for (size_t i = 0u; i < n; ++i) v[i] = 1.0;
    for (int it = 0; it < 4; ++it) {
      double max_ratio = 0.0;
      double max_mv = 0.0;
      for (size_t i = 0u; i < n; ++i) {
        const double *row = M + i * n;
        double acc = 0.0;
        for (size_t j = 0u; j < n; ++j) acc += row[j] * v[j];
        mv[i] = acc;
        double r = acc / v[i];
        if (r > max_ratio) max_ratio = r;
        if (acc > max_mv) max_mv = acc;
      }
      if (max_ratio < best) best = max_ratio;
      if (!(max_mv > 1e-30)) break;
      double inv_m = 1.0 / max_mv;
      for (size_t i = 0u; i < n; ++i) {
        v[i] = mv[i] * inv_m + 1e-12;
      }
    }
  }
  res.rho_upper = best;

  if (!singular) {
    zc_hw_radii_t rad = zc_hw_exact_stability_radii(y_U, adj_mask, n);
    res.r_l2_ug = rad.r_l2;

    double res_sq = 0.0;
    for (size_t i = 0u; i < n; ++i) {
      double v = 0.0;
      for (size_t j = 0u; j < n; ++j) v += (M[i * n + j] - M_U_loc[i * n + j]) * x_U[j];
      res_sq += v * v;
    }
    if (res.rho_upper < 1.0 - 1e-12) {
      res.pert_bound_l2 = sqrt(res_sq) / (1.0 - res.rho_upper);
      res.fixed_point_certified = (res.pert_bound_l2 < res.r_l2_ug - 1e-12);
    } else {
      res.pert_bound_l2 = 1e300;
      res.fixed_point_certified = false;
    }
  } else {
    res.r_l2_ug = 0.0;
    res.pert_bound_l2 = 1e300;
    res.fixed_point_certified = false;
  }
  return res;
}

typedef struct {
  uint32_t rounds;
  uint32_t unwind_layers;
  double   max_shrink_ratio;
  bool     shrink_bound_ok;
} zcvid_sxii_treesurg_stats_t;

typedef struct {
  uint32_t to;
  uint8_t  parity;
} zcvid_sxii_z2edge_t;

typedef struct {
  uint8_t  is_chain;
  uint32_t node;
  uint32_t arg1;
  uint32_t arg2;
} zcvid_sxii_unwind_op_t;

static inline size_t zc_hw_align64(size_t x) {
  return (x + 63u) & ~(size_t)63u;
}

static inline size_t zcvid_sxii_treesurg_scratch_bytes(uint32_t n, uint32_t num_edges) {
  if (n == 0u) return 64u;
  size_t pool_sz = (num_edges > 0u) ? (size_t)num_edges : 1u;
  size_t buf_b_cnt = ((size_t)n > pool_sz) ? (size_t)n : pool_sz;

  size_t fb = 64u;
  fb += zc_hw_align64((size_t)n * sizeof(uint32_t));
  fb += zc_hw_align64((size_t)n * sizeof(uint32_t));
  fb += zc_hw_align64((size_t)n * sizeof(uint32_t));
  fb += zc_hw_align64((size_t)n * sizeof(uint32_t));
  fb += zc_hw_align64(((size_t)n + 1u) * sizeof(uint32_t));
  fb += zc_hw_align64(((size_t)n + 1u) * sizeof(uint32_t));
  fb += zc_hw_align64(pool_sz * sizeof(zcvid_sxii_z2edge_t));
  fb += zc_hw_align64(pool_sz * sizeof(zcvid_sxii_z2edge_t));
  fb += zc_hw_align64((pool_sz + 1u) * sizeof(zcvid_sxii_z2edge_t));
  fb += zc_hw_align64((size_t)n);
  fb += zc_hw_align64((size_t)n);
  fb += zc_hw_align64((size_t)n * sizeof(uint32_t));
  fb += zc_hw_align64((size_t)n * sizeof(uint32_t));
  fb += zc_hw_align64(buf_b_cnt * sizeof(uint32_t));
  fb += zc_hw_align64((size_t)n);
  fb += zc_hw_align64((size_t)n);
  fb += zc_hw_align64(((size_t)n + 1u) * sizeof(zcvid_sxii_unwind_op_t));
  fb += zc_hw_align64((2u * (size_t)n + 4u) * sizeof(uint32_t));

  size_t tb = 0u;
  if (n <= (uint32_t)ZC_SPEC_MAX_CAP) {
    size_t tree_edges = (num_edges < n) ? (size_t)num_edges : (size_t)(n - 1u);
    size_t adj_cnt = (tree_edges > 0u) ? (2u * tree_edges) : 1u;
    tb = 64u;
    tb += zc_hw_align64((size_t)n * sizeof(uint32_t));
    tb += zc_hw_align64(((size_t)n + 1u) * sizeof(uint32_t));
    tb += zc_hw_align64(adj_cnt * sizeof(uint32_t));
    tb += zc_hw_align64((size_t)n * sizeof(uint32_t));
    tb += zc_hw_align64((size_t)n * sizeof(uint32_t));
    tb += zc_hw_align64((size_t)n * sizeof(uint32_t));
    tb += zc_hw_align64((size_t)n * sizeof(uint16_t));
    tb += zc_hw_align64((size_t)n * sizeof(uint16_t));
    tb += zc_hw_align64((size_t)n * sizeof(uint32_t));
    tb += zc_hw_align64((size_t)n);
    tb += zc_hw_align64((size_t)n);
    tb += zc_spec_arena_bytes_for_cap((uint16_t)n);
    tb += zc_spec_treesurg_scratch_bytes((uint16_t)n);
  }
  return (tb > fb) ? tb : fb;
}

static inline zcvid_sxii_treesurg_stats_t zc_hw_treesurg_general_scratch(
    uint32_t n,
    const uint32_t *edge_u,
    const uint32_t *edge_v,
    uint32_t num_edges,
    const uint32_t *rank,
    uint8_t *out_dec,
    uint8_t *aligned_base) {
  zcvid_sxii_treesurg_stats_t st;
  memset(&st, 0, sizeof(st));
  st.shrink_bound_ok = true;

  size_t pool_sz = (num_edges > 0u) ? (size_t)num_edges : 1u;
  size_t buf_b_cnt = ((size_t)n > pool_sz) ? (size_t)n : pool_sz;
  size_t off = 0u;

  uint32_t *in_cap  = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64((size_t)n * sizeof(uint32_t));
  uint32_t *out_cap = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64((size_t)n * sizeof(uint32_t));
  uint32_t *in_deg  = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64((size_t)n * sizeof(uint32_t));
  uint32_t *out_deg = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64((size_t)n * sizeof(uint32_t));
  uint32_t *in_off  = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64(((size_t)n + 1u) * sizeof(uint32_t));
  uint32_t *out_off = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64(((size_t)n + 1u) * sizeof(uint32_t));
  zcvid_sxii_z2edge_t *in_pool   = (zcvid_sxii_z2edge_t *)(void *)(aligned_base + off); off += zc_hw_align64(pool_sz * sizeof(zcvid_sxii_z2edge_t));
  zcvid_sxii_z2edge_t *out_pool  = (zcvid_sxii_z2edge_t *)(void *)(aligned_base + off); off += zc_hw_align64(pool_sz * sizeof(zcvid_sxii_z2edge_t));
  zcvid_sxii_z2edge_t *sink_deps = (zcvid_sxii_z2edge_t *)(void *)(aligned_base + off); off += zc_hw_align64((pool_sz + 1u) * sizeof(zcvid_sxii_z2edge_t));
  uint8_t  *active    = aligned_base + off; off += zc_hw_align64((size_t)n);
  int8_t   *known_val = (int8_t *)(void *)(aligned_base + off); off += zc_hw_align64((size_t)n);
  uint32_t *act_list  = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64((size_t)n * sizeof(uint32_t));
  uint32_t *buf_a     = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64((size_t)n * sizeof(uint32_t));
  uint32_t *buf_b     = (uint32_t *)(void *)(aligned_base + off); off += zc_hw_align64(buf_b_cnt * sizeof(uint32_t));
  uint8_t  *is_chain  = aligned_base + off; off += zc_hw_align64((size_t)n);
  uint8_t  *vis_chain = aligned_base + off; off += zc_hw_align64((size_t)n);
  zcvid_sxii_unwind_op_t *ops = (zcvid_sxii_unwind_op_t *)(void *)(aligned_base + off); off += zc_hw_align64(((size_t)n + 1u) * sizeof(zcvid_sxii_unwind_op_t));
  uint32_t *layer_start = (uint32_t *)(void *)(aligned_base + off);

  memset(in_cap, 0, (size_t)n * sizeof(uint32_t));
  memset(out_cap, 0, (size_t)n * sizeof(uint32_t));
  memset(in_deg, 0, (size_t)n * sizeof(uint32_t));
  memset(out_deg, 0, (size_t)n * sizeof(uint32_t));
  in_off[0] = 0u;
  out_off[0] = 0u;
  memset(is_chain, 0, (size_t)n);
  memset(vis_chain, 0, (size_t)n);

  for (uint32_t e = 0u; e < num_edges; ++e) {
    uint32_t u = edge_u[e], v = edge_v[e];
    if (rank[u] < rank[v]) { out_cap[u]++; in_cap[v]++; }
    else                   { out_cap[v]++; in_cap[u]++; }
  }
  for (uint32_t i = 0u; i < n; ++i) {
    in_off[i + 1u]  = in_off[i]  + in_cap[i];
    out_off[i + 1u] = out_off[i] + out_cap[i];
  }
  for (uint32_t e = 0u; e < num_edges; ++e) {
    uint32_t u = edge_u[e], v = edge_v[e];
    uint32_t src = (rank[u] < rank[v]) ? u : v;
    uint32_t dst = (rank[u] < rank[v]) ? v : u;
    out_pool[out_off[src] + out_deg[src]].to = dst;
    out_pool[out_off[src] + out_deg[src]].parity = 0u;
    out_deg[src]++;
    in_pool[in_off[dst] + in_deg[dst]].to = src;
    in_pool[in_off[dst] + in_deg[dst]].parity = 0u;
    in_deg[dst]++;
  }

  uint32_t ops_cnt = 0u, layers_cnt = 0u, deps_cnt = 0u;
  for (uint32_t i = 0u; i < n; ++i) {
    active[i] = 1u;
    known_val[i] = -1;
    out_dec[i] = 2u;
    act_list[i] = i;
  }
  uint32_t act_cnt = n;

  while (act_cnt > 0u) {
    uint32_t m_start = act_cnt;

    uint32_t src_cnt = 0u;
    for (uint32_t i = 0u; i < act_cnt; ++i) {
      uint32_t v = act_list[i];
      if (in_deg[v] == 0u) buf_a[src_cnt++] = v;
    }
    uint32_t kill_cnt = 0u;
    for (uint32_t i = 0u; i < src_cnt; ++i) {
      uint32_t v = buf_a[i];
      uint8_t val_v = (known_val[v] >= 0) ? (uint8_t)known_val[v] : 1u;
      out_dec[v] = val_v;
      active[v] = 0u;
      for (uint32_t e = 0u; e < out_deg[v]; ++e) {
        uint32_t w = out_pool[out_off[v] + e].to;
        uint8_t  p = out_pool[out_off[v] + e].parity;
        zcvid_sxii_z2edge_t *iw = &in_pool[in_off[w]];
        for (uint32_t j = 0u; j < in_deg[w]; ++j) {
          if (iw[j].to == v) {
            iw[j] = iw[in_deg[w] - 1u];
            in_deg[w]--;
            break;
          }
        }
        if ((uint8_t)(val_v ^ p) == 1u) buf_b[kill_cnt++] = w;
      }
      out_deg[v] = 0u;
    }
    for (uint32_t i = 0u; i < kill_cnt; ++i) {
      uint32_t w = buf_b[i];
      if (!active[w]) continue;
      known_val[w] = 0;
      zcvid_sxii_z2edge_t *iw = &in_pool[in_off[w]];
      for (uint32_t j = 0u; j < in_deg[w]; ++j) {
        uint32_t u = iw[j].to;
        zcvid_sxii_z2edge_t *ou = &out_pool[out_off[u]];
        for (uint32_t k = 0u; k < out_deg[u]; ++k) {
          if (ou[k].to == w) {
            ou[k] = ou[out_deg[u] - 1u];
            out_deg[u]--;
            break;
          }
        }
      }
      in_deg[w] = 0u;
    }

    uint32_t sink_layer_begin = ops_cnt;
    uint32_t sink_cnt = 0u;
    for (uint32_t i = 0u; i < act_cnt; ++i) {
      uint32_t v = act_list[i];
      if (active[v] && out_deg[v] == 0u) buf_a[sink_cnt++] = v;
    }
    for (uint32_t i = 0u; i < sink_cnt; ++i) {
      uint32_t v = buf_a[i];
      active[v] = 0u;
      if (known_val[v] >= 0) {
        out_dec[v] = (uint8_t)known_val[v];
      } else if (in_deg[v] == 0u) {
        out_dec[v] = 1u;
      } else {
        uint32_t d_start = deps_cnt;
        zcvid_sxii_z2edge_t *iv = &in_pool[in_off[v]];
        for (uint32_t j = 0u; j < in_deg[v]; ++j) {
          sink_deps[deps_cnt++] = iv[j];
        }
        ops[ops_cnt].is_chain = 0u;
        ops[ops_cnt].node = v;
        ops[ops_cnt].arg1 = d_start;
        ops[ops_cnt].arg2 = in_deg[v];
        ops_cnt++;
      }
      zcvid_sxii_z2edge_t *iv = &in_pool[in_off[v]];
      for (uint32_t j = 0u; j < in_deg[v]; ++j) {
        uint32_t u = iv[j].to;
        zcvid_sxii_z2edge_t *ou = &out_pool[out_off[u]];
        for (uint32_t k = 0u; k < out_deg[u]; ++k) {
          if (ou[k].to == v) {
            ou[k] = ou[out_deg[u] - 1u];
            out_deg[u]--;
            break;
          }
        }
      }
      in_deg[v] = 0u;
    }
    if (ops_cnt > sink_layer_begin) {
      layer_start[layers_cnt++] = sink_layer_begin;
    }

    uint32_t c_cnt = 0u;
    for (uint32_t i = 0u; i < act_cnt; ++i) {
      uint32_t v = act_list[i];
      if (active[v] && known_val[v] < 0 && in_deg[v] == 1u && out_deg[v] == 1u) {
        is_chain[v] = 1u;
        vis_chain[v] = 0u;
        buf_a[c_cnt++] = v;
      } else {
        is_chain[v] = 0u;
      }
    }
    uint32_t comp_cnt = 0u;
    for (uint32_t i = 0u; i < c_cnt; ++i) {
      uint32_t v = buf_a[i];
      if (vis_chain[v]) continue;
      uint32_t head = v;
      while (1) {
        uint32_t u = in_pool[in_off[head]].to;
        if (is_chain[u] && !vis_chain[u]) head = u;
        else break;
      }
      uint32_t cur = head, idx = 0u;
      while (is_chain[cur] && !vis_chain[cur]) {
        vis_chain[cur] = 1u;
        if ((idx & 1u) == 0u) buf_b[comp_cnt++] = cur;
        cur = out_pool[out_off[cur]].to;
        idx++;
      }
    }

    uint32_t chain_layer_begin = ops_cnt;
    for (uint32_t i = 0u; i < comp_cnt; ++i) {
      uint32_t x = buf_b[i];
      uint32_t a = in_pool[in_off[x]].to;
      uint8_t  p1 = in_pool[in_off[x]].parity;
      uint32_t b = out_pool[out_off[x]].to;
      uint8_t  p2 = out_pool[out_off[x]].parity;
      uint8_t  p_new = (uint8_t)(p1 ^ p2 ^ 1u);

      ops[ops_cnt].is_chain = 1u;
      ops[ops_cnt].node = x;
      ops[ops_cnt].arg1 = a;
      ops[ops_cnt].arg2 = (uint32_t)p1;
      ops_cnt++;

      zcvid_sxii_z2edge_t *oa = &out_pool[out_off[a]];
      for (uint32_t k = 0u; k < out_deg[a]; ++k) {
        if (oa[k].to == x) {
          oa[k].to = b;
          oa[k].parity = p_new;
          break;
        }
      }
      zcvid_sxii_z2edge_t *ib = &in_pool[in_off[b]];
      for (uint32_t k = 0u; k < in_deg[b]; ++k) {
        if (ib[k].to == x) {
          ib[k].to = a;
          ib[k].parity = p_new;
          break;
        }
      }
      in_deg[x] = 0u;
      out_deg[x] = 0u;
      active[x] = 0u;
    }
    if (ops_cnt > chain_layer_begin) {
      layer_start[layers_cnt++] = chain_layer_begin;
    }
    for (uint32_t i = 0u; i < c_cnt; ++i) is_chain[buf_a[i]] = 0u;

    uint32_t next_act = 0u;
    for (uint32_t i = 0u; i < act_cnt; ++i) {
      uint32_t v = act_list[i];
      if (active[v]) act_list[next_act++] = v;
    }
    act_cnt = next_act;
    st.rounds++;

    double ratio = (double)act_cnt / (double)m_start;
    if (ratio > st.max_shrink_ratio) st.max_shrink_ratio = ratio;
    if (3u * act_cnt > 2u * m_start) st.shrink_bound_ok = false;
  }

  layer_start[layers_cnt] = ops_cnt;
  st.unwind_layers = layers_cnt;
  for (uint32_t L = layers_cnt; L > 0u; --L) {
    uint32_t beg = layer_start[L - 1u];
    uint32_t end = layer_start[L];
    for (uint32_t i = beg; i < end; ++i) {
      if (ops[i].is_chain) {
        out_dec[ops[i].node] = (uint8_t)(1u ^ out_dec[ops[i].arg1] ^ (uint8_t)ops[i].arg2);
      } else {
        uint8_t killed = 0u;
        for (uint32_t j = 0u; j < ops[i].arg2; ++j) {
          zcvid_sxii_z2edge_t dep = sink_deps[ops[i].arg1 + j];
          if ((uint8_t)(out_dec[dep.to] ^ dep.parity) == 1u) {
            killed = 1u;
            break;
          }
        }
        out_dec[ops[i].node] = killed ? 0u : 1u;
      }
    }
  }
  return st;
}

static inline zcvid_sxii_treesurg_stats_t zcvid_sxii_treesurg_z2_mis_scratch(
    uint32_t n,
    const uint32_t *edge_u,
    const uint32_t *edge_v,
    uint32_t num_edges,
    const uint32_t *rank,
    uint8_t *out_dec,
    uint8_t *scratch,
    size_t scratch_bytes) {
  zcvid_sxii_treesurg_stats_t st;
  memset(&st, 0, sizeof(st));
  st.shrink_bound_ok = true;
  if (n == 0u || !rank || !out_dec) return st;
  if (num_edges > 0u && (!edge_u || !edge_v)) return st;
  for (uint32_t e = 0u; e < num_edges; ++e) {
    if (edge_u[e] >= n || edge_v[e] >= n) {
      st.shrink_bound_ok = false;
      return st;
    }
  }
  if (!scratch || scratch_bytes < zcvid_sxii_treesurg_scratch_bytes(n, num_edges)) {
    st.shrink_bound_ok = false;
    return st;
  }

  uintptr_t raw_addr = (uintptr_t)scratch;
  uintptr_t aligned_addr = (raw_addr + 63u) & ~(uintptr_t)63u;
  uint8_t *base = (uint8_t *)aligned_addr;

  if (n <= (uint32_t)ZC_SPEC_MAX_CAP && num_edges < n) {
    bool is_forest = true;
    for (uint32_t e = 0u; e < num_edges; ++e) {
      if (edge_u[e] == edge_v[e] || rank[edge_u[e]] == rank[edge_v[e]]) {
        is_forest = false;
        break;
      }
    }

    if (is_forest) {
      size_t adj_cnt = (num_edges > 0u) ? (2u * (size_t)num_edges) : 1u;
      size_t off_pos = 0u;
      uint32_t *deg           = (uint32_t *)(void *)(base + off_pos); off_pos += zc_hw_align64((size_t)n * sizeof(uint32_t));
      uint32_t *off           = (uint32_t *)(void *)(base + off_pos); off_pos += zc_hw_align64(((size_t)n + 1u) * sizeof(uint32_t));
      uint32_t *adj           = (uint32_t *)(void *)(base + off_pos); off_pos += zc_hw_align64(adj_cnt * sizeof(uint32_t));
      uint32_t *comp_q        = (uint32_t *)(void *)(base + off_pos); off_pos += zc_hw_align64((size_t)n * sizeof(uint32_t));
      uint32_t *orig_to_local = (uint32_t *)(void *)(base + off_pos); off_pos += zc_hw_align64((size_t)n * sizeof(uint32_t));
      uint32_t *local_to_orig = (uint32_t *)(void *)(base + off_pos); off_pos += zc_hw_align64((size_t)n * sizeof(uint32_t));
      uint16_t *parent_local  = (uint16_t *)(void *)(base + off_pos); off_pos += zc_hw_align64((size_t)n * sizeof(uint16_t));
      uint16_t *depth_local   = (uint16_t *)(void *)(base + off_pos); off_pos += zc_hw_align64((size_t)n * sizeof(uint16_t));
      uint32_t *rank_local    = (uint32_t *)(void *)(base + off_pos); off_pos += zc_hw_align64((size_t)n * sizeof(uint32_t));
      uint8_t  *out_local     = base + off_pos; off_pos += zc_hw_align64((size_t)n);
      uint8_t  *visited       = base + off_pos; off_pos += zc_hw_align64((size_t)n);
      uint8_t  *spec_arena    = base + off_pos; off_pos += zc_spec_arena_bytes_for_cap((uint16_t)n);
      uint8_t  *ts_scratch    = base + off_pos;

      memset(deg, 0, (size_t)n * sizeof(uint32_t));
      for (uint32_t e = 0u; e < num_edges; ++e) {
        deg[edge_u[e]]++;
        deg[edge_v[e]]++;
      }
      off[0] = 0u;
      for (uint32_t i = 0u; i < n; ++i) {
        off[i + 1u] = off[i] + deg[i];
        deg[i] = 0u;
      }
      for (uint32_t e = 0u; e < num_edges; ++e) {
        uint32_t u = edge_u[e], v = edge_v[e];
        adj[off[u] + deg[u]++] = v;
        adj[off[v] + deg[v]++] = u;
      }

      /* Pass 1: Verify every connected component is acyclic simple tree */
      memset(visited, 0, (size_t)n);
      for (uint32_t s = 0u; s < n; ++s) {
        if (visited[s]) continue;
        uint32_t qh = 0u, qt = 0u;
        uint64_t deg_sum = 0ULL;
        visited[s] = 1u;
        comp_q[qt++] = s;
        while (qh < qt) {
          uint32_t u = comp_q[qh++];
          deg_sum += (uint64_t)deg[u];
          for (uint32_t e = off[u]; e < off[u + 1u]; ++e) {
            uint32_t w = adj[e];
            if (!visited[w]) {
              visited[w] = 1u;
              comp_q[qt++] = w;
            }
          }
        }
        if (deg_sum != 2ULL * (uint64_t)(qt - 1u)) {
          is_forest = false;
          break;
        }
      }

      if (is_forest) {
        memset(visited, 0, (size_t)n);
        for (uint32_t s = 0u; s < n; ++s) {
          if (visited[s]) continue;
          uint32_t qh = 0u, qt = 0u;
          visited[s] = 1u;
          comp_q[qt++] = s;
          uint32_t root = s;
          while (qh < qt) {
            uint32_t u = comp_q[qh++];
            if (rank[u] < rank[root] || (rank[u] == rank[root] && u < root)) {
              root = u;
            }
            for (uint32_t e = off[u]; e < off[u + 1u]; ++e) {
              uint32_t w = adj[e];
              if (!visited[w]) {
                visited[w] = 1u;
                comp_q[qt++] = w;
              }
            }
          }
          uint32_t n_c = qt;
          if (n_c == 1u) {
            out_dec[s] = 1u;
            continue;
          }

          /* BFS re-root at 0 with parent_local < lv */
          qh = 0u;
          qt = 0u;
          visited[root] = 2u;
          orig_to_local[root] = 0u;
          local_to_orig[0] = root;
          parent_local[0] = 0u;
          depth_local[0] = 0u;
          qt = 1u;
          while (qh < qt) {
            uint32_t lv = qh++;
            uint32_t u = local_to_orig[lv];
            for (uint32_t e = off[u]; e < off[u + 1u]; ++e) {
              uint32_t w = adj[e];
              if (visited[w] != 2u) {
                visited[w] = 2u;
                uint32_t clv = qt++;
                orig_to_local[w] = clv;
                local_to_orig[clv] = w;
                parent_local[clv] = (uint16_t)lv;
                depth_local[clv] = (uint16_t)(depth_local[lv] + 1u);
              }
            }
          }

          bool monotone = true;
          uint16_t max_d = 0u;
          for (uint32_t lv = 1u; lv < n_c; ++lv) {
            if (depth_local[lv] > max_d) max_d = depth_local[lv];
            if (!(rank[local_to_orig[parent_local[lv]]] < rank[local_to_orig[lv]])) {
              monotone = false;
            }
          }

          zc_spec_tree_t tree;
          size_t req_arena = zc_spec_arena_bytes_for_cap((uint16_t)n_c);
          zc_spec_tree_init(&tree, spec_arena, req_arena, req_arena, 0u,
                            ZC_SPEC_DEDUP_TRIE, 0u, 0ULL);
          for (uint32_t lv = 1u; lv < n_c; ++lv) {
            zc_spec_node_t nd;
            memset(&nd, 0, sizeof(nd));
            nd.parent = parent_local[lv];
            nd.depth = depth_local[lv];
            nd.ref_count = 1u;
            nd.flags = (uint16_t)(ZC_SPEC_FLAG_ACCEPT | ZC_SPEC_FLAG_ALIVE);
            zc_spec_store_node(&tree, (uint16_t)lv, &nd);
          }
          tree.node_count = (uint16_t)n_c;
          tree.max_depth_seen = max_d;

          if (monotone) {
            zc_spec_contract_res_t cres = zc_spec_contract_branchless(
                &tree, ZC_SPEC_CONTRACT_Z2_PARITY, 1u, out_local);
            if (cres.rounds > st.rounds) st.rounds = cres.rounds;
            if (cres.rounds > 0u && st.max_shrink_ratio < 0.5) {
              st.max_shrink_ratio = 0.5;
            }
          } else {
            for (uint32_t lv = 0u; lv < n_c; ++lv) {
              rank_local[lv] = rank[local_to_orig[lv]];
            }
            size_t ts_req = zc_spec_treesurg_scratch_bytes((uint16_t)n_c);
            zc_spec_treesurg_res_t tres = zc_spec_treesurg_arbitrary_rank(
                &tree, rank_local, out_local, ts_scratch, ts_req);
            if (tres.rounds > st.rounds) st.rounds = tres.rounds;
            if (tres.unwind_layers > st.unwind_layers) st.unwind_layers = tres.unwind_layers;
            if (tres.max_shrink_ratio > st.max_shrink_ratio) {
              st.max_shrink_ratio = tres.max_shrink_ratio;
            }
            if (!tres.shrink_bound_ok) st.shrink_bound_ok = false;
          }

          for (uint32_t lv = 0u; lv < n_c; ++lv) {
            out_dec[local_to_orig[lv]] = out_local[lv];
          }
        }
        if (st.rounds == 0u && n > 0u) st.rounds = 1u;
        return st;
      }
    }
  }

  return zc_hw_treesurg_general_scratch(n, edge_u, edge_v, num_edges, rank, out_dec, base);
}

static inline zcvid_sxii_treesurg_stats_t zcvid_sxii_treesurg_z2_mis(
    uint32_t n,
    const uint32_t *edge_u,
    const uint32_t *edge_v,
    uint32_t num_edges,
    const uint32_t *rank,
    uint8_t *out_dec) {
  zcvid_sxii_treesurg_stats_t st;
  memset(&st, 0, sizeof(st));
  st.shrink_bound_ok = true;
  if (n == 0u || !rank || !out_dec) return st;
  if (num_edges > 0u && (!edge_u || !edge_v)) return st;
  for (uint32_t e = 0u; e < num_edges; ++e) {
    if (edge_u[e] >= n || edge_v[e] >= n) {
      st.shrink_bound_ok = false;
      return st;
    }
  }

  uint32_t *in_cap  = (uint32_t *)calloc(n, sizeof(uint32_t));
  uint32_t *out_cap = (uint32_t *)calloc(n, sizeof(uint32_t));
  uint32_t *in_deg  = (uint32_t *)calloc(n, sizeof(uint32_t));
  uint32_t *out_deg = (uint32_t *)calloc(n, sizeof(uint32_t));
  for (uint32_t e = 0u; e < num_edges; ++e) {
    uint32_t u = edge_u[e], v = edge_v[e];
    if (rank[u] < rank[v]) { out_cap[u]++; in_cap[v]++; }
    else                   { out_cap[v]++; in_cap[u]++; }
  }
  uint32_t *in_off  = (uint32_t *)calloc(n + 1u, sizeof(uint32_t));
  uint32_t *out_off = (uint32_t *)calloc(n + 1u, sizeof(uint32_t));
  for (uint32_t i = 0u; i < n; ++i) {
    in_off[i + 1u]  = in_off[i]  + in_cap[i];
    out_off[i + 1u] = out_off[i] + out_cap[i];
  }
  uint32_t pool_sz = (num_edges > 0u) ? num_edges : 1u;
  zcvid_sxii_z2edge_t *in_pool  = (zcvid_sxii_z2edge_t *)malloc(pool_sz * sizeof(zcvid_sxii_z2edge_t));
  zcvid_sxii_z2edge_t *out_pool = (zcvid_sxii_z2edge_t *)malloc(pool_sz * sizeof(zcvid_sxii_z2edge_t));

  for (uint32_t e = 0u; e < num_edges; ++e) {
    uint32_t u = edge_u[e], v = edge_v[e];
    uint32_t src = (rank[u] < rank[v]) ? u : v;
    uint32_t dst = (rank[u] < rank[v]) ? v : u;
    out_pool[out_off[src] + out_deg[src]].to = dst;
    out_pool[out_off[src] + out_deg[src]].parity = 0u;
    out_deg[src]++;
    in_pool[in_off[dst] + in_deg[dst]].to = src;
    in_pool[in_off[dst] + in_deg[dst]].parity = 0u;
    in_deg[dst]++;
  }

  uint8_t  *active    = (uint8_t *)malloc(n);
  int8_t   *known_val = (int8_t *)malloc(n);
  uint32_t *act_list  = (uint32_t *)malloc(n * sizeof(uint32_t));
  uint32_t *buf_a     = (uint32_t *)malloc(n * sizeof(uint32_t));
  uint32_t *buf_b     = (uint32_t *)malloc(n * sizeof(uint32_t));
  uint8_t  *is_chain  = (uint8_t *)calloc(n, 1u);
  uint8_t  *vis_chain = (uint8_t *)calloc(n, 1u);

  zcvid_sxii_unwind_op_t *ops = (zcvid_sxii_unwind_op_t *)malloc((size_t)(n + 1u) * sizeof(zcvid_sxii_unwind_op_t));
  uint32_t *layer_start = (uint32_t *)malloc((size_t)(2u * n + 4u) * sizeof(uint32_t));
  zcvid_sxii_z2edge_t *sink_deps = (zcvid_sxii_z2edge_t *)malloc((size_t)(pool_sz + 1u) * sizeof(zcvid_sxii_z2edge_t));
  uint32_t ops_cnt = 0u, layers_cnt = 0u, deps_cnt = 0u;

  for (uint32_t i = 0u; i < n; ++i) {
    active[i] = 1u;
    known_val[i] = -1;
    out_dec[i] = 2u;
    act_list[i] = i;
  }
  uint32_t act_cnt = n;

  while (act_cnt > 0u) {
    uint32_t m_start = act_cnt;

    /* Phase A: Sources (in_deg == 0) */
    uint32_t src_cnt = 0u;
    for (uint32_t i = 0u; i < act_cnt; ++i) {
      uint32_t v = act_list[i];
      if (in_deg[v] == 0u) buf_a[src_cnt++] = v;
    }
    uint32_t kill_cnt = 0u;
    for (uint32_t i = 0u; i < src_cnt; ++i) {
      uint32_t v = buf_a[i];
      uint8_t val_v = (known_val[v] >= 0) ? (uint8_t)known_val[v] : 1u;
      out_dec[v] = val_v;
      active[v] = 0u;
      for (uint32_t e = 0u; e < out_deg[v]; ++e) {
        uint32_t w = out_pool[out_off[v] + e].to;
        uint8_t  p = out_pool[out_off[v] + e].parity;
        zcvid_sxii_z2edge_t *iw = &in_pool[in_off[w]];
        for (uint32_t j = 0u; j < in_deg[w]; ++j) {
          if (iw[j].to == v) {
            iw[j] = iw[in_deg[w] - 1u];
            in_deg[w]--;
            break;
          }
        }
        if ((uint8_t)(val_v ^ p) == 1u) buf_b[kill_cnt++] = w;
      }
      out_deg[v] = 0u;
    }
    for (uint32_t i = 0u; i < kill_cnt; ++i) {
      uint32_t w = buf_b[i];
      if (!active[w]) continue;
      known_val[w] = 0;
      zcvid_sxii_z2edge_t *iw = &in_pool[in_off[w]];
      for (uint32_t j = 0u; j < in_deg[w]; ++j) {
        uint32_t u = iw[j].to;
        zcvid_sxii_z2edge_t *ou = &out_pool[out_off[u]];
        for (uint32_t k = 0u; k < out_deg[u]; ++k) {
          if (ou[k].to == w) {
            ou[k] = ou[out_deg[u] - 1u];
            out_deg[u]--;
            break;
          }
        }
      }
      in_deg[w] = 0u;
    }

    /* Phase B: Sinks (out_deg == 0 on remaining active nodes) */
    uint32_t sink_layer_begin = ops_cnt;
    uint32_t sink_cnt = 0u;
    for (uint32_t i = 0u; i < act_cnt; ++i) {
      uint32_t v = act_list[i];
      if (active[v] && out_deg[v] == 0u) buf_a[sink_cnt++] = v;
    }
    for (uint32_t i = 0u; i < sink_cnt; ++i) {
      uint32_t v = buf_a[i];
      active[v] = 0u;
      if (known_val[v] >= 0) {
        out_dec[v] = (uint8_t)known_val[v];
      } else if (in_deg[v] == 0u) {
        out_dec[v] = 1u;
      } else {
        uint32_t d_start = deps_cnt;
        zcvid_sxii_z2edge_t *iv = &in_pool[in_off[v]];
        for (uint32_t j = 0u; j < in_deg[v]; ++j) {
          sink_deps[deps_cnt++] = iv[j];
        }
        ops[ops_cnt].is_chain = 0u;
        ops[ops_cnt].node = v;
        ops[ops_cnt].arg1 = d_start;
        ops[ops_cnt].arg2 = in_deg[v];
        ops_cnt++;
      }
      zcvid_sxii_z2edge_t *iv = &in_pool[in_off[v]];
      for (uint32_t j = 0u; j < in_deg[v]; ++j) {
        uint32_t u = iv[j].to;
        zcvid_sxii_z2edge_t *ou = &out_pool[out_off[u]];
        for (uint32_t k = 0u; k < out_deg[u]; ++k) {
          if (ou[k].to == v) {
            ou[k] = ou[out_deg[u] - 1u];
            out_deg[u]--;
            break;
          }
        }
      }
      in_deg[v] = 0u;
    }
    if (ops_cnt > sink_layer_begin) {
      layer_start[layers_cnt++] = sink_layer_begin;
    }

    /* Phase C: Chain Compression (in_deg == 1, out_deg == 1) */
    uint32_t c_cnt = 0u;
    for (uint32_t i = 0u; i < act_cnt; ++i) {
      uint32_t v = act_list[i];
      if (active[v] && known_val[v] < 0 && in_deg[v] == 1u && out_deg[v] == 1u) {
        is_chain[v] = 1u;
        vis_chain[v] = 0u;
        buf_a[c_cnt++] = v;
      } else {
        is_chain[v] = 0u;
      }
    }
    uint32_t comp_cnt = 0u;
    for (uint32_t i = 0u; i < c_cnt; ++i) {
      uint32_t v = buf_a[i];
      if (vis_chain[v]) continue;
      uint32_t head = v;
      while (1) {
        uint32_t u = in_pool[in_off[head]].to;
        if (is_chain[u] && !vis_chain[u]) head = u;
        else break;
      }
      uint32_t cur = head, idx = 0u;
      while (is_chain[cur] && !vis_chain[cur]) {
        vis_chain[cur] = 1u;
        if ((idx & 1u) == 0u) buf_b[comp_cnt++] = cur;
        cur = out_pool[out_off[cur]].to;
        idx++;
      }
    }

    uint32_t chain_layer_begin = ops_cnt;
    for (uint32_t i = 0u; i < comp_cnt; ++i) {
      uint32_t x = buf_b[i];
      uint32_t a = in_pool[in_off[x]].to;
      uint8_t  p1 = in_pool[in_off[x]].parity;
      uint32_t b = out_pool[out_off[x]].to;
      uint8_t  p2 = out_pool[out_off[x]].parity;
      uint8_t  p_new = (uint8_t)(p1 ^ p2 ^ 1u);

      ops[ops_cnt].is_chain = 1u;
      ops[ops_cnt].node = x;
      ops[ops_cnt].arg1 = a;
      ops[ops_cnt].arg2 = (uint32_t)p1;
      ops_cnt++;

      zcvid_sxii_z2edge_t *oa = &out_pool[out_off[a]];
      for (uint32_t k = 0u; k < out_deg[a]; ++k) {
        if (oa[k].to == x) {
          oa[k].to = b;
          oa[k].parity = p_new;
          break;
        }
      }
      zcvid_sxii_z2edge_t *ib = &in_pool[in_off[b]];
      for (uint32_t k = 0u; k < in_deg[b]; ++k) {
        if (ib[k].to == x) {
          ib[k].to = a;
          ib[k].parity = p_new;
          break;
        }
      }
      in_deg[x] = 0u;
      out_deg[x] = 0u;
      active[x] = 0u;
    }
    if (ops_cnt > chain_layer_begin) {
      layer_start[layers_cnt++] = chain_layer_begin;
    }
    for (uint32_t i = 0u; i < c_cnt; ++i) is_chain[buf_a[i]] = 0u;

    uint32_t next_act = 0u;
    for (uint32_t i = 0u; i < act_cnt; ++i) {
      uint32_t v = act_list[i];
      if (active[v]) act_list[next_act++] = v;
    }
    act_cnt = next_act;
    st.rounds++;

    double ratio = (double)act_cnt / (double)m_start;
    if (ratio > st.max_shrink_ratio) st.max_shrink_ratio = ratio;
    if (3u * act_cnt > 2u * m_start) st.shrink_bound_ok = false;
  }

  layer_start[layers_cnt] = ops_cnt;
  st.unwind_layers = layers_cnt;
  for (uint32_t L = layers_cnt; L > 0u; --L) {
    uint32_t beg = layer_start[L - 1u];
    uint32_t end = layer_start[L];
    for (uint32_t i = beg; i < end; ++i) {
      if (ops[i].is_chain) {
        out_dec[ops[i].node] = (uint8_t)(1u ^ out_dec[ops[i].arg1] ^ (uint8_t)ops[i].arg2);
      } else {
        uint8_t killed = 0u;
        for (uint32_t j = 0u; j < ops[i].arg2; ++j) {
          zcvid_sxii_z2edge_t dep = sink_deps[ops[i].arg1 + j];
          if ((uint8_t)(out_dec[dep.to] ^ dep.parity) == 1u) {
            killed = 1u;
            break;
          }
        }
        out_dec[ops[i].node] = killed ? 0u : 1u;
      }
    }
  }

  free(in_cap); free(out_cap); free(in_deg); free(out_deg);
  free(in_off); free(out_off); free(in_pool); free(out_pool);
  free(active); free(known_val); free(act_list); free(buf_a); free(buf_b);
  free(is_chain); free(vis_chain); free(ops); free(layer_start); free(sink_deps);
  return st;
}

#ifdef __cplusplus
}
#endif

#endif /* ZC_HAHN_WEIL_RC_H */
