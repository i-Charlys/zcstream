/*
 * zcvid_kv_cert.h - Problem #4: Microsecond Geometric Invalidation Certificate
 *                   for Nonlinear KV-Caches (C11 + Optional AVX2)
 *
 * Bridges zcmath Theorem XI.3 (exact R_inf & R_2 isotonic star-cone stability
 * radii of non-convex greedy chambers U_{S*}) and Tool 8 (orthogonal Frobenius
 * projection M_U = P_G M P_G onto the uniqueness manifold U_G & inversion-free
 * l_2 stability certificate) to nonlinear tree/DAG KV-caches (CacheBlend,
 * UlaCache, SeKV, ggml / llama.cpp).
 *
 * Key mathematical guarantees (zero false skip positives):
 *   1. O(d) Per-Block Centroid-Pythagoras Decomposition (zero key-scan on hit):
 *        k_{b,j} = mu_b + e_{b,j},   sum_j e_{b,j} = 0  ==>  <1, e_b> = 0.
 *      For query shift dq = q' - q and block key perturbation ||dk_{b,j}||_2 <= dK_b:
 *        c_b   = s * <dq, mu_b>
 *        eta_b = s * (||dq||_2 * rho_b + ||q'||_2 * dK_b)
 *      Every token score in block b is provably trapped in [y_{b,j}+c_b-eta_b, y_{b,j}+c_b+eta_b],
 *      and the mean-shifted l_2 block norm satisfies the exact orthogonal Pythagoras bound:
 *        ||y'_b - y_b - c_bar * 1||_2 <= sqrt(L_b*(c_b - c_bar)^2 + s^2*||dq||_2^2*V_b) + s*||q'||_2*F_b.
 *   2. Exact Global & Per-Block Top-k Certificates:
 *        - Directional Top-k:  L_{S*} > U_{\bar{S*}}  ==>  TopK(y') == S* (exact).
 *        - Per-block skip:     unchosen block b with y_{b,max} + c_b + eta_b < L_{S*}
 *                              cannot enter TopK(y') even if other blocks swap!
 *        - Theorem XI.3 R_inf: eps_inf < R_inf(y; G)  ==>  y' in U_{S*}.
 *        - Theorem XI.3 R_2:   B_2(dq, dK) < R_2(y; G) ==> y' in U_{S*}.
 *   3. Coupled Nonlinear KV-Cache (Tool 8 + Theorem XI.3, ZERO n x n inversion):
 *      For x' = H_G(M x' + b + db) with 0 <= M <= rho*I < I and M_U = P_G M P_G:
 *        ||(M - M_U) x*_U + db||_2 < (1 - rho) * R_2(y*_U; G)
 *      guarantees S* remains an exact fixed point of (M, b + db).
 *
 * Strict C11 compliance:
 *   - Flat _Alignas(32) byte arenas, opaque typed offsets (zc_kv_block_ref_t,
 *     zc_kv_vec_ref_t), strict-aliasing-safe memcpy loads/stores (zero raw
 *     struct casts on uint8_t[]), zero mutable globals, optional AVX2 path with
 *     exact scalar fallback.
 */

#ifndef ZCVID_KV_CERT_H
#define ZCVID_KV_CERT_H

#include <math.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * 1. Opaque Typed Offset Handles & Flat Arena Layout (Strict Aliasing Safe)
 * ========================================================================= */

typedef struct {
    int32_t off; /* Byte offset into block metadata arena, or -1 for root/none */
} zc_kv_block_ref_t;

typedef struct {
    uint32_t off; /* Byte offset into aligned centroid arena */
} zc_kv_vec_ref_t;

#define ZC_KV_BLOCK_NONE ((zc_kv_block_ref_t){ -1 })

typedef enum {
    ZC_KV_DECISION_RECOMPUTE    = 0u, /* Must evaluate block keys */
    ZC_KV_DECISION_SKIP_OUTSIDE = 1u, /* Certified: 0 tokens can enter Top-k */
    ZC_KV_DECISION_CERT_INSIDE  = 2u, /* Certified: all tokens stay in Top-k */
    ZC_KV_DECISION_SKIP_GLOBAL  = 3u  /* Certified: entire chamber U_{S*} preserved */
} zc_kv_block_decision_t;

/* Fixed-size descriptor serialized via memcpy into the flat metadata buffer. */
typedef struct {
    zc_kv_block_ref_t parent_ref;     /* Nonlinear DAG/tree parent block byte offset */
    zc_kv_vec_ref_t   centroid_ref;   /* Centroid mu_b byte offset in centroid arena */
    uint32_t          block_id;
    uint32_t          token_start;    /* First token index in [0, total_tokens) */
    uint32_t          token_count;    /* L_b = number of keys in block b */
    uint32_t          selected_count; /* |S* cap I_b| */
    double            radius_key;     /* rho_b = max_j ||k_{b,j} - mu_b||_2 */
    double            var_key;        /* V_b   = sum_j ||k_{b,j} - mu_b||_2^2 */
    double            max_key_norm;   /* max_j ||k_{b,j}||_2 */
    double            y_sel_min;      /* min_{j in S* cap I_b} y_{b,j}, or +1e300 */
    double            y_unsel_max;    /* max_{j in I_b \ S*} y_{b,j}, or -1e300 */
} zc_kv_block_meta_t;

typedef struct {
    uint8_t *meta_arena;       /* Flat byte buffer holding zc_kv_block_meta_t[] */
    size_t   meta_arena_bytes;
    uint8_t *vec_arena;        /* Flat byte buffer holding centroids mu_b[d] */
    size_t   vec_arena_bytes;
    uint32_t num_blocks;
    uint32_t total_tokens;
    uint32_t dim;
    uint32_t top_k;
    double   inv_sqrt_d;       /* Attention logit scale 1 / sqrt(d) */
    double   r_inf_topk;       /* Exact Theorem XI.3 Top-k l_inf radius */
    double   r_l2_topk;        /* Exact Theorem XI.3 Top-k l_2 radius */
    double   y_kth;            /* Baseline k-th largest score y_{(k)} */
    double   y_k1th;           /* Baseline (k+1)-th largest score y_{(k+1)} */
    zc_kv_vec_ref_t base_q_ref;/* Byte offset of cached baseline query q in vec_arena */
} zc_kv_cache_t;

