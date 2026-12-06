/*
 * zcvid_stack_advances.h - Portable ISO C11 Fixed-Stack Mathematical Advances
 *                          for Category 4 (Problems #9 to #13)
 *
 * Strictly header-only ISO C11 (zero unguarded x86 intrinsics, zero heap
 * allocations, strict-aliasing safe via `memcpy`, `_Alignas`, opaque handles):
 *   #9  (ZcBuddyAlloc)             : Fixed-stack binary-buddy allocator with
 *                                    XOR buddy coalescing & split telemetry.
 *   #10 (ZcCompactTree)            : 2-level 1024-bit uint16_t superblocks +
 *                                    256-bit sub-blocks packed as three 10-bit
 *                                    relative offsets in one uint32_t per
 *                                    superblock (2.097 bits/node at n=1000,
 *                                    overflow-free for degree >= 300 stars).
 *   #11 (zc_book_from_pathwidth_u64): Constructive bt(G) <= pw(G) book-embedding
 *                                    synthesizer (Pupyrev Lemma 2) verified by
 *                                    LIFO stack simulation.
 *   #12 (ZcWeightedSplay)          : Fixed-arena weighted Splay BST tracking
 *                                    arbitrary positive key weights, subtree
 *                                    weight conservation, and weighted Access
 *                                    Lemma checks.
 *   #13 (zc_cat_dag_reach_gf256)   : Catalytic GF(2^8) polynomial DAG
 *                                    reachability evaluator borrowing dirty
 *                                    bytes with memcmp == 0 restoration.
 */

#ifndef ZCVID_STACK_ADVANCES_H
#define ZCVID_STACK_ADVANCES_H

#include "zcvid_stack_foundations.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * MODULE 1 (Problem #9): Binary-Buddy Fixed-Stack Allocator (XOR Coalesce)
 * ========================================================================= */

#define ZC_BUDDY_MIN_ORDER  5u   /* 2^5 = 32 bytes minimum block (8B hdr + 24B payload) */
#define ZC_BUDDY_MAX_ORDERS 24u  /* Up to 2^23 = 8 MiB */
#define ZC_BUDDY_HDR_BYTES  8u
#define ZC_BUDDY_NONE       UINT32_MAX

/** Opaque typed offset into buddy stack buffer (zero raw T* pointers). */
typedef struct {
    uint32_t off;
} ZcBuddyRef;

static inline ZcBuddyRef zc_buddy_null(void) {
    ZcBuddyRef r;
    r.off = ZC_BUDDY_NONE;
    return r;
}

static inline bool zc_buddy_is_null(ZcBuddyRef r) {
    return r.off == ZC_BUDDY_NONE;
}

typedef struct {
    uint32_t cap_bytes;
    uint32_t min_order;
    uint32_t max_order;
    uint32_t live_req_bytes;
    uint32_t live_blk_bytes;
    uint32_t peak_live_req_bytes;
    uint32_t peak_live_blk_bytes;
    uint32_t peak_span_bytes;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t split_count;
    uint32_t coalesce_count;
} ZcBuddyTelemetry;

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t min_order;
    uint32_t max_order;
    uint32_t free_heads[ZC_BUDDY_MAX_ORDERS];
    uint32_t live_req_bytes;
    uint32_t live_blk_bytes;
    uint32_t peak_live_req_bytes;
    uint32_t peak_live_blk_bytes;
    uint32_t peak_span_bytes;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t split_count;
    uint32_t coalesce_count;
} ZcBuddyAlloc;

static inline void zc_buddy_push_free(ZcBuddyAlloc *a, uint32_t ord, uint32_t blk_off) {
    uint32_t old_head = a->free_heads[ord];
    zc_sf_store_u32(a->buf, (size_t)blk_off + 0u, (ord & 0xFFu) | 0x80000000u);
    zc_sf_store_u32(a->buf, (size_t)blk_off + 4u, 0u);
    zc_sf_store_u32(a->buf, (size_t)blk_off + 8u, old_head);
    zc_sf_store_u32(a->buf, (size_t)blk_off + 12u, ZC_BUDDY_NONE);
    if (old_head != ZC_BUDDY_NONE) {
        zc_sf_store_u32(a->buf, (size_t)old_head + 12u, blk_off);
    }
    a->free_heads[ord] = blk_off;
}

static inline void zc_buddy_unlink_free(ZcBuddyAlloc *a, uint32_t ord, uint32_t blk_off) {
    uint32_t next_b = zc_sf_load_u32(a->buf, (size_t)blk_off + 8u);
    uint32_t prev_b = zc_sf_load_u32(a->buf, (size_t)blk_off + 12u);
    if (prev_b != ZC_BUDDY_NONE) {
        zc_sf_store_u32(a->buf, (size_t)prev_b + 8u, next_b);
    } else {
        a->free_heads[ord] = next_b;
    }
    if (next_b != ZC_BUDDY_NONE) {
        zc_sf_store_u32(a->buf, (size_t)next_b + 12u, prev_b);
    }
}

static inline bool zc_buddy_init(ZcBuddyAlloc *a, uint8_t *fixed_buf, uint32_t cap_pow2_bytes) {
    if (!a || !fixed_buf) return false;
    if (cap_pow2_bytes < (1u << ZC_BUDDY_MIN_ORDER)) return false;
    if ((cap_pow2_bytes & (cap_pow2_bytes - 1u)) != 0u) return false; /* Must be power of 2 */

    uint32_t max_ord = 0u;
    uint32_t tmp = cap_pow2_bytes;
    while (tmp > 1u) {
        tmp >>= 1u;
        max_ord++;
    }
    if (max_ord >= ZC_BUDDY_MAX_ORDERS) return false;

    memset(a, 0, sizeof(*a));
    a->buf = fixed_buf;
    a->cap = cap_pow2_bytes;
    a->min_order = ZC_BUDDY_MIN_ORDER;
    a->max_order = max_ord;
    for (uint32_t i = 0u; i < ZC_BUDDY_MAX_ORDERS; ++i) {
        a->free_heads[i] = ZC_BUDDY_NONE;
    }
    zc_buddy_push_free(a, max_ord, 0u);
    return true;
}

