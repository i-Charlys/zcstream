/*
 * test_m5_zcmath.c - M5 Verification Suite for Problems #4, #5, #9, #10
 *
 * Verifies:
 *   1. Zero-malloc execution inside zcvid_sxii_treesurg_z2_mis_scratch,
 *      zcvid_sxii_project_ug_and_certify, zc_math_link_ctrl_step, ZcStackAlloc,
 *      and ZcCompactTree using preprocessor heap-call counting hooks.
 *   2. 100% bit-identical out_dec between zcvid_sxii_treesurg_z2_mis_scratch and
 *      legacy zcvid_sxii_treesurg_z2_mis across 1,000+ monotone trees,
 *      arbitrary-rank trees, multi-component CTU forests, single-node trees,
 *      and cyclic/tied-rank fallback graphs (`st.rounds >= 1`, `st.shrink_bound_ok`).
 *   3. Collatz-Wielandt U_G spectral upper bound soundness (`rho_upper >= lambda_max - 1e-12`)
 *      with 0 matrix inversions, rho >= 1 boundary rejection, and exact parity
 *      with zc_math_link_ctrl_certify_csr (`zc_kv_certify_coupled_ug`).
 *   4. ZcStackAlloc LIFO telemetry (`empirical_ratio_blk == 1.0`) and
 *      ZcCompactTree 3-level CTU tree invariants (`zc_compact_verify_invariants == true`).
 */

#include <assert.h>
#include <math.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_heap_alloc_calls = 0ULL;
static bool g_track_heap = false;

static void *tracked_malloc(size_t sz) {
  if (g_track_heap) g_heap_alloc_calls++;
  return malloc(sz);
}

static void *tracked_calloc(size_t n, size_t sz) {
  if (g_track_heap) g_heap_alloc_calls++;
  return calloc(n, sz);
}

static void tracked_free(void *p) {
  if (g_track_heap && p != NULL) g_heap_alloc_calls++;
  free(p);
}

/* Intercept any heap calls made inside zc_hahn_weil_rc.h / zcvid_spec_tree_flat.h / zc_math_link_ctrl.h */
#define malloc(sz)     tracked_malloc(sz)
#define calloc(n, sz)  tracked_calloc(n, sz)
#define free(p)        tracked_free(p)

#include "zc_math_link_ctrl.h"
#include "zcvid_stack_advances.h"

#undef malloc
#undef calloc
#undef free

static uint32_t xs32(uint32_t *s) {
  uint32_t x = *s;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *s = x ? x : 0x12345678U;
  return x;
}

static void verify_dag_mis(uint32_t n, const uint32_t *eu, const uint32_t *ev,
                           uint32_t m, const uint32_t *rank, const uint8_t *dec) {
  uint8_t *killed = (uint8_t *)calloc(n, 1U);
  assert(killed != NULL);
  for (uint32_t e = 0U; e < m; ++e) {
    uint32_t u = eu[e], v = ev[e];
    uint32_t src = (rank[u] < rank[v]) ? u : v;
    uint32_t dst = (rank[u] < rank[v]) ? v : u;
    assert(dec[src] == 0U || dec[src] == 1U);
    assert(dec[dst] == 0U || dec[dst] == 1U);
    assert(!(dec[src] == 1U && dec[dst] == 1U)); /* Independent set */
    if (dec[src] == 1U) killed[dst] = 1U;
  }
  for (uint32_t v = 0U; v < n; ++v) {
    if (!killed[v]) assert(dec[v] == 1U); /* Maximal w.r.t. lower-rank predecessors */
  }
  free(killed);
}