/* Strict-aliasing-safe memcpy accessors (ZERO raw pointer casts on uint8_t[]). */
static inline zc_kv_block_meta_t zc_kv_load_meta(const zc_kv_cache_t *c, uint32_t b) {
    zc_kv_block_meta_t m;
    size_t off = (size_t)b * sizeof(zc_kv_block_meta_t);
    memcpy(&m, c->meta_arena + off, sizeof(zc_kv_block_meta_t));
    return m;
}

static inline void zc_kv_store_meta(zc_kv_cache_t *c, uint32_t b, const zc_kv_block_meta_t *m) {
    size_t off = (size_t)b * sizeof(zc_kv_block_meta_t);
    memcpy(c->meta_arena + off, m, sizeof(zc_kv_block_meta_t));
}

static inline zc_kv_block_ref_t zc_kv_block_ref_of(uint32_t b) {
    zc_kv_block_ref_t r;
    r.off = (int32_t)((size_t)b * sizeof(zc_kv_block_meta_t));
    return r;
}

static inline bool zc_kv_load_meta_by_ref(
    const zc_kv_cache_t *c,
    zc_kv_block_ref_t ref,
    zc_kv_block_meta_t *out_m) {
    if (!c || !out_m || ref.off < 0) return false;
    size_t off = (size_t)ref.off;
    if (off + sizeof(zc_kv_block_meta_t) > c->meta_arena_bytes) return false;
    memcpy(out_m, c->meta_arena + off, sizeof(zc_kv_block_meta_t));
    return true;
}

static inline size_t zc_kv_required_meta_bytes(uint32_t num_blocks) {
    return (size_t)num_blocks * sizeof(zc_kv_block_meta_t);
}

static inline size_t zc_kv_required_vec_bytes(uint32_t num_blocks, uint32_t dim) {
    /* Space for num_blocks centroids + 1 cached baseline query q (32B aligned stride) */
    size_t row_bytes = (size_t)dim * sizeof(double);
    size_t aligned_row = (row_bytes + 31u) & ~(size_t)31u;
    return ((size_t)num_blocks + 1u) * aligned_row;
}

static inline size_t zc_kv_vec_stride_bytes(uint32_t dim) {
    size_t row_bytes = (size_t)dim * sizeof(double);
    return (row_bytes + 31u) & ~(size_t)31u;
}

/* =========================================================================
 * 2. AVX2 + Exact Scalar Vector Primitives (Chunked Strict-Aliasing Loads)
 * ========================================================================= */

static inline double zc_kv_dot_scalar(const double *a, const double *b, size_t d) {
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
    size_t i = 0u;
    for (; i + 4u <= d; i += 4u) {
        s0 += a[i + 0u] * b[i + 0u];
        s1 += a[i + 1u] * b[i + 1u];
        s2 += a[i + 2u] * b[i + 2u];
        s3 += a[i + 3u] * b[i + 3u];
    }
    double sum = (s0 + s1) + (s2 + s3);
    for (; i < d; ++i) sum += a[i] * b[i];
    return sum;
}

static inline double zc_kv_dot_avx2(const double *a, const double *b, size_t d) {
#if defined(__AVX2__)
    __m256d acc = _mm256_setzero_pd();
    size_t i = 0u;
    for (; i + 4u <= d; i += 4u) {
        __m256d va = _mm256_loadu_pd(a + i);
        __m256d vb = _mm256_loadu_pd(b + i);
        acc = _mm256_add_pd(acc, _mm256_mul_pd(va, vb));
    }
    double lanes[4];
    _mm256_storeu_pd(lanes, acc);
    double sum = (lanes[0] + lanes[1]) + (lanes[2] + lanes[3]);
    for (; i < d; ++i) sum += a[i] * b[i];
    return sum;
#else
    return zc_kv_dot_scalar(a, b, d);
#endif
}

static inline double zc_kv_dot_vec_arena(
    const double *q_vec,
    const uint8_t *vec_arena,
    zc_kv_vec_ref_t ref,
    size_t d,
    bool use_avx2) {
    /* Strict-aliasing-safe chunked memcpy into stack-aligned double buffer. */
    alignas(32) double tmp[64];
    double total = 0.0;
    size_t i = 0u;
    while (i < d) {
        size_t chunk = d - i;
        if (chunk > 64u) chunk = 64u;
        memcpy(tmp, vec_arena + ref.off + i * sizeof(double), chunk * sizeof(double));
        total += use_avx2 ? zc_kv_dot_avx2(q_vec + i, tmp, chunk)
                          : zc_kv_dot_scalar(q_vec + i, tmp, chunk);
        i += chunk;
    }
    return total;
}

static inline double zc_kv_norm2_sq(const double *a, size_t d, bool use_avx2) {
    return use_avx2 ? zc_kv_dot_avx2(a, a, d) : zc_kv_dot_scalar(a, a, d);
}

static inline double zc_kv_sub_norm2_sq(
    const double *a,
    const double *b,
    size_t d,
    bool use_avx2) {
#if defined(__AVX2__)
    if (use_avx2) {
        __m256d acc = _mm256_setzero_pd();
        size_t i = 0u;
        for (; i + 4u <= d; i += 4u) {
            __m256d diff = _mm256_sub_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(b + i));
            acc = _mm256_add_pd(acc, _mm256_mul_pd(diff, diff));
        }
        double lanes[4];
        _mm256_storeu_pd(lanes, acc);
        double sum = (lanes[0] + lanes[1]) + (lanes[2] + lanes[3]);
        for (; i < d; ++i) {
            double df = a[i] - b[i];
            sum += df * df;
        }
        return sum;
    }
#else
    (void)use_avx2;