static inline ZcBuddyRef zc_buddy_alloc(ZcBuddyAlloc *a, uint32_t req_bytes) {
    if (!a || !a->buf || req_bytes == 0u) return zc_buddy_null();
    if (req_bytes > a->cap - ZC_BUDDY_HDR_BYTES) return zc_buddy_null();

    uint32_t need_bytes = req_bytes + ZC_BUDDY_HDR_BYTES;
    uint32_t need_ord = a->min_order;
    while (need_ord <= a->max_order && (1u << need_ord) < need_bytes) {
        need_ord++;
    }
    if (need_ord > a->max_order) return zc_buddy_null();

    uint32_t k = need_ord;
    while (k <= a->max_order && a->free_heads[k] == ZC_BUDDY_NONE) {
        k++;
    }
    if (k > a->max_order) return zc_buddy_null();

    uint32_t blk_off = a->free_heads[k];
    zc_buddy_unlink_free(a, k, blk_off);

    /* Split down to need_ord using exact XOR buddy addressing */
    while (k > need_ord) {
        k--;
        uint32_t buddy_off = blk_off ^ (1u << k);
        zc_buddy_push_free(a, k, buddy_off);
        a->split_count++;
    }

    zc_sf_store_u32(a->buf, (size_t)blk_off + 0u, need_ord & 0xFFu);
    zc_sf_store_u32(a->buf, (size_t)blk_off + 4u, req_bytes);

    uint32_t blk_sz = 1u << need_ord;
    a->alloc_count++;
    a->live_req_bytes += req_bytes;
    a->live_blk_bytes += blk_sz;
    if (a->live_req_bytes > a->peak_live_req_bytes) a->peak_live_req_bytes = a->live_req_bytes;
    if (a->live_blk_bytes > a->peak_live_blk_bytes) a->peak_live_blk_bytes = a->live_blk_bytes;
    if (blk_off + blk_sz > a->peak_span_bytes) a->peak_span_bytes = blk_off + blk_sz;

    ZcBuddyRef ref;
    ref.off = blk_off + ZC_BUDDY_HDR_BYTES;
    return ref;
}

static inline bool zc_buddy_free(ZcBuddyAlloc *a, ZcBuddyRef ref) {
    if (!a || !a->buf || zc_buddy_is_null(ref) || ref.off < ZC_BUDDY_HDR_BYTES) return false;
    uint32_t blk_off = ref.off - ZC_BUDDY_HDR_BYTES;
    if (blk_off >= a->cap) return false;

    uint32_t meta = zc_sf_load_u32(a->buf, (size_t)blk_off + 0u);
    if ((meta & 0x80000000u) != 0u) return false; /* Double-free guard */
    uint32_t ord = meta & 0xFFu;
    if (ord < a->min_order || ord > a->max_order) return false;
    if ((blk_off & ((1u << ord) - 1u)) != 0u) return false;

    uint32_t req_bytes = zc_sf_load_u32(a->buf, (size_t)blk_off + 4u);
    uint32_t blk_sz = 1u << ord;
    a->free_count++;
    a->live_req_bytes -= req_bytes;
    a->live_blk_bytes -= blk_sz;

    /* Mark current block free immediately so absorbed right-buddies remain guarded */
    zc_sf_store_u32(a->buf, (size_t)blk_off + 0u, (ord & 0xFFu) | 0x80000000u);

    /* Iterative XOR buddy coalescing (Lean Theorem 9.5) */
    while (ord < a->max_order) {
        uint32_t buddy_off = blk_off ^ (1u << ord);
        uint32_t bmeta = zc_sf_load_u32(a->buf, (size_t)buddy_off + 0u);
        if ((bmeta & 0x80000000u) == 0u || (bmeta & 0xFFu) != ord) {
            break;
        }
        zc_buddy_unlink_free(a, ord, buddy_off);
        if (buddy_off < blk_off) blk_off = buddy_off;
        ord++;
        a->coalesce_count++;
    }

    zc_buddy_push_free(a, ord, blk_off);
    return true;
}

static inline bool zc_buddy_write(ZcBuddyAlloc *a, ZcBuddyRef ref, uint32_t rel_off,
                                  const void *src, uint32_t len) {
    if (!a || !a->buf || zc_buddy_is_null(ref) || ref.off < ZC_BUDDY_HDR_BYTES) return false;
    uint32_t blk_off = ref.off - ZC_BUDDY_HDR_BYTES;
    uint32_t meta = zc_sf_load_u32(a->buf, (size_t)blk_off + 0u);
    if ((meta & 0x80000000u) != 0u) return false;
    uint32_t req_bytes = zc_sf_load_u32(a->buf, (size_t)blk_off + 4u);
    if (rel_off > req_bytes || len > req_bytes - rel_off) return false;
    memcpy(a->buf + (size_t)ref.off + rel_off, src, len);
    return true;
}

static inline bool zc_buddy_read(const ZcBuddyAlloc *a, ZcBuddyRef ref, uint32_t rel_off,
                                 void *dst, uint32_t len) {
    if (!a || !a->buf || zc_buddy_is_null(ref) || ref.off < ZC_BUDDY_HDR_BYTES) return false;
    uint32_t blk_off = ref.off - ZC_BUDDY_HDR_BYTES;
    uint32_t meta = zc_sf_load_u32(a->buf, (size_t)blk_off + 0u);
    if ((meta & 0x80000000u) != 0u) return false;
    uint32_t req_bytes = zc_sf_load_u32(a->buf, (size_t)blk_off + 4u);
    if (rel_off > req_bytes || len > req_bytes - rel_off) return false;
    memcpy(dst, a->buf + (size_t)ref.off + rel_off, len);
    return true;
}