static void test_treesurg_equivalence_and_zero_malloc(void) {
  uint32_t rng = 0x9E3779B9U;

  /* Large reusable scratch buffer */
  size_t max_scr = zcvid_sxii_treesurg_scratch_bytes(3000U, 3000U);
  uint8_t *scratch = (uint8_t *)malloc(max_scr);
  uint32_t *eu = (uint32_t *)malloc(3000U * sizeof(uint32_t));
  uint32_t *ev = (uint32_t *)malloc(3000U * sizeof(uint32_t));
  uint32_t *rank = (uint32_t *)malloc(3000U * sizeof(uint32_t));
  uint8_t *dec_fast = (uint8_t *)malloc(3000U);
  uint8_t *dec_ref  = (uint8_t *)malloc(3000U);
  assert(scratch && eu && ev && rank && dec_fast && dec_ref);

  /* 1. Single-node edge case */
  rank[0] = 0U;
  g_heap_alloc_calls = 0ULL;
  g_track_heap = true;
  zcvid_sxii_treesurg_stats_t st1 =
      zcvid_sxii_treesurg_z2_mis_scratch(1U, NULL, NULL, 0U, rank, dec_fast, scratch, max_scr);
  g_track_heap = false;
  assert(g_heap_alloc_calls == 0ULL);
  zcvid_sxii_treesurg_stats_t ref1 = zcvid_sxii_treesurg_z2_mis(1U, NULL, NULL, 0U, rank, dec_ref);
  assert(dec_fast[0] == 1U && dec_fast[0] == dec_ref[0]);
  assert(st1.rounds >= 1U && st1.shrink_bound_ok && ref1.rounds == 1U);

  /* 2. 1,000 randomized trees/forests (monotone + arbitrary ranks) + cyclic fallback cases */
  for (uint32_t tc = 0U; tc < 1000U; ++tc) {
    uint32_t n = 2U + (xs32(&rng) % 250U);
    uint32_t num_comps = 1U + (tc % 5U);
    if (num_comps > n) num_comps = n;

    uint32_t m = 0U;
    uint32_t comp_start = 0U;
    for (uint32_t c = 0U; c < num_comps; ++c) {
      uint32_t rem_comps = num_comps - c;
      uint32_t comp_end = (rem_comps == 1U) ? n : (comp_start + 1U + (xs32(&rng) % (n - comp_start - rem_comps + 1U)));
      for (uint32_t v = comp_start + 1U; v < comp_end; ++v) {
        uint32_t p = comp_start + (xs32(&rng) % (v - comp_start));
        if (tc & 1U) { eu[m] = p; ev[m] = v; }
        else         { eu[m] = v; ev[m] = p; }
        m++;
      }
      comp_start = comp_end;
    }

    if ((tc % 4U) == 0U) {
      /* Monotone root-to-leaf rank -> exercises zc_spec_contract_branchless */
      for (uint32_t i = 0U; i < n; ++i) rank[i] = i;
    } else {
      /* Random permutation rank -> exercises zc_spec_treesurg_arbitrary_rank */
      for (uint32_t i = 0U; i < n; ++i) rank[i] = i;
      for (uint32_t i = n - 1U; i > 0U; --i) {
        uint32_t j = xs32(&rng) % (i + 1U);
        uint32_t tmp = rank[i]; rank[i] = rank[j]; rank[j] = tmp;
      }
    }

    /* Every 20th test case: inject an extra cycle edge to test flat-scratch general fallback */
    if ((tc % 20U) == 19U && n >= 4U) {
      eu[m] = 0U;
      ev[m] = n - 1U;
      m++;
    }

    size_t req_scr = zcvid_sxii_treesurg_scratch_bytes(n, m);
    assert(req_scr <= max_scr);

    memset(dec_fast, 0xEE, n);
    memset(dec_ref, 0xDD, n);

    g_heap_alloc_calls = 0ULL;
    g_track_heap = true;
    zcvid_sxii_treesurg_stats_t st =
        zcvid_sxii_treesurg_z2_mis_scratch(n, eu, ev, m, rank, dec_fast, scratch, req_scr);
    g_track_heap = false;
    assert(g_heap_alloc_calls == 0ULL);

    zcvid_sxii_treesurg_stats_t ref_st =
        zcvid_sxii_treesurg_z2_mis(n, eu, ev, m, rank, dec_ref);
    (void)ref_st;

    assert(memcmp(dec_fast, dec_ref, n) == 0);
    assert(st.rounds >= 1U);
    assert(st.shrink_bound_ok);
    verify_dag_mis(n, eu, ev, m, rank, dec_fast);
  }

  /* 3. Exact 1080p 3-level CTU forest geometry (1920x1080 -> 60x34 = 2040 tiles, N_ts = 2685) */
  {
    const uint32_t tx_cnt = 60U, ty_cnt = 34U;
    const uint32_t n_l2 = tx_cnt * ty_cnt;
    const uint32_t ctu_cols = (tx_cnt + 1U) >> 1, ctu_rows = (ty_cnt + 1U) >> 1;
    const uint32_t n_l1 = ctu_cols * ctu_rows;
    const uint32_t sctu_cols = (ctu_cols + 1U) >> 1, sctu_rows = (ctu_rows + 1U) >> 1;
    const uint32_t n_l0 = sctu_cols * sctu_rows;
    const uint32_t N_ts = n_l2 + n_l1 + n_l0;
    uint32_t e = 0U;
    for (uint32_t ty = 0U; ty < ty_cnt; ++ty) {
      for (uint32_t tx = 0U; tx < tx_cnt; ++tx) {
        uint32_t ti = ty * tx_cnt + tx;
        uint32_t cid = (ty >> 1) * ctu_cols + (tx >> 1);
        eu[e] = n_l2 + cid; ev[e] = ti; e++;
      }
    }
    for (uint32_t cy = 0U; cy < ctu_rows; ++cy) {
      for (uint32_t cx = 0U; cx < ctu_cols; ++cx) {
        uint32_t cid = cy * ctu_cols + cx;
        uint32_t sid = (cy >> 1) * sctu_cols + (cx >> 1);
        eu[e] = n_l2 + n_l1 + sid; ev[e] = n_l2 + cid; e++;
      }
    }
    for (uint32_t i = 0U; i < N_ts; ++i) rank[i] = i;
    for (uint32_t i = N_ts - 1U; i > 0U; --i) {
      uint32_t j = xs32(&rng) % (i + 1U);
      uint32_t tmp = rank[i]; rank[i] = rank[j]; rank[j] = tmp;
    }
    size_t req_scr = zcvid_sxii_treesurg_scratch_bytes(N_ts, e);
    assert(req_scr <= max_scr);

    g_heap_alloc_calls = 0ULL;
    g_track_heap = true;
    zcvid_sxii_treesurg_stats_t st_1080 =
        zcvid_sxii_treesurg_z2_mis_scratch(N_ts, eu, ev, e, rank, dec_fast, scratch, req_scr);
    g_track_heap = false;
    assert(g_heap_alloc_calls == 0ULL);
    zcvid_sxii_treesurg_z2_mis(N_ts, eu, ev, e, rank, dec_ref);
    assert(memcmp(dec_fast, dec_ref, N_ts) == 0);
    assert(st_1080.rounds >= 1U && st_1080.shrink_bound_ok);
    verify_dag_mis(N_ts, eu, ev, e, rank, dec_fast);
  }

  free(dec_ref);
  free(dec_fast);
  free(rank);
  free(ev);
  free(eu);
  free(scratch);
  printf("[TEST] Problem #5 TreeSurg 100%% bit-exactness + 0-malloc (1000+ forests + 1080p CTU)... PASSED\n");
}

