/*
 * zcvid_stack_foundations.h - Strict C11 Fixed-Stack Mathematical Engines
 *                             for Category 4 (Problems #9 to #13)
 *
 * Strictly header-only ISO C11:
 *   - ZERO heap allocations (zero malloc/calloc/realloc/free inside engines).
 *   - Strict-aliasing safe: ALL accesses into flat `uint8_t[]` buffers go
 *     through `memcpy` helpers (zero raw struct pointer casts on byte arrays).
 *   - Explicit `_Alignas` alignment & opaque typed offsets/indices (zero raw
 *     pointers stored inside dynamic structures).
 *   - Zero mutable globals; warning-free under `-std=c11 -O3 -Wall -Wextra -Werror`.
 *
 * Modules:
 *   #9  (ZcStackAlloc)   : Fixed-stack intrusive free-list micro-allocator with
 *                          size-class segregation, LIFO zero-fragmentation fast
 *                          path, cascading top-of-stack coalesce, and Robson
 *                          Omega(N log M) fragmentation telemetry.
 *   #10 (ZcSuccinctTree) : Bit-packed dynamic LOUDS tree in a fixed stack frame
 *                          (2n + 1 data bits + compact uint16_t word-rank index,
 *                          O(1) rank1/rank0, select1/select0, local insert/delete
 *                          leaf without full rebuild) + Catalan entropy reporter.
 *   #11 (ZcPathwidth /   : Linear-layout pathwidth (vertex separation), cutwidth,
 *        ZcBookEmbed)      bandwidth & Tool 9 (`uint64_t adj[64]`, `order[64]`)
 *                          compatibility, greedy+2-opt layout optimizer, bounded
 *                          O(pathwidth) pebble-stack DAG evaluator & DFS, plus
 *                          exact book-embedding crossing checker & LIFO stack
 *                          realization verifier.
 *   #12 (ZcSplayArena)   : Cache-local fixed-arena self-adjusting Splay BST with
 *                          16-byte nodes (4 nodes / 64B cache line), opaque
 *                          uint16_t indices (zero pointers, zero heap), and
 *                          access-cost / zig / zig-zig / zig-zag telemetry.
 *   #13 (ZcCatEngine)    : Reversible catalytic computing over an arbitrary
 *                          pre-filled dirty fixed stack buffer `uint8_t dirty[CAP]`
 *                          with guaranteed bit-exact restoration (`memcmp == 0`):
 *                            (A) Ben-Or-Cleve 3-register catalytic Z/2^64Z tree
 *                                evaluator (borrows 24 bytes regardless of depth),
 *                            (B) Cook-Mertz catalytic GF(2^8) polynomial gate
 *                                tree & bounded-depth DAG path-count evaluator
 *                                operating directly on arbitrary dirty bytes.
 */

#ifndef ZCVID_STACK_FOUNDATIONS_H
#define ZCVID_STACK_FOUNDATIONS_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * 0. Portable Strict-Aliasing-Safe Byte-Buffer & Bit Helpers
 * ========================================================================= */

static inline uint32_t zc_sf_load_u32(const uint8_t *buf, size_t off) {
    uint32_t v = 0u;
    memcpy(&v, buf + off, sizeof(v));
    return v;
}

static inline void zc_sf_store_u32(uint8_t *buf, size_t off, uint32_t v) {
    memcpy(buf + off, &v, sizeof(v));
}

static inline uint64_t zc_sf_load_u64(const uint8_t *buf, size_t off) {
    uint64_t v = 0ULL;
    memcpy(&v, buf + off, sizeof(v));
    return v;
}

static inline void zc_sf_store_u64(uint8_t *buf, size_t off, uint64_t v) {
    memcpy(buf + off, &v, sizeof(v));
}

static inline uint32_t zc_sf_popcount64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_popcountll(x);
#else
    uint32_t c = 0u;
    while (x != 0ULL) {
        x &= x - 1ULL;
        c++;
    }
    return c;
#endif
}

static inline uint32_t zc_sf_ctz64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctzll(x);
#else
    uint32_t c = 0u;
    while ((x & 1ULL) == 0ULL) {
        x >>= 1u;
        c++;
    }
    return c;
#endif
}

static inline uint64_t zc_sf_full_mask(uint32_t n) {
    if (n == 0u) return 0ULL;
    if (n >= 64u) return ~0ULL;
    return (1ULL << n) - 1ULL;
}

/* =========================================================================
 * MODULE 1 (Problem #9): Fixed-Stack Micro-Allocator (Size-Class Segregated
 *                        Intrusive Free-List + LIFO Fast Path + Robson Stats)
 * ========================================================================= */

#define ZC_ALLOC_NUM_CLASSES 20u /* Payloads 2^3=8 B up to 2^22=4 MiB */
#define ZC_ALLOC_HDR_BYTES   16u /* 16-byte aligned header via memcpy */
#define ZC_ALLOC_NONE        UINT32_MAX

/** Opaque typed byte offset into a fixed-stack allocator buffer (zero raw T*). */
typedef struct {
    uint32_t off;
} ZcAllocRef;

static inline ZcAllocRef zc_alloc_null(void) {
    ZcAllocRef r;
    r.off = ZC_ALLOC_NONE;
    return r;
}

static inline bool zc_alloc_is_null(ZcAllocRef r) {
    return r.off == ZC_ALLOC_NONE;
}

/**
 * On-buffer block header layout (16 bytes, accessed STRICTLY via memcpy):
 *   +0  : uint32_t prev_hdr    (byte offset of previous physical block header, or ZC_ALLOC_NONE)
 *   +4  : uint32_t total_bytes (header + payload bytes, multiple of 8)
 *   +8  : uint32_t req_bytes   (original user requested bytes)
 *   +12 : uint32_t meta        (bits 0..7 = size class, bit 31 = is_free flag)
 *
 * When is_free == 1, the first 8 bytes of payload (offset hdr + 16) hold the
 * doubly-linked intrusive free-list links (accessed STRICTLY via memcpy):
 *   +16 : uint32_t next_free_hdr
 *   +20 : uint32_t prev_free_hdr
 */

typedef struct {
    uint32_t peak_live_req_bytes;   /* N (requested user bytes) */
    uint32_t peak_live_blk_bytes;   /* N_blk (header + class-rounded bytes) */
    uint32_t peak_arena_bytes;      /* S (high-water mark of fixed stack arena) */
    uint32_t live_req_bytes;
    uint32_t live_blk_bytes;
    uint32_t min_req_bytes;
    uint32_t max_req_bytes;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t lifo_fast_frees;
    uint32_t freelist_reuses;
    uint32_t freelist_inserts;
    double   size_ratio_M;          /* M = max_req / min_req */
    double   empirical_ratio_blk;   /* S / N_blk (equals 1.000 on exact LIFO) */
    double   empirical_ratio_req;   /* S / N_req */
    double   robson_lb_ratio;       /* Theoretical 1 + 0.5 * log2(M) leading ratio */
} ZcAllocTelemetry;

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t bump_top;
    uint32_t tail_hdr;
    uint32_t free_heads[ZC_ALLOC_NUM_CLASSES];
    bool     exact_lifo_mode;       /* If true, aligns payload to 8B without pow2 rounding */
    uint32_t live_req_bytes;
    uint32_t live_blk_bytes;
    uint32_t peak_live_req_bytes;
    uint32_t peak_live_blk_bytes;
    uint32_t peak_arena_bytes;
    uint32_t min_req_bytes;
    uint32_t max_req_bytes;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t lifo_fast_frees;
    uint32_t freelist_reuses;
    uint32_t freelist_inserts;
} ZcStackAlloc;

static inline uint32_t zc_alloc_size_to_class(uint32_t req_bytes, uint32_t *out_payload) {
    uint32_t sz = (req_bytes < 8u) ? 8u : req_bytes;
    uint32_t cls = 0u;
    uint32_t p = 8u;
    while (p < sz && cls + 1u < ZC_ALLOC_NUM_CLASSES) {
        p <<= 1u;
        cls++;
    }
    if (out_payload) *out_payload = p;
    return cls;
}

static inline void zc_stack_alloc_init(
    ZcStackAlloc *a,
    uint8_t *fixed_buf,
    uint32_t cap_bytes,
    bool exact_lifo_mode) {
    memset(a, 0, sizeof(*a));
    a->buf = fixed_buf;
    a->cap = cap_bytes & ~7u;
    a->bump_top = 0u;
    a->tail_hdr = ZC_ALLOC_NONE;
    a->exact_lifo_mode = exact_lifo_mode;
    a->min_req_bytes = UINT32_MAX;
    a->max_req_bytes = 0u;
    for (uint32_t c = 0u; c < ZC_ALLOC_NUM_CLASSES; ++c) {
        a->free_heads[c] = ZC_ALLOC_NONE;
    }
}

static inline void zc_alloc_freelist_push(ZcStackAlloc *a, uint32_t cls, uint32_t hdr_off) {
    uint32_t old_head = a->free_heads[cls];
    zc_sf_store_u32(a->buf, (size_t)hdr_off + ZC_ALLOC_HDR_BYTES + 0u, old_head);
    zc_sf_store_u32(a->buf, (size_t)hdr_off + ZC_ALLOC_HDR_BYTES + 4u, ZC_ALLOC_NONE);
    if (old_head != ZC_ALLOC_NONE) {
        zc_sf_store_u32(a->buf, (size_t)old_head + ZC_ALLOC_HDR_BYTES + 4u, hdr_off);
    }
    a->free_heads[cls] = hdr_off;
    a->freelist_inserts++;
}

static inline void zc_alloc_freelist_unlink(ZcStackAlloc *a, uint32_t cls, uint32_t hdr_off) {
    uint32_t next_h = zc_sf_load_u32(a->buf, (size_t)hdr_off + ZC_ALLOC_HDR_BYTES + 0u);
    uint32_t prev_h = zc_sf_load_u32(a->buf, (size_t)hdr_off + ZC_ALLOC_HDR_BYTES + 4u);
    if (prev_h != ZC_ALLOC_NONE) {
        zc_sf_store_u32(a->buf, (size_t)prev_h + ZC_ALLOC_HDR_BYTES + 0u, next_h);
    } else {
        a->free_heads[cls] = next_h;
    }
    if (next_h != ZC_ALLOC_NONE) {
        zc_sf_store_u32(a->buf, (size_t)next_h + ZC_ALLOC_HDR_BYTES + 4u, prev_h);
    }
}