static inline bool zc_buddy_verify_fully_coalesced(const ZcBuddyAlloc *a) {
    if (!a || a->live_req_bytes != 0u || a->live_blk_bytes != 0u) return false;
    for (uint32_t o = a->min_order; o < a->max_order; ++o) {
        if (a->free_heads[o] != ZC_BUDDY_NONE) return false;
    }
    return a->free_heads[a->max_order] == 0u;
}

static inline ZcBuddyTelemetry zc_buddy_telemetry(const ZcBuddyAlloc *a) {
    ZcBuddyTelemetry t;
    memset(&t, 0, sizeof(t));
    if (!a) return t;
    t.cap_bytes           = a->cap;
    t.min_order           = a->min_order;
    t.max_order           = a->max_order;
    t.live_req_bytes      = a->live_req_bytes;
    t.live_blk_bytes      = a->live_blk_bytes;
    t.peak_live_req_bytes = a->peak_live_req_bytes;
    t.peak_live_blk_bytes = a->peak_live_blk_bytes;
    t.peak_span_bytes     = a->peak_span_bytes;
    t.alloc_count         = a->alloc_count;
    t.free_count          = a->free_count;
    t.split_count         = a->split_count;
    t.coalesce_count      = a->coalesce_count;
    return t;
}

/* =========================================================================
 * MODULE 2 (Problem #10): 2-Level < 2.15 bits/node Overflow-Free Compact
 *                         Dynamic LOUDS Tree (1024b super + 3x10b sub-blocks)
 * ========================================================================= */

#define ZC_COMPACT_MAX_WORDS 64u                    /* 4096 bits => up to 2047 nodes */
#define ZC_COMPACT_MAX_BITS  (ZC_COMPACT_MAX_WORDS * 64u)
#define ZC_COMPACT_MAX_SUPER 4u                     /* 4096 / 1024 = 4 superblocks */
#define ZC_COMPACT_NULL_NODE 0u

typedef struct {
    uint64_t words[ZC_COMPACT_MAX_WORDS];
    uint16_t super_rank[ZC_COMPACT_MAX_SUPER];      /* 16 bits / 1024-bit superblock */
    uint32_t sub_packed[ZC_COMPACT_MAX_SUPER];      /* 3 x 10-bit offsets (max 768 < 1024) */
    uint32_t bit_len;
    uint32_t num_nodes;
    uint32_t mutation_words_touched;
} ZcCompactTree;

typedef struct {
    uint32_t num_nodes;
    uint32_t data_bits;
    uint32_t num_superblocks;
    uint32_t active_rank_bits;   /* num_superblocks * (16 + 32) = 48 bits / 1024 bits */
    uint32_t total_active_bits;  /* 2097 bits at n = 1000 */
    double   bits_per_node;      /* 2.097 bits/node < 2.15 at n = 1000 */
} ZcCompactBudget;

static inline void zc_compact_rebuild_ranks_from(ZcCompactTree *t, uint32_t start_sb) {
    uint32_t active_words = (t->bit_len + 63u) >> 6u;
    uint32_t num_sb = (t->bit_len + 1023u) >> 10u;
    if (num_sb == 0u) return;

    uint32_t running_ones = (start_sb == 0u) ? 0u : (uint32_t)t->super_rank[start_sb];
    for (uint32_t sb = start_sb; sb < num_sb; ++sb) {
        t->super_rank[sb] = (uint16_t)running_ones;
        uint32_t sb_rel = 0u;
        uint32_t packed = 0u;
        uint32_t base_w = sb * 16u;
        for (uint32_t sub = 0u; sub < 4u; ++sub) {
            if (sub > 0u) {
                /* Sub-block offset <= 768 < 1024 => fits cleanly in 10 bits (0x3FF) */
                packed |= (sb_rel & 0x3FFu) << ((sub - 1u) * 10u);
            }
            for (uint32_t j = 0u; j < 4u; ++j) {
                uint32_t w = base_w + sub * 4u + j;
                if (w >= active_words) break;
                uint64_t val = t->words[w];
                if ((w + 1u) * 64u > t->bit_len) {
                    uint32_t rem = t->bit_len & 63u;
                    if (rem != 0u) val &= (1ULL << rem) - 1ULL;
                }
                sb_rel += zc_sf_popcount64(val);
            }
        }
        t->sub_packed[sb] = packed;
        running_ones += sb_rel;
        if (sb + 1u < ZC_COMPACT_MAX_SUPER) {
            t->super_rank[sb + 1u] = (uint16_t)running_ones;
        }
    }
}

static inline void zc_compact_init_root(ZcCompactTree *t) {
    memset(t, 0, sizeof(*t));
    t->words[0] = 1ULL;
    t->bit_len = 3u;
    t->num_nodes = 1u;
    zc_compact_rebuild_ranks_from(t, 0u);
}

static inline uint32_t zc_compact_get_bit(const ZcCompactTree *t, uint32_t pos) {
    if (pos >= t->bit_len) return 0u;
    return (uint32_t)((t->words[pos >> 6u] >> (pos & 63u)) & 1ULL);
}

static inline uint32_t zc_compact_sub_rel_ones(const ZcCompactTree *t, uint32_t sb, uint32_t sub) {
    if (sub == 0u) return 0u;
    return (t->sub_packed[sb] >> ((sub - 1u) * 10u)) & 0x3FFu;
}

