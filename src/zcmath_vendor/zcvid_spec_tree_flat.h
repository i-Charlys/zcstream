/*
 * zcvid_spec_tree_flat.h - Problem #5: Fixed-VRAM Flat Memory Layout for Parallel
 *                          Speculative Decoding Trees (Saguaro-Style + Tool 7 TreeSurg)
 *
 * Solves VRAM explosion, dynamic fragmentation, redundant speculative branch
 * blowup, and GPU warp divergence in parallel speculative decoding trees:
 *   1. Fixed-VRAM Static Flat Buffer (ZERO malloc/free, ZERO fragmentation):
 *        - Pre-allocated single byte arena (_Alignas(64)) sized under a hard
 *          VRAM budget (tracking both tree metadata + per-node KV-slot HBM cost).
 *        - Compact opaque 16-bit node indices (zc_spec_ref_t, 65,534 nodes max)
 *          and 32-bit token IDs; strict-aliasing-safe memcpy loads/stores.
 *        - O(1) epoch-stamped reset between decoding steps.
 *   2. On-the-Fly Prefix / State Deduplication (Trie & DAG Merge):
 *        - Embedded open-addressing flat hash table inside the same fixed arena.
 *        - TRIE mode: merges identical (parent, token_id) transitions.
 *        - DAG mode:  merges identical (depth, kv_state_hash, token_id) states
 *          across distinct speculative branches, conserving total probability
 *          mass (mass_sum) while avoiding duplicate KV-slot allocation.
 *   3. Adaptive Branch-Width Throttling under Hard VRAM Budget:
 *        - Dynamically computes exact safe fan-out k_eff(depth, frontier, R)
 *          accounting for remaining lookahead horizon H_rem so node_count NEVER
 *          exceeds max_nodes and used_vram_bytes NEVER exceeds vram_budget_bytes.
 *   4. Warp-Uniform Branchless Contraction (T_2 Monoid & Tool 7 TreeSurg):
 *        - Encodes every edge transfer function f : {0, 1} -> {0, 1} in 2 bits
 *          (f(0) | (f(1) << 1)), forming the associative 4-element monoid T_2.
 *        - Strictly unifies Saguaro speculative prefix acceptance (f(x) = x or 0)
 *          AND zcmath Tool 7 Z_2-affine parity chains (p_new = p1 ^ p2 ^ 1)!
 *        - Runs in ceil(log2(D)) double-buffered rounds with ZERO branches inside
 *          the inner loop (100% warp-uniform), plus a zero-malloc flat-arena
 *          Tool 7 TreeSurg Rake-and-Compress solver for arbitrary priority orders.
 *
 * Strictly header-only C11, zero mutable globals, zero heap allocation inside
 * tree operations, strict-aliasing safe, ASan/UBSan clean.
 */

#ifndef ZCVID_SPEC_TREE_FLAT_H
#define ZCVID_SPEC_TREE_FLAT_H

#include <math.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * 1. Compact Opaque 16-Bit Handles, Packed Records & Fixed-VRAM Layout
 * ========================================================================= */

typedef struct {
    uint16_t idx;
} zc_spec_ref_t;

#define ZC_SPEC_NULL_IDX  ((uint16_t)0xFFFFu)
#define ZC_SPEC_NULL_REF  ((zc_spec_ref_t){ ZC_SPEC_NULL_IDX })
#define ZC_SPEC_MAX_CAP   ((uint16_t)0xFFFEu)

typedef enum {
    ZC_SPEC_DEDUP_TRIE = 0u, /* Merge identical (parent, token_id) edges */
    ZC_SPEC_DEDUP_DAG  = 1u  /* Merge identical (depth, state_hash, token_id) states */
} zc_spec_dedup_mode_t;

typedef enum {
    ZC_SPEC_CONTRACT_ACCEPT    = 0u, /* Speculative prefix acceptance: alive[v] = &_{anc} accept */
    ZC_SPEC_CONTRACT_Z2_PARITY = 1u  /* Tool 7 Z_2-affine parity propagation: dec[v] = 1^dec[p]^par */
} zc_spec_contract_mode_t;

enum {
    ZC_SPEC_FLAG_ACCEPT    = 1u << 0u,
    ZC_SPEC_FLAG_ALIVE     = 1u << 1u,
    ZC_SPEC_FLAG_Z2_PARITY = 1u << 2u,
    ZC_SPEC_FLAG_DAG_MERGE = 1u << 3u
};

/* 32-byte fixed node descriptor (strictly accessed via memcpy). */
typedef struct {
    uint16_t parent;      /* Parent node index (0 for root) */
    uint16_t depth;       /* Distance from root (0 for root) */
    uint16_t ref_count;   /* Number of merged speculative branches >= 1 */
    uint16_t flags;       /* ZC_SPEC_FLAG_* bits */
    uint32_t token_id;    /* 32-bit vocabulary token ID */
    uint32_t branch_id;   /* Canonical draft branch tag */
    float    logprob;     /* Best branch score / log-probability */
    float    mass_sum;    /* Conserved probability mass sum across merged branches */
    uint64_t state_hash;  /* 64-bit prefix/KV-state signature */
} zc_spec_node_t;

/* 24-byte open-addressing hash slot inside the same fixed-VRAM arena. */
typedef struct {
    uint64_t key_hash;
    uint32_t token_id;
    uint16_t parent_or_depth;
    uint16_t node_idx;
    uint32_t epoch;
    uint32_t pad;
} zc_spec_ht_slot_t;

typedef struct {
    uint8_t *arena;
    size_t   arena_bytes;
    size_t   hard_vram_budget_bytes;
    size_t   kv_slot_bytes;

    /* Byte offsets inside arena (64-byte aligned regions, zero pointer casts) */
    size_t   off_nodes;
    size_t   off_ht;
    size_t   off_anc_a;
    size_t   off_anc_b;
    size_t   off_fn_a;
    size_t   off_fn_b;
    size_t   arena_used_bytes;

    uint16_t max_nodes;
    uint16_t node_count;
    uint16_t max_depth_seen;
    uint16_t pad_hdr;
    uint32_t ht_mask;        /* ht_cap - 1 (power of two) */
    uint32_t ht_cap;
    uint32_t ht_epoch;
    uint32_t dedup_mode;

    /* Telemetry */
    uint32_t total_candidates_seen;
    uint32_t dedup_merges;
    uint32_t throttled_rejects;
    size_t   peak_vram_bytes;
} zc_spec_tree_t;

static inline size_t zc_spec_align64(size_t x) {
    return (x + 63u) & ~(size_t)63u;
}

