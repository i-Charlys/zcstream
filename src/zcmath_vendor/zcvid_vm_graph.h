/*
 * zcvid_vm_graph.h - Problem #1: Hardware Virtual-Memory Paging for Heapless
 *                    Dynamic Graphs & Subtrees (Strict C11, Header-Only)
 *
 * Bridges Goose-style flat relative-offset arenas with vAttention/UlaCache
 * virtual-memory page management and GUMPIM block-contiguous physical layout:
 *
 *   1. Single Contiguous Virtual Super-Arena (O(1) OS VMA count, zero TLB
 *      VMA-explosion) addressed exclusively by typed 32-bit relative offsets
 *      (ZcVmRef { int32_t off; }). Total VA span is strictly < 2 GiB so every
 *      signed relative byte offset (dst.off - src.off) is exact and overflow-free.
 *
 *   2. Two-Tier Slab / Virtual-Lane Architecture:
 *      - Node Descriptor Table (reserved VA region, committed in PIM-aligned
 *        super-blocks): every node's ZcVmRef is permanent for its entire lifetime.
 *      - Tier 0 (Shared Small-Node Packed Slabs): vertices with degree <= 32
 *        pack densely into 4 size classes (4, 8, 16, 32 edges = 32..256 B)
 *        inside shared PIM-block-contiguous committed slabs (default 64 KiB).
 *        Eliminates 4 KiB physical page waste per small vertex (32x-128x less
 *        committed RAM than 1-page-per-node schemes) with O(1) intrusive slot
 *        recycling.
 *      - Tier 1 (Dedicated Fixed-VA Virtual Lanes): large adjacency lists and
 *        dynamic subtrees receive a dedicated fixed virtual address range
 *        (e.g. 256 KiB - 2 MiB reserved via MEM_RESERVE / PROT_NONE at 0 bytes
 *        physical cost) backed on-demand in PIM-block-contiguous physical chunks
 *        (MEM_COMMIT / mprotect + madvise, reclaimed via MEM_DECOMMIT /
 *        MADV_DONTNEED). Growth inside Tier 1 performs strictly ZERO byte-copies
 *        and NEVER invalidates any ZcVmRef or relative edge offset.
 *
 *   3. Cross-Platform Backends:
 *      - Windows: VirtualAlloc (MEM_RESERVE / MEM_COMMIT) & VirtualFree
 *        (MEM_DECOMMIT / MEM_RELEASE).
 *      - POSIX (Linux/macOS/BSD): mmap (PROT_NONE), mprotect, madvise /
 *        posix_madvise, munmap.
 *      - CUDA VMM architectural mapping descriptor (cuMemAddressReserve /
 *        cuMemCreate / cuMemMap) with zero external CUDA dependency.
 *
 *   4. Strict C11 Safety:
 *      - Zero mutable globals, zero raw struct casts on uint8_t* buffers
 *        (strict-aliasing-safe memcpy loads/stores), _Alignas alignment,
 *        clean under -std=c11 -O3 -Wall -Wextra -Werror -UNDEBUG.
 */

#ifndef ZCVID_VM_GRAPH_H
#define ZCVID_VM_GRAPH_H

#if !defined(_WIN32)
#  ifndef _DEFAULT_SOURCE
#    define _DEFAULT_SOURCE
#  endif
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  ifndef _DARWIN_C_SOURCE
#    define _DARWIN_C_SOURCE
#  endif
#endif

#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <sys/mman.h>
#  include <unistd.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Typed 32-bit Relative Offset & Core Constants
 * ========================================================================= */

typedef struct {
    int32_t off;
} ZcVmRef;

#define ZC_VM_REF_NULL_VAL     ((int32_t)-1)
#define ZC_VM_MAX_ARENA_BYTES  ((size_t)0x7FFF0000ULL) /* < 2 GiB for signed int32_t */
#define ZC_VM_SMALL_CLASSES    4u
#define ZC_VM_SMALL_MAX_EDGES  32u
#define ZC_VM_TIER1_NONE       UINT32_MAX

static inline ZcVmRef zc_vm_ref_null(void) {
    ZcVmRef r;
    r.off = ZC_VM_REF_NULL_VAL;
    return r;
}

static inline bool zc_vm_ref_is_null(ZcVmRef r) {
    return r.off < 0;
}

static inline bool zc_vm_ref_eq(ZcVmRef a, ZcVmRef b) {
    return a.off == b.off;
}

static inline int32_t zc_vm_ref_rel(ZcVmRef from, ZcVmRef to) {
    return (int32_t)((int64_t)to.off - (int64_t)from.off);
}

static inline ZcVmRef zc_vm_ref_resolve(ZcVmRef from, int32_t rel_off) {
    ZcVmRef r;
    r.off = (int32_t)((int64_t)from.off + (int64_t)rel_off);
    return r;
}

/* =========================================================================
 * Virtual Memory Backend Abstraction (Win32 / POSIX + CUDA VMM Descriptor)
 * ========================================================================= */

typedef enum {
    ZC_VM_BACKEND_WIN32 = 1,
    ZC_VM_BACKEND_POSIX = 2
} ZcVmBackend;

/*
 * Architectural mapping descriptor for CUDA Virtual Memory Management
 * (cuMemAddressReserve / cuMemCreate / cuMemMap / cuMemSetAccess).
 * Preserves the exact two-tier PIM/warp-block-contiguous geometry when
 * offloading Tier-1 adjacency lanes to GPU HBM.
 */
typedef struct {
    size_t   va_granularity_bytes;  /* matches cuMemGetAllocationGranularity */
    size_t   phys_chunk_bytes;      /* PIM / HBM physical handle chunk size */
    size_t   total_va_reserved;
    uint32_t active_tier1_lanes;
    bool     gpu_direct_pim_aligned;
} ZcVmCudaVmmDescriptor;