#endif
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
    size_t i = 0u;
    for (; i + 4u <= d; i += 4u) {
        double d0 = a[i + 0u] - b[i + 0u];
        double d1 = a[i + 1u] - b[i + 1u];
        double d2 = a[i + 2u] - b[i + 2u];
        double d3 = a[i + 3u] - b[i + 3u];
        s0 += d0 * d0;
        s1 += d1 * d1;
        s2 += d2 * d2;
        s3 += d3 * d3;
    }
    double sum = (s0 + s1) + (s2 + s3);
    for (; i < d; ++i) {
        double df = a[i] - b[i];
        sum += df * df;
    }
    return sum;
}

/* =========================================================================
 * 3. Deterministic Descending Sort & Theorem XI.3 Exact Isotonic Radii
 * ========================================================================= */

static inline bool zc_kv_score_before(uint32_t a, uint32_t b, const double *y) {
    return (y[a] > y[b]) || (y[a] == y[b] && a < b);
}

static inline void zc_kv_sort_desc_idx(
    uint32_t *order,
    uint32_t *tmp,
    const double *y,
    size_t n) {
    if (n <= 1u) return;
    uint32_t *src = order;
    uint32_t *dst = tmp;
    for (size_t width = 1u; width < n; width <<= 1u) {
        for (size_t left = 0u; left < n; left += 2u * width) {
            size_t mid = left + width;
            if (mid > n) mid = n;
            size_t right = left + 2u * width;
            if (right > n) right = n;
            size_t i = left, j = mid, k = left;
            while (i < mid && j < right) {
                if (zc_kv_score_before(src[i], src[j], y)) dst[k++] = src[i++];
                else                                       dst[k++] = src[j++];
            }
            while (i < mid)   dst[k++] = src[i++];
            while (j < right) dst[k++] = src[j++];
        }
        uint32_t *sw = src;
        src = dst;
        dst = sw;
    }
    if (src != order) memcpy(order, src, n * sizeof(uint32_t));
}

/* Exact Theorem XI.3 isotonic star-cone projection for a single unchosen vertex v
 * with k blockers whose scores are sorted descending in bvals[0..k-1]. */
static inline double zc_kv_isotonic_star_cone_sq(
    double y_v,
    const double *bvals_desc,
    size_t k,
    uint32_t *out_active_m,
    double *out_pooled_mean) {
    if (k == 0u) {
        if (out_active_m) *out_active_m = 0u;
        if (out_pooled_mean) *out_pooled_mean = y_v;
        return 0.0;
    }
    if (bvals_desc[0] <= y_v) {
        if (out_active_m) *out_active_m = 1u;
        if (out_pooled_mean) *out_pooled_mean = y_v;
        return 0.0;
    }
    double pref = y_v;
    size_t chosen_m = 1u;
    double chosen_mean = 0.5 * (y_v + bvals_desc[0]);
    for (size_t m = 1u; m <= k; ++m) {
        pref += bvals_desc[m - 1u];
        double mean_m = pref / (double)(m + 1u);
        bool ok_hi = (bvals_desc[m - 1u] > mean_m);
        bool ok_lo = (m == k) || (mean_m >= bvals_desc[m]);
        if (ok_hi && ok_lo) {
            chosen_m = m;
            chosen_mean = mean_m;
            break;
        }
    }
    double d2 = (y_v - chosen_mean) * (y_v - chosen_mean);
    for (size_t j = 0u; j < chosen_m; ++j) {
        double df = bvals_desc[j] - chosen_mean;
        d2 += df * df;
    }
    if (out_active_m) *out_active_m = (uint32_t)chosen_m;
    if (out_pooled_mean) *out_pooled_mean = chosen_mean;
    return d2;
}

typedef struct {
    size_t   mis_size;
    double   r_inf;
    double   r_l2;
    uint32_t r_l2_vertex;
    uint32_t r_l2_active_blockers;
    double   r_l2_pooled_mean;
} zc_kv_graph_radii_t;

/* Computes exact greedy MIS S* and Theorem XI.3 R_inf, R_2 on CSR graph G. */
static inline zc_kv_graph_radii_t zc_kv_exact_graph_radii(
    const double *y,
    const uint32_t *adj_off,
    const uint32_t *adj_nbr,
    size_t n,
    uint8_t *out_in_mis) {
    zc_kv_graph_radii_t res;
    memset(&res, 0, sizeof(res));
    if (n == 0u || !y || !adj_off) return res;

    uint32_t *order = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint32_t *tmp   = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint8_t  *blk   = (uint8_t *)calloc(n, 1u);
    uint8_t  *in_s  = out_in_mis ? out_in_mis : (uint8_t *)malloc(n);
    if (!order || !tmp || !blk || !in_s) {
        free(order); free(tmp); free(blk);
        if (!out_in_mis) free(in_s);
        return res;
    }

    for (size_t i = 0u; i < n; ++i) {
        order[i] = (uint32_t)i;
        in_s[i] = 0u;
    }
    zc_kv_sort_desc_idx(order, tmp, y, n);

    size_t mis_cnt = 0u;
    for (size_t i = 0u; i < n; ++i) {
        uint32_t v = order[i];
        if (!blk[v]) {
            in_s[v] = 1u;
            mis_cnt++;
            for (uint32_t e = adj_off[v]; e < adj_off[v + 1u]; ++e) {
                blk[adj_nbr[e]] = 1u;
            }
        }
    }
    res.mis_size = mis_cnt;

    size_t max_deg = 1u;
    for (size_t v = 0u; v < n; ++v) {
        size_t dg = (size_t)(adj_off[v + 1u] - adj_off[v]);
        if (dg > max_deg) max_deg = dg;
    }
    double *bvals = (double *)malloc(max_deg * sizeof(double));
    if (!bvals) {
        free(order); free(tmp); free(blk);
        if (!out_in_mis) free(in_s);
        return res;
    }

    double best_rinf = 1e300;
    double best_r2_sq = 1e300;
    for (size_t v = 0u; v < n; ++v) {
        if (in_s[v]) continue;
        size_t k = 0u;
        for (uint32_t e = adj_off[v]; e < adj_off[v + 1u]; ++e) {
            uint32_t w = adj_nbr[e];
            if (in_s[w]) bvals[k++] = y[w];
        }
        if (k == 0u) continue;
        /* Insertion sort descending (degrees in conflict/KV graphs are small; fallback safe) */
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
        if (ri < 0.0) ri = 0.0;
        if (ri < best_rinf) best_rinf = ri;

        uint32_t act_m = 0u;
        double mean_m = 0.0;
        double d2 = zc_kv_isotonic_star_cone_sq(y[v], bvals, k, &act_m, &mean_m);
        if (d2 < best_r2_sq) {
            best_r2_sq = d2;
            res.r_l2_vertex = (uint32_t)v;
            res.r_l2_active_blockers = act_m;
            res.r_l2_pooled_mean = mean_m;
        }
    }

    res.r_inf = (best_rinf < 1e299) ? best_rinf : 0.0;
    res.r_l2  = (best_r2_sq < 1e299) ? sqrt(best_r2_sq) : 0.0;

    free(bvals); free(order); free(tmp); free(blk);
    if (!out_in_mis) free(in_s);
    return res;
}