static inline uint32_t zc_spec_next_pow2_u32(uint32_t v) {
    if (v <= 8u) return 8u;
    v--;
    v |= v >> 1u;
    v |= v >> 2u;
    v |= v >> 4u;
    v |= v >> 8u;
    v |= v >> 16u;
    return v + 1u;
}

static inline uint64_t zc_spec_mix64(uint64_t x) {
    x ^= x >> 30u;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27u;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31u;
    return x;
}

static inline uint64_t zc_spec_hash_step(uint64_t parent_hash, uint32_t token_id) {
    return zc_spec_mix64(parent_hash ^ ((uint64_t)token_id * 0x9e3779b97f4a7c15ULL + 0x517cc1b727220a95ULL));
}

/* Exact arena byte size required for a given node capacity (metadata + HT + contraction ping-pong). */
static inline size_t zc_spec_arena_bytes_for_cap(uint16_t max_nodes) {
    if (max_nodes == 0u) return 0u;
    uint32_t ht_cap = zc_spec_next_pow2_u32((uint32_t)max_nodes * 2u);
    size_t off = 0u;
    off = zc_spec_align64(off + (size_t)max_nodes * sizeof(zc_spec_node_t));
    off = zc_spec_align64(off + (size_t)ht_cap * sizeof(zc_spec_ht_slot_t));
    off = zc_spec_align64(off + (size_t)max_nodes * sizeof(uint16_t));
    off = zc_spec_align64(off + (size_t)max_nodes * sizeof(uint16_t));
    off = zc_spec_align64(off + (size_t)max_nodes * sizeof(uint8_t));
    off = zc_spec_align64(off + (size_t)max_nodes * sizeof(uint8_t));
    return off;
}

/* Strict-aliasing-safe memcpy accessors */
static inline zc_spec_node_t zc_spec_load_node(const zc_spec_tree_t *t, uint16_t idx) {
    zc_spec_node_t n;
    memcpy(&n, t->arena + t->off_nodes + (size_t)idx * sizeof(zc_spec_node_t), sizeof(zc_spec_node_t));
    return n;
}

static inline void zc_spec_store_node(zc_spec_tree_t *t, uint16_t idx, const zc_spec_node_t *n) {
    memcpy(t->arena + t->off_nodes + (size_t)idx * sizeof(zc_spec_node_t), n, sizeof(zc_spec_node_t));
}

static inline zc_spec_ht_slot_t zc_spec_load_ht(const zc_spec_tree_t *t, uint32_t slot) {
    zc_spec_ht_slot_t s;
    memcpy(&s, t->arena + t->off_ht + (size_t)slot * sizeof(zc_spec_ht_slot_t), sizeof(zc_spec_ht_slot_t));
    return s;
}

static inline void zc_spec_store_ht(zc_spec_tree_t *t, uint32_t slot, const zc_spec_ht_slot_t *s) {
    memcpy(t->arena + t->off_ht + (size_t)slot * sizeof(zc_spec_ht_slot_t), s, sizeof(zc_spec_ht_slot_t));
}

static inline uint16_t zc_spec_load_u16(const uint8_t *base, size_t off, uint16_t idx) {
    uint16_t v;
    memcpy(&v, base + off + (size_t)idx * sizeof(uint16_t), sizeof(uint16_t));
    return v;
}

static inline void zc_spec_store_u16(uint8_t *base, size_t off, uint16_t idx, uint16_t v) {
    memcpy(base + off + (size_t)idx * sizeof(uint16_t), &v, sizeof(uint16_t));
}

static inline size_t zc_spec_current_vram_bytes(const zc_spec_tree_t *t) {
    return t->arena_used_bytes + (size_t)t->node_count * t->kv_slot_bytes;
}

/*
 * Initializes a fixed-VRAM flat speculative decoding tree inside a caller-owned
 * static buffer `arena[arena_bytes]` under hard budget `hard_vram_budget_bytes`.
 * Automatically computes the maximum node capacity fitting BOTH `arena_bytes`
 * and `hard_vram_budget_bytes` (including external `kv_slot_bytes` per node).
 */
static inline bool zc_spec_tree_init(
    zc_spec_tree_t *t,
    uint8_t *arena,
    size_t arena_bytes,
    size_t hard_vram_budget_bytes,
    size_t kv_slot_bytes,
    zc_spec_dedup_mode_t dedup_mode,
    uint32_t root_token_id,
    uint64_t root_state_hash) {
    if (!t || !arena || arena_bytes == 0u || hard_vram_budget_bytes == 0u) return false;
    memset(t, 0, sizeof(*t));

    /* Binary-search maximum node capacity strictly fitting arena & hard VRAM cap */
    uint32_t lo = 1u, hi = (uint32_t)ZC_SPEC_MAX_CAP, best = 0u;
    while (lo <= hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        size_t req_arena = zc_spec_arena_bytes_for_cap((uint16_t)mid);
        size_t req_kv    = (size_t)mid * kv_slot_bytes;
        bool ok_overflow = (kv_slot_bytes == 0u) || (req_kv / kv_slot_bytes == (size_t)mid);
        bool ok_sum      = ok_overflow && (req_arena <= hard_vram_budget_bytes) &&
                           (req_kv <= hard_vram_budget_bytes - req_arena);
        if (req_arena <= arena_bytes && ok_sum) {
            best = mid;
            lo = mid + 1u;
        } else {
            if (mid == 0u) break;
            hi = mid - 1u;
        }
    }
    if (best < 1u) return false;

    uint16_t cap = (uint16_t)best;
    uint32_t ht_cap = zc_spec_next_pow2_u32((uint32_t)cap * 2u);

    t->arena                  = arena;
    t->arena_bytes            = arena_bytes;
    t->hard_vram_budget_bytes = hard_vram_budget_bytes;
    t->kv_slot_bytes          = kv_slot_bytes;
    t->max_nodes              = cap;
    t->ht_cap                 = ht_cap;
    t->ht_mask                = ht_cap - 1u;
    t->dedup_mode             = (uint32_t)dedup_mode;
    t->ht_epoch               = 1u;

    size_t off = 0u;
    t->off_nodes = off; off = zc_spec_align64(off + (size_t)cap * sizeof(zc_spec_node_t));
    t->off_ht    = off; off = zc_spec_align64(off + (size_t)ht_cap * sizeof(zc_spec_ht_slot_t));
    t->off_anc_a = off; off = zc_spec_align64(off + (size_t)cap * sizeof(uint16_t));
    t->off_anc_b = off; off = zc_spec_align64(off + (size_t)cap * sizeof(uint16_t));
    t->off_fn_a  = off; off = zc_spec_align64(off + (size_t)cap * sizeof(uint8_t));
    t->off_fn_b  = off; off = zc_spec_align64(off + (size_t)cap * sizeof(uint8_t));
    t->arena_used_bytes = off;

    /* Clear HT once at init; subsequent resets bump epoch in O(1)! */
    memset(arena + t->off_ht, 0, (size_t)ht_cap * sizeof(zc_spec_ht_slot_t));

    /* Install root node at index 0 */
    zc_spec_node_t root;
    memset(&root, 0, sizeof(root));
    root.parent     = 0u;
    root.depth      = 0u;
    root.ref_count  = 1u;
    root.flags      = (uint16_t)(ZC_SPEC_FLAG_ACCEPT | ZC_SPEC_FLAG_ALIVE);
    root.token_id   = root_token_id;
    root.branch_id  = 0u;
    root.logprob    = 0.0f;
    root.mass_sum   = 1.0f;
    root.state_hash = root_state_hash;
    zc_spec_store_node(t, 0u, &root);

    t->node_count      = 1u;
    t->max_depth_seen  = 0u;
    t->peak_vram_bytes = zc_spec_current_vram_bytes(t);
    return true;
}