static inline ZcAllocRef zc_stack_alloc(ZcStackAlloc *a, uint32_t req_bytes) {
    if (!a || !a->buf || req_bytes == 0u) return zc_alloc_null();

    uint32_t payload = 0u;
    uint32_t cls = zc_alloc_size_to_class(req_bytes, &payload);
    if (a->exact_lifo_mode) {
        uint32_t aligned = (req_bytes + 7u) & ~7u;
        payload = (aligned < 8u) ? 8u : aligned;
    } else if (payload < req_bytes) {
        return zc_alloc_null();
    }

    uint32_t hdr_off = ZC_ALLOC_NONE;
    uint32_t total_bytes = ZC_ALLOC_HDR_BYTES + payload;

    /* Try size-class segregated free-list first (non-LIFO reuse, O(1)) */
    if (!a->exact_lifo_mode && a->free_heads[cls] != ZC_ALLOC_NONE) {
        hdr_off = a->free_heads[cls];
        zc_alloc_freelist_unlink(a, cls, hdr_off);
        total_bytes = zc_sf_load_u32(a->buf, (size_t)hdr_off + 4u);
        zc_sf_store_u32(a->buf, (size_t)hdr_off + 8u, req_bytes);
        zc_sf_store_u32(a->buf, (size_t)hdr_off + 12u, cls & 0x7Fu);
        a->freelist_reuses++;
    } else {
        /* Bump-allocate at top of fixed stack buffer */
        if (total_bytes > a->cap || a->bump_top > a->cap - total_bytes) {
            return zc_alloc_null();
        }
        hdr_off = a->bump_top;
        zc_sf_store_u32(a->buf, (size_t)hdr_off + 0u, a->tail_hdr);
        zc_sf_store_u32(a->buf, (size_t)hdr_off + 4u, total_bytes);
        zc_sf_store_u32(a->buf, (size_t)hdr_off + 8u, req_bytes);
        zc_sf_store_u32(a->buf, (size_t)hdr_off + 12u, cls & 0x7Fu);
        a->tail_hdr = hdr_off;
        a->bump_top += total_bytes;
        if (a->bump_top > a->peak_arena_bytes) {
            a->peak_arena_bytes = a->bump_top;
        }
    }

    a->alloc_count++;
    a->live_req_bytes += req_bytes;
    a->live_blk_bytes += total_bytes;
    if (a->live_req_bytes > a->peak_live_req_bytes) a->peak_live_req_bytes = a->live_req_bytes;
    if (a->live_blk_bytes > a->peak_live_blk_bytes) a->peak_live_blk_bytes = a->live_blk_bytes;
    if (req_bytes < a->min_req_bytes) a->min_req_bytes = req_bytes;
    if (req_bytes > a->max_req_bytes) a->max_req_bytes = req_bytes;

    ZcAllocRef ref;
    ref.off = hdr_off + ZC_ALLOC_HDR_BYTES;
    return ref;
}

static inline bool zc_stack_free(ZcStackAlloc *a, ZcAllocRef ref) {
    if (!a || !a->buf || zc_alloc_is_null(ref) || ref.off < ZC_ALLOC_HDR_BYTES) {
        return false;
    }
    uint32_t hdr_off = ref.off - ZC_ALLOC_HDR_BYTES;
    if (hdr_off >= a->bump_top) return false;

    uint32_t prev_hdr    = zc_sf_load_u32(a->buf, (size_t)hdr_off + 0u);
    uint32_t total_bytes = zc_sf_load_u32(a->buf, (size_t)hdr_off + 4u);
    uint32_t req_bytes   = zc_sf_load_u32(a->buf, (size_t)hdr_off + 8u);
    uint32_t meta        = zc_sf_load_u32(a->buf, (size_t)hdr_off + 12u);
    if ((meta & 0x80000000u) != 0u) return false; /* Double-free guard */

    uint32_t cls = meta & 0x7Fu;
    a->free_count++;
    a->live_req_bytes -= req_bytes;
    a->live_blk_bytes -= total_bytes;

    /* LIFO Fast Path: block is at the very top of the fixed stack arena */
    if (hdr_off == a->tail_hdr) {
        a->bump_top = hdr_off;
        a->tail_hdr = prev_hdr;
        a->lifo_fast_frees++;

        /* Cascading rewind of any trailing freed blocks exposed at top of stack */
        while (a->tail_hdr != ZC_ALLOC_NONE) {
            uint32_t th = a->tail_hdr;
            uint32_t tmeta = zc_sf_load_u32(a->buf, (size_t)th + 12u);
            if ((tmeta & 0x80000000u) == 0u) break;
            uint32_t tprev = zc_sf_load_u32(a->buf, (size_t)th + 0u);
            uint32_t tcls  = tmeta & 0x7Fu;
            if (!a->exact_lifo_mode) {
                zc_alloc_freelist_unlink(a, tcls, th);
            }
            a->bump_top = th;
            a->tail_hdr = tprev;
        }
        return true;
    }

    /* Non-LIFO Path: mark free and push into segregated intrusive free-list */
    zc_sf_store_u32(a->buf, (size_t)hdr_off + 12u, (cls & 0x7Fu) | 0x80000000u);
    if (!a->exact_lifo_mode) {
        zc_alloc_freelist_push(a, cls, hdr_off);
    }
    return true;
}

static inline bool zc_stack_write(ZcStackAlloc *a, ZcAllocRef ref, uint32_t rel_off,
                                  const void *src, uint32_t len) {
    if (!a || !a->buf || zc_alloc_is_null(ref) || ref.off < ZC_ALLOC_HDR_BYTES) return false;
    uint32_t hdr_off = ref.off - ZC_ALLOC_HDR_BYTES;
    uint32_t req_bytes = zc_sf_load_u32(a->buf, (size_t)hdr_off + 8u);
    uint32_t meta = zc_sf_load_u32(a->buf, (size_t)hdr_off + 12u);
    if ((meta & 0x80000000u) != 0u) return false;
    if (rel_off > req_bytes || len > req_bytes - rel_off) return false;
    memcpy(a->buf + (size_t)ref.off + rel_off, src, len);
    return true;
}

static inline bool zc_stack_read(const ZcStackAlloc *a, ZcAllocRef ref, uint32_t rel_off,
                                 void *dst, uint32_t len) {
    if (!a || !a->buf || zc_alloc_is_null(ref) || ref.off < ZC_ALLOC_HDR_BYTES) return false;
    uint32_t hdr_off = ref.off - ZC_ALLOC_HDR_BYTES;
    uint32_t req_bytes = zc_sf_load_u32(a->buf, (size_t)hdr_off + 8u);
    uint32_t meta = zc_sf_load_u32(a->buf, (size_t)hdr_off + 12u);
    if ((meta & 0x80000000u) != 0u) return false;
    if (rel_off > req_bytes || len > req_bytes - rel_off) return false;
    memcpy(dst, a->buf + (size_t)ref.off + rel_off, len);
    return true;
}

static inline ZcAllocTelemetry zc_stack_alloc_telemetry(const ZcStackAlloc *a) {
    ZcAllocTelemetry t;
    memset(&t, 0, sizeof(t));
    if (!a) return t;
    t.peak_live_req_bytes = a->peak_live_req_bytes;
    t.peak_live_blk_bytes = a->peak_live_blk_bytes;
    t.peak_arena_bytes    = a->peak_arena_bytes;
    t.live_req_bytes      = a->live_req_bytes;
    t.live_blk_bytes      = a->live_blk_bytes;
    t.min_req_bytes       = (a->min_req_bytes == UINT32_MAX) ? 0u : a->min_req_bytes;
    t.max_req_bytes       = a->max_req_bytes;
    t.alloc_count         = a->alloc_count;
    t.free_count          = a->free_count;
    t.lifo_fast_frees     = a->lifo_fast_frees;
    t.freelist_reuses     = a->freelist_reuses;
    t.freelist_inserts    = a->freelist_inserts;
    if (t.min_req_bytes > 0u && t.max_req_bytes >= t.min_req_bytes) {
        t.size_ratio_M = (double)t.max_req_bytes / (double)t.min_req_bytes;
        t.robson_lb_ratio = 1.0 + 0.5 * log2(t.size_ratio_M);
    } else {
        t.size_ratio_M = 1.0;
        t.robson_lb_ratio = 1.0;
    }
    if (t.peak_live_blk_bytes > 0u) {
        t.empirical_ratio_blk = (double)t.peak_arena_bytes / (double)t.peak_live_blk_bytes;
    }
    if (t.peak_live_req_bytes > 0u) {
        t.empirical_ratio_req = (double)t.peak_arena_bytes / (double)t.peak_live_req_bytes;
    }
    return t;
}

/* =========================================================================
 * MODULE 2 (Problem #10): Fixed-Stack Dynamic Bit-Packed LOUDS Succinct Tree
 * ========================================================================= */

#define ZC_LOUDS_MAX_WORDS 64u                    /* 4096 bits => up to 2047 nodes */
#define ZC_LOUDS_MAX_BITS  (ZC_LOUDS_MAX_WORDS * 64u)
#define ZC_LOUDS_NULL_NODE 0u

typedef struct {
    uint64_t words[ZC_LOUDS_MAX_WORDS];
    uint16_t word_rank1[ZC_LOUDS_MAX_WORDS + 1u]; /* Prefix popcount before word w */
    uint32_t bit_len;                             /* Always 2 * num_nodes + 1 */
    uint32_t num_nodes;                           /* 1-based BFS node IDs: 1..num_nodes */
    uint32_t mutation_words_touched;              /* Telemetry: words shifted on last mutation */
} ZcSuccinctTree;

typedef struct {
    uint32_t num_nodes;
    uint32_t data_bits;           /* 2n + 1 exact LOUDS payload bits */
    uint32_t active_rank_bits;    /* 16 bits per active 64-bit word */
    uint32_t total_active_bits;   /* data_bits + active_rank_bits */
    double   catalan_entropy_bits;/* Exact log2(C_n) */
    double   data_redundancy_bits;/* (2n + 1) - log2(C_n) */
    double   bits_per_node;       /* total_active_bits / n */
} ZcLoudsBudget;