/* =========================================================================
 * 4. Nonlinear KV-Cache Builder & Microsecond O(d) Perturbation Certifier
 * ========================================================================= */

/*
 * Builds a flat nonlinear KV-cache summary in caller-owned byte arenas.
 * - keys:          [total_tokens * dim] row-major double array
 * - q_base:        [dim] baseline query vector
 * - block_starts:  [num_blocks + 1] CSR-style token boundaries (block_starts[num_blocks] == total_tokens)
 * - block_parents: [num_blocks] parent block index (or -1 for root in DAG/tree KV-cache); nullable
 * - out_scores:    optional [total_tokens] baseline attention logits y_i = <q, k_i> / sqrt(d)
 * - out_in_topk:   optional [total_tokens] baseline Top-k selection mask (0 or 1)
 */
static inline bool zc_kv_cache_build(
    zc_kv_cache_t *cache,
    uint8_t *meta_arena,
    size_t meta_arena_bytes,
    uint8_t *vec_arena,
    size_t vec_arena_bytes,
    const double *keys,
    const double *q_base,
    uint32_t total_tokens,
    uint32_t dim,
    uint32_t top_k,
    uint32_t num_blocks,
    const uint32_t *block_starts,
    const int32_t *block_parents,
    bool use_avx2,
    double *out_scores,
    uint8_t *out_in_topk) {
    if (!cache || !meta_arena || !vec_arena || !keys || !q_base || !block_starts) return false;
    if (total_tokens == 0u || dim == 0u || num_blocks == 0u) return false;
    if (top_k == 0u || top_k >= total_tokens) return false;
    if (meta_arena_bytes < zc_kv_required_meta_bytes(num_blocks)) return false;
    if (vec_arena_bytes  < zc_kv_required_vec_bytes(num_blocks, dim)) return false;
    if (block_starts[0] != 0u || block_starts[num_blocks] != total_tokens) return false;

    memset(cache, 0, sizeof(*cache));
    cache->meta_arena       = meta_arena;
    cache->meta_arena_bytes = meta_arena_bytes;
    cache->vec_arena        = vec_arena;
    cache->vec_arena_bytes  = vec_arena_bytes;
    cache->num_blocks       = num_blocks;
    cache->total_tokens     = total_tokens;
    cache->dim              = dim;
    cache->top_k            = top_k;
    cache->inv_sqrt_d       = 1.0 / sqrt((double)dim);

    size_t stride = zc_kv_vec_stride_bytes(dim);
    cache->base_q_ref.off = (uint32_t)((size_t)num_blocks * stride);
    memcpy(vec_arena + cache->base_q_ref.off, q_base, (size_t)dim * sizeof(double));

    double   *scores = out_scores ? out_scores : (double *)malloc((size_t)total_tokens * sizeof(double));
    uint8_t  *in_tk  = out_in_topk ? out_in_topk : (uint8_t *)malloc((size_t)total_tokens);
    uint32_t *order  = (uint32_t *)malloc((size_t)total_tokens * sizeof(uint32_t));
    uint32_t *tmp    = (uint32_t *)malloc((size_t)total_tokens * sizeof(uint32_t));
    double   *mu_buf = (double *)malloc((size_t)dim * sizeof(double));
    if (!scores || !in_tk || !order || !tmp || !mu_buf) {
        if (!out_scores) free(scores);
        if (!out_in_topk) free(in_tk);
        free(order); free(tmp); free(mu_buf);
        return false;
    }

    for (uint32_t i = 0u; i < total_tokens; ++i) {
        const double *ki = keys + (size_t)i * (size_t)dim;
        scores[i] = cache->inv_sqrt_d * (use_avx2 ? zc_kv_dot_avx2(q_base, ki, dim)
                                                  : zc_kv_dot_scalar(q_base, ki, dim));
        order[i] = i;
        in_tk[i] = 0u;
    }
    zc_kv_sort_desc_idx(order, tmp, scores, total_tokens);
    for (uint32_t r = 0u; r < top_k; ++r) {
        in_tk[order[r]] = 1u;
    }

    cache->y_kth  = scores[order[top_k - 1u]];
    cache->y_k1th = scores[order[top_k]];
    double gap = cache->y_kth - cache->y_k1th;
    if (gap < 0.0) gap = 0.0;
    cache->r_inf_topk = 0.5 * gap;
    cache->r_l2_topk  = gap * 0.70710678118654752440; /* 1 / sqrt(2) */

    /* Build O(d) geometric summary for every KV block */
    for (uint32_t b = 0u; b < num_blocks; ++b) {
        uint32_t beg = block_starts[b];
        uint32_t end = block_starts[b + 1u];
        uint32_t cnt = (end >= beg) ? (end - beg) : 0u;

        zc_kv_block_meta_t m;
        memset(&m, 0, sizeof(m));
        m.block_id = b;
        m.token_start = beg;
        m.token_count = cnt;
        m.centroid_ref.off = (uint32_t)((size_t)b * stride);
        if (block_parents && block_parents[b] >= 0 && (uint32_t)block_parents[b] < num_blocks) {
            m.parent_ref = zc_kv_block_ref_of((uint32_t)block_parents[b]);
        } else {
            m.parent_ref = ZC_KV_BLOCK_NONE;
        }
        m.y_sel_min   =  1e300;
        m.y_unsel_max = -1e300;

        memset(mu_buf, 0, (size_t)dim * sizeof(double));
        if (cnt > 0u) {
            for (uint32_t j = beg; j < end; ++j) {
                const double *kj = keys + (size_t)j * (size_t)dim;
                for (uint32_t t = 0u; t < dim; ++t) mu_buf[t] += kj[t];
                if (in_tk[j]) {
                    m.selected_count++;
                    if (scores[j] < m.y_sel_min) m.y_sel_min = scores[j];
                } else {
                    if (scores[j] > m.y_unsel_max) m.y_unsel_max = scores[j];
                }
            }
            double inv_cnt = 1.0 / (double)cnt;
            for (uint32_t t = 0u; t < dim; ++t) mu_buf[t] *= inv_cnt;

            double max_r_sq = 0.0;
            double var_sum  = 0.0;
            double max_kn_sq = 0.0;
            for (uint32_t j = beg; j < end; ++j) {
                const double *kj = keys + (size_t)j * (size_t)dim;
                double dsq = zc_kv_sub_norm2_sq(kj, mu_buf, dim, use_avx2);
                double ksq = zc_kv_norm2_sq(kj, dim, use_avx2);
                if (dsq > max_r_sq) max_r_sq = dsq;
                var_sum += dsq;
                if (ksq > max_kn_sq) max_kn_sq = ksq;
            }
            m.radius_key   = sqrt(max_r_sq);
            m.var_key      = var_sum;
            m.max_key_norm = sqrt(max_kn_sq);
        }
        memcpy(vec_arena + m.centroid_ref.off, mu_buf, (size_t)dim * sizeof(double));
        zc_kv_store_meta(cache, b, &m);
    }

    if (!out_scores) free(scores);
    if (!out_in_topk) free(in_tk);
    free(order); free(tmp); free(mu_buf);
    return true;
}