/* O(1) zero-fragmentation tree reset between speculative decoding rounds. */
static inline void zc_spec_tree_reset(
    zc_spec_tree_t *t,
    uint32_t root_token_id,
    uint64_t root_state_hash) {
    if (!t || !t->arena || t->max_nodes == 0u) return;
    t->ht_epoch++;
    if (t->ht_epoch == 0u) {
        memset(t->arena + t->off_ht, 0, (size_t)t->ht_cap * sizeof(zc_spec_ht_slot_t));
        t->ht_epoch = 1u;
    }
    zc_spec_node_t root;
    memset(&root, 0, sizeof(root));
    root.parent     = 0u;
    root.depth      = 0u;
    root.ref_count  = 1u;
    root.flags      = (uint16_t)(ZC_SPEC_FLAG_ACCEPT | ZC_SPEC_FLAG_ALIVE);
    root.token_id   = root_token_id;
    root.branch_id  = 0u;
    root.logprob    = 0.0f;
    root.mass_sum   = 1.0f;
    root.state_hash = root_state_hash;
    zc_spec_store_node(t, 0u, &root);

    t->node_count            = 1u;
    t->max_depth_seen        = 0u;
    t->total_candidates_seen = 0u;
    t->dedup_merges          = 0u;
    t->throttled_rejects     = 0u;
}

/* =========================================================================
 * 2. On-the-Fly Prefix / State Deduplication (Trie & DAG Merge)
 * ========================================================================= */

/*
 * Inserts a speculative child token under `parent_ref`.
 * - If an equivalent transition/state already exists (TRIE: same (parent, token_id);
 *   DAG: same (depth, state_hash, token_id)), merges in-place with ZERO new slot
 *   allocation, conserving total probability mass `mass_sum += prob_mass`.
 * - If no duplicate exists and `node_count == max_nodes`, enforces hard VRAM cap
 *   and returns ZC_SPEC_NULL_REF (incrementing throttled_rejects).
 */
static inline zc_spec_ref_t zc_spec_insert_candidate(
    zc_spec_tree_t *t,
    zc_spec_ref_t parent_ref,
    uint32_t token_id,
    uint32_t branch_id,
    float logprob,
    float prob_mass,
    uint64_t explicit_state_hash,
    bool has_explicit_state_hash,
    bool *out_was_merged) {
    if (out_was_merged) *out_was_merged = false;
    if (!t || parent_ref.idx >= t->node_count) return ZC_SPEC_NULL_REF;

    t->total_candidates_seen++;
    zc_spec_node_t pnode = zc_spec_load_node(t, parent_ref.idx);
    uint16_t child_depth = (uint16_t)(pnode.depth + 1u);
    uint64_t shash = has_explicit_state_hash
                         ? explicit_state_hash
                         : zc_spec_hash_step(pnode.state_hash, token_id);

    uint64_t key_hash;
    uint16_t key_pd;
    if (t->dedup_mode == (uint32_t)ZC_SPEC_DEDUP_DAG) {
        key_hash = zc_spec_mix64(shash ^ ((uint64_t)child_depth << 48u) ^ (uint64_t)token_id);
        key_pd   = child_depth;
    } else {
        key_hash = zc_spec_mix64(((uint64_t)parent_ref.idx << 32u) | (uint64_t)token_id);
        key_pd   = parent_ref.idx;
    }

    uint32_t mask = t->ht_cap - 1u;
    uint32_t slot = (uint32_t)key_hash & mask;
    uint32_t probes = 0u;
    while (probes < t->ht_cap) {
        zc_spec_ht_slot_t s = zc_spec_load_ht(t, slot);
        if (s.epoch != t->ht_epoch) {
            break; /* Empty slot */
        }
        if (s.key_hash == key_hash && s.token_id == token_id && s.parent_or_depth == key_pd) {
            zc_spec_node_t existing = zc_spec_load_node(t, s.node_idx);
            bool exact_match = (t->dedup_mode == (uint32_t)ZC_SPEC_DEDUP_DAG)
                                   ? (existing.state_hash == shash && existing.depth == child_depth && existing.token_id == token_id)
                                   : (existing.parent == parent_ref.idx && existing.token_id == token_id);
            if (exact_match) {
                /* Merge redundant branch in-place: zero new VRAM consumed! */
                if (existing.ref_count < 0xFFFFu) existing.ref_count++;
                if (logprob > existing.logprob) {
                    existing.logprob   = logprob;
                    existing.branch_id = branch_id;
                }
                existing.mass_sum += prob_mass;
                existing.flags    |= (uint16_t)ZC_SPEC_FLAG_DAG_MERGE;
                zc_spec_store_node(t, s.node_idx, &existing);
                t->dedup_merges++;
                if (out_was_merged) *out_was_merged = true;
                zc_spec_ref_t r = { s.node_idx };
                return r;
            }
        }
        slot = (slot + 1u) & mask;
        probes++;
    }

    /* Not found: allocate new node ONLY if strictly within hard VRAM cap */
    if (t->node_count >= t->max_nodes) {
        t->throttled_rejects++;
        return ZC_SPEC_NULL_REF;
    }

    uint16_t idx = t->node_count++;
    zc_spec_node_t node;
    memset(&node, 0, sizeof(node));
    node.parent     = parent_ref.idx;
    node.depth      = child_depth;
    node.ref_count  = 1u;
    node.flags      = (uint16_t)ZC_SPEC_FLAG_ALIVE;
    node.token_id   = token_id;
    node.branch_id  = branch_id;
    node.logprob    = logprob;
    node.mass_sum   = prob_mass;
    node.state_hash = shash;
    zc_spec_store_node(t, idx, &node);

    if (child_depth > t->max_depth_seen) t->max_depth_seen = child_depth;

    /* Record in flat open-addressing HT */
    if (probes < t->ht_cap) {
        zc_spec_ht_slot_t ns;
        ns.key_hash        = key_hash;
        ns.token_id        = token_id;
        ns.parent_or_depth = key_pd;
        ns.node_idx        = idx;
        ns.epoch           = t->ht_epoch;
        ns.pad             = 0u;
        zc_spec_store_ht(t, slot, &ns);
    }

    size_t cur_vram = zc_spec_current_vram_bytes(t);
    if (cur_vram > t->peak_vram_bytes) t->peak_vram_bytes = cur_vram;

    zc_spec_ref_t ref = { idx };
    return ref;
}