static double approx_lambda_max_sym(const double *M, size_t n) {
  double x[64], y[64];
  for (size_t i = 0U; i < n; ++i) x[i] = 1.0 / sqrt((double)n);
  double lam = 0.0;
  for (int it = 0; it < 64; ++it) {
    double nrm2 = 0.0;
    for (size_t i = 0U; i < n; ++i) {
      double acc = 0.0;
      for (size_t j = 0U; j < n; ++j) acc += M[i * n + j] * x[j];
      y[i] = acc;
      nrm2 += acc * acc;
    }
    double ray = 0.0;
    for (size_t i = 0U; i < n; ++i) ray += x[i] * y[i];
    lam = ray;
    double nrm = sqrt(nrm2);
    if (nrm < 1e-30) break;
    for (size_t i = 0U; i < n; ++i) x[i] = y[i] / nrm;
  }
  return lam;
}

static void test_collatz_wielandt_ug_and_csr_parity(void) {
  uint32_t rng = 0x5555AAAAU;

  /* 1. 250 random nonnegative symmetric PSD matrices (0 <= M < I) + zero-malloc check */
  for (uint32_t tc = 0U; tc < 250U; ++tc) {
    size_t n = 4U + (tc % 20U);
    double M[64 * 64];
    double b[64];
    uint64_t adj_mask[64];
    memset(M, 0, sizeof(M));
    memset(adj_mask, 0, sizeof(adj_mask));

    size_t groups = 2U + (tc % 3U);
    uint8_t grp[64];
    for (size_t i = 0U; i < n; ++i) {
      grp[i] = (uint8_t)(i % groups);
      b[i] = 2.0 + 0.1 * (double)(xs32(&rng) % 10U);
    }
    for (size_t i = 0U; i < n; ++i) {
      for (size_t j = 0U; j < n; ++j) {
        if (grp[i] == grp[j]) {
          M[i * n + j] += 0.03;
          if (i != j) adj_mask[i] |= (1ULL << j);
        }
      }
    }
    for (size_t p = 0U; p < n; ++p) {
      size_t u = xs32(&rng) % n;
      size_t v = xs32(&rng) % n;
      double w = 0.002 * (double)(1U + (xs32(&rng) % 10U));
      M[u * n + u] += w;
      M[v * n + v] += w;
      M[u * n + v] += w;
      M[v * n + u] += w;
    }

    double lam_exact = approx_lambda_max_sym(M, n);

    g_heap_alloc_calls = 0ULL;
    g_track_heap = true;
    zcvid_sxii_ug_cert_t ucert =
        zcvid_sxii_project_ug_and_certify(M, b, adj_mask, n, NULL, NULL);
    g_track_heap = false;
    assert(g_heap_alloc_calls == 0ULL);
    assert(ucert.rho_upper >= lam_exact - 1e-12);

    /* CSR parity via zc_math_link_ctrl_certify_csr -> zc_kv_certify_coupled_ug */
    uint32_t adj_off[65];
    uint32_t adj_nbr[64 * 64];
    adj_off[0] = 0U;
    uint32_t ep = 0U;
    for (size_t i = 0U; i < n; ++i) {
      for (size_t j = 0U; j < n; ++j) {
        if ((adj_mask[i] >> j) & 1ULL) adj_nbr[ep++] = (uint32_t)j;
      }
      adj_off[i + 1U] = ep;
    }
    zc_kv_coupled_cert_t csr_cert = zc_math_link_ctrl_certify_csr(
        M, b, NULL, 0.0, adj_off, adj_nbr, n, NULL, NULL);
    assert(fabs(ucert.rho_upper - csr_cert.rho_upper) < 1e-12);
    assert(fabs(ucert.r_l2_ug - csr_cert.r_l2_ug) < 1e-12);
    assert(fabs(ucert.pythag_residual - csr_cert.pythag_residual) < 1e-12);
    assert(ucert.num_components == csr_cert.num_components);
    if (ucert.rho_upper < 1.0 - 1e-12) {
      assert(fabs(ucert.pert_bound_l2 - csr_cert.pert_bound_l2) < 1e-9);
    }
  }

  /* 2. Boundary rho >= 1.0 -> must report pert_bound_l2 == 1e300, fixed_point_certified == false */
  {
    double M1[4 * 4];
    for (size_t i = 0U; i < 4U; ++i) {
      for (size_t j = 0U; j < 4U; ++j) M1[i * 4U + j] = 0.25;
    }
    double b1[4] = {2.0, 1.0, 2.5, 0.5};
    uint64_t adj1[4] = {0x2ULL, 0x1ULL, 0x8ULL, 0x4ULL};
    zcvid_sxii_ug_cert_t uc1 = zcvid_sxii_project_ug_and_certify(M1, b1, adj1, 4U, NULL, NULL);
    assert(uc1.rho_upper >= 1.0 - 1e-12);
    assert(uc1.pert_bound_l2 >= 1e299);
    assert(uc1.fixed_point_certified == false);
  }

  /* 2b. Singular / near-singular (I - M_bar * diag(cnt_s)) regression probes */
  {
    /* Probe A: N=1, M=[[1.0]] */
    double M_s1[1] = {1.0};
    double b_s1[1] = {1.5};
    uint64_t adj_s1[1] = {0ULL};
    double x_u1[1] = {42.0};
    g_heap_alloc_calls = 0ULL;
    g_track_heap = true;
    zcvid_sxii_ug_cert_t c_s1 = zcvid_sxii_project_ug_and_certify(M_s1, b_s1, adj_s1, 1U, NULL, x_u1);
    g_track_heap = false;
    assert(g_heap_alloc_calls == 0ULL);
    assert(c_s1.rho_upper >= 1.0 - 1e-12);
    assert(c_s1.pert_bound_l2 >= 1e299);
    assert(c_s1.fixed_point_certified == false);
    assert(x_u1[0] == 0.0);

    /* Probe B: N=8 and N=64, M=I */
    const size_t id_sizes[2] = {8U, 64U};
    for (size_t s = 0U; s < 2U; ++s) {
      size_t n_id = id_sizes[s];
      double M_id[64 * 64];
      double b_id[64];
      uint64_t adj_id[64];
      double x_uid[64];
      memset(M_id, 0, sizeof(M_id));
      memset(adj_id, 0, sizeof(adj_id));
      for (size_t i = 0U; i < n_id; ++i) {
        M_id[i * n_id + i] = 1.0;
        b_id[i] = 1.0 + 0.05 * (double)i;
        x_uid[i] = 99.0;
      }
      g_heap_alloc_calls = 0ULL;
      g_track_heap = true;
      zcvid_sxii_ug_cert_t c_id = zcvid_sxii_project_ug_and_certify(M_id, b_id, adj_id, n_id, NULL, x_uid);
      g_track_heap = false;
      assert(g_heap_alloc_calls == 0ULL);
      assert(c_id.rho_upper >= 1.0 - 1e-12);
      assert(c_id.pert_bound_l2 >= 1e299);
      assert(c_id.fixed_point_certified == false);
      for (size_t i = 0U; i < n_id; ++i) assert(x_uid[i] == 0.0);
    }

    /* Probe C: N=4, M=diag(1.0 - 1e-15) (near-singular pivot < 1e-14) */
    double M_ns[4 * 4];
    double b_ns[4] = {1.0, 2.0, 3.0, 4.0};
    uint64_t adj_ns[4] = {0ULL, 0ULL, 0ULL, 0ULL};
    double x_uns[4] = {7.0, 7.0, 7.0, 7.0};
    memset(M_ns, 0, sizeof(M_ns));
    for (size_t i = 0U; i < 4U; ++i) M_ns[i * 4U + i] = 1.0 - 1e-15;
    g_heap_alloc_calls = 0ULL;
    g_track_heap = true;
    zcvid_sxii_ug_cert_t c_ns = zcvid_sxii_project_ug_and_certify(M_ns, b_ns, adj_ns, 4U, NULL, x_uns);
    g_track_heap = false;
    assert(g_heap_alloc_calls == 0ULL);
    assert(c_ns.rho_upper >= (1.0 - 1e-15) - 1e-12);
    assert(c_ns.pert_bound_l2 >= 1e299);
    assert(c_ns.fixed_point_certified == false);
    for (size_t i = 0U; i < 4U; ++i) assert(x_uns[i] == 0.0);

    /* Probe D: N=8 mixed-sign M[i][i]=0.3 / off-diagonal +-0.1 (exact lambda_max=1.0) */
    double M_ms[8 * 8];
    double b_ms[8] = {1.5, 1.4, 1.3, 1.2, 1.1, 1.0, 0.9, 0.8};
    uint64_t adj_ms[8] = {0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL};
    double x_ums[8] = {5.0, 5.0, 5.0, 5.0, 5.0, 5.0, 5.0, 5.0};
    for (size_t i = 0U; i < 8U; ++i) {
      double si = (i < 4U) ? 1.0 : -1.0;
      for (size_t j = 0U; j < 8U; ++j) {
        double sj = (j < 4U) ? 1.0 : -1.0;
        M_ms[i * 8U + j] = ((i == j) ? 0.2 : 0.0) + 0.1 * si * sj;
      }
    }
    g_heap_alloc_calls = 0ULL;
    g_track_heap = true;
    zcvid_sxii_ug_cert_t c_ms = zcvid_sxii_project_ug_and_certify(M_ms, b_ms, adj_ms, 8U, NULL, x_ums);
    g_track_heap = false;
    assert(g_heap_alloc_calls == 0ULL);
    assert(c_ms.rho_upper >= 1.0 - 1e-12);
    assert(c_ms.pert_bound_l2 >= 1e299);
    assert(c_ms.fixed_point_certified == false);
    for (size_t i = 0U; i < 8U; ++i) assert(x_ums[i] == 0.0);

    /* Probe E: N=4, M=0.5*11^T with 2 x K_2 (exact lambda_max=2.0) */
    double M_k2[4 * 4];
    for (size_t i = 0U; i < 4U; ++i) {
      for (size_t j = 0U; j < 4U; ++j) M_k2[i * 4U + j] = 0.5;
    }
    double b_k2[4] = {2.0, 1.0, 2.5, 0.5};
    uint64_t adj_k2[4] = {0x2ULL, 0x1ULL, 0x8ULL, 0x4ULL};
    double x_uk2[4] = {3.0, 3.0, 3.0, 3.0};
    g_heap_alloc_calls = 0ULL;
    g_track_heap = true;
    zcvid_sxii_ug_cert_t c_k2 = zcvid_sxii_project_ug_and_certify(M_k2, b_k2, adj_k2, 4U, NULL, x_uk2);
    g_track_heap = false;
    assert(g_heap_alloc_calls == 0ULL);
    assert(c_k2.rho_upper >= 2.0 - 1e-12);
    assert(c_k2.pert_bound_l2 >= 1e299);
    assert(c_k2.fixed_point_certified == false);
    for (size_t i = 0U; i < 4U; ++i) assert(x_uk2[i] == 0.0);
  }

  /* 3. Zero-malloc zc_math_link_ctrl_step trace -> 0 Lyapunov violations, ug_cert_hits > 0 */
  {
    zc_math_link_ctrl_t ctrl;
    zc_math_link_ctrl_init(&ctrl, 25000000U, 4U, true, 0ULL);
    g_heap_alloc_calls = 0ULL;
    g_track_heap = true;
    for (uint32_t t = 0U; t < 120U; ++t) {
      uint64_t now = (uint64_t)t * 100000ULL;
      zc_math_link_ctrl_on_rtt(&ctrl, (t >= 40U && t < 80U) ? 8.0 : 2.5);
      if (t >= 40U && t < 60U) zc_math_link_ctrl_on_nack(&ctrl, 2U, now);
      uint8_t fec = 0U;
      (void)zc_math_link_ctrl_step(&ctrl, now, (uint64_t)(t + 1U) * 200ULL,
                                   400000ULL, 370000ULL, &fec);
    }
    g_track_heap = false;
    assert(g_heap_alloc_calls == 0ULL);
    assert(ctrl.lyap_violations == 0ULL);
    assert(ctrl.ug_cert_hits > 0ULL);
    assert(ctrl.ug_cert_total > 0ULL);
  }

  printf("[TEST] Problem #4 Collatz-Wielandt U_G + CSR parity + zero-malloc controller... PASSED\n");
}