typedef struct {
    bool     chamber_preserved;     /* Sound global guarantee: TopK(y') == S* */
    bool     dir_certified;         /* L_{S*} > U_{\bar{S*}} */
    bool     linf_certified;        /* Theorem XI.3: eps_inf < R_inf */
    bool     l2_certified;          /* Theorem XI.3 + Pythagoras: B_2 < R_2 */
    double   lower_selected;        /* Guaranteed lower bound L_{S*} */
    double   upper_unselected;      /* Guaranteed upper bound U_{\bar{S*}} */
    double   eps_inf_eff;           /* Shift-invariant effective l_inf score bound */
    double   b2_eff;                /* Shift-invariant orthogonal l_2 score bound */
    double   r_inf_used;            /* R_inf threshold tested */
    double   r_l2_used;             /* R_2 threshold tested */
    uint32_t blocks_skipped;        /* Number of blocks soundly skipped/certified */
    uint32_t blocks_recompute;      /* Number of blocks requiring key evaluation */
} zc_kv_cert_result_t;

/*
 * Microsecond O(B * d) geometric invalidation certificate (O(d) per KV block,
 * ZERO key-scan, ZERO matrix inversion).
 *
 * - q_new:           [dim] perturbed query vector q' = q + dq
 * - delta_k_inf:     optional [num_blocks] per-block max_j ||dk_{b,j}||_2 (NULL => 0)
 * - delta_k_frob:    optional [num_blocks] per-block ||dK_b||_F (NULL => sqrt(L_b)*delta_k_inf[b])
 * - custom_r_inf:    if > 0, test Theorem XI.3 R_inf against this value; else cache->r_inf_topk
 * - custom_r_l2:     if > 0, test Theorem XI.3 R_2 against this value; else cache->r_l2_topk
 * - out_decisions:   optional [num_blocks] per-block zc_kv_block_decision_t
 * - scratch_c_b:     optional [num_blocks] caller scratch to avoid malloc (NULL => stack/temp)
 */