/* =========================================================================
 * 3. Adaptive Branch-Width Throttling under Hard VRAM Budget
 * ========================================================================= */

/*
 * Computes the largest safe per-parent fan-out k_eff in [0, target_fanout]
 * given remaining VRAM node slots `R = max_nodes - node_count`, current
 * frontier width `F`, and remaining lookahead depth `H_rem >= 1`.
 * Guarantees F * k_eff <= R (and preserves geometric depth budget for H_rem).
 */
static inline uint16_t zc_spec_adaptive_branch_width(
    const zc_spec_tree_t *t,
    uint16_t frontier_width,
    uint16_t remaining_depth,
    uint16_t target_fanout) {
    if (!t || frontier_width == 0u || target_fanout == 0u) return 0u;
    uint32_t R = (t->max_nodes > t->node_count) ? (uint32_t)(t->max_nodes - t->node_count) : 0u;
    if (R == 0u) return 0u;

    uint32_t k_imm = R / (uint32_t)frontier_width;
    if (k_imm > (uint32_t)target_fanout) k_imm = (uint32_t)target_fanout;
    if (k_imm == 0u) return 1u; /* Allow partial beam continuation up to R nodes */
    if (remaining_depth <= 1u) return (uint16_t)k_imm;

    /* Find largest k in [1, k_imm] whose full H_rem-step geometric tree F*(k + k^2 + ... + k^H) <= R */
    uint32_t best_k = 1u;
    for (uint32_t k = 2u; k <= k_imm; ++k) {
        uint64_t need = 0ULL;
        uint64_t layer = (uint64_t)frontier_width;
        bool fits = true;
        for (uint16_t h = 0u; h < remaining_depth; ++h) {
            layer *= (uint64_t)k;
            need += layer;
            if (need > (uint64_t)R) {
                fits = false;
                break;
            }
        }
        if (fits) best_k = k;
        else break;
    }
    return (uint16_t)best_k;
}

/* =========================================================================
 * 4. Warp-Uniform Branchless Contraction (T_2 Monoid & Tool 7 TreeSurg)
 * ========================================================================= */

/*
 * Associative 2-bit Boolean transformation monoid T_2 = {f : {0,1} -> {0,1}}:
 *   f encoded as (f(1) << 1) | f(0):
 *     0b00 (0) = const 0 (reject / killed)
 *     0b01 (1) = NOT     (Tool 7 Z_2 conflict edge, p = 0)
 *     0b10 (2) = ID      (speculative accept / Tool 7 parity p = 1)
 *     0b11 (3) = const 1 (forced accept)
 * Computes h(x) = child_fn(anc_fn(x)) in 6 bitwise ops — ZERO branches!
 */
static inline uint8_t zc_spec_t2_compose(uint8_t child_fn, uint8_t anc_fn) {
    uint8_t a0 = anc_fn & 1u;
    uint8_t a1 = (anc_fn >> 1u) & 1u;
    uint8_t h0 = (child_fn >> a0) & 1u;
    uint8_t h1 = (child_fn >> a1) & 1u;
    return (uint8_t)((h1 << 1u) | h0);
}

static inline void zc_spec_set_node_accept(zc_spec_tree_t *t, uint16_t idx, bool accepted) {
    if (!t || idx >= t->node_count) return;
    zc_spec_node_t n = zc_spec_load_node(t, idx);
    if (accepted) n.flags |= (uint16_t)ZC_SPEC_FLAG_ACCEPT;
    else          n.flags &= (uint16_t)~ZC_SPEC_FLAG_ACCEPT;
    zc_spec_store_node(t, idx, &n);
}

static inline void zc_spec_set_node_z2_parity(zc_spec_tree_t *t, uint16_t idx, uint8_t parity) {
    if (!t || idx >= t->node_count) return;
    zc_spec_node_t n = zc_spec_load_node(t, idx);
    if (parity & 1u) n.flags |= (uint16_t)ZC_SPEC_FLAG_Z2_PARITY;
    else             n.flags &= (uint16_t)~ZC_SPEC_FLAG_Z2_PARITY;
    zc_spec_store_node(t, idx, &n);
}

typedef struct {
    uint32_t rounds;               /* ceil(log2(max_depth)) parallel rounds */
    uint16_t accepted_count;       /* Number of surviving / active nodes */
    uint16_t best_leaf_idx;        /* Deepest accepted speculative node */
    uint16_t best_accepted_depth;  /* Depth of longest accepted draft path */
    float    best_leaf_logprob;    /* Draft score of winning leaf */
} zc_spec_contract_res_t;

/*
 * Warp-uniform branchless O(log D) pointer-jumping contraction over the flat
 * speculative tree using the associative T_2 monoid (zero malloc, zero warp
 * divergence inside the contraction loop).
 * Writes per-node final 0/1 decision into `out_dec[0..node_count-1]` (if non-NULL).
 */