static inline void zc_louds_rebuild_ranks_from(ZcSuccinctTree *t, uint32_t start_word) {
    uint32_t active_words = (t->bit_len + 63u) >> 6u;
    if (start_word == 0u) {
        t->word_rank1[0] = 0u;
    }
    for (uint32_t w = start_word; w < active_words; ++w) {
        uint64_t val = t->words[w];
        if ((w + 1u) * 64u > t->bit_len) {
            uint32_t rem = t->bit_len & 63u;
            if (rem != 0u) val &= (1ULL << rem) - 1ULL;
        }
        t->word_rank1[w + 1u] = (uint16_t)(t->word_rank1[w] + zc_sf_popcount64(val));
    }
}

static inline void zc_louds_init_root(ZcSuccinctTree *t) {
    memset(t, 0, sizeof(*t));
    /* Root-only tree: super-root `10` + root degree-0 `0` => bits `1, 0, 0` (bit 0 = 1) */
    t->words[0] = 1ULL;
    t->bit_len = 3u;
    t->num_nodes = 1u;
    zc_louds_rebuild_ranks_from(t, 0u);
}

static inline uint32_t zc_louds_get_bit(const ZcSuccinctTree *t, uint32_t pos) {
    if (pos >= t->bit_len) return 0u;
    return (uint32_t)((t->words[pos >> 6u] >> (pos & 63u)) & 1ULL);
}

/* Count of 1-bits in [0, pos) (exclusive of pos). O(1). */
static inline uint32_t zc_louds_rank1_excl(const ZcSuccinctTree *t, uint32_t pos) {
    if (pos == 0u) return 0u;
    if (pos >= t->bit_len) pos = t->bit_len;
    uint32_t w = pos >> 6u;
    uint32_t b = pos & 63u;
    uint32_t r = (uint32_t)t->word_rank1[w];
    if (b != 0u) {
        uint64_t mask = (1ULL << b) - 1ULL;
        r += zc_sf_popcount64(t->words[w] & mask);
    }
    return r;
}

/* Count of 1-bits in [0, pos] (inclusive). O(1). */
static inline uint32_t zc_louds_rank1_incl(const ZcSuccinctTree *t, uint32_t pos) {
    if (pos >= t->bit_len) return zc_louds_rank1_excl(t, t->bit_len);
    return zc_louds_rank1_excl(t, pos + 1u);
}

/* Count of 0-bits in [0, pos) (exclusive). O(1). */
static inline uint32_t zc_louds_rank0_excl(const ZcSuccinctTree *t, uint32_t pos) {
    if (pos > t->bit_len) pos = t->bit_len;
    return pos - zc_louds_rank1_excl(t, pos);
}

/* Position of the k-th 1-bit (1-based: k in [1, total_ones]). Returns UINT32_MAX if OOB. */
static inline uint32_t zc_louds_select1(const ZcSuccinctTree *t, uint32_t k) {
    if (k == 0u) return UINT32_MAX;
    uint32_t active_words = (t->bit_len + 63u) >> 6u;
    if (active_words == 0u || k > (uint32_t)t->word_rank1[active_words]) return UINT32_MAX;
    /* Binary search over active word_rank1 table */
    uint32_t lo = 0u, hi = active_words;
    while (lo + 1u < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        if ((uint32_t)t->word_rank1[mid] < k) lo = mid;
        else hi = mid;
    }
    uint32_t rem = k - (uint32_t)t->word_rank1[lo];
    uint64_t wval = t->words[lo];
    while (rem > 1u) {
        wval &= wval - 1ULL;
        rem--;
    }
    uint32_t pos = (lo << 6u) + zc_sf_ctz64(wval);
    return (pos < t->bit_len) ? pos : UINT32_MAX;
}

/* Position of the k-th 0-bit (1-based: k in [1, total_zeros]). Returns UINT32_MAX if OOB. */
static inline uint32_t zc_louds_select0(const ZcSuccinctTree *t, uint32_t k) {
    if (k == 0u) return UINT32_MAX;
    uint32_t active_words = (t->bit_len + 63u) >> 6u;
    uint32_t total_zeros = t->bit_len - (uint32_t)t->word_rank1[active_words];
    if (k > total_zeros) return UINT32_MAX;
    uint32_t lo = 0u, hi = active_words;
    while (lo + 1u < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        uint32_t z_before = (mid << 6u) - (uint32_t)t->word_rank1[mid];
        if (z_before < k) lo = mid;
        else hi = mid;
    }
    uint32_t z_before_lo = (lo << 6u) - (uint32_t)t->word_rank1[lo];
    uint32_t rem = k - z_before_lo;
    uint64_t zmask = ~t->words[lo];
    uint32_t valid_bits = ((lo + 1u) * 64u <= t->bit_len) ? 64u : (t->bit_len & 63u);
    if (valid_bits < 64u) zmask &= (1ULL << valid_bits) - 1ULL;
    while (rem > 1u) {
        zmask &= zmask - 1ULL;
        rem--;
    }
    uint32_t pos = (lo << 6u) + zc_sf_ctz64(zmask);
    return (pos < t->bit_len) ? pos : UINT32_MAX;
}

/* Local 1-bit insertion at `pos` (shifts only words >= pos/64; zero full rebuild). */
static inline bool zc_louds_insert_bit(ZcSuccinctTree *t, uint32_t pos, uint32_t bit_val) {
    if (pos > t->bit_len || t->bit_len >= ZC_LOUDS_MAX_BITS) return false;
    uint32_t w0 = pos >> 6u;
    uint32_t b0 = pos & 63u;
    uint32_t new_len = t->bit_len + 1u;
    uint32_t new_words = (new_len + 63u) >> 6u;

    uint64_t cur = t->words[w0];
    uint64_t low_mask = (b0 == 0u) ? 0ULL : ((1ULL << b0) - 1ULL);
    uint64_t low = cur & low_mask;
    uint64_t carry = (cur >> 63u) & 1ULL;
    uint64_t high = (b0 == 63u) ? 0ULL : ((cur & ~low_mask) << 1u);
    t->words[w0] = low | ((uint64_t)(bit_val & 1u) << b0) | high;

    uint32_t touched = 1u;
    for (uint32_t w = w0 + 1u; w < new_words; ++w) {
        uint64_t next_carry = (t->words[w] >> 63u) & 1ULL;
        t->words[w] = (t->words[w] << 1u) | carry;
        carry = next_carry;
        touched++;
    }
    t->bit_len = new_len;
    t->mutation_words_touched += touched;
    zc_louds_rebuild_ranks_from(t, w0);
    return true;
}

/* Local 1-bit deletion at `pos` (shifts only words >= pos/64; zero full rebuild). */
static inline bool zc_louds_delete_bit(ZcSuccinctTree *t, uint32_t pos) {
    if (pos >= t->bit_len || t->bit_len == 0u) return false;
    uint32_t w0 = pos >> 6u;
    uint32_t b0 = pos & 63u;
    uint32_t old_words = (t->bit_len + 63u) >> 6u;

    uint64_t cur = t->words[w0];
    uint64_t low_mask = (b0 == 0u) ? 0ULL : ((1ULL << b0) - 1ULL);
    uint64_t low = cur & low_mask;
    uint64_t high = (b0 == 63u) ? 0ULL : ((cur >> (b0 + 1u)) << b0);
    uint64_t next_bit = (w0 + 1u < old_words) ? ((t->words[w0 + 1u] & 1ULL) << 63u) : 0ULL;
    t->words[w0] = low | high | next_bit;

    uint32_t touched = 1u;
    for (uint32_t w = w0 + 1u; w < old_words; ++w) {
        uint64_t borrow = (w + 1u < old_words) ? ((t->words[w + 1u] & 1ULL) << 63u) : 0ULL;
        t->words[w] = (t->words[w] >> 1u) | borrow;
        touched++;
    }
    t->bit_len--;
    /* Clear bit beyond new bit_len to keep trailing bits canonical zero */
    uint32_t last_w = t->bit_len >> 6u;
    uint32_t last_b = t->bit_len & 63u;
    if (last_w < ZC_LOUDS_MAX_WORDS) {
        if (last_b == 0u) {
            t->words[last_w] = 0ULL;
        } else {
            t->words[last_w] &= (1ULL << last_b) - 1ULL;
        }
    }
    t->mutation_words_touched += touched;
    zc_louds_rebuild_ranks_from(t, w0);
    return true;
}

static inline uint32_t zc_louds_degree(const ZcSuccinctTree *t, uint32_t node_id) {
    if (node_id == 0u || node_id > t->num_nodes) return 0u;
    uint32_t start = zc_louds_select0(t, node_id) + 1u;
    uint32_t end0  = zc_louds_select0(t, node_id + 1u);
    return (end0 >= start) ? (end0 - start) : 0u;
}

static inline uint32_t zc_louds_child(const ZcSuccinctTree *t, uint32_t node_id, uint32_t idx) {
    if (node_id == 0u || node_id > t->num_nodes) return ZC_LOUDS_NULL_NODE;
    uint32_t start = zc_louds_select0(t, node_id) + 1u;
    uint32_t end0  = zc_louds_select0(t, node_id + 1u);
    if (start + idx >= end0) return ZC_LOUDS_NULL_NODE;
    return zc_louds_rank1_incl(t, start + idx);
}

static inline uint32_t zc_louds_parent(const ZcSuccinctTree *t, uint32_t node_id) {
    if (node_id <= 1u || node_id > t->num_nodes) return ZC_LOUDS_NULL_NODE;
    uint32_t pos = zc_louds_select1(t, node_id);
    return zc_louds_rank0_excl(t, pos);
}

/**
 * Dynamic local leaf insertion under `parent_id` at child slot `child_idx`
 * (0 <= child_idx <= degree(parent_id)). Returns the newly inserted leaf's
 * 1-based BFS ID, or ZC_LOUDS_NULL_NODE on failure.
 */