static inline zc_kv_cert_result_t zc_kv_certify_perturbation(
    const zc_kv_cache_t *cache,
    const double *q_new,
    const double *delta_k_inf,
    const double *delta_k_frob,
    double custom_r_inf,
    double custom_r_l2,
    bool use_avx2,
    uint8_t *out_decisions,
    double *scratch_c_b,
    double *scratch_eta_b) {
    zc_kv_cert_result_t res;
    memset(&res, 0, sizeof(res));
    if (!cache || !q_new || cache->num_blocks == 0u || cache->dim == 0u) return res;

    const uint32_t B = cache->num_blocks;
    const uint32_t d = cache->dim;
    const double   s = cache->inv_sqrt_d;

    /* Stack fast-path for typical head dims d <= 256 and B <= 1024 -> ZERO malloc! */
    alignas(32) double dq_stack[256];
    double cb_stack[1024];
    double et_stack[1024];
    double *dq   = (d <= 256u) ? dq_stack : (double *)malloc((size_t)d * sizeof(double));
    double *cb   = scratch_c_b   ? scratch_c_b   : ((B <= 1024u) ? cb_stack : (double *)malloc((size_t)B * sizeof(double)));
    double *etab = scratch_eta_b ? scratch_eta_b : ((B <= 1024u) ? et_stack : (double *)malloc((size_t)B * sizeof(double)));
    if (!dq || !cb || !etab) {
        if (dq != dq_stack) free(dq);
        if (!scratch_c_b && cb != cb_stack) free(cb);
        if (!scratch_eta_b && etab != et_stack) free(etab);
        return res;
    }

    /* Compute dq = q' - q_base via strict-aliasing-safe chunked memcpy */
    {
        alignas(32) double qb_chunk[64];
        size_t i = 0u;
        while (i < (size_t)d) {
            size_t chunk = (size_t)d - i;
            if (chunk > 64u) chunk = 64u;
            memcpy(qb_chunk, cache->vec_arena + cache->base_q_ref.off + i * sizeof(double),
                   chunk * sizeof(double));
            for (size_t t = 0u; t < chunk; ++t) dq[i + t] = q_new[i + t] - qb_chunk[t];
            i += chunk;
        }
    }

    const double norm_dq_sq = zc_kv_norm2_sq(dq, d, use_avx2);
    const double norm_dq    = sqrt(norm_dq_sq);
    const double norm_qp    = sqrt(zc_kv_norm2_sq(q_new, d, use_avx2));

    /* Pass 1 (O(B * d)): compute c_b, eta_b, directional bounds, and mean shift c_bar */
    double lower_sel   =  1e300;
    double upper_unsel = -1e300;
    double min_lo      =  1e300;
    double max_hi      = -1e300;
    double sum_L_cb    = 0.0;

    for (uint32_t b = 0u; b < B; ++b) {
        zc_kv_block_meta_t m = zc_kv_load_meta(cache, b);
        double dot_dq_mu = zc_kv_dot_vec_arena(dq, cache->vec_arena, m.centroid_ref, d, use_avx2);
        double c_b = s * dot_dq_mu;
        double dk_inf = delta_k_inf ? delta_k_inf[b] : 0.0;
        if (dk_inf < 0.0) dk_inf = 0.0;
        double eta_raw = s * (norm_dq * m.radius_key + norm_qp * dk_inf);
        /* Conservative FP safety margin ensuring 0 false positives under IEEE-754 rounding */
        double fp_pad = 1e-12 * (1.0 + fabs(c_b) + eta_raw + s * norm_qp * m.max_key_norm);
        double eta_b = eta_raw + fp_pad;

        cb[b]   = c_b;
        etab[b] = eta_b;
        sum_L_cb += (double)m.token_count * c_b;

        if (c_b - eta_b < min_lo) min_lo = c_b - eta_b;
        if (c_b + eta_b > max_hi) max_hi = c_b + eta_b;

        if (m.selected_count > 0u) {
            double lo_s = m.y_sel_min + c_b - eta_b;
            if (lo_s < lower_sel) lower_sel = lo_s;
        }
        if (m.selected_count < m.token_count) {
            double hi_u = m.y_unsel_max + c_b + eta_b;
            if (hi_u > upper_unsel) upper_unsel = hi_u;
        }
    }

    /* Pass 2 (O(B)): Orthogonal Pythagoras l_2 bound B_2 around global shift c_bar */
    const double c_bar = sum_L_cb / (double)cache->total_tokens;
    const double s2_dq2 = (s * s) * norm_dq_sq;
    double b2_sq_sum = 0.0;
    for (uint32_t b = 0u; b < B; ++b) {
        zc_kv_block_meta_t m = zc_kv_load_meta(cache, b);
        double dc = cb[b] - c_bar;
        double q_term_sq = (double)m.token_count * (dc * dc) + s2_dq2 * m.var_key;
        double q_term = sqrt(q_term_sq > 0.0 ? q_term_sq : 0.0);
        double fk = 0.0;
        if (delta_k_frob) {
            fk = (delta_k_frob[b] > 0.0) ? delta_k_frob[b] : 0.0;
        } else if (delta_k_inf && delta_k_inf[b] > 0.0) {
            fk = sqrt((double)m.token_count) * delta_k_inf[b];
        }
        double k_term = s * norm_qp * fk;
        double blk_l2 = q_term + k_term + 1e-12 * (1.0 + q_term + k_term);
        b2_sq_sum += blk_l2 * blk_l2;
    }

    const double eps_inf = 0.5 * (max_hi - min_lo);
    const double b2_eff  = sqrt(b2_sq_sum);
    const double r_inf   = (custom_r_inf > 0.0) ? custom_r_inf : cache->r_inf_topk;
    const double r_l2    = (custom_r_l2  > 0.0) ? custom_r_l2  : cache->r_l2_topk;

    res.lower_selected   = lower_sel;
    res.upper_unselected = upper_unsel;
    res.eps_inf_eff      = eps_inf;
    res.b2_eff           = b2_eff;
    res.r_inf_used       = r_inf;
    res.r_l2_used        = r_l2;

    res.dir_certified    = (lower_sel > upper_unsel);
    res.linf_certified   = (r_inf > 0.0) && (eps_inf < r_inf * (1.0 - 1e-12));
    res.l2_certified     = (r_l2  > 0.0) && (b2_eff  < r_l2  * (1.0 - 1e-12));
    bool custom_chamber  = (custom_r_inf > 0.0) || (custom_r_l2 > 0.0);
    res.chamber_preserved = custom_chamber
                                ? (res.linf_certified || res.l2_certified)
                                : (res.dir_certified || res.linf_certified || res.l2_certified);

    /* Pass 3 (O(B)): Per-block sound skip / retention decisions */
    uint32_t skipped = 0u, recomp = 0u;
    for (uint32_t b = 0u; b < B; ++b) {
        zc_kv_block_meta_t m = zc_kv_load_meta(cache, b);
        uint8_t dec = (uint8_t)ZC_KV_DECISION_RECOMPUTE;
        if (res.chamber_preserved) {
            dec = (uint8_t)ZC_KV_DECISION_SKIP_GLOBAL;
        } else if (m.selected_count == 0u && (m.y_unsel_max + cb[b] + etab[b] < lower_sel)) {
            /* Sound proof: all k elements of S* satisfy y'_w >= lower_sel > y'_v for v in block b. */
            dec = (uint8_t)ZC_KV_DECISION_SKIP_OUTSIDE;
        } else if (m.selected_count == m.token_count && (m.y_sel_min + cb[b] - etab[b] > upper_unsel)) {
            /* Sound proof: all N-k elements outside S* satisfy y'_v <= upper_unsel < y'_w for w in block b. */
            dec = (uint8_t)ZC_KV_DECISION_CERT_INSIDE;
        }
        if (dec == (uint8_t)ZC_KV_DECISION_RECOMPUTE) recomp++;
        else skipped++;
        if (out_decisions) out_decisions[b] = dec;
    }
    res.blocks_skipped   = skipped;
    res.blocks_recompute = recomp;

    if (dq != dq_stack) free(dq);
    if (!scratch_c_b && cb != cb_stack) free(cb);
    if (!scratch_eta_b && etab != et_stack) free(etab);
    return res;
}