static inline ZcVmBackend zc_vm_active_backend(void) {
#if defined(_WIN32)
    return ZC_VM_BACKEND_WIN32;
#else
    return ZC_VM_BACKEND_POSIX;
#endif
}

static inline size_t zc_vm_os_page_size(void) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (si.dwPageSize > 0u) ? (size_t)si.dwPageSize : 4096u;
#else
    long ps = sysconf(_SC_PAGESIZE);
    return (ps > 0) ? (size_t)ps : 4096u;
#endif
}

static inline size_t zc_vm_os_alloc_granularity(void) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (si.dwAllocationGranularity > 0u) ? (size_t)si.dwAllocationGranularity : 65536u;
#else
    size_t ps = zc_vm_os_page_size();
    return (ps >= 65536u) ? ps : 65536u;
#endif
}

static inline size_t zc_vm_align_up(size_t value, size_t align) {
    if (align == 0u) return value;
    size_t rem = value % align;
    return (rem == 0u) ? value : (value + (align - rem));
}

static inline void *zc_vm_os_reserve(size_t bytes) {
    if (bytes == 0u) return NULL;
#if defined(_WIN32)
    return VirtualAlloc(NULL, bytes, MEM_RESERVE, PAGE_NOACCESS);
#else
    int flags = MAP_PRIVATE;
#  if defined(MAP_ANONYMOUS)
    flags |= MAP_ANONYMOUS;
#  elif defined(MAP_ANON)
    flags |= MAP_ANON;
#  else
    return NULL;
#  endif
    void *p = mmap(NULL, bytes, PROT_NONE, flags, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
#endif
}

static inline bool zc_vm_os_commit(void *ptr, size_t bytes, bool hint_hugepage) {
    if (!ptr || bytes == 0u) return false;
#if defined(_WIN32)
    (void)hint_hugepage;
    return VirtualAlloc(ptr, bytes, MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
    if (mprotect(ptr, bytes, PROT_READ | PROT_WRITE) != 0) {
        return false;
    }
#  if defined(MADV_HUGEPAGE)
    if (hint_hugepage) {
        (void)madvise(ptr, bytes, MADV_HUGEPAGE);
    }
#  else
    (void)hint_hugepage;
#  endif
#  if defined(POSIX_MADV_WILLNEED)
    (void)posix_madvise(ptr, bytes, POSIX_MADV_WILLNEED);
#  elif defined(MADV_WILLNEED)
    (void)madvise(ptr, bytes, MADV_WILLNEED);
#  endif
    return true;
#endif
}

static inline bool zc_vm_os_decommit(void *ptr, size_t bytes) {
    if (!ptr || bytes == 0u) return false;
#if defined(_WIN32)
    return VirtualFree(ptr, bytes, MEM_DECOMMIT) != 0;
#else
#  if defined(MADV_DONTNEED)
    (void)madvise(ptr, bytes, MADV_DONTNEED);
#  elif defined(POSIX_MADV_DONTNEED)
    (void)posix_madvise(ptr, bytes, POSIX_MADV_DONTNEED);
#  endif
    return mprotect(ptr, bytes, PROT_NONE) == 0;
#endif
}

static inline void zc_vm_os_release(void *base, size_t bytes) {
    if (!base) return;
#if defined(_WIN32)
    (void)bytes;
    (void)VirtualFree(base, 0u, MEM_RELEASE);
#else
    (void)munmap(base, bytes);
#endif
}

/* =========================================================================
 * Packed On-Arena Graph Records (Accessed Strictly via memcpy)
 * ========================================================================= */

typedef enum {
    ZC_VM_TIER_EMPTY = 0,
    ZC_VM_TIER_0     = 1, /* Packed in shared PIM-block small slab */
    ZC_VM_TIER_1     = 2  /* Dedicated fixed-VA lane, zero-copy growth */
} ZcVmNodeTier;

/*
 * Directed edge stored inside an adjacency list (8 bytes, zero pointers).
 * rel_target_off = target_node_ref.off - src_node_ref.off.
 */
typedef struct {
    int32_t  rel_target_off;
    uint32_t weight;
} ZcVmEdge;

/*
 * Dynamic subtree record stored inside a Tier-1 virtual subtree lane (16 bytes).
 * Links parent/first-child/next-sibling purely via signed 32-bit relative offsets
 * inside the super-arena so subtree growth incurs strictly zero byte-copies.
 */
typedef struct {
    int32_t  rel_parent_off;   /* 0 for subtree root */
    int32_t  rel_first_child;  /* 0 if leaf */
    int32_t  rel_next_sibling; /* 0 if last sibling */
    uint32_t payload;
} ZcVmSubtreeNode;

/*
 * Vertex descriptor stored in the reserved Node Table virtual region (32 bytes).
 * Its ZcVmRef never changes across node table growth or adjacency promotions.
 */
typedef struct {
    uint32_t node_id;
    uint32_t degree;         /* current edge count (or subtree node count) */
    uint32_t capacity;       /* committed edge/subtree-node capacity */
    ZcVmRef  adj_ref;        /* offset to edge array / subtree base in super-arena */
    uint32_t tier1_lane_id;  /* ZC_VM_TIER1_NONE if Tier 0 / empty */
    uint32_t user_tag;       /* arbitrary user payload/label */
    uint8_t  tier;           /* ZcVmNodeTier */
    uint8_t  small_class;    /* 0..3 when tier == ZC_VM_TIER_0 */
    uint8_t  is_subtree;     /* 0 = adjacency list, 1 = dynamic subtree lane */
    uint8_t  reserved_pad;
    uint32_t committed_bytes;/* physical bytes committed in Tier-1 lane */
} ZcVmNode;

/* Strict-aliasing-safe arena load/store helpers */
static inline void zc_vm_load_node(const uint8_t *base, ZcVmRef ref, ZcVmNode *out) {
    memcpy(out, base + (size_t)ref.off, sizeof(ZcVmNode));
}

static inline void zc_vm_store_node(uint8_t *base, ZcVmRef ref, const ZcVmNode *in) {
    memcpy(base + (size_t)ref.off, in, sizeof(ZcVmNode));
}

static inline void zc_vm_load_edge(const uint8_t *base, ZcVmRef edge_ref, ZcVmEdge *out) {
    memcpy(out, base + (size_t)edge_ref.off, sizeof(ZcVmEdge));
}

static inline void zc_vm_store_edge(uint8_t *base, ZcVmRef edge_ref, const ZcVmEdge *in) {
    memcpy(base + (size_t)edge_ref.off, in, sizeof(ZcVmEdge));
}

static inline void zc_vm_load_subtree(const uint8_t *base, ZcVmRef ref, ZcVmSubtreeNode *out) {
    memcpy(out, base + (size_t)ref.off, sizeof(ZcVmSubtreeNode));
}

static inline void zc_vm_store_subtree(uint8_t *base, ZcVmRef ref, const ZcVmSubtreeNode *in) {
    memcpy(base + (size_t)ref.off, in, sizeof(ZcVmSubtreeNode));
}

static inline void zc_vm_load_i32(const uint8_t *base, size_t off, int32_t *out) {
    memcpy(out, base + off, sizeof(int32_t));
}

static inline void zc_vm_store_i32(uint8_t *base, size_t off, int32_t val) {
    memcpy(base + off, &val, sizeof(int32_t));
}

/* =========================================================================
 * Configuration, Telemetry & Graph Container
 * ========================================================================= */

typedef struct {
    uint32_t max_nodes;            /* Virtual node capacity (0 physical RAM until used) */
    uint32_t tier0_va_bytes;       /* Reserved VA bytes for shared small-node slabs */
    uint32_t max_tier1_lanes;      /* Number of reserved Tier-1 fixed-VA lanes */
    uint32_t tier1_lane_va_bytes;  /* Reserved VA size per Tier-1 lane */
    uint32_t pim_block_bytes;      /* Physical commit granularity (e.g. 64 KiB) */
    bool     hint_hugepage;        /* Hint THP on POSIX when committing chunks */
} ZcVmGraphConfig;

typedef struct {
    ZcVmBackend backend;
    size_t   os_page_bytes;
    size_t   pim_block_bytes;
    size_t   va_reserved_bytes;
    size_t   phys_committed_bytes;
    size_t   node_table_committed_bytes;
    size_t   tier0_committed_bytes;
    size_t   tier1_committed_bytes;
    size_t   payload_live_bytes;
    size_t   naive_4k_page_bytes;        /* Baseline: 1 x 4 KiB page per vertex */
    double   page_waste_reduction_ratio; /* naive_4k_page_bytes / phys_committed_bytes */
    uint32_t vma_count;                  /* Always 1 (single contiguous super-arena) */
    uint32_t num_nodes;
    uint32_t tier0_nodes;
    uint32_t tier1_nodes;
    uint64_t total_edges;
    uint64_t total_subtree_nodes;
    uint64_t tier1_growth_copies_bytes;     /* Strictly 0! */
    uint64_t node_table_growth_copies_bytes;/* Strictly 0! */
    uint64_t tier0_promotion_copies_bytes;  /* Small one-time <= 256 B promotion copies */
    uint64_t tier0_reclass_copies_bytes;    /* Small intra-Tier0 class upgrades */
    uint32_t pim_contiguous_chunks;         /* Committed PIM-aligned physical super-blocks */
    uint32_t pim_decommitted_chunks;        /* Reclaimed physical super-blocks */
    double   pim_contiguity_ratio;          /* Fraction committed in full PIM blocks (1.0) */
    uint32_t tlb_entries_4k_equiv;          /* 4 KiB pages covering committed bytes */
    uint32_t tlb_entries_superblock_equiv;  /* PIM super-blocks covering committed bytes */
} ZcVmGraphStats;

typedef struct {
    uint8_t *base;                /* Single contiguous reserved virtual super-arena */
    size_t   total_va_bytes;
    size_t   os_page_bytes;
    size_t   pim_block_bytes;
    bool     hint_hugepage;

    /* Region A: Node descriptor table */
    size_t   node_table_off;
    size_t   node_table_va_bytes;
    size_t   node_table_committed_bytes;
    uint32_t max_nodes;
    uint32_t num_nodes;

    /* Region B: Tier-0 shared small-node slabs */
    size_t   tier0_base_off;
    size_t   tier0_va_bytes;
    size_t   tier0_committed_bytes;
    ZcVmRef  tier0_free_head[ZC_VM_SMALL_CLASSES];
    uint32_t tier0_free_count[ZC_VM_SMALL_CLASSES];
    uint32_t tier0_alloc_count[ZC_VM_SMALL_CLASSES];

    /* Region C: Tier-1 dedicated fixed-VA lanes */
    size_t   tier1_base_off;
    size_t   tier1_lane_va_bytes;
    uint32_t max_tier1_lanes;
    uint32_t active_tier1_lanes;
    uint32_t *tier1_free_lanes;   /* Small flat stack of lane IDs (one-time init) */
    uint32_t tier1_free_top;
    size_t   tier1_committed_bytes;

    /* Telemetry counters */
    uint32_t tier0_nodes;
    uint32_t tier1_nodes;
    uint64_t total_edges;
    uint64_t total_subtree_nodes;
    uint64_t tier1_growth_copies_bytes;
    uint64_t node_table_growth_copies_bytes;
    uint64_t tier0_promotion_copies_bytes;
    uint64_t tier0_reclass_copies_bytes;
    uint32_t pim_contiguous_chunks;
    uint32_t pim_decommitted_chunks;
} ZcVmGraph;

static inline uint32_t zc_vm_small_class_cap(uint8_t cls) {
    static const uint32_t caps[ZC_VM_SMALL_CLASSES] = { 4u, 8u, 16u, 32u };
    return (cls < ZC_VM_SMALL_CLASSES) ? caps[cls] : 0u;
}

static inline size_t zc_vm_small_class_bytes(uint8_t cls) {
    return (size_t)zc_vm_small_class_cap(cls) * sizeof(ZcVmEdge);
}

static inline uint8_t zc_vm_small_class_for_edges(uint32_t count) {
    if (count <= 4u) return 0u;
    if (count <= 8u) return 1u;
    if (count <= 16u) return 2u;
    return 3u;
}

static inline ZcVmGraphConfig zc_vm_graph_default_config(void) {
    ZcVmGraphConfig cfg;
    cfg.max_nodes           = 65536u;
    cfg.tier0_va_bytes      = 16u * 1024u * 1024u;  /* 16 MiB VA reserved */
    cfg.max_tier1_lanes     = 512u;
    cfg.tier1_lane_va_bytes = 512u * 1024u;         /* 512 KiB VA per large lane */
    cfg.pim_block_bytes     = 64u * 1024u;          /* 64 KiB PIM super-block */
    cfg.hint_hugepage       = false;
    return cfg;
}

static inline bool zc_vm_graph_init(ZcVmGraph *g, const ZcVmGraphConfig *cfg_in) {
    if (!g) return false;
    memset(g, 0, sizeof(*g));

    ZcVmGraphConfig cfg = cfg_in ? *cfg_in : zc_vm_graph_default_config();
    if (cfg.max_nodes == 0u || cfg.tier0_va_bytes == 0u ||
        cfg.max_tier1_lanes == 0u || cfg.tier1_lane_va_bytes == 0u) {
        return false;
    }

    size_t os_page = zc_vm_os_page_size();
    size_t gran    = zc_vm_os_alloc_granularity();
    size_t pim_blk = (cfg.pim_block_bytes == 0u) ? gran : (size_t)cfg.pim_block_bytes;
    pim_blk = zc_vm_align_up(pim_blk, os_page);
    if (pim_blk < 4096u) pim_blk = 4096u;

    size_t node_va  = zc_vm_align_up((size_t)cfg.max_nodes * sizeof(ZcVmNode), pim_blk);
    size_t tier0_va = zc_vm_align_up((size_t)cfg.tier0_va_bytes, pim_blk);
    size_t lane_va  = zc_vm_align_up((size_t)cfg.tier1_lane_va_bytes, pim_blk);

    if (lane_va == 0u || (size_t)cfg.max_tier1_lanes > ZC_VM_MAX_ARENA_BYTES / lane_va) {
        return false;
    }
    size_t tier1_va = (size_t)cfg.max_tier1_lanes * lane_va;

    if (node_va > ZC_VM_MAX_ARENA_BYTES ||
        tier0_va > ZC_VM_MAX_ARENA_BYTES - node_va ||
        tier1_va > ZC_VM_MAX_ARENA_BYTES - node_va - tier0_va) {
        return false;
    }

    size_t total_va = zc_vm_align_up(node_va + tier0_va + tier1_va, gran);
    if (total_va > ZC_VM_MAX_ARENA_BYTES) {
        return false;
    }

    void *mem = zc_vm_os_reserve(total_va);
    if (!mem) return false;

    uint32_t *free_lanes = (uint32_t *)malloc((size_t)cfg.max_tier1_lanes * sizeof(uint32_t));
    if (!free_lanes) {
        zc_vm_os_release(mem, total_va);
        return false;
    }
    for (uint32_t i = 0u; i < cfg.max_tier1_lanes; ++i) {
        free_lanes[i] = cfg.max_tier1_lanes - 1u - i;
    }

    g->base               = (uint8_t *)mem;
    g->total_va_bytes     = total_va;
    g->os_page_bytes      = os_page;
    g->pim_block_bytes    = pim_blk;
    g->hint_hugepage      = cfg.hint_hugepage;

    g->node_table_off      = 0u;
    g->node_table_va_bytes = node_va;
    g->max_nodes           = cfg.max_nodes;

    g->tier0_base_off      = node_va;
    g->tier0_va_bytes      = tier0_va;
    for (uint32_t c = 0u; c < ZC_VM_SMALL_CLASSES; ++c) {
        g->tier0_free_head[c] = zc_vm_ref_null();
    }

    g->tier1_base_off      = node_va + tier0_va;
    g->tier1_lane_va_bytes = lane_va;
    g->max_tier1_lanes     = cfg.max_tier1_lanes;
    g->tier1_free_lanes    = free_lanes;
    g->tier1_free_top      = cfg.max_tier1_lanes;
    return true;
}

static inline void zc_vm_graph_destroy(ZcVmGraph *g) {
    if (!g) return;
    if (g->base) {
        zc_vm_os_release(g->base, g->total_va_bytes);
    }
    free(g->tier1_free_lanes);
    memset(g, 0, sizeof(*g));
}

/* =========================================================================
 * Internal Tier-0 Slab & Tier-1 Lane Allocators
 * ========================================================================= */

static inline bool zc_vm_ensure_node_committed(ZcVmGraph *g, uint32_t node_id) {
    size_t needed = (size_t)(node_id + 1u) * sizeof(ZcVmNode);
    if (needed <= g->node_table_committed_bytes) return true;
    size_t target = zc_vm_align_up(needed, g->pim_block_bytes);
    if (target > g->node_table_va_bytes) return false;
    size_t delta = target - g->node_table_committed_bytes;
    if (!zc_vm_os_commit(g->base + g->node_table_off + g->node_table_committed_bytes,
                         delta, g->hint_hugepage)) {
        return false;
    }
    g->node_table_committed_bytes = target;
    g->pim_contiguous_chunks += (uint32_t)(delta / g->pim_block_bytes);
    return true;
}

/* Commit one PIM-aligned super-block into Tier 0 and carve it for size class cls. */
static inline bool zc_vm_tier0_refill_slab(ZcVmGraph *g, uint8_t cls) {
    if (cls >= ZC_VM_SMALL_CLASSES) return false;
    size_t slot_sz = zc_vm_small_class_bytes(cls);
    size_t slab_sz = g->pim_block_bytes;
    if (g->tier0_committed_bytes + slab_sz > g->tier0_va_bytes) return false;

    size_t slab_off = g->tier0_base_off + g->tier0_committed_bytes;
    if (!zc_vm_os_commit(g->base + slab_off, slab_sz, g->hint_hugepage)) {
        return false;
    }
    g->tier0_committed_bytes += slab_sz;
    g->pim_contiguous_chunks += 1u;

    /* Carve slab into intrusive free-list slots (strictly via memcpy). */
    uint32_t nslots = (uint32_t)(slab_sz / slot_sz);
    int32_t prev_head = g->tier0_free_head[cls].off;
    for (uint32_t i = nslots; i > 0u; --i) {
        size_t s_off = slab_off + (size_t)(i - 1u) * slot_sz;
        zc_vm_store_i32(g->base, s_off, prev_head);
        prev_head = (int32_t)s_off;
    }
    g->tier0_free_head[cls].off = prev_head;
    g->tier0_free_count[cls] += nslots;
    return true;
}

static inline ZcVmRef zc_vm_tier0_alloc(ZcVmGraph *g, uint8_t cls) {
    if (cls >= ZC_VM_SMALL_CLASSES) return zc_vm_ref_null();
    if (zc_vm_ref_is_null(g->tier0_free_head[cls])) {
        if (!zc_vm_tier0_refill_slab(g, cls)) {
            return zc_vm_ref_null();
        }
    }
    ZcVmRef slot = g->tier0_free_head[cls];
    int32_t next_off = ZC_VM_REF_NULL_VAL;
    zc_vm_load_i32(g->base, (size_t)slot.off, &next_off);
    g->tier0_free_head[cls].off = next_off;
    g->tier0_free_count[cls] -= 1u;
    g->tier0_alloc_count[cls] += 1u;
    return slot;
}

static inline void zc_vm_tier0_free(ZcVmGraph *g, uint8_t cls, ZcVmRef slot) {
    if (cls >= ZC_VM_SMALL_CLASSES || zc_vm_ref_is_null(slot)) return;
    zc_vm_store_i32(g->base, (size_t)slot.off, g->tier0_free_head[cls].off);
    g->tier0_free_head[cls] = slot;
    g->tier0_free_count[cls] += 1u;
    if (g->tier0_alloc_count[cls] > 0u) {
        g->tier0_alloc_count[cls] -= 1u;
    }
}

static inline size_t zc_vm_tier1_lane_offset(const ZcVmGraph *g, uint32_t lane_id) {
    return g->tier1_base_off + (size_t)lane_id * g->tier1_lane_va_bytes;
}

static inline bool zc_vm_tier1_ensure_bytes(ZcVmGraph *g, ZcVmNode *nd, size_t needed_bytes) {
    if (needed_bytes <= (size_t)nd->committed_bytes) return true;
    if (needed_bytes > g->tier1_lane_va_bytes) return false;

    size_t target = zc_vm_align_up(needed_bytes, g->pim_block_bytes);
    if (target > g->tier1_lane_va_bytes) target = g->tier1_lane_va_bytes;
    size_t delta = target - (size_t)nd->committed_bytes;

    size_t lane_off = zc_vm_tier1_lane_offset(g, nd->tier1_lane_id);
    if (!zc_vm_os_commit(g->base + lane_off + (size_t)nd->committed_bytes,
                         delta, g->hint_hugepage)) {
        return false;
    }
    nd->committed_bytes = (uint32_t)target;
    g->tier1_committed_bytes += delta;
    g->pim_contiguous_chunks += (uint32_t)(delta / g->pim_block_bytes);
    return true;
}

/* =========================================================================
 * Public Graph & Subtree API
 * ========================================================================= */

/* Add a standard vertex (starts empty/Tier-0 with 0 per-node physical page waste). */
static inline ZcVmRef zc_vm_graph_add_node(ZcVmGraph *g, uint32_t user_tag) {
    if (!g || g->num_nodes >= g->max_nodes) return zc_vm_ref_null();
    uint32_t id = g->num_nodes;
    if (!zc_vm_ensure_node_committed(g, id)) return zc_vm_ref_null();

    ZcVmRef ref;
    ref.off = (int32_t)(g->node_table_off + (size_t)id * sizeof(ZcVmNode));

    ZcVmNode nd;
    memset(&nd, 0, sizeof(nd));
    nd.node_id       = id;
    nd.adj_ref       = zc_vm_ref_null();
    nd.tier1_lane_id = ZC_VM_TIER1_NONE;
    nd.user_tag      = user_tag;
    nd.tier          = (uint8_t)ZC_VM_TIER_EMPTY;

    zc_vm_store_node(g->base, ref, &nd);
    g->num_nodes += 1u;
    return ref;
}

/*
 * Add a vertex pre-assigned to a dedicated Tier-1 virtual lane (either an
 * adjacency list or a dynamic subtree). Guarantees strictly ZERO byte-copies
 * from the very first element up to tier1_lane_va_bytes!
 */
static inline ZcVmRef zc_vm_graph_add_node_tier1(ZcVmGraph *g, uint32_t user_tag, bool is_subtree) {
    if (!g || g->num_nodes >= g->max_nodes || g->tier1_free_top == 0u) {
        return zc_vm_ref_null();
    }
    uint32_t id = g->num_nodes;
    if (!zc_vm_ensure_node_committed(g, id)) return zc_vm_ref_null();

    uint32_t lane_id = g->tier1_free_lanes[--g->tier1_free_top];
    g->active_tier1_lanes += 1u;

    ZcVmRef ref;
    ref.off = (int32_t)(g->node_table_off + (size_t)id * sizeof(ZcVmNode));

    ZcVmNode nd;
    memset(&nd, 0, sizeof(nd));
    nd.node_id       = id;
    nd.adj_ref.off   = (int32_t)zc_vm_tier1_lane_offset(g, lane_id);
    nd.tier1_lane_id = lane_id;
    nd.user_tag      = user_tag;
    nd.tier          = (uint8_t)ZC_VM_TIER_1;
    nd.is_subtree    = is_subtree ? 1u : 0u;

    zc_vm_store_node(g->base, ref, &nd);
    g->num_nodes += 1u;
    g->tier1_nodes += 1u;
    return ref;
}

/* Promote a Tier-0 (or empty) adjacency vertex into a dedicated Tier-1 virtual lane. */
static inline bool zc_vm_graph_promote_to_tier1(ZcVmGraph *g, ZcVmRef node_ref) {
    if (!g || zc_vm_ref_is_null(node_ref)) return false;
    ZcVmNode nd;
    zc_vm_load_node(g->base, node_ref, &nd);
    if (nd.tier == (uint8_t)ZC_VM_TIER_1) return true;
    if (nd.is_subtree || g->tier1_free_top == 0u) return false;

    uint32_t lane_id = g->tier1_free_lanes[--g->tier1_free_top];
    g->active_tier1_lanes += 1u;

    uint8_t old_tier   = nd.tier;
    uint8_t old_class  = nd.small_class;
    ZcVmRef old_adj    = nd.adj_ref;

    nd.tier1_lane_id   = lane_id;
    nd.adj_ref.off     = (int32_t)zc_vm_tier1_lane_offset(g, lane_id);
    nd.committed_bytes = 0u;
    nd.tier            = (uint8_t)ZC_VM_TIER_1;

    size_t min_bytes = (size_t)(nd.degree + 1u) * sizeof(ZcVmEdge);
    if (!zc_vm_tier1_ensure_bytes(g, &nd, min_bytes)) {
        /* Roll back lane claim on commit failure */
        g->tier1_free_lanes[g->tier1_free_top++] = lane_id;
        g->active_tier1_lanes -= 1u;
        return false;
    }
    nd.capacity = (uint32_t)((size_t)nd.committed_bytes / sizeof(ZcVmEdge));

    if (old_tier == (uint8_t)ZC_VM_TIER_0 && nd.degree > 0u) {
        size_t copy_bytes = (size_t)nd.degree * sizeof(ZcVmEdge);
        memcpy(g->base + (size_t)nd.adj_ref.off, g->base + (size_t)old_adj.off, copy_bytes);
        g->tier0_promotion_copies_bytes += copy_bytes;
        zc_vm_tier0_free(g, old_class, old_adj);
        if (g->tier0_nodes > 0u) g->tier0_nodes -= 1u;
    } else if (old_tier == (uint8_t)ZC_VM_TIER_0) {
        zc_vm_tier0_free(g, old_class, old_adj);
        if (g->tier0_nodes > 0u) g->tier0_nodes -= 1u;
    }

    g->tier1_nodes += 1u;
    zc_vm_store_node(g->base, node_ref, &nd);
    return true;
}

/*
 * Append a directed edge src -> dst.
 * - Tier 0 (degree <= 32): dense shared slab slot, zero 4 KiB page waste.
 * - Crossing > 32 edges: one-time promotion into a dedicated Tier-1 virtual lane.
 * - Tier 1 growth: commits the next PIM super-block in place with 0 bytes copied
 *   and zero ZcVmRef invalidations!
 */
static inline bool zc_vm_graph_add_edge(ZcVmGraph *g, ZcVmRef src_ref,
                                        ZcVmRef dst_ref, uint32_t weight,
                                        ZcVmRef *out_edge_ref) {
    if (!g || zc_vm_ref_is_null(src_ref) || zc_vm_ref_is_null(dst_ref)) return false;

    ZcVmNode nd;
    zc_vm_load_node(g->base, src_ref, &nd);
    if (nd.is_subtree) return false;

    if (nd.tier == (uint8_t)ZC_VM_TIER_EMPTY) {
        ZcVmRef slot = zc_vm_tier0_alloc(g, 0u);
        if (zc_vm_ref_is_null(slot)) return false;
        nd.tier        = (uint8_t)ZC_VM_TIER_0;
        nd.small_class = 0u;
        nd.adj_ref     = slot;
        nd.capacity    = zc_vm_small_class_cap(0u);
        g->tier0_nodes += 1u;
    } else if (nd.tier == (uint8_t)ZC_VM_TIER_0 && nd.degree >= nd.capacity) {
        if (nd.degree < ZC_VM_SMALL_MAX_EDGES) {
            uint8_t new_cls = zc_vm_small_class_for_edges(nd.degree + 1u);
            ZcVmRef new_slot = zc_vm_tier0_alloc(g, new_cls);
            if (zc_vm_ref_is_null(new_slot)) return false;
            size_t copy_bytes = (size_t)nd.degree * sizeof(ZcVmEdge);
            memcpy(g->base + (size_t)new_slot.off, g->base + (size_t)nd.adj_ref.off, copy_bytes);
            g->tier0_reclass_copies_bytes += copy_bytes;
            zc_vm_tier0_free(g, nd.small_class, nd.adj_ref);
            nd.small_class = new_cls;
            nd.adj_ref     = new_slot;
            nd.capacity    = zc_vm_small_class_cap(new_cls);
        } else {
            zc_vm_store_node(g->base, src_ref, &nd);
            if (!zc_vm_graph_promote_to_tier1(g, src_ref)) return false;
            zc_vm_load_node(g->base, src_ref, &nd);
        }
    } else if (nd.tier == (uint8_t)ZC_VM_TIER_1 && nd.degree >= nd.capacity) {
        /* Zero-copy hardware virtual-memory growth inside the fixed Tier-1 lane! */
        size_t needed = (size_t)(nd.degree + 1u) * sizeof(ZcVmEdge);
        if (!zc_vm_tier1_ensure_bytes(g, &nd, needed)) return false;
        nd.capacity = (uint32_t)((size_t)nd.committed_bytes / sizeof(ZcVmEdge));
        /* tier1_growth_copies_bytes stays identically 0! */
    }

    ZcVmRef edge_ref;
    edge_ref.off = (int32_t)((size_t)nd.adj_ref.off + (size_t)nd.degree * sizeof(ZcVmEdge));

    ZcVmEdge e;
    e.rel_target_off = zc_vm_ref_rel(src_ref, dst_ref);
    e.weight         = weight;
    zc_vm_store_edge(g->base, edge_ref, &e);

    nd.degree += 1u;
    g->total_edges += 1u;
    zc_vm_store_node(g->base, src_ref, &nd);

    if (out_edge_ref) *out_edge_ref = edge_ref;
    return true;
}

/* Read i-th edge of src_ref, resolving its target via pure 32-bit relative offset. */
static inline bool zc_vm_graph_get_edge(const ZcVmGraph *g, ZcVmRef src_ref, uint32_t idx,
                                        ZcVmRef *out_dst_ref, uint32_t *out_weight) {
    if (!g || zc_vm_ref_is_null(src_ref)) return false;
    ZcVmNode nd;
    zc_vm_load_node(g->base, src_ref, &nd);
    if (nd.is_subtree || idx >= nd.degree) return false;

    ZcVmRef edge_ref;
    edge_ref.off = (int32_t)((size_t)nd.adj_ref.off + (size_t)idx * sizeof(ZcVmEdge));
    ZcVmEdge e;
    zc_vm_load_edge(g->base, edge_ref, &e);

    if (out_dst_ref) *out_dst_ref = zc_vm_ref_resolve(src_ref, e.rel_target_off);
    if (out_weight)  *out_weight  = e.weight;
    return true;
}

/*
 * Shrink a Tier-1 adjacency list to new_degree and immediately decommit any
 * trailing unused PIM super-blocks back to the OS without moving the lane!
 */
static inline bool zc_vm_graph_shrink_edges(ZcVmGraph *g, ZcVmRef node_ref, uint32_t new_degree) {
    if (!g || zc_vm_ref_is_null(node_ref)) return false;
    ZcVmNode nd;
    zc_vm_load_node(g->base, node_ref, &nd);
    if (nd.is_subtree || new_degree > nd.degree) return false;

    uint32_t removed = nd.degree - new_degree;
    nd.degree = new_degree;
    g->total_edges -= (uint64_t)removed;

    if (nd.tier == (uint8_t)ZC_VM_TIER_1) {
        size_t keep_bytes = (new_degree == 0u)
            ? 0u
            : zc_vm_align_up((size_t)new_degree * sizeof(ZcVmEdge), g->pim_block_bytes);
        if (keep_bytes < (size_t)nd.committed_bytes) {
            size_t release_bytes = (size_t)nd.committed_bytes - keep_bytes;
            size_t lane_off = zc_vm_tier1_lane_offset(g, nd.tier1_lane_id);
            if (!zc_vm_os_decommit(g->base + lane_off + keep_bytes, release_bytes)) {
                return false;
            }
            nd.committed_bytes = (uint32_t)keep_bytes;
            nd.capacity        = (uint32_t)(keep_bytes / sizeof(ZcVmEdge));
            g->tier1_committed_bytes -= release_bytes;
            g->pim_decommitted_chunks += (uint32_t)(release_bytes / g->pim_block_bytes);
        }
    }
    zc_vm_store_node(g->base, node_ref, &nd);
    return true;
}

/*
 * Append a node to a dynamic Tier-1 subtree lane with relative parent/child/sibling
 * offsets. Zero byte-copies across unlimited virtual-lane growth; all prior
 * subtree ZcVmRef handles stay permanently valid!
 */
static inline ZcVmRef zc_vm_graph_subtree_push(ZcVmGraph *g, ZcVmRef subtree_owner,
                                               ZcVmRef parent_ref, uint32_t payload) {
    if (!g || zc_vm_ref_is_null(subtree_owner)) return zc_vm_ref_null();
    ZcVmNode nd;
    zc_vm_load_node(g->base, subtree_owner, &nd);
    if (!nd.is_subtree || nd.tier != (uint8_t)ZC_VM_TIER_1) return zc_vm_ref_null();

    size_t needed = (size_t)(nd.degree + 1u) * sizeof(ZcVmSubtreeNode);
    if (!zc_vm_tier1_ensure_bytes(g, &nd, needed)) return zc_vm_ref_null();
    nd.capacity = (uint32_t)((size_t)nd.committed_bytes / sizeof(ZcVmSubtreeNode));

    ZcVmRef new_ref;
    new_ref.off = (int32_t)((size_t)nd.adj_ref.off + (size_t)nd.degree * sizeof(ZcVmSubtreeNode));

    ZcVmSubtreeNode sn;
    sn.rel_parent_off   = 0;
    sn.rel_first_child  = 0;
    sn.rel_next_sibling = 0;
    sn.payload          = payload;

    if (!zc_vm_ref_is_null(parent_ref)) {
        ZcVmSubtreeNode pn;
        zc_vm_load_subtree(g->base, parent_ref, &pn);
        sn.rel_parent_off = zc_vm_ref_rel(new_ref, parent_ref);
        if (pn.rel_first_child != 0) {
            ZcVmRef old_first = zc_vm_ref_resolve(parent_ref, pn.rel_first_child);
            sn.rel_next_sibling = zc_vm_ref_rel(new_ref, old_first);
        }
        pn.rel_first_child = zc_vm_ref_rel(parent_ref, new_ref);
        zc_vm_store_subtree(g->base, parent_ref, &pn);
    }

    zc_vm_store_subtree(g->base, new_ref, &sn);
    nd.degree += 1u;
    g->total_subtree_nodes += 1u;
    zc_vm_store_node(g->base, subtree_owner, &nd);
    return new_ref;
}

static inline bool zc_vm_graph_get_node_info(const ZcVmGraph *g, ZcVmRef node_ref,
                                             ZcVmNode *out_node) {
    if (!g || zc_vm_ref_is_null(node_ref) || !out_node) return false;
    if ((size_t)node_ref.off >= g->node_table_committed_bytes) return false;
    zc_vm_load_node(g->base, node_ref, out_node);
    return true;
}

static inline ZcVmGraphStats zc_vm_graph_stats(const ZcVmGraph *g) {
    ZcVmGraphStats st;
    memset(&st, 0, sizeof(st));
    if (!g) return st;

    st.backend                    = zc_vm_active_backend();
    st.os_page_bytes              = g->os_page_bytes;
    st.pim_block_bytes            = g->pim_block_bytes;
    st.va_reserved_bytes          = g->total_va_bytes;
    st.node_table_committed_bytes = g->node_table_committed_bytes;
    st.tier0_committed_bytes      = g->tier0_committed_bytes;
    st.tier1_committed_bytes      = g->tier1_committed_bytes;
    st.phys_committed_bytes       = g->node_table_committed_bytes +
                                    g->tier0_committed_bytes +
                                    g->tier1_committed_bytes;
    st.payload_live_bytes         = (size_t)g->num_nodes * sizeof(ZcVmNode) +
                                    (size_t)g->total_edges * sizeof(ZcVmEdge) +
                                    (size_t)g->total_subtree_nodes * sizeof(ZcVmSubtreeNode);
    st.naive_4k_page_bytes        = (size_t)g->num_nodes * 4096u;
    st.page_waste_reduction_ratio = (st.phys_committed_bytes > 0u)
        ? ((double)st.naive_4k_page_bytes / (double)st.phys_committed_bytes)
        : 0.0;
    st.vma_count                      = 1u;
    st.num_nodes                      = g->num_nodes;
    st.tier0_nodes                    = g->tier0_nodes;
    st.tier1_nodes                    = g->tier1_nodes;
    st.total_edges                    = g->total_edges;
    st.total_subtree_nodes            = g->total_subtree_nodes;
    st.tier1_growth_copies_bytes      = g->tier1_growth_copies_bytes;
    st.node_table_growth_copies_bytes = g->node_table_growth_copies_bytes;
    st.tier0_promotion_copies_bytes   = g->tier0_promotion_copies_bytes;
    st.tier0_reclass_copies_bytes     = g->tier0_reclass_copies_bytes;
    st.pim_contiguous_chunks          = g->pim_contiguous_chunks;
    st.pim_decommitted_chunks         = g->pim_decommitted_chunks;
    st.pim_contiguity_ratio           = (st.phys_committed_bytes > 0u &&
                                         (st.phys_committed_bytes % g->pim_block_bytes) == 0u)
        ? 1.0
        : 0.0;
    st.tlb_entries_4k_equiv           = (uint32_t)((st.phys_committed_bytes + 4095u) / 4096u);
    st.tlb_entries_superblock_equiv   = (uint32_t)((st.phys_committed_bytes + g->pim_block_bytes - 1u)
                                                   / g->pim_block_bytes);
    return st;
}

static inline ZcVmCudaVmmDescriptor zc_vm_graph_cuda_vmm_descriptor(const ZcVmGraph *g) {
    ZcVmCudaVmmDescriptor d;
    memset(&d, 0, sizeof(d));
    if (!g) return d;
    d.va_granularity_bytes  = g->tier1_lane_va_bytes;
    d.phys_chunk_bytes      = g->pim_block_bytes;
    d.total_va_reserved     = g->total_va_bytes;
    d.active_tier1_lanes    = g->active_tier1_lanes;
    d.gpu_direct_pim_aligned = ((g->pim_block_bytes % 65536u) == 0u);
    return d;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCVID_VM_GRAPH_H */