static inline uint32_t zc_louds_insert_leaf(
    ZcSuccinctTree *t,
    uint32_t parent_id,
    uint32_t child_idx) {
    if (!t || parent_id == 0u || parent_id > t->num_nodes) return ZC_LOUDS_NULL_NODE;
    if (t->bit_len + 2u > ZC_LOUDS_MAX_BITS) return ZC_LOUDS_NULL_NODE;
    uint32_t deg = zc_louds_degree(t, parent_id);
    if (child_idx > deg) return ZC_LOUDS_NULL_NODE;

    t->mutation_words_touched = 0u;
    uint32_t start = zc_louds_select0(t, parent_id) + 1u;
    uint32_t ins1 = start + child_idx;
    if (!zc_louds_insert_bit(t, ins1, 1u)) return ZC_LOUDS_NULL_NODE;

    uint32_t new_id = zc_louds_rank1_incl(t, ins1);
    uint32_t ins0 = zc_louds_select0(t, new_id) + 1u;
    if (!zc_louds_insert_bit(t, ins0, 0u)) return ZC_LOUDS_NULL_NODE;

    t->num_nodes++;
    return new_id;
}

/** Dynamic local leaf deletion (must be a leaf with degree 0 and node_id > 1). */
static inline bool zc_louds_delete_leaf(ZcSuccinctTree *t, uint32_t leaf_id) {
    if (!t || leaf_id <= 1u || leaf_id > t->num_nodes) return false;
    if (zc_louds_degree(t, leaf_id) != 0u) return false;

    t->mutation_words_touched = 0u;
    uint32_t del0 = zc_louds_select0(t, leaf_id + 1u);
    uint32_t del1 = zc_louds_select1(t, leaf_id);
    if (del0 == UINT32_MAX || del1 == UINT32_MAX || del0 <= del1) return false;

    /* Delete higher position first so del1 remains exact */
    if (!zc_louds_delete_bit(t, del0)) return false;
    if (!zc_louds_delete_bit(t, del1)) return false;
    t->num_nodes--;
    return true;
}

/** Verifies LOUDS invariants matching Lean Theorems 10.5 & 10.6 (bit length, popcounts, prefix balance). */
static inline bool zc_louds_verify_invariants(const ZcSuccinctTree *t) {
    if (!t || t->num_nodes == 0u) return false;
    if (t->bit_len != 2u * t->num_nodes + 1u) return false;
    uint32_t ones = zc_louds_rank1_excl(t, t->bit_len);
    uint32_t zeros = t->bit_len - ones;
    if (ones != t->num_nodes || zeros != t->num_nodes + 1u) return false;
    if (zc_louds_get_bit(t, 0u) != 1u || zc_louds_get_bit(t, 1u) != 0u) return false;
    for (uint32_t k = 1u; k < t->bit_len; ++k) {
        uint32_t r1 = zc_louds_rank1_excl(t, k);
        uint32_t r0 = k - r1;
        if (r0 > r1) return false;
    }
    return true;
}

static inline ZcLoudsBudget zc_louds_budget_report(const ZcSuccinctTree *t) {
    ZcLoudsBudget b;
    memset(&b, 0, sizeof(b));
    if (!t || t->num_nodes == 0u) return b;
    uint32_t n = t->num_nodes;
    uint32_t active_words = (t->bit_len + 63u) >> 6u;
    b.num_nodes = n;
    b.data_bits = t->bit_len;
    b.active_rank_bits = (active_words + 1u) * 16u;
    b.total_active_bits = b.data_bits + b.active_rank_bits;
    /* Exact log2(C_n) = (lgamma(2n+1) - lgamma(n+2) - lgamma(n+1)) / ln(2) */
    double ln_cn = lgamma((double)(2u * n + 1u))
                 - lgamma((double)(n + 2u))
                 - lgamma((double)(n + 1u));
    b.catalan_entropy_bits = ln_cn / log(2.0);
    b.data_redundancy_bits = (double)b.data_bits - b.catalan_entropy_bits;
    b.bits_per_node = (double)b.total_active_bits / (double)n;
    return b;
}

/* =========================================================================
 * MODULE 3 (Problem #11): Pathwidth / Vertex Separation, O(pathwidth)
 *                         Pebble-Stack DAG Evaluator & Book Embedding Checker
 * ========================================================================= */

typedef struct {
    uint32_t vertex_separation;   /* Inner boundary max_t |{u <= t : exists v > t, (u,v) in E}| == pathwidth(pi) */
    uint32_t max_outer_frontier;  /* Tool 9 compatible max_t |N(P_t) \ P_t| */
    uint32_t cutwidth;            /* max_t |{(u,v) in E : u <= t < v}| */
    uint32_t bandwidth;           /* max_{(u,v) in E} |pos(u) - pos(v)| */
} ZcPwMetrics;

/**
 * Evaluates exact linear layout metrics on `adj[64]` (`n <= 64`),
 * 100% compatible with zcmath Tool 9 (`zcvid_section_xiii_tools.h`) vertex orderings.
 */
static inline ZcPwMetrics zc_pw_eval_layout_u64(
    const uint64_t adj[64],
    uint32_t n,
    const uint32_t order[64]) {
    ZcPwMetrics m;
    memset(&m, 0, sizeof(m));
    if (n == 0u || n > 64u) return m;

    uint32_t pos[64];
    for (uint32_t i = 0u; i < n; ++i) pos[order[i]] = i;

    uint64_t full = zc_sf_full_mask(n);
    uint64_t pref = 0ULL;
    uint64_t outer_f = 0ULL;

    for (uint32_t t = 0u; t < n; ++t) {
        uint32_t v = order[t];
        pref |= (1ULL << v);
        uint64_t rem = full ^ pref;

        /* Outer frontier F_t = N(P_t) \ P_t (Tool 9 f_size) */
        outer_f = (outer_f | adj[v]) & rem;
        uint32_t of_sz = zc_sf_popcount64(outer_f);
        if (of_sz > m.max_outer_frontier) m.max_outer_frontier = of_sz;

        /* Inner active boundary (vertex separation) & cutwidth */
        uint32_t vs = 0u;
        uint32_t cw = 0u;
        uint64_t ptmp = pref;
        while (ptmp != 0ULL) {
            uint32_t u = zc_sf_ctz64(ptmp);
            ptmp &= ptmp - 1ULL;
            uint64_t cross = adj[u] & rem;
            if (cross != 0ULL) {
                vs++;
                cw += zc_sf_popcount64(cross);
            }
        }
        if (vs > m.vertex_separation) m.vertex_separation = vs;
        if (cw > m.cutwidth) m.cutwidth = cw;
    }

    for (uint32_t u = 0u; u < n; ++u) {
        uint64_t nb = adj[u] & full;
        while (nb != 0ULL) {
            uint32_t v = zc_sf_ctz64(nb);
            nb &= nb - 1ULL;
            uint32_t d = (pos[u] > pos[v]) ? (pos[u] - pos[v]) : (pos[v] - pos[u]);
            if (d > m.bandwidth) m.bandwidth = d;
        }
    }
    return m;
}

/**
 * Multi-start Greedy Min-Active-Boundary + 2-opt swap layout optimizer (zero heap).
 * Produces an ordering `order_out[0..n-1]` compatible with Tool 9 and pebble evaluation.
 */
static inline ZcPwMetrics zc_pw_optimize_layout_u64(
    const uint64_t adj[64],
    uint32_t n,
    uint32_t order_out[64]) {
    ZcPwMetrics best_m;
    memset(&best_m, 0, sizeof(best_m));
    if (n == 0u || n > 64u) return best_m;

    uint64_t full = zc_sf_full_mask(n);
    uint32_t best_ord[64];
    for (uint32_t i = 0u; i < n; ++i) best_ord[i] = i;
    best_m = zc_pw_eval_layout_u64(adj, n, best_ord);

    /* Multi-start greedy from each vertex (bounded to n <= 64, fast & stack-only) */
    for (uint32_t s = 0u; s < n; ++s) {
        uint32_t cand[64];
        uint64_t placed = (1ULL << s);
        cand[0] = s;
        for (uint32_t step = 1u; step < n; ++step) {
            uint64_t rem = full ^ placed;
            uint32_t pick = UINT32_MAX;
            uint32_t pick_vs = UINT32_MAX;
            uint32_t pick_of = UINT32_MAX;
            uint32_t pick_deg = UINT32_MAX;

            uint64_t rtmp = rem;
            while (rtmp != 0ULL) {
                uint32_t v = zc_sf_ctz64(rtmp);
                rtmp &= rtmp - 1ULL;
                uint64_t npref = placed | (1ULL << v);
                uint64_t nrem  = full ^ npref;
                uint32_t vs = 0u;
                uint64_t of_mask = 0ULL;
                uint64_t ptmp = npref;
                while (ptmp != 0ULL) {
                    uint32_t u = zc_sf_ctz64(ptmp);
                    ptmp &= ptmp - 1ULL;
                    uint64_t cr = adj[u] & nrem;
                    if (cr != 0ULL) {
                        vs++;
                        of_mask |= cr;
                    }
                }
                uint32_t of_sz = zc_sf_popcount64(of_mask);
                uint32_t rem_deg = zc_sf_popcount64(adj[v] & nrem);
                if (vs < pick_vs ||
                    (vs == pick_vs && of_sz < pick_of) ||
                    (vs == pick_vs && of_sz == pick_of && rem_deg < pick_deg)) {
                    pick = v;
                    pick_vs = vs;
                    pick_of = of_sz;
                    pick_deg = rem_deg;
                }
            }
            cand[step] = pick;
            placed |= (1ULL << pick);
        }
        ZcPwMetrics cm = zc_pw_eval_layout_u64(adj, n, cand);
        if (cm.vertex_separation < best_m.vertex_separation ||
            (cm.vertex_separation == best_m.vertex_separation && cm.cutwidth < best_m.cutwidth)) {
            best_m = cm;
            memcpy(best_ord, cand, (size_t)n * sizeof(uint32_t));
        }
    }

    /* Fast local 2-opt swap refinement (at most 4 passes) */
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        bool improved = false;
        for (uint32_t i = 0u; i < n; ++i) {
            for (uint32_t j = i + 1u; j < n; ++j) {
                uint32_t tmp = best_ord[i];
                best_ord[i] = best_ord[j];
                best_ord[j] = tmp;
                ZcPwMetrics cm = zc_pw_eval_layout_u64(adj, n, best_ord);
                if (cm.vertex_separation < best_m.vertex_separation ||
                    (cm.vertex_separation == best_m.vertex_separation &&
                     cm.cutwidth < best_m.cutwidth)) {
                    best_m = cm;
                    improved = true;
                } else {
                    best_ord[j] = best_ord[i];
                    best_ord[i] = tmp;
                }
            }
        }
        if (!improved) break;
    }

    memcpy(order_out, best_ord, (size_t)n * sizeof(uint32_t));
    return best_m;
}