/* =========================================================================
 * 5. Coupled Nonlinear KV-Cache Certificate (Tool 8 U_G Projection + R_2)
 *    Inversion-free fixed-point stability for x' = H_G(M x' + b + db)
 * ========================================================================= */

typedef struct {
    bool     certified;         /* true iff ||(M - M_U)x*_U + db||_2 < (1 - rho) * R_2(y*_U; G) */
    uint32_t num_components;    /* k connected components of conflict graph G */
    double   rho_upper;         /* Spectral upper bound rho in (lambda_max(M), 1), zero n x n inv */
    double   r_l2_ug;           /* Exact Theorem XI.3 R_2(y*_U; G) */
    double   residual_l2;       /* ||(M - M_U) x*_U + db||_2 (or triangle upper bound) */
    double   pert_bound_l2;     /* residual_l2 / (1 - rho_upper) */
    double   pythag_residual;   /* | ||M - M_U||_F^2 - (||M||_F^2 - ||M_U||_F^2) | */
} zc_kv_coupled_cert_t;

/*
 * Fast O(n^2) inversion-free sound spectral upper bound on lambda_max(M):
 *   - min(Gershgorin, Frobenius) is sound for any symmetric matrix M.
 *   - For symmetric M >= 0, Collatz-Wielandt guarantees for ANY v > 0:
 *       lambda_max(M) <= max_i (M v)_i / v_i
 *     which tightens rapidly in 4 power steps with zero matrix inversion!
 */
static inline double zc_kv_fast_spectral_bound(const double *M, size_t n) {
    double gersh = 0.0;
    double frob_sq = 0.0;
    bool all_nonneg = true;
    for (size_t i = 0u; i < n; ++i) {
        double rsum = 0.0;
        const double *row = M + i * n;
        for (size_t j = 0u; j < n; ++j) {
            double v = row[j];
            if (v < 0.0) all_nonneg = false;
            rsum += fabs(v);
            frob_sq += v * v;
        }
        if (rsum > gersh) gersh = rsum;
    }
    double best = sqrt(frob_sq);
    if (gersh < best) best = gersh;

    if (all_nonneg && n > 0u) {
        double *v  = (double *)malloc(n * sizeof(double));
        double *mv = (double *)malloc(n * sizeof(double));
        if (v && mv) {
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
                double eps_floor = 1e-12;
                for (size_t i = 0u; i < n; ++i) {
                    v[i] = mv[i] * inv_m + eps_floor; /* strictly positive! */
                }
            }
        }
        free(v);
        free(mv);
    }
    return best;
}

/*
 * Tool 8 + Theorem XI.3 coupled nonlinear KV certificate (ZERO n x n inversion!).
 * - M:           [n * n] symmetric PSD contraction (0 <= M < I, M >= 0)
 * - b_base:      [n] baseline KV attention scores (b_base > 0)
 * - delta_b:     optional [n] exact score perturbation vector (NULL => use delta_b_l2_ub)
 * - delta_b_l2_ub: upper bound on ||delta_b||_2 when delta_b == NULL (e.g. from O(d) block scan)
 * - adj_off/nbr: CSR conflict graph G (k connected components)
 * - out_s_star:  optional [n] unique U_G equilibrium support S* = Greedy_G(b_base)
 * - out_x_u:     optional [n] reduced O(k^3) equilibrium vector x*_U
 */