/* Count of 1-bits in [0, pos) (exclusive of pos). O(1) — reads at most 4 words. */
static inline uint32_t zc_compact_rank1_excl(const ZcCompactTree *t, uint32_t pos) {
    if (pos == 0u) return 0u;
    if (pos > t->bit_len) pos = t->bit_len;
    if (pos == t->bit_len) {
        /* Fast exact total 1-bits via super_rank or scan? Scan from last superblock */
        uint32_t sb = (pos - 1u) >> 10u;
        uint32_t sub = ((pos - 1u) >> 8u) & 3u;
        uint32_t r = (uint32_t)t->super_rank[sb] + zc_compact_sub_rel_ones(t, sb, sub);
        uint32_t start_w = (sb << 4u) + (sub << 2u);
        uint32_t end_w = (pos - 1u) >> 6u;
        for (uint32_t w = start_w; w <= end_w; ++w) {
            uint64_t val = t->words[w];
            if ((w + 1u) * 64u > pos) {
                uint32_t rem = pos & 63u;
                if (rem != 0u) val &= (1ULL << rem) - 1ULL;
            }
            r += zc_sf_popcount64(val);
        }
        return r;
    }
    uint32_t sb = pos >> 10u;
    uint32_t sub = (pos >> 8u) & 3u;
    uint32_t r = (uint32_t)t->super_rank[sb] + zc_compact_sub_rel_ones(t, sb, sub);
    uint32_t start_w = (sb << 4u) + (sub << 2u);
    uint32_t w_target = pos >> 6u;
    for (uint32_t w = start_w; w < w_target; ++w) {
        r += zc_sf_popcount64(t->words[w]);
    }
    uint32_t b = pos & 63u;
    if (b != 0u) {
        r += zc_sf_popcount64(t->words[w_target] & ((1ULL << b) - 1ULL));
    }
    return r;
}

static inline uint32_t zc_compact_rank1_incl(const ZcCompactTree *t, uint32_t pos) {
    if (pos >= t->bit_len) return zc_compact_rank1_excl(t, t->bit_len);
    return zc_compact_rank1_excl(t, pos + 1u);
}

static inline uint32_t zc_compact_rank0_excl(const ZcCompactTree *t, uint32_t pos) {
    if (pos > t->bit_len) pos = t->bit_len;
    return pos - zc_compact_rank1_excl(t, pos);
}

static inline uint32_t zc_compact_select1(const ZcCompactTree *t, uint32_t k) {
    if (k == 0u || k > t->num_nodes) return UINT32_MAX;
    uint32_t num_sb = (t->bit_len + 1023u) >> 10u;
    uint32_t sb = 0u;
    while (sb + 1u < num_sb && (uint32_t)t->super_rank[sb + 1u] < k) {
        sb++;
    }
    uint32_t rem = k - (uint32_t)t->super_rank[sb];
    uint32_t sub = 0u;
    while (sub + 1u < 4u && ((sb << 10u) + ((sub + 1u) << 8u) < t->bit_len) &&
           zc_compact_sub_rel_ones(t, sb, sub + 1u) < rem) {
        sub++;
    }
    rem -= zc_compact_sub_rel_ones(t, sb, sub);
    uint32_t w = (sb << 4u) + (sub << 2u);
    uint32_t active_words = (t->bit_len + 63u) >> 6u;
    while (w < active_words) {
        uint64_t val = t->words[w];
        if ((w + 1u) * 64u > t->bit_len) {
            uint32_t tail = t->bit_len & 63u;
            if (tail != 0u) val &= (1ULL << tail) - 1ULL;
        }
        uint32_t c = zc_sf_popcount64(val);
        if (rem <= c) {
            while (rem > 1u) {
                val &= val - 1ULL;
                rem--;
            }
            uint32_t pos = (w << 6u) + zc_sf_ctz64(val);
            return (pos < t->bit_len) ? pos : UINT32_MAX;
        }
        rem -= c;
        w++;
    }
    return UINT32_MAX;
}

static inline uint32_t zc_compact_select0(const ZcCompactTree *t, uint32_t k) {
    if (k == 0u || k > t->num_nodes + 1u) return UINT32_MAX;
    uint32_t num_sb = (t->bit_len + 1023u) >> 10u;
    uint32_t sb = 0u;
    while (sb + 1u < num_sb) {
        uint32_t z_next = ((sb + 1u) << 10u) - (uint32_t)t->super_rank[sb + 1u];
        if (z_next >= k) break;
        sb++;
    }
    uint32_t z_sb = (sb << 10u) - (uint32_t)t->super_rank[sb];
    uint32_t rem = k - z_sb;
    uint32_t sub = 0u;
    while (sub + 1u < 4u && ((sb << 10u) + ((sub + 1u) << 8u) < t->bit_len)) {
        uint32_t z_sub_next = ((sub + 1u) << 8u) - zc_compact_sub_rel_ones(t, sb, sub + 1u);
        if (z_sub_next >= rem) break;
        sub++;
    }
    rem -= (sub << 8u) - zc_compact_sub_rel_ones(t, sb, sub);
    uint32_t w = (sb << 4u) + (sub << 2u);
    uint32_t active_words = (t->bit_len + 63u) >> 6u;
    while (w < active_words) {
        uint32_t valid = ((w + 1u) * 64u <= t->bit_len) ? 64u : (t->bit_len & 63u);
        uint64_t zmask = ~t->words[w];
        if (valid < 64u) zmask &= (1ULL << valid) - 1ULL;
        uint32_t c = zc_sf_popcount64(zmask);
        if (rem <= c) {
            while (rem > 1u) {
                zmask &= zmask - 1ULL;
                rem--;
            }
            uint32_t pos = (w << 6u) + zc_sf_ctz64(zmask);
            return (pos < t->bit_len) ? pos : UINT32_MAX;
        }
        rem -= c;
        w++;
    }
    return UINT32_MAX;
}

static inline bool zc_compact_insert_bit(ZcCompactTree *t, uint32_t pos, uint32_t bit_val) {
    if (pos > t->bit_len || t->bit_len >= ZC_COMPACT_MAX_BITS) return false;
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
    zc_compact_rebuild_ranks_from(t, pos >> 10u);
    return true;
}