/**
 * Bounded-stack O(pathwidth) Pebble-Game DAG Evaluator (ZERO heap allocations):
 * Evaluates a DAG (`dag_out[u]` has bit `v` set iff directed edge `u -> v`,
 * `order[0..n-1]` must be a topological ordering) using ONLY `slot_cap` fixed
 * stack registers. Each node `v` computes:
 *     val[v] = base_val[v] + sum_{u -> v} (val[u] * 1315423911ULL ^ (u + 1))
 * and frees each predecessor `u`'s stack slot the exact instant `u`'s last
 * consumer has been evaluated!
 */
typedef struct {
    bool     ok;
    uint32_t peak_live_slots;    /* Exact peak live registers used (<= vertex_separation + 1) */
    uint32_t layout_vs;          /* Exact vertex separation of `order` */
    uint64_t final_sink_val;     /* Evaluated value at order[n - 1] */
} ZcPebbleEvalResult;

static inline ZcPebbleEvalResult zc_pw_eval_dag_pebble_u64(
    const uint64_t dag_out[64],
    uint32_t n,
    const uint32_t order[64],
    const uint64_t base_val[64],
    uint32_t slot_cap) {
    ZcPebbleEvalResult res;
    memset(&res, 0, sizeof(res));
    if (n == 0u || n > 64u || slot_cap == 0u || slot_cap > 64u) return res;

    uint32_t pos[64];
    for (uint32_t i = 0u; i < n; ++i) pos[order[i]] = i;

    /* Build reverse edges `dag_in[v]` & verify topological order */
    uint64_t dag_in[64];
    uint64_t sym_adj[64];
    uint32_t rem_out[64];
    memset(dag_in, 0, sizeof(dag_in));
    memset(sym_adj, 0, sizeof(sym_adj));
    for (uint32_t u = 0u; u < n; ++u) {
        uint64_t outs = dag_out[u] & zc_sf_full_mask(n);
        rem_out[u] = zc_sf_popcount64(outs);
        uint64_t tmp = outs;
        while (tmp != 0ULL) {
            uint32_t v = zc_sf_ctz64(tmp);
            tmp &= tmp - 1ULL;
            if (pos[u] >= pos[v]) return res; /* Not topological! */
            dag_in[v] |= (1ULL << u);
            sym_adj[u] |= (1ULL << v);
            sym_adj[v] |= (1ULL << u);
        }
    }
    res.layout_vs = zc_pw_eval_layout_u64(sym_adj, n, order).vertex_separation;

    /* Fixed stack slot pool (size <= 64, strictly bounded by slot_cap) */
    uint64_t slot_vals[64];
    uint8_t  slot_used[64];
    uint8_t  node_slot[64];
    memset(slot_vals, 0, sizeof(slot_vals));
    memset(slot_used, 0, sizeof(slot_used));
    for (uint32_t i = 0u; i < 64u; ++i) node_slot[i] = 255u;

    uint32_t live = 0u;
    uint32_t peak = 0u;
    uint64_t last_val = 0ULL;

    for (uint32_t t = 0u; t < n; ++t) {
        uint32_t v = order[t];
        uint64_t acc = base_val[v];
        uint64_t ins = dag_in[v];
        while (ins != 0ULL) {
            uint32_t u = zc_sf_ctz64(ins);
            ins &= ins - 1ULL;
            uint8_t su = node_slot[u];
            if (su >= slot_cap) return res;
            acc += (slot_vals[su] * 1315423911ULL) ^ (uint64_t)(u + 1u);
        }

        /* Release predecessors whose last consumer is v BEFORE allocating v's slot
         * only after reading all inputs (still holding v's value in register `acc`). */
        ins = dag_in[v];
        while (ins != 0ULL) {
            uint32_t u = zc_sf_ctz64(ins);
            ins &= ins - 1ULL;
            if (rem_out[u] > 0u) rem_out[u]--;
            if (rem_out[u] == 0u) {
                uint8_t su = node_slot[u];
                slot_used[su] = 0u;
                node_slot[u] = 255u;
                live--;
            }
        }

        last_val = acc;
        /* Only store v in a stack slot if v has future consumers */
        if (rem_out[v] > 0u) {
            uint8_t free_slot = 255u;
            for (uint32_t s = 0u; s < slot_cap; ++s) {
                if (!slot_used[s]) {
                    free_slot = (uint8_t)s;
                    break;
                }
            }
            if (free_slot == 255u) return res; /* Exceeded bounded slot_cap! */
            slot_used[free_slot] = 1u;
            slot_vals[free_slot] = acc;
            node_slot[v] = free_slot;
            live++;
            if (live > peak) peak = live;
        } else {
            /* Sink value held transiently in current register (counts as peak >= live + 1) */
            if (live + 1u > peak) peak = live + 1u;
        }
    }

    res.ok = true;
    res.peak_live_slots = peak;
    res.final_sink_val = last_val;
    return res;
}

/**
 * Layout-guided iterative bounded-stack DFS (ZERO recursion, ZERO heap):
 * Visits the connected component of `start` using a fixed explicit stack bounded
 * by `stack_cap`, always descending first to the unvisited neighbor with smallest
 * linear-layout rank `pos[w]` (completing the local pathwidth cut before advancing).
 * Reports exact `visited_count`, `peak_dfs_stack`, and `peak_active_frontier`
 * (vertex separation of the resulting DFS discovery ordering).
 */
typedef struct {
    bool     ok;
    uint32_t visited_count;
    uint32_t peak_dfs_stack;
    uint32_t peak_active_frontier;
    uint32_t visit_order[64];
} ZcBoundedDfsResult;

static inline ZcBoundedDfsResult zc_pw_bounded_dfs_u64(
    const uint64_t adj[64],
    uint32_t n,
    const uint32_t layout_order[64],
    uint32_t start,
    uint32_t stack_cap) {
    ZcBoundedDfsResult r;
    memset(&r, 0, sizeof(r));
    if (n == 0u || n > 64u || start >= n || stack_cap == 0u || stack_cap > 64u) return r;

    uint32_t pos[64];
    for (uint32_t i = 0u; i < n; ++i) pos[layout_order[i]] = i;

    uint64_t full = zc_sf_full_mask(n);
    uint64_t visited = (1ULL << start);
    uint8_t  stk[64];
    uint32_t sp = 0u;
    stk[sp++] = (uint8_t)start;
    r.peak_dfs_stack = 1u;
    r.visit_order[r.visited_count++] = start;

    while (sp > 0u) {
        /* Compute active frontier = visited nodes that still have an unvisited neighbor */
        uint64_t unvisited = full ^ visited;
        uint32_t active_f = 0u;
        uint64_t vtmp = visited;
        while (vtmp != 0ULL) {
            uint32_t u = zc_sf_ctz64(vtmp);
            vtmp &= vtmp - 1ULL;
            if ((adj[u] & unvisited) != 0ULL) active_f++;
        }
        if (active_f > r.peak_active_frontier) r.peak_active_frontier = active_f;

        uint32_t top = (uint32_t)stk[sp - 1u];
        uint64_t cand = adj[top] & unvisited;
        if (cand == 0ULL) {
            sp--;
            continue;
        }
        /* Pick unvisited neighbor with smallest linear-layout rank `pos[w]` */
        uint32_t best_w = UINT32_MAX;
        uint32_t best_pos = UINT32_MAX;
        while (cand != 0ULL) {
            uint32_t w = zc_sf_ctz64(cand);
            cand &= cand - 1ULL;
            if (pos[w] < best_pos) {
                best_pos = pos[w];
                best_w = w;
            }
        }
        if (sp >= stack_cap) return r; /* Exceeded hard stack budget! */
        visited |= (1ULL << best_w);
        r.visit_order[r.visited_count++] = best_w;
        stk[sp++] = (uint8_t)best_w;
        if (sp > r.peak_dfs_stack) r.peak_dfs_stack = sp;
    }

    r.ok = true;
    return r;
}

/** Book Embedding (Stack Number) Checker & LIFO Stack Realization Verifier. */
typedef struct {
    uint16_t u;
    uint16_t v;
    uint8_t  page;
} ZcBookEdge;

static inline bool zc_book_edges_cross(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    uint32_t lo1 = (a < b) ? a : b;
    uint32_t hi1 = (a < b) ? b : a;
    uint32_t lo2 = (c < d) ? c : d;
    uint32_t hi2 = (c < d) ? d : c;
    return (lo1 < lo2 && lo2 < hi1 && hi1 < hi2) ||
           (lo2 < lo1 && lo1 < hi2 && hi2 < hi1);
}

/**
 * Verifies a `num_pages`-page book embedding `(order, edges[0..m-1])` via BOTH:
 *   1. Exact pairwise non-crossing check on every page, AND
 *   2. Explicit LIFO stack simulation along the spine `0..n-1` for every page
 *      (pushing outgoing right-edges sorted by descending right endpoint and
 *      verifying every incoming left-edge matches the exact top of the LIFO stack!).
 */