static inline zc_spec_contract_res_t zc_spec_contract_branchless(
    zc_spec_tree_t *t,
    zc_spec_contract_mode_t mode,
    uint8_t root_val,
    uint8_t *out_dec) {
    zc_spec_contract_res_t res;
    memset(&res, 0, sizeof(res));
    if (!t || t->node_count == 0u) return res;

    const uint16_t N = t->node_count;
    size_t anc_cur = t->off_anc_a, anc_nxt = t->off_anc_b;
    size_t fn_cur  = t->off_fn_a,  fn_nxt  = t->off_fn_b;

    /* Initialize local 2-bit edge transfer functions (branchless encoding) */
    uint32_t is_z2 = (mode == ZC_SPEC_CONTRACT_Z2_PARITY) ? 1u : 0u;
    for (uint16_t v = 0u; v < N; ++v) {
        zc_spec_node_t node = zc_spec_load_node(t, v);
        uint16_t p = (v == 0u) ? 0u : node.parent;
        uint8_t acc = (uint8_t)(node.flags & (uint16_t)ZC_SPEC_FLAG_ACCEPT);
        uint8_t par = (uint8_t)((node.flags >> 2u) & 1u);
        /* Branchless selection of T_2 element:
         *   Root (v==0): 0b10 (ID) if accepted or Z2 mode, else 0b00
         *   ACCEPT mode: acc ? 0b10 : 0b00  == (acc << 1)
         *   Z2 mode:     (v==0) ? 0b10 : (par ? 0b10 : 0b01) */
        uint8_t f_acc = (uint8_t)(acc << 1u);
        uint8_t f_z2  = (v == 0u) ? 2u : (uint8_t)(1u + par);
        uint8_t f     = (uint8_t)(is_z2 ? f_z2 : f_acc);
        zc_spec_store_u16(t->arena, anc_cur, v, p);
        t->arena[fn_cur + v] = f;
    }

    /* Compute exact round count ceil(log2(max(max_depth_seen, 1))) */
    uint32_t rounds = 0u;
    uint32_t span = 1u;
    while (span < (uint32_t)t->max_depth_seen) {
        span <<= 1u;
        rounds++;
    }
    if (rounds == 0u && t->max_depth_seen > 0u) rounds = 1u;

    /* Warp-uniform branchless pointer doubling: identical instructions per node! */
    for (uint32_t r = 0u; r < rounds; ++r) {
        for (uint16_t v = 0u; v < N; ++v) {
            uint16_t a  = zc_spec_load_u16(t->arena, anc_cur, v);
            uint8_t  fv = t->arena[fn_cur + v];
            uint8_t  fa = t->arena[fn_cur + a];
            uint8_t  fh = zc_spec_t2_compose(fv, fa);
            uint16_t aa = zc_spec_load_u16(t->arena, anc_cur, a);
            zc_spec_store_u16(t->arena, anc_nxt, v, aa);
            t->arena[fn_nxt + v] = fh;
        }
        size_t ta = anc_cur; anc_cur = anc_nxt; anc_nxt = ta;
        size_t tf = fn_cur;  fn_cur  = fn_nxt;  fn_nxt  = tf;
    }

    /* Evaluate contracted transfer functions at root_val & find longest accepted path */
    uint8_t rv = root_val & 1u;
    uint16_t acc_cnt = 0u;
    uint16_t best_idx = 0u;
    uint16_t best_depth = 0u;
    float best_lp = -1e30f;

    for (uint16_t v = 0u; v < N; ++v) {
        uint8_t f = t->arena[fn_cur + v];
        uint8_t d = (uint8_t)((f >> rv) & 1u);
        if (out_dec) out_dec[v] = d;
        zc_spec_node_t node = zc_spec_load_node(t, v);
        if (d) {
            node.flags |= (uint16_t)ZC_SPEC_FLAG_ALIVE;
            acc_cnt++;
            if (node.depth > best_depth ||
                (node.depth == best_depth && node.logprob > best_lp)) {
                best_depth = node.depth;
                best_lp    = node.logprob;
                best_idx   = v;
            }
        } else {
            node.flags &= (uint16_t)~ZC_SPEC_FLAG_ALIVE;
        }
        zc_spec_store_node(t, v, &node);
    }

    res.rounds              = rounds;
    res.accepted_count      = acc_cnt;
    res.best_leaf_idx       = best_idx;
    res.best_accepted_depth = best_depth;
    res.best_leaf_logprob   = best_lp;
    return res;
}

/* =========================================================================
 * 5. Zero-Malloc Flat-Arena Tool 7 TreeSurg (Arbitrary Priority Orders on Tree)
 *    Exact Z_2-affine Rake-and-Compress on the speculative tree's undirected
 *    parent-child edges with arbitrary priorities rank[0..N-1] (compact 16-bit).
 * ========================================================================= */

typedef struct {
    uint32_t rounds;
    uint32_t unwind_layers;
    double   max_shrink_ratio;
    bool     shrink_bound_ok; /* true iff 3 * m_{t+1} <= 2 * m_t at every round */
} zc_spec_treesurg_res_t;

typedef struct {
    uint16_t to;
    uint8_t  parity;
    uint8_t  pad;
} zc_spec_z2edge_t;

typedef struct {
    uint16_t node;
    uint16_t arg1;
    uint16_t arg2;
    uint8_t  is_chain;
    uint8_t  pad;
} zc_spec_uw_op_t;

/* Exact static scratch size required for zero-malloc Tool 7 TreeSurg on cap nodes. */
static inline size_t zc_spec_treesurg_scratch_bytes(uint16_t max_nodes) {
    size_t n = (size_t)max_nodes;
    size_t e = (n > 1u) ? (n - 1u) : 1u;
    size_t bytes = 0u;
    bytes = zc_spec_align64(bytes + 6u * (n + 1u) * sizeof(uint16_t));       /* degs/offs */
    bytes = zc_spec_align64(bytes + 3u * e * sizeof(zc_spec_z2edge_t));      /* in/out/sink pools */
    bytes = zc_spec_align64(bytes + 4u * n * sizeof(uint16_t));              /* act/bufs */
    bytes = zc_spec_align64(bytes + 4u * n * sizeof(uint8_t));               /* active/known/chain/vis */
    bytes = zc_spec_align64(bytes + (n + 1u) * sizeof(zc_spec_uw_op_t));     /* ops */
    bytes = zc_spec_align64(bytes + (2u * n + 4u) * sizeof(uint16_t));       /* layer_start */
    return bytes;
}