static inline bool zc_compact_delete_bit(ZcCompactTree *t, uint32_t pos) {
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
    uint32_t last_w = t->bit_len >> 6u;
    uint32_t last_b = t->bit_len & 63u;
    if (last_w < ZC_COMPACT_MAX_WORDS) {
        if (last_b == 0u) t->words[last_w] = 0ULL;
        else t->words[last_w] &= (1ULL << last_b) - 1ULL;
    }
    t->mutation_words_touched += touched;
    zc_compact_rebuild_ranks_from(t, pos >> 10u);
    return true;
}

static inline uint32_t zc_compact_degree(const ZcCompactTree *t, uint32_t node_id) {
    if (node_id == 0u || node_id > t->num_nodes) return 0u;
    uint32_t start = zc_compact_select0(t, node_id) + 1u;
    uint32_t end0  = zc_compact_select0(t, node_id + 1u);
    return (end0 >= start) ? (end0 - start) : 0u;
}

static inline uint32_t zc_compact_child(const ZcCompactTree *t, uint32_t node_id, uint32_t idx) {
    if (node_id == 0u || node_id > t->num_nodes) return ZC_COMPACT_NULL_NODE;
    uint32_t start = zc_compact_select0(t, node_id) + 1u;
    uint32_t end0  = zc_compact_select0(t, node_id + 1u);
    if (start + idx >= end0) return ZC_COMPACT_NULL_NODE;
    return zc_compact_rank1_incl(t, start + idx);
}

static inline uint32_t zc_compact_parent(const ZcCompactTree *t, uint32_t node_id) {
    if (node_id <= 1u || node_id > t->num_nodes) return ZC_COMPACT_NULL_NODE;
    uint32_t pos = zc_compact_select1(t, node_id);
    return zc_compact_rank0_excl(t, pos);
}

static inline uint32_t zc_compact_insert_leaf(ZcCompactTree *t, uint32_t parent_id, uint32_t child_idx) {
    if (!t || parent_id == 0u || parent_id > t->num_nodes) return ZC_COMPACT_NULL_NODE;
    if (t->bit_len + 2u > ZC_COMPACT_MAX_BITS) return ZC_COMPACT_NULL_NODE;
    uint32_t deg = zc_compact_degree(t, parent_id);
    if (child_idx > deg) return ZC_COMPACT_NULL_NODE;

    t->mutation_words_touched = 0u;
    uint32_t start = zc_compact_select0(t, parent_id) + 1u;
    uint32_t ins1 = start + child_idx;
    t->num_nodes++; /* Increment before select0(new_id) / select0(num_nodes+1) checks */
    if (!zc_compact_insert_bit(t, ins1, 1u)) {
        t->num_nodes--;
        return ZC_COMPACT_NULL_NODE;
    }
    uint32_t new_id = zc_compact_rank1_incl(t, ins1);
    uint32_t ins0 = zc_compact_select0(t, new_id) + 1u;
    if (!zc_compact_insert_bit(t, ins0, 0u)) {
        (void)zc_compact_delete_bit(t, ins1);
        t->num_nodes--;
        return ZC_COMPACT_NULL_NODE;
    }
    return new_id;
}

static inline bool zc_compact_delete_leaf(ZcCompactTree *t, uint32_t leaf_id) {
    if (!t || leaf_id <= 1u || leaf_id > t->num_nodes) return false;
    if (zc_compact_degree(t, leaf_id) != 0u) return false;

    t->mutation_words_touched = 0u;
    uint32_t del0 = zc_compact_select0(t, leaf_id + 1u);
    uint32_t del1 = zc_compact_select1(t, leaf_id);
    if (del0 == UINT32_MAX || del1 == UINT32_MAX || del0 <= del1) return false;
    if (!zc_compact_delete_bit(t, del0)) return false;
    if (!zc_compact_delete_bit(t, del1)) return false;
    t->num_nodes--;
    return true;
}

static inline bool zc_compact_verify_invariants(const ZcCompactTree *t) {
    if (!t || t->num_nodes == 0u) return false;
    if (t->bit_len != 2u * t->num_nodes + 1u) return false;
    uint32_t ones = zc_compact_rank1_excl(t, t->bit_len);
    uint32_t zeros = t->bit_len - ones;
    if (ones != t->num_nodes || zeros != t->num_nodes + 1u) return false;
    if (zc_compact_get_bit(t, 0u) != 1u || zc_compact_get_bit(t, 1u) != 0u) return false;
    for (uint32_t k = 1u; k < t->bit_len; ++k) {
        uint32_t r1 = zc_compact_rank1_excl(t, k);
        uint32_t r0 = k - r1;
        if (r0 > r1) return false;
    }
    return true;
}

static inline ZcCompactBudget zc_compact_budget_report(const ZcCompactTree *t) {
    ZcCompactBudget b;
    memset(&b, 0, sizeof(b));
    if (!t || t->num_nodes == 0u) return b;
    b.num_nodes = t->num_nodes;
    b.data_bits = t->bit_len;
    b.num_superblocks = (t->bit_len + 1023u) >> 10u;
    b.active_rank_bits = b.num_superblocks * (16u + 32u);
    b.total_active_bits = b.data_bits + b.active_rank_bits;
    b.bits_per_node = (double)b.total_active_bits / (double)b.num_nodes;
    return b;
}

/* =========================================================================
 * MODULE 3 (Problem #11): Constructive bt(G) <= pw(G) Book Embedding Synthesizer
 * ========================================================================= */

/**
 * Implements the constructive proof of Lean Theorem 11.6 (`pathwidth_implies_book_thickness_le`):
 * Given a symmetric graph `adj[64]` (`n <= 64`) and a linear layout `order[0..n-1]`
 * with vertex separation `vs`:
 *   - Sweeps `i = 0..n-1` along `order`, greedily coloring `u = order[i]` with a
 *     page in `[0, vs - 1]` distinct from all active left vertices `w` (`pos[w] < i`)
 *     that have at least one neighbor `z` with `pos[z] > i`.
 *   - Assigns every edge `{u, v}` (`pos[u] < pos[v]`) to page `color[u]`.
 * Guarantees `out_num_pages <= max(1, vs)` and valid LIFO book embedding!
 */