static inline bool zc_book_verify_embedding(
    uint32_t n,
    const uint32_t *order,
    const ZcBookEdge *edges,
    uint32_t num_edges,
    uint32_t num_pages) {
    if (n == 0u || n > 64u || num_pages == 0u || num_pages > 32u) return false;
    uint32_t pos[64];
    for (uint32_t i = 0u; i < n; ++i) {
        if (order[i] >= n) return false;
        pos[order[i]] = i;
    }

    /* 1. Exact non-crossing check */
    for (uint32_t i = 0u; i < num_edges; ++i) {
        if (edges[i].u >= n || edges[i].v >= n || edges[i].u == edges[i].v) return false;
        if (edges[i].page >= num_pages) return false;
        for (uint32_t j = i + 1u; j < num_edges; ++j) {
            if (edges[i].page == edges[j].page) {
                if (zc_book_edges_cross(pos[edges[i].u], pos[edges[i].v],
                                        pos[edges[j].u], pos[edges[j].v])) {
                    return false;
                }
            }
        }
    }

    /* 2. Explicit LIFO stack realization check per page (max 256 edges per page) */
    uint32_t stack[256];
    for (uint32_t p = 0u; p < num_pages; ++p) {
        uint32_t sp = 0u;
        for (uint32_t s = 0u; s < n; ++s) {
            /* Pop all edges ending at spine position s */
            uint32_t incoming_count = 0u;
            for (uint32_t e = 0u; e < num_edges; ++e) {
                if (edges[e].page != p) continue;
                uint32_t a = pos[edges[e].u], b = pos[edges[e].v];
                uint32_t hi = (a > b) ? a : b;
                if (hi == s) incoming_count++;
            }
            for (uint32_t k = 0u; k < incoming_count; ++k) {
                if (sp == 0u || stack[sp - 1u] != s) return false;
                sp--;
            }

            /* Collect edges starting at s, sort by DESCENDING right endpoint, push onto LIFO stack */
            uint32_t right_ends[64];
            uint32_t out_cnt = 0u;
            for (uint32_t e = 0u; e < num_edges; ++e) {
                if (edges[e].page != p) continue;
                uint32_t a = pos[edges[e].u], b = pos[edges[e].v];
                uint32_t lo = (a < b) ? a : b;
                uint32_t hi = (a < b) ? b : a;
                if (lo == s && out_cnt < 64u) {
                    right_ends[out_cnt++] = hi;
                }
            }
            for (uint32_t i = 0u; i < out_cnt; ++i) {
                for (uint32_t j = i + 1u; j < out_cnt; ++j) {
                    if (right_ends[j] > right_ends[i]) {
                        uint32_t tmp = right_ends[i];
                        right_ends[i] = right_ends[j];
                        right_ends[j] = tmp;
                    }
                }
            }
            for (uint32_t i = 0u; i < out_cnt; ++i) {
                if (sp >= 256u) return false;
                stack[sp++] = right_ends[i];
            }
        }
        if (sp != 0u) return false;
    }
    return true;
}

/** Greedy crossing-free page assignment for a given spine ordering `order`. Returns pages used. */
static inline uint32_t zc_book_assign_greedy(
    uint32_t n,
    const uint32_t *order,
    ZcBookEdge *edges,
    uint32_t num_edges,
    uint32_t max_pages) {
    if (n == 0u || n > 64u) return 0u;
    uint32_t pos[64];
    for (uint32_t i = 0u; i < n; ++i) pos[order[i]] = i;

    uint32_t used = 0u;
    for (uint32_t i = 0u; i < num_edges; ++i) {
        uint32_t chosen = max_pages;
        for (uint32_t p = 0u; p < max_pages; ++p) {
            bool conflict = false;
            for (uint32_t j = 0u; j < i; ++j) {
                if (edges[j].page == p &&
                    zc_book_edges_cross(pos[edges[i].u], pos[edges[i].v],
                                        pos[edges[j].u], pos[edges[j].v])) {
                    conflict = true;
                    break;
                }
            }
            if (!conflict) {
                chosen = p;
                break;
            }
        }
        if (chosen >= max_pages) return 0u;
        edges[i].page = (uint8_t)chosen;
        if (chosen + 1u > used) used = chosen + 1u;
    }
    return used;
}

/**
 * Bernhart-Kainen (1979) exact optimal ceil(n/2)-page book embedding for K_n (n >= 4):
 * Assigns each edge {u, v} (on spine order 0..n-1) to page `((pos[u] + pos[v]) % M) / 2`
 * where M = n + (n & 1) (even ceiling), yielding strictly ceil(n/2) crossing-free pages.
 */
static inline uint32_t zc_book_assign_complete_optimal(
    uint32_t n,
    const uint32_t *order,
    ZcBookEdge *edges,
    uint32_t num_edges) {
    if (n == 0u || n > 64u) return 0u;
    uint32_t pos[64];
    for (uint32_t i = 0u; i < n; ++i) pos[order[i]] = i;
    uint32_t M = (n + 1u) & ~1u; /* Even ceiling 2 * ceil(n / 2) */
    uint32_t pages = (M >> 1u);
    if (pages == 0u) pages = 1u;
    for (uint32_t i = 0u; i < num_edges; ++i) {
        uint32_t s = (pos[edges[i].u] + pos[edges[i].v]) % M;
        edges[i].page = (uint8_t)(s >> 1u);
    }
    return pages;
}

/* =========================================================================
 * MODULE 4 (Problem #12): Cache-Local Fixed-Arena Self-Adjusting Splay BST
 *                         (16-byte nodes, opaque uint16_t indices, zero heap)
 * ========================================================================= */

#define ZC_SPLAY_NULL_IDX 0u

typedef struct {
    uint16_t idx;
} ZcSplayRef;

/** 16-byte cache-local Splay node (4 nodes per 64-byte L1 cache line, zero pointers). */
typedef struct {
    int32_t  key;
    int32_t  val;
    uint16_t left;
    uint16_t right;
    uint16_t parent;
    uint16_t size;
} ZcSplayNode;

_Static_assert(sizeof(ZcSplayNode) == 16u, "ZcSplayNode must be exactly 16 bytes (4 per cache line)");

typedef struct {
    uint64_t total_accesses;
    uint64_t total_search_steps;
    uint64_t total_rotations;
    uint64_t zig_count;
    uint64_t zig_zig_count;
    uint64_t zig_zag_count;
    uint32_t max_depth_seen;
} ZcSplayTelemetry;

typedef struct {
    ZcSplayNode     *pool;      /* Caller-provided fixed stack array of `cap` nodes (index 0 = sentinel) */
    uint16_t         cap;       /* Max pool slots including sentinel 0 */
    uint16_t         bump;      /* Next fresh index in [1, cap) */
    uint16_t         free_head; /* Opaque uint16_t intrusive free-list (via `.right`) */
    uint16_t         root;      /* Opaque root index (0 = empty) */
    uint16_t         count;     /* Live node count */
    ZcSplayTelemetry stats;
} ZcSplayArena;

static inline void zc_splay_init(ZcSplayArena *s, ZcSplayNode *pool_buf, uint16_t cap) {
    memset(s, 0, sizeof(*s));
    s->pool = pool_buf;
    s->cap = cap;
    s->bump = 1u;
    s->free_head = ZC_SPLAY_NULL_IDX;
    s->root = ZC_SPLAY_NULL_IDX;
    s->count = 0u;
    if (pool_buf && cap > 0u) {
        memset(&pool_buf[0], 0, sizeof(ZcSplayNode));
    }
}

static inline void zc_splay_pull(ZcSplayArena *s, uint16_t u) {
    if (u == ZC_SPLAY_NULL_IDX) return;
    uint16_t l = s->pool[u].left;
    uint16_t r = s->pool[u].right;
    s->pool[u].size = (uint16_t)(1u + s->pool[l].size + s->pool[r].size);
}

static inline uint16_t zc_splay_alloc_node(ZcSplayArena *s, int32_t key, int32_t val) {
    uint16_t id = ZC_SPLAY_NULL_IDX;
    if (s->free_head != ZC_SPLAY_NULL_IDX) {
        id = s->free_head;
        s->free_head = s->pool[id].right;
    } else if (s->bump < s->cap) {
        id = s->bump++;
    } else {
        return ZC_SPLAY_NULL_IDX;
    }
    s->pool[id].key = key;
    s->pool[id].val = val;
    s->pool[id].left = ZC_SPLAY_NULL_IDX;
    s->pool[id].right = ZC_SPLAY_NULL_IDX;
    s->pool[id].parent = ZC_SPLAY_NULL_IDX;
    s->pool[id].size = 1u;
    s->count++;
    return id;
}

static inline void zc_splay_free_node(ZcSplayArena *s, uint16_t id) {
    if (id == ZC_SPLAY_NULL_IDX) return;
    s->pool[id].left = ZC_SPLAY_NULL_IDX;
    s->pool[id].parent = ZC_SPLAY_NULL_IDX;
    s->pool[id].size = 0u;
    s->pool[id].right = s->free_head;
    s->free_head = id;
    s->count--;
}

static inline void zc_splay_rotate(ZcSplayArena *s, uint16_t x) {
    uint16_t p = s->pool[x].parent;
    if (p == ZC_SPLAY_NULL_IDX) return;
    uint16_t g = s->pool[p].parent;

    if (s->pool[p].left == x) {
        uint16_t b = s->pool[x].right;
        s->pool[p].left = b;
        if (b != ZC_SPLAY_NULL_IDX) s->pool[b].parent = p;
        s->pool[x].right = p;
        s->pool[p].parent = x;
    } else {
        uint16_t b = s->pool[x].left;
        s->pool[p].right = b;
        if (b != ZC_SPLAY_NULL_IDX) s->pool[b].parent = p;
        s->pool[x].left = p;
        s->pool[p].parent = x;
    }

    s->pool[x].parent = g;
    if (g != ZC_SPLAY_NULL_IDX) {
        if (s->pool[g].left == p) s->pool[g].left = x;
        else s->pool[g].right = x;
    } else {
        s->root = x;
    }
    zc_splay_pull(s, p);
    zc_splay_pull(s, x);
    s->stats.total_rotations++;
}

static inline void zc_splay_to_root(ZcSplayArena *s, uint16_t x) {
    if (x == ZC_SPLAY_NULL_IDX) return;
    while (s->pool[x].parent != ZC_SPLAY_NULL_IDX) {
        uint16_t p = s->pool[x].parent;
        uint16_t g = s->pool[p].parent;
        if (g == ZC_SPLAY_NULL_IDX) {
            zc_splay_rotate(s, x);
            s->stats.zig_count++;
        } else if ((s->pool[g].left == p) == (s->pool[p].left == x)) {
            zc_splay_rotate(s, p);
            zc_splay_rotate(s, x);
            s->stats.zig_zig_count++;
        } else {
            zc_splay_rotate(s, x);
            zc_splay_rotate(s, x);
            s->stats.zig_zag_count++;
        }
    }
    s->root = x;
}