static inline zc_kv_coupled_cert_t zc_kv_certify_coupled_ug(
    const double *M,
    const double *b_base,
    const double *delta_b,
    double delta_b_l2_ub,
    const uint32_t *adj_off,
    const uint32_t *adj_nbr,
    size_t n,
    bool use_avx2,
    uint8_t *out_s_star,
    double *out_x_u) {
    zc_kv_coupled_cert_t res;
    memset(&res, 0, sizeof(res));
    if (n == 0u || !M || !b_base || !adj_off) return res;

    /* 1. Connected components via BFS on CSR graph G */
    uint32_t *comp_id = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint32_t *comp_sz = (uint32_t *)calloc(n, sizeof(uint32_t));
    uint32_t *queue   = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint8_t  *in_s    = out_s_star ? out_s_star : (uint8_t *)malloc(n);
    if (!comp_id || !comp_sz || !queue || !in_s) {
        free(comp_id); free(comp_sz); free(queue);
        if (!out_s_star) free(in_s);
        return res;
    }
    for (size_t i = 0u; i < n; ++i) comp_id[i] = UINT32_MAX;

    uint32_t k = 0u;
    for (size_t s = 0u; s < n; ++s) {
        if (comp_id[s] != UINT32_MAX) continue;
        size_t qh = 0u, qt = 0u;
        comp_id[s] = k;
        comp_sz[k] = 1u;
        queue[qt++] = (uint32_t)s;
        while (qh < qt) {
            uint32_t u = queue[qh++];
            for (uint32_t e = adj_off[u]; e < adj_off[u + 1u]; ++e) {
                uint32_t v = adj_nbr[e];
                if (comp_id[v] == UINT32_MAX) {
                    comp_id[v] = k;
                    comp_sz[k]++;
                    queue[qt++] = v;
                }
            }
        }
        k++;
    }
    res.num_components = k;

    /* 2. Exact orthogonal Frobenius projection M_U = P_G M P_G */
    double *M_bar = (double *)calloc((size_t)k * (size_t)k, sizeof(double));
    double *A     = (double *)malloc((size_t)k * (size_t)(k + 1u) * sizeof(double));
    double *x_U   = (double *)malloc(n * sizeof(double));
    double *y_U   = (double *)malloc(n * sizeof(double));
    uint32_t *cnt_s = (uint32_t *)calloc((size_t)k, sizeof(uint32_t));
    double *sum_b   = (double *)calloc((size_t)k, sizeof(double));
    if (!M_bar || !A || !x_U || !y_U || !cnt_s || !sum_b) {
        free(comp_id); free(comp_sz); free(queue);
        if (!out_s_star) free(in_s);
        free(M_bar); free(A); free(x_U); free(y_U); free(cnt_s); free(sum_b);
        return res;
    }

    for (size_t i = 0u; i < n; ++i) {
        uint32_t ci = comp_id[i];
        const double *row = M + i * n;
        for (size_t j = 0u; j < n; ++j) {
            M_bar[(size_t)ci * k + comp_id[j]] += row[j];
        }
    }
    for (uint32_t r = 0u; r < k; ++r) {
        for (uint32_t c = 0u; c < k; ++c) {
            M_bar[(size_t)r * k + c] /= (double)((size_t)comp_sz[r] * (size_t)comp_sz[c]);
        }
    }

    double f_m = 0.0, f_u = 0.0, f_d = 0.0;
    for (size_t i = 0u; i < n; ++i) {
        uint32_t ci = comp_id[i];
        const double *row = M + i * n;
        for (size_t j = 0u; j < n; ++j) {
            double mv = row[j];
            double mu = M_bar[(size_t)ci * k + comp_id[j]];
            double dv = mv - mu;
            f_m += mv * mv;
            f_u += mu * mu;
            f_d += dv * dv;
        }
    }
    res.pythag_residual = fabs(f_d - (f_m - f_u));

    /* 3. O(k^3) reduced equilibrium on U_G (ZERO n x n inversion!) */
    (void)zc_kv_exact_graph_radii(b_base, adj_off, adj_nbr, n, in_s);
    for (size_t i = 0u; i < n; ++i) {
        if (in_s[i]) {
            cnt_s[comp_id[i]]++;
            sum_b[comp_id[i]] += b_base[i];
        }
    }
    for (uint32_t r = 0u; r < k; ++r) {
        double rhs = 0.0;
        for (uint32_t c = 0u; c < k; ++c) {
            double mb = M_bar[(size_t)r * k + c];
            A[(size_t)r * (k + 1u) + c] = ((r == c) ? 1.0 : 0.0) - mb * (double)cnt_s[c];
            rhs += mb * sum_b[c];
        }
        A[(size_t)r * (k + 1u) + k] = rhs;
    }

    bool solve_ok = true;
    for (uint32_t col = 0u; col < k; ++col) {
        uint32_t piv = col;
        double best = fabs(A[(size_t)col * (k + 1u) + col]);
        for (uint32_t r = col + 1u; r < k; ++r) {
            double av = fabs(A[(size_t)r * (k + 1u) + col]);
            if (av > best) { best = av; piv = r; }
        }
        if (!(best > 1e-14)) { solve_ok = false; break; }
        if (piv != col) {
            for (uint32_t j = col; j <= k; ++j) {
                double t = A[(size_t)col * (k + 1u) + j];
                A[(size_t)col * (k + 1u) + j] = A[(size_t)piv * (k + 1u) + j];
                A[(size_t)piv * (k + 1u) + j] = t;
            }
        }
        double inv_p = 1.0 / A[(size_t)col * (k + 1u) + col];
        for (uint32_t j = col; j <= k; ++j) A[(size_t)col * (k + 1u) + j] *= inv_p;
        for (uint32_t r = 0u; r < k; ++r) {
            if (r == col) continue;
            double fac = A[(size_t)r * (k + 1u) + col];
            if (fac == 0.0) continue;
            for (uint32_t j = col; j <= k; ++j) {
                A[(size_t)r * (k + 1u) + j] -= fac * A[(size_t)col * (k + 1u) + j];
            }
        }
    }

    if (solve_ok) {
        for (size_t i = 0u; i < n; ++i) {
            double alpha = A[(size_t)comp_id[i] * (k + 1u) + k];
            y_U[i] = b_base[i] + alpha;
            x_U[i] = in_s[i] ? y_U[i] : 0.0;
        }
        if (out_x_u) memcpy(out_x_u, x_U, n * sizeof(double));

        /* 4. Exact Theorem XI.3 R_2(y*_U; G) */
        zc_kv_graph_radii_t rad = zc_kv_exact_graph_radii(y_U, adj_off, adj_nbr, n, NULL);
        res.r_l2_ug = rad.r_l2;

        /* 5. Inversion-free spectral bound rho < 1 */
        double rho = zc_kv_fast_spectral_bound(M, n);
        res.rho_upper = rho;

        /* 6. Compute ||(M - M_U) x*_U + delta_b||_2 (AVX2 accelerated row dot) */
        double *sum_x_comp = (double *)calloc((size_t)k, sizeof(double));
        if (sum_x_comp) {
            for (size_t j = 0u; j < n; ++j) sum_x_comp[comp_id[j]] += x_U[j];
            double res_sq = 0.0;
            double dmx_sq = 0.0;
            for (size_t i = 0u; i < n; ++i) {
                double mx_i = use_avx2 ? zc_kv_dot_avx2(M + i * n, x_U, n)
                                       : zc_kv_dot_scalar(M + i * n, x_U, n);
                double mux_i = 0.0;
                uint32_t ci = comp_id[i];
                for (uint32_t c = 0u; c < k; ++c) {
                    mux_i += M_bar[(size_t)ci * k + c] * sum_x_comp[c];
                }
                double dmx_i = mx_i - mux_i;
                dmx_sq += dmx_i * dmx_i;
                double tot_i = dmx_i + (delta_b ? delta_b[i] : 0.0);
                res_sq += tot_i * tot_i;
            }
            free(sum_x_comp);

            double residual = delta_b ? sqrt(res_sq) : (sqrt(dmx_sq) + (delta_b_l2_ub > 0.0 ? delta_b_l2_ub : 0.0));
            res.residual_l2 = residual;
            if (rho < 1.0 - 1e-12) {
                res.pert_bound_l2 = residual / (1.0 - rho);
                res.certified = (res.r_l2_ug > 0.0) &&
                                (res.pert_bound_l2 < res.r_l2_ug * (1.0 - 1e-12));
            } else {
                res.pert_bound_l2 = 1e300;
                res.certified = false;
            }
        }
    }

    free(comp_id); free(comp_sz); free(queue);
    if (!out_s_star) free(in_s);
    free(M_bar); free(A); free(x_U); free(y_U); free(cnt_s); free(sum_b);
    return res;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCVID_KV_CERT_H */