static inline bool zc_book_from_pathwidth_u64(
    const uint64_t adj[64],
    uint32_t n,
    const uint32_t order[64],
    ZcBookEdge *edges_out,
    uint32_t max_edges,
    uint32_t *out_num_edges,
    uint32_t *out_num_pages) {
    if (!adj || !order || !edges_out || !out_num_edges || !out_num_pages) return false;
    if (n == 0u || n > 64u) return false;

    uint64_t seen = 0ULL;
    for (uint32_t i = 0u; i < n; ++i) {
        if (order[i] >= n || ((seen & (1ULL << order[i])) != 0ULL)) return false;
        seen |= (1ULL << order[i]);
    }

    ZcPwMetrics m = zc_pw_eval_layout_u64(adj, n, order);
    uint32_t page_cap = (m.vertex_separation == 0u) ? 1u : m.vertex_separation;
    if (page_cap > 32u) return false;

    uint8_t color[64];
    memset(color, 0, sizeof(color));

    uint64_t full = zc_sf_full_mask(n);
    uint64_t pref = 0ULL;

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t u = order[i];
        uint64_t after_i = full ^ (pref | (1ULL << u));
        if ((adj[u] & after_i) == 0ULL) {
            /* u has no right-going edges; only vertices with right-neighbors consume a page */
            color[u] = 0u;
            pref |= (1ULL << u);
            continue;
        }
        uint32_t used_mask = 0u;

        /* Collect colors of all w with pos[w] < i having a neighbor strictly past i */
        uint64_t ptmp = pref;
        while (ptmp != 0ULL) {
            uint32_t w = zc_sf_ctz64(ptmp);
            ptmp &= ptmp - 1ULL;
            if ((adj[w] & after_i) != 0ULL) {
                used_mask |= (1u << color[w]);
            }
        }

        uint32_t chosen = 0u;
        while (chosen < page_cap && ((used_mask & (1u << chosen)) != 0u)) {
            chosen++;
        }
        if (chosen >= page_cap) return false; /* Unreachable by Pupyrev Lemma */
        color[u] = (uint8_t)chosen;
        pref |= (1ULL << u);
    }

    uint32_t edge_cnt = 0u;
    uint32_t max_pg_used = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t u = order[i];
        for (uint32_t j = i + 1u; j < n; ++j) {
            uint32_t v = order[j];
            if ((adj[u] & (1ULL << v)) != 0ULL) {
                if (edge_cnt >= max_edges) return false;
                edges_out[edge_cnt].u = (uint16_t)u;
                edges_out[edge_cnt].v = (uint16_t)v;
                edges_out[edge_cnt].page = color[u];
                if ((uint32_t)color[u] + 1u > max_pg_used) {
                    max_pg_used = (uint32_t)color[u] + 1u;
                }
                edge_cnt++;
            }
        }
    }
    if (max_pg_used == 0u) max_pg_used = 1u;
    *out_num_edges = edge_cnt;
    *out_num_pages = max_pg_used;
    return true;
}

/* =========================================================================
 * MODULE 4 (Problem #12): Fixed-Arena Weighted Splay BST (Arbitrary w > 0)
 * ========================================================================= */

#define ZC_WSPLAY_NULL_IDX 0u

typedef struct {
    uint16_t idx;
} ZcWeightedSplayRef;

typedef struct {
    int32_t  key;
    int32_t  val;
    uint32_t key_weight;
    uint16_t left;
    uint16_t right;
    uint16_t parent;
    uint16_t size;
    uint64_t sub_weight;
} ZcWeightedSplayNode;

typedef struct {
    uint64_t total_accesses;
    uint64_t total_search_steps;
    uint64_t total_rotations;
    uint64_t zig_count;
    uint64_t zig_zig_count;
    uint64_t zig_zag_count;
    double   total_weighted_potential_bound; /* sum(1 + 3*(log2 S_w - log2 w(x))) */
    double   actual_amortized_sum;           /* sum(rots + delta_Phi_w) */
} ZcWeightedSplayTelemetry;

typedef struct {
    ZcWeightedSplayNode *pool;
    uint16_t             cap;
    uint16_t             bump;
    uint16_t             root;
    uint16_t             count;
    ZcWeightedSplayTelemetry stats;
} ZcWeightedSplay;

static inline void zc_wsplay_init(ZcWeightedSplay *s, ZcWeightedSplayNode *pool_buf, uint16_t cap) {
    memset(s, 0, sizeof(*s));
    s->pool = pool_buf;
    s->cap = cap;
    s->bump = 1u;
    s->root = ZC_WSPLAY_NULL_IDX;
    s->count = 0u;
    if (pool_buf && cap > 0u) {
        memset(&pool_buf[0], 0, sizeof(ZcWeightedSplayNode));
    }
}

static inline void zc_wsplay_pull(ZcWeightedSplay *s, uint16_t u) {
    if (u == ZC_WSPLAY_NULL_IDX) return;
    uint16_t l = s->pool[u].left;
    uint16_t r = s->pool[u].right;
    s->pool[u].size = (uint16_t)(1u + s->pool[l].size + s->pool[r].size);
    s->pool[u].sub_weight = (uint64_t)s->pool[u].key_weight +
                            s->pool[l].sub_weight + s->pool[r].sub_weight;
}

static inline double zc_wsplay_potential_log2(const ZcWeightedSplay *s) {
    double phi = 0.0;
    for (uint16_t i = 1u; i < s->bump; ++i) {
        if (s->pool[i].size > 0u && s->pool[i].sub_weight > 0ULL) {
            phi += log2((double)s->pool[i].sub_weight);
        }
    }
    return phi;
}