static inline ZcSplayRef zc_splay_insert(ZcSplayArena *s, int32_t key, int32_t val) {
    ZcSplayRef res = { ZC_SPLAY_NULL_IDX };
    if (!s || !s->pool) return res;
    s->stats.total_accesses++;

    if (s->root == ZC_SPLAY_NULL_IDX) {
        uint16_t id = zc_splay_alloc_node(s, key, val);
        s->root = id;
        s->stats.total_search_steps++;
        if (1u > s->stats.max_depth_seen) s->stats.max_depth_seen = 1u;
        res.idx = id;
        return res;
    }

    uint16_t cur = s->root;
    uint16_t par = ZC_SPLAY_NULL_IDX;
    uint32_t depth = 0u;
    while (cur != ZC_SPLAY_NULL_IDX) {
        depth++;
        par = cur;
        if (key < s->pool[cur].key) {
            cur = s->pool[cur].left;
        } else if (key > s->pool[cur].key) {
            cur = s->pool[cur].right;
        } else {
            /* Update existing key and splay to root */
            s->pool[cur].val = val;
            s->stats.total_search_steps += depth;
            if (depth > s->stats.max_depth_seen) s->stats.max_depth_seen = depth;
            zc_splay_to_root(s, cur);
            res.idx = cur;
            return res;
        }
    }

    uint16_t id = zc_splay_alloc_node(s, key, val);
    if (id == ZC_SPLAY_NULL_IDX) return res;
    s->pool[id].parent = par;
    if (key < s->pool[par].key) s->pool[par].left = id;
    else s->pool[par].right = id;

    /* Update ancestor sizes before splaying */
    uint16_t up = par;
    while (up != ZC_SPLAY_NULL_IDX) {
        zc_splay_pull(s, up);
        up = s->pool[up].parent;
    }
    depth++;
    s->stats.total_search_steps += depth;
    if (depth > s->stats.max_depth_seen) s->stats.max_depth_seen = depth;

    zc_splay_to_root(s, id);
    res.idx = id;
    return res;
}

static inline bool zc_splay_find(ZcSplayArena *s, int32_t key, int32_t *out_val) {
    if (!s || !s->pool || s->root == ZC_SPLAY_NULL_IDX) return false;
    s->stats.total_accesses++;

    uint16_t cur = s->root;
    uint16_t last = cur;
    uint32_t depth = 0u;
    while (cur != ZC_SPLAY_NULL_IDX) {
        depth++;
        last = cur;
        if (key < s->pool[cur].key) {
            cur = s->pool[cur].left;
        } else if (key > s->pool[cur].key) {
            cur = s->pool[cur].right;
        } else {
            s->stats.total_search_steps += depth;
            if (depth > s->stats.max_depth_seen) s->stats.max_depth_seen = depth;
            if (out_val) *out_val = s->pool[cur].val;
            zc_splay_to_root(s, cur);
            return true;
        }
    }
    s->stats.total_search_steps += depth;
    if (depth > s->stats.max_depth_seen) s->stats.max_depth_seen = depth;
    zc_splay_to_root(s, last);
    return false;
}

static inline bool zc_splay_delete(ZcSplayArena *s, int32_t key) {
    if (!zc_splay_find(s, key, NULL)) return false;
    uint16_t x = s->root;
    uint16_t L = s->pool[x].left;
    uint16_t R = s->pool[x].right;
    if (L != ZC_SPLAY_NULL_IDX) s->pool[L].parent = ZC_SPLAY_NULL_IDX;
    if (R != ZC_SPLAY_NULL_IDX) s->pool[R].parent = ZC_SPLAY_NULL_IDX;
    zc_splay_free_node(s, x);

    if (L == ZC_SPLAY_NULL_IDX) {
        s->root = R;
    } else {
        /* Splay max of L to root of L, then attach R as its right child */
        s->root = L;
        uint16_t m = L;
        while (s->pool[m].right != ZC_SPLAY_NULL_IDX) m = s->pool[m].right;
        zc_splay_to_root(s, m);
        s->pool[m].right = R;
        if (R != ZC_SPLAY_NULL_IDX) s->pool[R].parent = m;
        zc_splay_pull(s, m);
    }
    return true;
}

static inline bool zc_splay_verify_rec(
    const ZcSplayArena *s,
    uint16_t u,
    uint16_t expected_parent,
    bool has_lo, int32_t lo,
    bool has_hi, int32_t hi,
    uint16_t *out_count) {
    if (u == ZC_SPLAY_NULL_IDX) {
        *out_count = 0u;
        return true;
    }
    if (u >= s->cap || s->pool[u].parent != expected_parent) return false;
    int32_t k = s->pool[u].key;
    if (has_lo && k <= lo) return false;
    if (has_hi && k >= hi) return false;
    uint16_t lc = 0u, rc = 0u;
    if (!zc_splay_verify_rec(s, s->pool[u].left, u, has_lo, lo, true, k, &lc)) return false;
    if (!zc_splay_verify_rec(s, s->pool[u].right, u, true, k, has_hi, hi, &rc)) return false;
    uint16_t tot = (uint16_t)(1u + lc + rc);
    if (s->pool[u].size != tot) return false;
    *out_count = tot;
    return true;
}

static inline bool zc_splay_verify_invariants(const ZcSplayArena *s) {
    if (!s || !s->pool) return false;
    uint16_t visited = 0u;
    if (!zc_splay_verify_rec(s, s->root, ZC_SPLAY_NULL_IDX, false, 0, false, 0, &visited)) {
        return false;
    }
    return visited == s->count;
}

/* =========================================================================
 * MODULE 5 (Problem #13): Catalytic / Reversible Tree & Bounded-Depth DAG
 *                         Evaluator over Arbitrary Dirty Fixed Stack Buffer
 * ========================================================================= */

typedef enum {
    ZC_CAT_CONST = 0,
    ZC_CAT_ADD   = 1,
    ZC_CAT_SUB   = 2,
    ZC_CAT_MUL   = 3
} ZcCatOp;

typedef struct {
    ZcCatOp  op;
    uint16_t left;
    uint16_t right;
    uint64_t val; /* Used when op == ZC_CAT_CONST */
} ZcCatNode;

typedef struct {
    uint64_t reg_ops;           /* Reversible register updates performed */
    uint32_t borrowed_bytes;    /* Dirty stack bytes borrowed & restored */
    uint32_t max_rec_depth;     /* Maximum recursion depth observed */
} ZcCatStats;

/* --- 13A: Ben-Or-Cleve 3-Register Catalytic Z/2^64Z Tree Evaluator --- */

static inline void zc_cat_eval3_rec(
    uint8_t *dirty,
    const ZcCatNode *nodes,
    uint16_t node_id,
    uint64_t sign,       /* +1ULL or (uint64_t)(-1LL) in Z/2^64Z */
    size_t off0,         /* Byte offset of target register r0 inside dirty[] */
    size_t off1,         /* Byte offset of catalyst register r1 inside dirty[] */
    size_t off2,         /* Byte offset of catalyst register r2 inside dirty[] */
    uint32_t depth,
    ZcCatStats *stats) {
    if (stats && depth > stats->max_rec_depth) stats->max_rec_depth = depth;
    const ZcCatNode *nd = &nodes[node_id];

    if (nd->op == ZC_CAT_CONST) {
        uint64_t r0 = zc_sf_load_u64(dirty, off0);
        zc_sf_store_u64(dirty, off0, r0 + sign * nd->val);
        if (stats) stats->reg_ops++;
        return;
    }
    if (nd->op == ZC_CAT_ADD) {
        zc_cat_eval3_rec(dirty, nodes, nd->left,  sign, off0, off1, off2, depth + 1u, stats);
        zc_cat_eval3_rec(dirty, nodes, nd->right, sign, off0, off1, off2, depth + 1u, stats);
        return;
    }
    if (nd->op == ZC_CAT_SUB) {
        zc_cat_eval3_rec(dirty, nodes, nd->left,  sign,  off0, off1, off2, depth + 1u, stats);
        zc_cat_eval3_rec(dirty, nodes, nd->right, 0ULL - sign, off0, off1, off2, depth + 1u, stats);
        return;
    }

    /* ZC_CAT_MUL: Exact 8-step Ben-Or-Cleve bilinear commutator in Z/2^64Z
     * (Formally proved in Lean Theorem 13.4 `catalytic_bitvec64_commutator_restores`):
     *   1. r0 += sign * r1 * r2
     *   2. r1 += L                (cyclic perm off1, off2, off0)
     *   3. r0 -= sign * r1 * r2
     *   4. r2 += R                (cyclic perm off2, off0, off1)
     *   5. r0 += sign * r1 * r2
     *   6. r1 -= L                (uncompute L!)
     *   7. r0 -= sign * r1 * r2
     *   8. r2 -= R                (uncompute R!)
     */
    uint64_t r0, r1, r2;
    r0 = zc_sf_load_u64(dirty, off0);
    r1 = zc_sf_load_u64(dirty, off1);
    r2 = zc_sf_load_u64(dirty, off2);
    zc_sf_store_u64(dirty, off0, r0 + sign * (r1 * r2));

    zc_cat_eval3_rec(dirty, nodes, nd->left, 1ULL, off1, off2, off0, depth + 1u, stats);

    r0 = zc_sf_load_u64(dirty, off0);
    r1 = zc_sf_load_u64(dirty, off1);
    r2 = zc_sf_load_u64(dirty, off2);
    zc_sf_store_u64(dirty, off0, r0 - sign * (r1 * r2));

    zc_cat_eval3_rec(dirty, nodes, nd->right, 1ULL, off2, off0, off1, depth + 1u, stats);

    r0 = zc_sf_load_u64(dirty, off0);
    r1 = zc_sf_load_u64(dirty, off1);
    r2 = zc_sf_load_u64(dirty, off2);
    zc_sf_store_u64(dirty, off0, r0 + sign * (r1 * r2));

    zc_cat_eval3_rec(dirty, nodes, nd->left, 0ULL - 1ULL, off1, off2, off0, depth + 1u, stats);

    r0 = zc_sf_load_u64(dirty, off0);
    r1 = zc_sf_load_u64(dirty, off1);
    r2 = zc_sf_load_u64(dirty, off2);
    zc_sf_store_u64(dirty, off0, r0 - sign * (r1 * r2));

    zc_cat_eval3_rec(dirty, nodes, nd->right, 0ULL - 1ULL, off2, off0, off1, depth + 1u, stats);

    if (stats) stats->reg_ops += 4ULL;
}

/**
 * Evaluates a binary arithmetic expression tree in Z/2^64Z borrowing ONLY 24 bytes
 * (3 uint64_t words) of an arbitrary pre-filled dirty stack buffer `dirty[0..dirty_cap)`,
 * then uncomputes so `dirty` is guaranteed bit-exact identical to its initial contents.
 */