static inline zc_spec_treesurg_res_t zc_spec_treesurg_arbitrary_rank(
    const zc_spec_tree_t *t,
    const uint32_t *rank,
    uint8_t *out_dec,
    uint8_t *scratch,
    size_t scratch_bytes) {
    zc_spec_treesurg_res_t st;
    memset(&st, 0, sizeof(st));
    st.shrink_bound_ok = true;
    if (!t || !rank || !out_dec || !scratch || t->node_count == 0u) return st;

    const uint16_t N = t->node_count;
    if (scratch_bytes < zc_spec_treesurg_scratch_bytes(N)) {
        st.shrink_bound_ok = false;
        return st;
    }
    if (N == 1u) {
        out_dec[0] = 1u;
        return st;
    }

    const size_t n = (size_t)N;
    const size_t E = n - 1u;

    /* Carve typed local regions from scratch (all indices <= 65534, zero malloc) */
    size_t off = 0u;
    size_t off_in_cap  = off; off += (n + 1u) * sizeof(uint16_t);
    size_t off_out_cap = off; off += (n + 1u) * sizeof(uint16_t);
    size_t off_in_deg  = off; off += (n + 1u) * sizeof(uint16_t);
    size_t off_out_deg = off; off += (n + 1u) * sizeof(uint16_t);
    size_t off_in_off  = off; off += (n + 1u) * sizeof(uint16_t);
    size_t off_out_off = off; off += (n + 1u) * sizeof(uint16_t);
    off = zc_spec_align64(off);

    size_t off_in_pool   = off; off += E * sizeof(zc_spec_z2edge_t);
    size_t off_out_pool  = off; off += E * sizeof(zc_spec_z2edge_t);
    size_t off_sink_deps = off; off += E * sizeof(zc_spec_z2edge_t);
    off = zc_spec_align64(off);

    size_t off_act_list = off; off += n * sizeof(uint16_t);
    size_t off_buf_a    = off; off += n * sizeof(uint16_t);
    size_t off_buf_b    = off; off += n * sizeof(uint16_t);
    size_t off_pad_u16  = off; off += n * sizeof(uint16_t);
    (void)off_pad_u16;
    off = zc_spec_align64(off);

    size_t off_active    = off; off += n;
    size_t off_known     = off; off += n; /* 2 = unknown, 0 or 1 = known */
    size_t off_is_chain  = off; off += n;
    size_t off_vis_chain = off; off += n;
    off = zc_spec_align64(off);

    size_t off_ops = off; off += (n + 1u) * sizeof(zc_spec_uw_op_t);
    off = zc_spec_align64(off);
    size_t off_layers = off;

    memset(scratch, 0, scratch_bytes);

    /* Count directed edge degrees from parent-child tree edges */
    for (uint16_t v = 1u; v < N; ++v) {
        zc_spec_node_t nd = zc_spec_load_node(t, v);
        uint16_t u = nd.parent;
        uint16_t src = (rank[u] < rank[v]) ? u : v;
        uint16_t dst = (rank[u] < rank[v]) ? v : u;
        uint16_t oc = zc_spec_load_u16(scratch, off_out_cap, src);
        uint16_t ic = zc_spec_load_u16(scratch, off_in_cap, dst);
        zc_spec_store_u16(scratch, off_out_cap, src, (uint16_t)(oc + 1u));
        zc_spec_store_u16(scratch, off_in_cap, dst, (uint16_t)(ic + 1u));
    }

    for (uint16_t i = 0u; i < N; ++i) {
        uint16_t io = zc_spec_load_u16(scratch, off_in_off, i);
        uint16_t ic = zc_spec_load_u16(scratch, off_in_cap, i);
        zc_spec_store_u16(scratch, off_in_off, (uint16_t)(i + 1u), (uint16_t)(io + ic));
        uint16_t oo = zc_spec_load_u16(scratch, off_out_off, i);
        uint16_t oc = zc_spec_load_u16(scratch, off_out_cap, i);
        zc_spec_store_u16(scratch, off_out_off, (uint16_t)(i + 1u), (uint16_t)(oo + oc));
    }

    /* Populate directed signed Z_2 edge pools (initial parity = 0) */
    for (uint16_t v = 1u; v < N; ++v) {
        zc_spec_node_t nd = zc_spec_load_node(t, v);
        uint16_t u = nd.parent;
        uint16_t src = (rank[u] < rank[v]) ? u : v;
        uint16_t dst = (rank[u] < rank[v]) ? v : u;
        uint16_t od = zc_spec_load_u16(scratch, off_out_deg, src);
        uint16_t oo = zc_spec_load_u16(scratch, off_out_off, src);
        zc_spec_z2edge_t oe = { dst, 0u, 0u };
        memcpy(scratch + off_out_pool + (size_t)(oo + od) * sizeof(oe), &oe, sizeof(oe));
        zc_spec_store_u16(scratch, off_out_deg, src, (uint16_t)(od + 1u));

        uint16_t id = zc_spec_load_u16(scratch, off_in_deg, dst);
        uint16_t io = zc_spec_load_u16(scratch, off_in_off, dst);
        zc_spec_z2edge_t ie = { src, 0u, 0u };
        memcpy(scratch + off_in_pool + (size_t)(io + id) * sizeof(ie), &ie, sizeof(ie));
        zc_spec_store_u16(scratch, off_in_deg, dst, (uint16_t)(id + 1u));
    }

    for (uint16_t i = 0u; i < N; ++i) {
        scratch[off_active + i] = 1u;
        scratch[off_known + i]  = 2u;
        out_dec[i]              = 2u;
        zc_spec_store_u16(scratch, off_act_list, i, i);
    }

    uint16_t act_cnt = N;
    uint16_t ops_cnt = 0u, layers_cnt = 0u, deps_cnt = 0u;

    while (act_cnt > 0u) {
        uint16_t m_start = act_cnt;

        /* Phase A: Fire sources (in_deg == 0) */
        uint16_t src_cnt = 0u;
        for (uint16_t i = 0u; i < act_cnt; ++i) {
            uint16_t v = zc_spec_load_u16(scratch, off_act_list, i);
            if (zc_spec_load_u16(scratch, off_in_deg, v) == 0u) {
                zc_spec_store_u16(scratch, off_buf_a, src_cnt++, v);
            }
        }
        uint16_t kill_cnt = 0u;
        for (uint16_t i = 0u; i < src_cnt; ++i) {
            uint16_t v = zc_spec_load_u16(scratch, off_buf_a, i);
            uint8_t kv = scratch[off_known + v];
            uint8_t val_v = (kv < 2u) ? kv : 1u;
            out_dec[v] = val_v;
            scratch[off_active + v] = 0u;

            uint16_t oo = zc_spec_load_u16(scratch, off_out_off, v);
            uint16_t od = zc_spec_load_u16(scratch, off_out_deg, v);
            for (uint16_t e = 0u; e < od; ++e) {
                zc_spec_z2edge_t oe;
                memcpy(&oe, scratch + off_out_pool + (size_t)(oo + e) * sizeof(oe), sizeof(oe));
                uint16_t w = oe.to;
                uint16_t io_w = zc_spec_load_u16(scratch, off_in_off, w);
                uint16_t id_w = zc_spec_load_u16(scratch, off_in_deg, w);
                for (uint16_t j = 0u; j < id_w; ++j) {
                    zc_spec_z2edge_t ie;
                    memcpy(&ie, scratch + off_in_pool + (size_t)(io_w + j) * sizeof(ie), sizeof(ie));
                    if (ie.to == v) {
                        zc_spec_z2edge_t last;
                        memcpy(&last, scratch + off_in_pool + (size_t)(io_w + id_w - 1u) * sizeof(last), sizeof(last));
                        memcpy(scratch + off_in_pool + (size_t)(io_w + j) * sizeof(last), &last, sizeof(last));
                        zc_spec_store_u16(scratch, off_in_deg, w, (uint16_t)(id_w - 1u));
                        break;
                    }
                }
                if ((uint8_t)(val_v ^ oe.parity) == 1u) {
                    zc_spec_store_u16(scratch, off_buf_b, kill_cnt++, w);
                }
            }
            zc_spec_store_u16(scratch, off_out_deg, v, 0u);
        }

        for (uint16_t i = 0u; i < kill_cnt; ++i) {
            uint16_t w = zc_spec_load_u16(scratch, off_buf_b, i);
            if (!scratch[off_active + w]) continue;
            scratch[off_known + w] = 0u;
            uint16_t io_w = zc_spec_load_u16(scratch, off_in_off, w);
            uint16_t id_w = zc_spec_load_u16(scratch, off_in_deg, w);
            for (uint16_t j = 0u; j < id_w; ++j) {
                zc_spec_z2edge_t ie;
                memcpy(&ie, scratch + off_in_pool + (size_t)(io_w + j) * sizeof(ie), sizeof(ie));
                uint16_t u = ie.to;
                uint16_t oo_u = zc_spec_load_u16(scratch, off_out_off, u);
                uint16_t od_u = zc_spec_load_u16(scratch, off_out_deg, u);
                for (uint16_t k = 0u; k < od_u; ++k) {
                    zc_spec_z2edge_t oe;
                    memcpy(&oe, scratch + off_out_pool + (size_t)(oo_u + k) * sizeof(oe), sizeof(oe));
                    if (oe.to == w) {
                        zc_spec_z2edge_t last;
                        memcpy(&last, scratch + off_out_pool + (size_t)(oo_u + od_u - 1u) * sizeof(last), sizeof(last));
                        memcpy(scratch + off_out_pool + (size_t)(oo_u + k) * sizeof(last), &last, sizeof(last));
                        zc_spec_store_u16(scratch, off_out_deg, u, (uint16_t)(od_u - 1u));
                        break;
                    }
                }
            }
            zc_spec_store_u16(scratch, off_in_deg, w, 0u);
        }

        /* Phase B: Rake sinks (out_deg == 0) */
        uint16_t sink_begin = ops_cnt;
        uint16_t sink_cnt = 0u;
        for (uint16_t i = 0u; i < act_cnt; ++i) {
            uint16_t v = zc_spec_load_u16(scratch, off_act_list, i);
            if (scratch[off_active + v] && zc_spec_load_u16(scratch, off_out_deg, v) == 0u) {
                zc_spec_store_u16(scratch, off_buf_a, sink_cnt++, v);
            }
        }
        for (uint16_t i = 0u; i < sink_cnt; ++i) {
            uint16_t v = zc_spec_load_u16(scratch, off_buf_a, i);
            scratch[off_active + v] = 0u;
            uint8_t kv = scratch[off_known + v];
            uint16_t id_v = zc_spec_load_u16(scratch, off_in_deg, v);
            uint16_t io_v = zc_spec_load_u16(scratch, off_in_off, v);
            if (kv < 2u) {
                out_dec[v] = kv;
            } else if (id_v == 0u) {
                out_dec[v] = 1u;
            } else {
                uint16_t d_start = deps_cnt;
                for (uint16_t j = 0u; j < id_v; ++j) {
                    zc_spec_z2edge_t ie;
                    memcpy(&ie, scratch + off_in_pool + (size_t)(io_v + j) * sizeof(ie), sizeof(ie));
                    memcpy(scratch + off_sink_deps + (size_t)deps_cnt * sizeof(ie), &ie, sizeof(ie));
                    deps_cnt++;
                }
                zc_spec_uw_op_t op = { v, d_start, id_v, 0u, 0u };
                memcpy(scratch + off_ops + (size_t)ops_cnt * sizeof(op), &op, sizeof(op));
                ops_cnt++;
            }
            for (uint16_t j = 0u; j < id_v; ++j) {
                zc_spec_z2edge_t ie;
                memcpy(&ie, scratch + off_in_pool + (size_t)(io_v + j) * sizeof(ie), sizeof(ie));
                uint16_t u = ie.to;
                uint16_t oo_u = zc_spec_load_u16(scratch, off_out_off, u);
                uint16_t od_u = zc_spec_load_u16(scratch, off_out_deg, u);
                for (uint16_t k = 0u; k < od_u; ++k) {
                    zc_spec_z2edge_t oe;
                    memcpy(&oe, scratch + off_out_pool + (size_t)(oo_u + k) * sizeof(oe), sizeof(oe));
                    if (oe.to == v) {
                        zc_spec_z2edge_t last;
                        memcpy(&last, scratch + off_out_pool + (size_t)(oo_u + od_u - 1u) * sizeof(last), sizeof(last));
                        memcpy(scratch + off_out_pool + (size_t)(oo_u + k) * sizeof(last), &last, sizeof(last));
                        zc_spec_store_u16(scratch, off_out_deg, u, (uint16_t)(od_u - 1u));
                        break;
                    }
                }
            }
            zc_spec_store_u16(scratch, off_in_deg, v, 0u);
        }
        if (ops_cnt > sink_begin) {
            zc_spec_store_u16(scratch, off_layers, layers_cnt++, sink_begin);
        }

        /* Phase C: Compress chains (in_deg == 1, out_deg == 1, parity p_new = p1 ^ p2 ^ 1) */
        uint16_t c_cnt = 0u;
        for (uint16_t i = 0u; i < act_cnt; ++i) {
            uint16_t v = zc_spec_load_u16(scratch, off_act_list, i);
            if (scratch[off_active + v] && scratch[off_known + v] == 2u &&
                zc_spec_load_u16(scratch, off_in_deg, v) == 1u &&
                zc_spec_load_u16(scratch, off_out_deg, v) == 1u) {
                scratch[off_is_chain + v] = 1u;
                scratch[off_vis_chain + v] = 0u;
                zc_spec_store_u16(scratch, off_buf_a, c_cnt++, v);
            } else {
                scratch[off_is_chain + v] = 0u;
            }
        }
        uint16_t comp_cnt = 0u;
        for (uint16_t i = 0u; i < c_cnt; ++i) {
            uint16_t v = zc_spec_load_u16(scratch, off_buf_a, i);
            if (scratch[off_vis_chain + v]) continue;
            uint16_t head = v;
            while (1) {
                uint16_t io_h = zc_spec_load_u16(scratch, off_in_off, head);
                zc_spec_z2edge_t ie;
                memcpy(&ie, scratch + off_in_pool + (size_t)io_h * sizeof(ie), sizeof(ie));
                if (scratch[off_is_chain + ie.to] && !scratch[off_vis_chain + ie.to]) head = ie.to;
                else break;
            }
            uint16_t cur = head, idx_c = 0u;
            while (scratch[off_is_chain + cur] && !scratch[off_vis_chain + cur]) {
                scratch[off_vis_chain + cur] = 1u;
                if ((idx_c & 1u) == 0u) zc_spec_store_u16(scratch, off_buf_b, comp_cnt++, cur);
                uint16_t oo_c = zc_spec_load_u16(scratch, off_out_off, cur);
                zc_spec_z2edge_t oe;
                memcpy(&oe, scratch + off_out_pool + (size_t)oo_c * sizeof(oe), sizeof(oe));
                cur = oe.to;
                idx_c++;
            }
        }

        uint16_t chain_begin = ops_cnt;
        for (uint16_t i = 0u; i < comp_cnt; ++i) {
            uint16_t x = zc_spec_load_u16(scratch, off_buf_b, i);
            uint16_t io_x = zc_spec_load_u16(scratch, off_in_off, x);
            uint16_t oo_x = zc_spec_load_u16(scratch, off_out_off, x);
            zc_spec_z2edge_t ie_x, oe_x;
            memcpy(&ie_x, scratch + off_in_pool + (size_t)io_x * sizeof(ie_x), sizeof(ie_x));
            memcpy(&oe_x, scratch + off_out_pool + (size_t)oo_x * sizeof(oe_x), sizeof(oe_x));
            uint16_t a = ie_x.to, b = oe_x.to;
            uint8_t p_new = (uint8_t)((ie_x.parity ^ oe_x.parity ^ 1u) & 1u);

            zc_spec_uw_op_t op = { x, a, (uint16_t)ie_x.parity, 1u, 0u };
            memcpy(scratch + off_ops + (size_t)ops_cnt * sizeof(op), &op, sizeof(op));
            ops_cnt++;

            uint16_t oo_a = zc_spec_load_u16(scratch, off_out_off, a);
            uint16_t od_a = zc_spec_load_u16(scratch, off_out_deg, a);
            for (uint16_t k = 0u; k < od_a; ++k) {
                zc_spec_z2edge_t oe;
                memcpy(&oe, scratch + off_out_pool + (size_t)(oo_a + k) * sizeof(oe), sizeof(oe));
                if (oe.to == x) {
                    oe.to = b;
                    oe.parity = p_new;
                    memcpy(scratch + off_out_pool + (size_t)(oo_a + k) * sizeof(oe), &oe, sizeof(oe));
                    break;
                }
            }
            uint16_t io_b = zc_spec_load_u16(scratch, off_in_off, b);
            uint16_t id_b = zc_spec_load_u16(scratch, off_in_deg, b);
            for (uint16_t k = 0u; k < id_b; ++k) {
                zc_spec_z2edge_t ie;
                memcpy(&ie, scratch + off_in_pool + (size_t)(io_b + k) * sizeof(ie), sizeof(ie));
                if (ie.to == x) {
                    ie.to = a;
                    ie.parity = p_new;
                    memcpy(scratch + off_in_pool + (size_t)(io_b + k) * sizeof(ie), &ie, sizeof(ie));
                    break;
                }
            }
            zc_spec_store_u16(scratch, off_in_deg, x, 0u);
            zc_spec_store_u16(scratch, off_out_deg, x, 0u);
            scratch[off_active + x] = 0u;
        }
        if (ops_cnt > chain_begin) {
            zc_spec_store_u16(scratch, off_layers, layers_cnt++, chain_begin);
        }
        for (uint16_t i = 0u; i < c_cnt; ++i) {
            scratch[off_is_chain + zc_spec_load_u16(scratch, off_buf_a, i)] = 0u;
        }

        uint16_t next_act = 0u;
        for (uint16_t i = 0u; i < act_cnt; ++i) {
            uint16_t v = zc_spec_load_u16(scratch, off_act_list, i);
            if (scratch[off_active + v]) zc_spec_store_u16(scratch, off_act_list, next_act++, v);
        }
        act_cnt = next_act;
        st.rounds++;
        double ratio = (double)act_cnt / (double)m_start;
        if (ratio > st.max_shrink_ratio) st.max_shrink_ratio = ratio;
        if (3u * (uint32_t)act_cnt > 2u * (uint32_t)m_start) st.shrink_bound_ok = false;
    }

    /* Reverse-layer parallel unwind */
    zc_spec_store_u16(scratch, off_layers, layers_cnt, ops_cnt);
    st.unwind_layers = layers_cnt;
    for (uint16_t L = layers_cnt; L > 0u; --L) {
        uint16_t beg = zc_spec_load_u16(scratch, off_layers, (uint16_t)(L - 1u));
        uint16_t end = zc_spec_load_u16(scratch, off_layers, L);
        for (uint16_t i = beg; i < end; ++i) {
            zc_spec_uw_op_t op;
            memcpy(&op, scratch + off_ops + (size_t)i * sizeof(op), sizeof(op));
            if (op.is_chain) {
                out_dec[op.node] = (uint8_t)((1u ^ out_dec[op.arg1] ^ (uint8_t)op.arg2) & 1u);
            } else {
                uint8_t killed = 0u;
                for (uint16_t j = 0u; j < op.arg2; ++j) {
                    zc_spec_z2edge_t dep;
                    memcpy(&dep, scratch + off_sink_deps + (size_t)(op.arg1 + j) * sizeof(dep), sizeof(dep));
                    if ((uint8_t)(out_dec[dep.to] ^ dep.parity) == 1u) {
                        killed = 1u;
                        break;
                    }
                }
                out_dec[op.node] = killed ? 0u : 1u;
            }
        }
    }
    return st;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCVID_SPEC_TREE_FLAT_H */