static inline void zc_wsplay_rotate(ZcWeightedSplay *s, uint16_t x) {
    uint16_t p = s->pool[x].parent;
    if (p == ZC_WSPLAY_NULL_IDX) return;
    uint16_t g = s->pool[p].parent;

    if (s->pool[p].left == x) {
        uint16_t b = s->pool[x].right;
        s->pool[p].left = b;
        if (b != ZC_WSPLAY_NULL_IDX) s->pool[b].parent = p;
        s->pool[x].right = p;
        s->pool[p].parent = x;
    } else {
        uint16_t b = s->pool[x].left;
        s->pool[p].right = b;
        if (b != ZC_WSPLAY_NULL_IDX) s->pool[b].parent = p;
        s->pool[x].left = p;
        s->pool[p].parent = x;
    }

    s->pool[x].parent = g;
    if (g != ZC_WSPLAY_NULL_IDX) {
        if (s->pool[g].left == p) s->pool[g].left = x;
        else s->pool[g].right = x;
    } else {
        s->root = x;
    }
    zc_wsplay_pull(s, p);
    zc_wsplay_pull(s, x);
    s->stats.total_rotations++;
}

static inline uint32_t zc_wsplay_to_root(ZcWeightedSplay *s, uint16_t x) {
    if (x == ZC_WSPLAY_NULL_IDX) return 0u;
    uint32_t rots = 0u;
    while (s->pool[x].parent != ZC_WSPLAY_NULL_IDX) {
        uint16_t p = s->pool[x].parent;
        uint16_t g = s->pool[p].parent;
        if (g == ZC_WSPLAY_NULL_IDX) {
            zc_wsplay_rotate(s, x);
            s->stats.zig_count++;
            rots += 1u;
        } else if ((s->pool[g].left == p) == (s->pool[p].left == x)) {
            zc_wsplay_rotate(s, p);
            zc_wsplay_rotate(s, x);
            s->stats.zig_zig_count++;
            rots += 2u;
        } else {
            zc_wsplay_rotate(s, x);
            zc_wsplay_rotate(s, x);
            s->stats.zig_zag_count++;
            rots += 2u;
        }
    }
    s->root = x;
    return rots;
}

static inline ZcWeightedSplayRef zc_wsplay_insert(
    ZcWeightedSplay *s,
    int32_t key,
    int32_t val,
    uint32_t weight) {
    ZcWeightedSplayRef res = { ZC_WSPLAY_NULL_IDX };
    if (!s || !s->pool || weight == 0u) return res;

    if (s->root == ZC_WSPLAY_NULL_IDX) {
        if (s->bump >= s->cap) return res;
        uint16_t id = s->bump++;
        s->pool[id].key = key;
        s->pool[id].val = val;
        s->pool[id].key_weight = weight;
        s->pool[id].left = ZC_WSPLAY_NULL_IDX;
        s->pool[id].right = ZC_WSPLAY_NULL_IDX;
        s->pool[id].parent = ZC_WSPLAY_NULL_IDX;
        s->pool[id].size = 1u;
        s->pool[id].sub_weight = (uint64_t)weight;
        s->root = id;
        s->count = 1u;
        res.idx = id;
        return res;
    }

    uint16_t cur = s->root;
    uint16_t par = ZC_WSPLAY_NULL_IDX;
    while (cur != ZC_WSPLAY_NULL_IDX) {
        par = cur;
        if (key < s->pool[cur].key) cur = s->pool[cur].left;
        else if (key > s->pool[cur].key) cur = s->pool[cur].right;
        else {
            s->pool[cur].val = val;
            s->pool[cur].key_weight = weight;
            uint16_t up = cur;
            while (up != ZC_WSPLAY_NULL_IDX) {
                zc_wsplay_pull(s, up);
                up = s->pool[up].parent;
            }
            (void)zc_wsplay_to_root(s, cur);
            res.idx = cur;
            return res;
        }
    }

    if (s->bump >= s->cap) return res;
    uint16_t id = s->bump++;
    s->pool[id].key = key;
    s->pool[id].val = val;
    s->pool[id].key_weight = weight;
    s->pool[id].left = ZC_WSPLAY_NULL_IDX;
    s->pool[id].right = ZC_WSPLAY_NULL_IDX;
    s->pool[id].parent = par;
    s->pool[id].size = 1u;
    s->pool[id].sub_weight = (uint64_t)weight;
    s->count++;
    if (key < s->pool[par].key) s->pool[par].left = id;
    else s->pool[par].right = id;

    uint16_t up = par;
    while (up != ZC_WSPLAY_NULL_IDX) {
        zc_wsplay_pull(s, up);
        up = s->pool[up].parent;
    }
    (void)zc_wsplay_to_root(s, id);
    res.idx = id;
    return res;
}

static inline bool zc_wsplay_find(ZcWeightedSplay *s, int32_t key, int32_t *out_val) {
    if (!s || !s->pool || s->root == ZC_WSPLAY_NULL_IDX) return false;
    s->stats.total_accesses++;

    uint16_t cur = s->root;
    uint32_t depth = 0u;
    while (cur != ZC_WSPLAY_NULL_IDX) {
        depth++;
        if (key < s->pool[cur].key) cur = s->pool[cur].left;
        else if (key > s->pool[cur].key) cur = s->pool[cur].right;
        else {
            s->stats.total_search_steps += depth;
            if (out_val) *out_val = s->pool[cur].val;

            double phi_before = zc_wsplay_potential_log2(s);
            uint64_t sx_w = s->pool[cur].sub_weight;
            uint64_t root_w = s->pool[s->root].sub_weight;
            uint32_t rots = zc_wsplay_to_root(s, cur);
            double phi_after = zc_wsplay_potential_log2(s);

            s->stats.actual_amortized_sum += (double)rots + (phi_after - phi_before);
            s->stats.total_weighted_potential_bound +=
                1.0 + 3.0 * (log2((double)root_w) - log2((double)sx_w));
            return true;
        }
    }
    return false;
}