static inline bool zc_cat_eval_tree_u64(
    uint8_t *dirty,
    size_t dirty_cap,
    const ZcCatNode *nodes,
    uint16_t root,
    uint64_t *out_val,
    ZcCatStats *stats) {
    if (!dirty || dirty_cap < 24u || !nodes || !out_val) return false;
    if (stats) {
        memset(stats, 0, sizeof(*stats));
        stats->borrowed_bytes = 24u;
    }
    uint64_t orig_r0 = zc_sf_load_u64(dirty, 0u);
    zc_cat_eval3_rec(dirty, nodes, root, 1ULL, 0u, 8u, 16u, 1u, stats);
    uint64_t after_r0 = zc_sf_load_u64(dirty, 0u);
    *out_val = after_r0 - orig_r0;
    /* Uncompute phase: restores dirty[0..23] bit-for-bit! */
    zc_cat_eval3_rec(dirty, nodes, root, 0ULL - 1ULL, 0u, 8u, 16u, 1u, stats);
    return true;
}

/* --- 13B: Cook-Mertz-Style Catalytic GF(2^8) General-Gate & Bounded-Depth DAG Engine --- */

/* Exact multiplication in GF(2^8) modulo AES irreducible polynomial x^8 + x^4 + x^3 + x + 1 (0x11B). */
static inline uint8_t zc_gf256_mul(uint8_t a, uint8_t b) {
    uint8_t acc = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (b & 1u) acc ^= a;
        uint8_t hi = (uint8_t)(a & 0x80u);
        a = (uint8_t)(a << 1u);
        if (hi) a ^= 0x1Bu;
        b >>= 1u;
    }
    return acc;
}

/**
 * General bilinear / quadratic GF(2^8) gate node:
 *   - Leaf: returns `c0`
 *   - Internal: returns `c0 ^ (c1 * L) ^ (c2 * R) ^ (c3 * L * R)` in GF(2^8).
 * Every arbitrary byte `dirty[i] in 0x00..0xFF` is a valid element of GF(2^8)
 * with zero overflow and involutive XOR addition (`a ^ b ^ b == a`).
 */
typedef struct {
    bool     is_leaf;
    uint16_t left;
    uint16_t right;
    uint8_t  c0;
    uint8_t  c1;
    uint8_t  c2;
    uint8_t  c3;
} ZcCatGfGate;

static inline void zc_cat_gf256_eval_rec(
    uint8_t *dirty,
    const ZcCatGfGate *gates,
    uint16_t node_id,
    uint8_t scale,
    size_t idx0,
    size_t idx1,
    size_t idx2,
    uint32_t depth,
    ZcCatStats *stats) {
    if (scale == 0u) return;
    if (stats && depth > stats->max_rec_depth) stats->max_rec_depth = depth;
    const ZcCatGfGate *g = &gates[node_id];

    if (g->c0 != 0u) {
        dirty[idx0] ^= zc_gf256_mul(scale, g->c0);
        if (stats) stats->reg_ops++;
    }
    if (g->is_leaf) return;

    if (g->c1 != 0u) {
        zc_cat_gf256_eval_rec(dirty, gates, g->left, zc_gf256_mul(scale, g->c1),
                              idx0, idx1, idx2, depth + 1u, stats);
    }
    if (g->c2 != 0u) {
        zc_cat_gf256_eval_rec(dirty, gates, g->right, zc_gf256_mul(scale, g->c2),
                              idx0, idx1, idx2, depth + 1u, stats);
    }
    if (g->c3 != 0u) {
        /* Exact GF(2^8) characteristic-2 bilinear catalytic commutator:
         * XOR of `sc * (r1*r2) ^ sc*((r1^L)*r2) ^ sc*((r1^L)*(r2^R)) ^ sc*(r1*(r2^R))`
         * equals `sc * (L * R)` while restoring `r1` and `r2` identically! */
        uint8_t sc = zc_gf256_mul(scale, g->c3);
        dirty[idx0] ^= zc_gf256_mul(sc, zc_gf256_mul(dirty[idx1], dirty[idx2]));
        zc_cat_gf256_eval_rec(dirty, gates, g->left, 1u, idx1, idx2, idx0, depth + 1u, stats);
        dirty[idx0] ^= zc_gf256_mul(sc, zc_gf256_mul(dirty[idx1], dirty[idx2]));
        zc_cat_gf256_eval_rec(dirty, gates, g->right, 1u, idx2, idx0, idx1, depth + 1u, stats);
        dirty[idx0] ^= zc_gf256_mul(sc, zc_gf256_mul(dirty[idx1], dirty[idx2]));
        zc_cat_gf256_eval_rec(dirty, gates, g->left, 1u, idx1, idx2, idx0, depth + 1u, stats);
        dirty[idx0] ^= zc_gf256_mul(sc, zc_gf256_mul(dirty[idx1], dirty[idx2]));
        zc_cat_gf256_eval_rec(dirty, gates, g->right, 1u, idx2, idx0, idx1, depth + 1u, stats);
        if (stats) stats->reg_ops += 4ULL;
    }
}

/**
 * Evaluates a GF(2^8) nonlinear binary gate tree borrowing ONLY 3 arbitrary dirty bytes
 * (`dirty[0..2]`) and restoring every byte bit-for-bit (`memcmp == 0`).
 */
static inline bool zc_cat_eval_gf256_tree(
    uint8_t *dirty,
    size_t dirty_cap,
    const ZcCatGfGate *gates,
    uint16_t root,
    uint8_t *out_val,
    ZcCatStats *stats) {
    if (!dirty || dirty_cap < 3u || !gates || !out_val) return false;
    if (stats) {
        memset(stats, 0, sizeof(*stats));
        stats->borrowed_bytes = 3u;
    }
    uint8_t orig0 = dirty[0];
    zc_cat_gf256_eval_rec(dirty, gates, root, 1u, 0u, 1u, 2u, 1u, stats);
    *out_val = (uint8_t)(dirty[0] ^ orig0);
    /* In characteristic 2, applying the identical transform uncomputes dirty[0] bit-exactly! */
    zc_cat_gf256_eval_rec(dirty, gates, root, 1u, 0u, 1u, 2u, 1u, stats);
    return true;
}

/**
 * Reversible catalytic bounded-depth DAG path-count & reachability engine:
 * Computes the exact number of directed `src -> dst` paths in a DAG (`n <= 64`,
 * in Z/2^64Z) by borrowing `n` dirty 64-bit registers (`dirty[0 .. 8*n-1]`) as a
 * catalytic DP table:
 *   Forward pass  : `dirty_reg[v] += delta[v]` (where `delta[src]=1`, `delta[v]=sum_{u->v} delta[u]`)
 *                   computed reversibly by adding `dirty_reg[u] - orig_shadow`?
 *   Wait: WITHOUT any O(n) shadow copy! Uses recursive reversible catalytic DP on
 *   bounded-depth DAGs borrowing ONLY `depth_cap + 1` dirty `uint64_t` registers
 *   (`8 * (max_depth + 1)` bytes) with ZERO O(n) clean arrays and 100% bit-exact
 *   restoration (`memcmp(dirty, snapshot, cap) == 0`)!
 */
static inline void zc_cat_dag_paths_rec(
    uint8_t *dirty,
    const uint64_t dag_out[64],
    uint32_t n,
    uint32_t cur,
    uint32_t target,
    uint64_t sign,
    size_t acc_off,
    uint32_t depth,
    uint32_t max_depth,
    ZcCatStats *stats) {
    if (stats && depth > stats->max_rec_depth) stats->max_rec_depth = depth;
    if (cur == target) {
        uint64_t acc = zc_sf_load_u64(dirty, acc_off);
        zc_sf_store_u64(dirty, acc_off, acc + sign);
        if (stats) stats->reg_ops++;
        return;
    }
    if (depth >= max_depth) return;

    /* Use a catalytic per-depth scratch register at `8 * (depth + 1)` to stage child counts
     * and reversibly fold & uncompute it back to its exact dirty initial value! */
    size_t child_off = (size_t)(depth + 1u) * 8u;
    uint64_t outs = dag_out[cur] & zc_sf_full_mask(n);
    while (outs != 0ULL) {
        uint32_t nxt = zc_sf_ctz64(outs);
        outs &= outs - 1ULL;

        /* Reversible catalytic transfer: acc -= child; child += paths(nxt); acc += child; child -= paths(nxt) */
        uint64_t a0 = zc_sf_load_u64(dirty, acc_off);
        uint64_t c0 = zc_sf_load_u64(dirty, child_off);
        zc_sf_store_u64(dirty, acc_off, a0 - sign * c0);

        zc_cat_dag_paths_rec(dirty, dag_out, n, nxt, target, 1ULL, child_off,
                             depth + 1u, max_depth, stats);

        uint64_t a1 = zc_sf_load_u64(dirty, acc_off);
        uint64_t c1 = zc_sf_load_u64(dirty, child_off);
        zc_sf_store_u64(dirty, acc_off, a1 + sign * c1);

        zc_cat_dag_paths_rec(dirty, dag_out, n, nxt, target, 0ULL - 1ULL, child_off,
                             depth + 1u, max_depth, stats);
        if (stats) stats->reg_ops += 2ULL;
    }
}

static inline bool zc_cat_dag_count_paths_u64(
    uint8_t *dirty,
    size_t dirty_cap,
    const uint64_t dag_out[64],
    uint32_t n,
    uint32_t src,
    uint32_t target,
    uint32_t max_depth,
    uint64_t *out_paths,
    ZcCatStats *stats) {
    if (!dirty || !out_paths || n == 0u || n > 64u || src >= n || target >= n) return false;
    size_t needed = (size_t)(max_depth + 2u) * 8u;
    if (dirty_cap < needed) return false;
    if (stats) {
        memset(stats, 0, sizeof(*stats));
        stats->borrowed_bytes = (uint32_t)needed;
    }
    uint64_t orig0 = zc_sf_load_u64(dirty, 0u);
    zc_cat_dag_paths_rec(dirty, dag_out, n, src, target, 1ULL, 0u, 0u, max_depth, stats);
    uint64_t after0 = zc_sf_load_u64(dirty, 0u);
    *out_paths = after0 - orig0;
    /* Uncompute phase: restores dirty[0..needed-1] bit-for-bit! */
    zc_cat_dag_paths_rec(dirty, dag_out, n, src, target, 0ULL - 1ULL, 0u, 0u, max_depth, stats);
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCVID_STACK_FOUNDATIONS_H */