static void test_stack_alloc_and_compact_tree(void) {
  _Alignas(64) uint8_t arena_buf[65536];
  ZcStackAlloc alloc;
  g_heap_alloc_calls = 0ULL;
  g_track_heap = true;
  zc_stack_alloc_init(&alloc, arena_buf, sizeof(arena_buf), true);
  ZcAllocRef r1 = zc_stack_alloc(&alloc, 1024U);
  ZcAllocRef r2 = zc_stack_alloc(&alloc, 2048U);
  ZcAllocRef r3 = zc_stack_alloc(&alloc, 4096U);
  assert(!zc_alloc_is_null(r1) && !zc_alloc_is_null(r2) && !zc_alloc_is_null(r3));
  ZcAllocTelemetry tel_peak = zc_stack_alloc_telemetry(&alloc);
  assert(tel_peak.empirical_ratio_blk == 1.0);
  assert(zc_stack_free(&alloc, r3));
  assert(zc_stack_free(&alloc, r2));
  assert(zc_stack_free(&alloc, r1));
  ZcAllocTelemetry tel_end = zc_stack_alloc_telemetry(&alloc);
  assert(tel_end.live_blk_bytes == 0U && tel_end.lifo_fast_frees == 3U);

  /* Build 3-level CTU tree (1 + 4 + 16 + 64 = 85 nodes) in ZcCompactTree */
  ZcCompactTree ct;
  zc_compact_init_root(&ct);
  uint32_t l1_ids[4], l2_ids[16];
  for (uint32_t i = 0U; i < 4U; ++i) {
    l1_ids[i] = zc_compact_insert_leaf(&ct, 1U, i);
    assert(l1_ids[i] != ZC_COMPACT_NULL_NODE);
  }
  for (uint32_t i = 0U; i < 4U; ++i) {
    for (uint32_t c = 0U; c < 4U; ++c) {
      l2_ids[i * 4U + c] = zc_compact_insert_leaf(&ct, l1_ids[i], c);
      assert(l2_ids[i * 4U + c] != ZC_COMPACT_NULL_NODE);
    }
  }
  for (uint32_t j = 0U; j < 16U; ++j) {
    for (uint32_t k = 0U; k < 4U; ++k) {
      assert(zc_compact_insert_leaf(&ct, l2_ids[j], k) != ZC_COMPACT_NULL_NODE);
    }
  }
  assert(ct.num_nodes == 85U);
  assert(zc_compact_verify_invariants(&ct));
  assert(zc_compact_degree(&ct, 1U) == 4U);
  for (uint32_t j = 0U; j < 16U; ++j) {
    assert(zc_compact_degree(&ct, l2_ids[j]) == 4U);
    uint32_t ch0 = zc_compact_child(&ct, l2_ids[j], 0U);
    assert(zc_compact_parent(&ct, ch0) == l2_ids[j]);
  }
  g_track_heap = false;
  assert(g_heap_alloc_calls == 0ULL);

  printf("[TEST] Problems #9/#10 ZcStackAlloc (LIFO ratio=1.000) + ZcCompactTree (85 nodes, 0 malloc)... PASSED\n");
}

int main(void) {
  test_treesurg_equivalence_and_zero_malloc();
  test_collatz_wielandt_ug_and_csr_parity();
  test_stack_alloc_and_compact_tree();
  printf("=== ALL M5 ZCMATH INTEGRATION TESTS PASSED ===\n");
  return 0;
}