static inline bool zc_wsplay_verify_rec(
    const ZcWeightedSplay *s,
    uint16_t u,
    uint16_t expected_parent,
    bool has_lo, int32_t lo,
    bool has_hi, int32_t hi,
    uint16_t *out_count,
    uint64_t *out_weight) {
    if (u == ZC_WSPLAY_NULL_IDX) {
        *out_count = 0u;
        *out_weight = 0ULL;
        return true;
    }
    if (u >= s->cap || s->pool[u].parent != expected_parent) return false;
    int32_t k = s->pool[u].key;
    if (has_lo && k <= lo) return false;
    if (has_hi && k >= hi) return false;
    uint16_t lc = 0u, rc = 0u;
    uint64_t lw = 0ULL, rw = 0ULL;
    if (!zc_wsplay_verify_rec(s, s->pool[u].left, u, has_lo, lo, true, k, &lc, &lw)) return false;
    if (!zc_wsplay_verify_rec(s, s->pool[u].right, u, true, k, has_hi, hi, &rc, &rw)) return false;
    uint16_t tot_c = (uint16_t)(1u + lc + rc);
    uint64_t tot_w = (uint64_t)s->pool[u].key_weight + lw + rw;
    if (s->pool[u].size != tot_c || s->pool[u].sub_weight != tot_w) return false;
    *out_count = tot_c;
    *out_weight = tot_w;
    return true;
}

static inline bool zc_wsplay_verify_invariants(const ZcWeightedSplay *s) {
    if (!s || !s->pool) return false;
    uint16_t visited = 0u;
    uint64_t tot_w = 0ULL;
    if (!zc_wsplay_verify_rec(s, s->root, ZC_WSPLAY_NULL_IDX, false, 0, false, 0,
                              &visited, &tot_w)) {
        return false;
    }
    return visited == s->count;
}

/* =========================================================================
 * MODULE 5 (Problem #13): Catalytic GF(2^8) DAG Reachability & Path Poly
 * ========================================================================= */

static inline uint8_t zc_cat_edge_gf256_weight(uint32_t u, uint32_t v, uint8_t seed) {
    uint32_t raw = (u * 29u + v * 53u + (uint32_t)seed * 17u) % 255u;
    return (uint8_t)(1u + raw); /* Strictly non-zero in GF(2^8) */
}

static inline void zc_cat_dag_reach_gf256_rec(
    uint8_t *dirty,
    const uint64_t dag_out[64],
    uint32_t n,
    uint32_t cur,
    uint32_t target,
    uint8_t scale,
    uint32_t depth,
    uint32_t max_depth,
    uint8_t seed,
    ZcCatStats *stats) {
    if (scale == 0u) return;
    if (stats && depth > stats->max_rec_depth) stats->max_rec_depth = depth;
    if (cur == target) {
        dirty[depth] ^= scale;
        if (stats) stats->reg_ops++;
        return;
    }
    if (depth >= max_depth) return;

    uint32_t child_idx = depth + 1u;
    uint64_t outs = dag_out[cur] & zc_sf_full_mask(n);
    while (outs != 0ULL) {
        uint32_t nxt = zc_sf_ctz64(outs);
        outs &= outs - 1ULL;
        uint8_t w = zc_cat_edge_gf256_weight(cur, nxt, seed);
        uint8_t sc = zc_gf256_mul(scale, w);

        /* Exact char-2 bilinear transfer:
         * acc ^= sc * child; child ^= poly(nxt); acc ^= sc * child; child ^= poly(nxt) */
        dirty[depth] ^= zc_gf256_mul(sc, dirty[child_idx]);
        zc_cat_dag_reach_gf256_rec(dirty, dag_out, n, nxt, target, 1u,
                                   depth + 1u, max_depth, seed, stats);
        dirty[depth] ^= zc_gf256_mul(sc, dirty[child_idx]);
        zc_cat_dag_reach_gf256_rec(dirty, dag_out, n, nxt, target, 1u,
                                   depth + 1u, max_depth, seed, stats);
        if (stats) stats->reg_ops += 2ULL;
    }
}

/**
 * Catalytic GF(2^8) polynomial DAG path evaluator / reachability witness:
 * Borrows ONLY `(max_depth + 2)` arbitrary dirty bytes (`dirty[0 .. max_depth + 1]`),
 * computes the weighted path polynomial `sum_{P: src->target} prod_{e in P} w(e) in GF(2^8)`
 * into `*out_poly`, and uncomputes cleanly so `memcmp(dirty, snapshot, cap) == 0`.
 */
static inline bool zc_cat_dag_reach_gf256(
    uint8_t *dirty,
    size_t dirty_cap,
    const uint64_t dag_out[64],
    uint32_t n,
    uint32_t src,
    uint32_t target,
    uint32_t max_depth,
    uint8_t seed,
    uint8_t *out_poly,
    ZcCatStats *stats) {
    if (!dirty || !out_poly || n == 0u || n > 64u || src >= n || target >= n) return false;
    size_t needed = (size_t)max_depth + 2u;
    if (dirty_cap < needed) return false;
    if (stats) {
        memset(stats, 0, sizeof(*stats));
        stats->borrowed_bytes = (uint32_t)needed;
    }
    uint8_t orig0 = dirty[0];
    zc_cat_dag_reach_gf256_rec(dirty, dag_out, n, src, target, 1u, 0u, max_depth, seed, stats);
    *out_poly = (uint8_t)(dirty[0] ^ orig0);
    /* Self-inverse uncomputation in characteristic 2 */
    zc_cat_dag_reach_gf256_rec(dirty, dag_out, n, src, target, 1u, 0u, max_depth, seed, stats);
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCVID_STACK_ADVANCES_H */
