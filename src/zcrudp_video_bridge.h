#ifndef ZCRUDP_VIDEO_BRIDGE_H
#define ZCRUDP_VIDEO_BRIDGE_H

#include "rudp_io.h"
#include "rudp_nextgen.h"
#include "zcvid_packed_compact.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Wire header for each video fragment transported over zcrudp::nextgen.
 * Kept compact (16 bytes) so each UDP datagram stays well within 1500B MTU.
 */
typedef struct {
  uint16_t magic;       /* 'ZV' = 0x5A56 */
  uint16_t tail_len;    /* Bytes in the last data fragment (1..ZC_FRAG_MTU) */
  uint32_t frame_id;    /* Monotonic frame index */
  uint16_t frag_idx;    /* 0..total_frags-1, or total_frags + parity_id */
  uint16_t total_frags; /* Number of data fragments in this frame */
  uint16_t payload_len; /* Actual bytes in this fragment (<= ZC_FRAG_MTU) */
  uint8_t flags;        /* bit 0 = keyframe, bit 1 = fec_parity */
  uint8_t parity_count; /* Total parity shards generated for this frame */
} zc_video_hdr_t;

/*
 * Every data fragment but the last carries exactly ZC_FRAG_MTU bytes; the
 * last carries tail_len. Repeating tail_len in each header lets the receiver
 * restore the exact frame length when FEC rebuilds the last fragment.
 *
 * FEC: parity 0 is a plain XOR, parities 1..3 are Cauchy rows over GF(2^8).
 * Data fragments ZC_FEC_COLUMN_PERIOD apart share a coefficient column, so
 * two losses exactly that far apart in one frame need retransmission.
 */
#define ZC_VIDEO_MAGIC 0x5A56U
#define ZC_VIDEO_FLAG_KEYFRAME 0x01U
#define ZC_VIDEO_FLAG_PARITY   0x02U
#define ZC_FRAG_MTU            1200U
#define ZC_MAX_FRAGS_PER_FRAME 16384U
#define ZC_MAX_PARITY_SHARDS   4U
#define ZC_FEC_COLUMN_PERIOD   239U

typedef struct {
  int loss_pct;        /* Random independent packet drop % (0..100) */
  int burst_prob_pct;  /* Probability to trigger a Gilbert-Elliott burst */
  int burst_len;       /* Consecutive packets dropped when burst triggers */
  int reorder_pct;     /* Probability to delay a packet out-of-order */
  int dup_pct;         /* Probability to duplicate a packet */
  uint32_t base_owd_us;/* Base one-way network delay in microseconds */
  uint32_t jitter_us;  /* Random jitter added to OWD in microseconds */
} zc_net_impair_t;

typedef struct {
  uint8_t data[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU];
  size_t len;
  uint64_t deliver_at_us;
  bool valid;
} zc_net_queued_pkt_t;

#define ZC_NET_QUEUE_CAP 2048U

/* A frame the transmitter keeps inside a pause-free compacting arena
 * (zcvid_packed_compact.h) so lost fragments can be sent again without
 * per-frame heap reallocations. */
typedef struct {
  bool valid;
  bool keyframe;
  uint8_t fec_shards;
  uint32_t frame_id;
  size_t len;
  ZcPackHandle handle;
} zc_tx_history_t;

typedef int (*zc_video_tx_seal_fn)(void *user_ctx,
                                   const uint8_t *plaintext, size_t pt_len,
                                   uint8_t *out_wire, size_t out_cap);

typedef void (*zc_video_pace_wait_fn)(void *user_ctx, uint32_t wait_us);

typedef struct {
  uint8_t *pool_backing;
  size_t pool_pages;
  rudp_page_pool_s page_pool;
  rudp_pacer_hull_s pacer_hull;
  rudp_ge_estimator_s ge_est;
  rudp_mixed_sched_s mixed_sched;
  bool mixed_sched_ready;
  uint64_t ge_fec_allocs;
  uint64_t sched_video_drops;
  uint8_t fec_shards; /* 0..ZC_MAX_PARITY_SHARDS */
  zc_net_impair_t impair;
  int burst_remaining;
  zc_net_queued_pkt_t queue[ZC_NET_QUEUE_CAP];
  uint64_t bytes_sent;
  uint64_t packets_sent;
  uint64_t packets_dropped_sim;
  uint64_t packets_reordered_sim;
  uint64_t packets_duplicated_sim;
  uint64_t fec_packets_sent;
  uint64_t send_errors;   /* OS refused the datagram, or delay queue full */
  uint32_t impair_rng;    /* xorshift32 state of the impairment simulator */
  /* Optional Winsock RIO batch TX state (host-side OS I/O, outside zcrudp) */
  bool rio_ready;
  void *rio_state;
  /* Retransmission history (zc_video_tx_enable_history), a ring by frame id
   * backed by a bounded-pause local-compaction arena (Problem #2). */
  zc_tx_history_t *history;
  uint32_t history_frames;
  ZcPackBuffer history_arena;
  bool history_arena_ready;
  uint64_t history_evictions;
  uint64_t frags_resent;
  uint64_t resend_misses; /* fragments asked for a frame no longer kept */
  /* Optional AEAD encryption callback applied per datagram before socket TX */
  zc_video_tx_seal_fn tx_seal_fn;
  void *tx_seal_ctx;
  /* Optional productive pacer wait callback and wait-harvest counters */
  zc_video_pace_wait_fn pace_wait_fn;
  void *pace_wait_ctx;
  bool pace_wait_active;
  uint64_t pace_wait_calls;
  uint64_t tail_probes_sent;
  /* Dual-link P3 Multipath Joint Cauchy Split state */
  rudp_multipath_s mp;
  bool mp_enabled;
  uintptr_t mp_sock2;
  uint8_t mp_dst2[128];
  int mp_dst2_len;
  uint32_t mp_rate1_bps;
  uint32_t mp_rate2_bps;
  rudp_mp_split_plan_s mp_last_plan;
  uint64_t mp_pkts_path1;
  uint64_t mp_pkts_path2;
  uint64_t mp_plans_computed;
} zc_video_tx_t;

/* Frames being reassembled at the same time. Jitter and reordering interleave
 * the datagrams of consecutive frames: with a single slot, the first datagram
 * of a newer frame threw away an older one that was a datagram short. */
#define ZC_RX_SLOTS 32U
#define ZC_RX_RECENT 64U

typedef struct {
  bool used;
  uint32_t frame_id;
  uint16_t total_frags;
  uint16_t tail_len;
  uint16_t received_data_frags;
  uint16_t highest_frag_seen;
  uint8_t flags;
  uint8_t parity_received_count;
  uint16_t parity_lens[ZC_MAX_PARITY_SHARDS];
  uint8_t parity_present[ZC_MAX_PARITY_SHARDS];
  bool complete;         /* ordered mode: whole, waiting for its turn */
  bool fec_used;
  uint64_t first_us;     /* when the slot was opened */
  uint64_t last_rx_us;   /* last datagram of this frame, 0 = none yet */
  uint64_t complete_us;
  uint64_t last_nack_us; /* 0 = never asked for */
  uint16_t *frag_lens;   /* ZC_MAX_FRAGS_PER_FRAME entries */
  uint8_t *frag_present; /* ZC_MAX_FRAGS_PER_FRAME entries */
  uint8_t *buf;          /* frame_cap bytes reserved, buf_committed of them usable */
  size_t buf_committed;
  uint8_t *parity_buf;   /* ZC_MAX_PARITY_SHARDS * ZC_FRAG_MTU */
  uint8_t xor_acc[ZC_FRAG_MTU]; /* Streaming XOR accumulator for O(1) 1-loss recovery */
} zc_video_rx_slot_t;

typedef struct {
  zc_video_rx_slot_t slots[ZC_RX_SLOTS];
  uint32_t last_completed_frame_id;
  /* false (default): frames are delivered in increasing id order only, and
   * completing one gives up on the older ones still in reassembly.
   * true: every frame is delivered when it completes, whatever the order
   * (for callers whose frames are independent). */
  bool allow_out_of_order;
  /* Ordered mode (zc_video_rx_set_ordered): frames are handed out by
   * zc_video_rx_next in id order, a missing one being waited for (and asked
   * for again, zc_video_rx_build_nack) for hold_us before it is given up. */
  bool ordered;
  uint64_t hold_us;
  uint64_t nack_delay_us;
  uint64_t nack_interval_us;
  uint64_t now_us;        /* zc_video_rx_tick */
  uint64_t nacks_built;
  uint64_t early_nacks_built;
  uint32_t recent_ids[ZC_RX_RECENT]; /* frames already delivered */
  uint32_t recent_count;
  uint32_t recent_pos;
  uint8_t *frame_buf;   /* The frame delivered by the last feed that returned 1 */
  size_t frame_cap;
  uint8_t slice_buf[ZC_FRAG_MTU]; /* Last slice from zc_video_rx_feed_slice */
  uint64_t frames_completed;
  uint64_t frames_fec_recovered;
  uint64_t frames_dropped;
  uint64_t dup_packets_ignored;
  uint64_t ooo_packets_seen;
  size_t slot_reserve;
  size_t slot_retain_bytes;
  uint64_t vm_decommits;
  uint64_t vm_decommit_bytes;
} zc_video_rx_t;

/* The pacer runs this many times faster than the encoder's bitrate (and up
 * to twice that when the delay feedback allows): at exactly the bitrate, a
 * frame larger than average (start, scene cut, burst of motion) waits for
 * the bucket and queues the frames behind it. Pacing only has to keep the
 * link from bursting, as WebRTC's pacer does at 2.5x. */
#define ZC_PACE_HEADROOM 2U
static inline uint32_t zc_pace_bps(uint32_t bitrate_bps, uint32_t factor) {
  uint64_t v = (uint64_t)bitrate_bps * factor;
  return (v > 0xF0000000ULL) ? 0xF0000000U : (uint32_t)v;
}

int zc_video_tx_init(zc_video_tx_t *tx, size_t pool_pages,
                     uint32_t initial_bps, uint32_t min_bps,
                     uint32_t max_bps, uint8_t fec_shards,
                     const zc_net_impair_t *impair, uint64_t now_us);
/**
 * Registers an optional per-datagram encryption/sealing hook (e.g. ZPSync
 * ChaCha20-Poly1305 AEAD). Applied when RIO is not enabled.
 */
void zc_video_tx_set_tx_seal(zc_video_tx_t *tx, zc_video_tx_seal_fn fn,
                             void *user_ctx);
/**
 * Registers a productive callback invoked whenever the SCReAM/L4S pacer has a
 * non-zero wait window, before sleeping/yielding.
 */
void zc_video_tx_set_pace_wait_cb(zc_video_tx_t *tx, zc_video_pace_wait_fn fn,
                                  void *user_ctx);
/**
 * Switches the transmitter to Winsock Registered I/O on a connected UDP socket
 * created with WSA_FLAG_REGISTERED_IO. Once enabled every datagram (data, FEC
 * parity, delayed/impaired packets) goes through RIO: ordinary
 * sendto/WSASendTo calls fail on such a socket, so the two paths cannot be
 * mixed. If this returns non-zero, send on a plain socket instead.
 */
int zc_video_tx_enable_rio(zc_video_tx_t *tx, uintptr_t connected_udp_sock);
void zc_video_tx_destroy(zc_video_tx_t *tx);

int zc_video_tx_send_frame(zc_video_tx_t *tx, uintptr_t udp_sock,
                           const void *dst_addr, int dst_addr_len,
                           uint32_t frame_id, const uint8_t *bitstream,
                           size_t len, bool is_keyframe, uint64_t now_us,
                           bool apply_impair);

/**
 * Flushes delayed/reordered/duplicated packets whose delivery timestamp has
 * arrived. Must be polled whenever any impairment is configured.
 */
int zc_video_tx_flush_net(zc_video_tx_t *tx, uintptr_t udp_sock,
                          const void *dst_addr, int dst_addr_len,
                          uint64_t now_us);

/**
 * Keeps a copy of the last `frames` frames sent (ids are expected to be
 * consecutive) so that zc_video_tx_resend can answer retransmission requests.
 */
int zc_video_tx_enable_history(zc_video_tx_t *tx, uint32_t frames);

/**
 * Queries live statistics of the pause-free compacting TX history arena.
 */
void zc_video_tx_history_stats(const zc_video_tx_t *tx,
                               uint32_t *out_live_bytes,
                               uint32_t *out_cap_bytes,
                               uint64_t *out_max_pause_bytes,
                               uint64_t *out_holes_coalesced);

/**
 * Sends again data fragments of a frame still in the history: the `count`
 * indices in `frags`, or every data fragment when count is 0. Returns the
 * number of fragments sent, 0 when the frame is no longer kept.
 */
int zc_video_tx_resend(zc_video_tx_t *tx, uintptr_t udp_sock,
                       const void *dst_addr, int dst_addr_len,
                       uint32_t frame_id, const uint16_t *frags, uint16_t count,
                       uint64_t now_us, bool apply_impair);

/**
 * Opportunistic Tail-Loss Probe (TLP): retransmits only the last data fragment
 * of `frame_id` if still present in TX history. Returns 1 if sent, 0 if absent.
 */
int zc_video_tx_send_tail_probe(zc_video_tx_t *tx, uintptr_t udp_sock,
                                const void *dst_addr, int dst_addr_len,
                                uint32_t frame_id, uint64_t now_us,
                                bool apply_impair);

/**
 * Feeds an OWD + acked-bytes sample back into the P1 convex-hull SCReAM/L4S
 * pacer and P2 Gilbert-Elliott loss estimator.
 */
void zc_video_tx_on_ack_at(zc_video_tx_t *tx, uint64_t now_us, uint32_t owd_us,
                           uint32_t acked_bytes, uint8_t ce_marked);
void zc_video_tx_on_ack(zc_video_tx_t *tx, uint32_t owd_us,
                        uint32_t acked_bytes, uint8_t ce_marked);

/**
 * Feeds lost fragment counts into the P2 Gilbert-Elliott burst estimator and
 * P4 mixed-load scheduler parity margin tracker.
 */
void zc_video_tx_on_nack(zc_video_tx_t *tx, uint32_t lost_frags);

/**
 * Computes deadline-constrained Cauchy FEC parity allocation coupled to active
 * hull pacer rate and online GE burst state. Returns 0 on success.
 */
int zc_video_tx_recommend_fec(zc_video_tx_t *tx, uint32_t frame_id,
                              uint16_t k_src, uint64_t rem_deadline_us,
                              uint32_t target_fail_q30, uint16_t max_r,
                              rudp_fec_alloc_plan_s *out_plan);

/**
 * Closed-loop P2 allocator: when k_src cannot satisfy target_fail_q30 inside
 * the wire/deadline budget, shrinks source block k_eff and sets media_budget_bps.
 */
int zc_video_tx_recommend_fec_closed_loop(zc_video_tx_t *tx, uint32_t frame_id,
                                          uint16_t k_src,
                                          uint64_t rem_deadline_us,
                                          uint32_t target_fail_q30,
                                          uint16_t max_r,
                                          rudp_fec_alloc_plan_s *out_plan);

/**
 * Enables P3 Dual-Link Joint Cauchy Splitting across primary socket and a
 * secondary link (sock2 / dst2_addr). Rates are in bytes/sec.
 */
int zc_video_tx_enable_multipath(zc_video_tx_t *tx, uintptr_t sock2,
                                 const void *dst2_addr, int dst2_len,
                                 uint32_t rate1_bps, uint32_t rate2_bps);

/**
 * Feeds per-path RTT and loss telemetry into P3 multipath path estimators.
 */
void zc_video_tx_mp_feedback(zc_video_tx_t *tx, uint8_t path_id,
                             uint32_t rtt_ms, bool lost, uint32_t now_ms);

/**
 * Returns the P4 Strict Network Calculus worst-case Class-0 (HID/control)
 * queuing/wakeup latency bound in microseconds.
 */
uint64_t zc_video_tx_mixed_sched_wc_delay_us(const zc_video_tx_t *tx);

/** Retransmission request: "ZCNK", u32 frame id, u16 count, count x u16
 *  fragment indices (count 0 = the whole frame). Little endian. */
#define ZC_NACK_MAGIC "ZCNK"
#define ZC_NACK_HDR_SZ 10U
#define ZC_NACK_MAX_FRAGS 512U
#define ZC_EARLY_NACK_GAP 3U

/**
 * Splits a link budget between video and what carrying it costs. Fragment
 * headers, FEC parity and retransmissions all ride on the same link, so a
 * video encoder sized to the full link rate overshoots it as soon as the link
 * loses packets. Call zc_rate_budget_update once per frame sent, with the
 * video bytes of that frame: it returns the rate to give the encoder.
 */
typedef struct {
  uint32_t link_bps;   /* what the link may carry, everything included */
  uint32_t ratio_q16;  /* video bytes per wire byte, running average (Q16) */
  uint64_t wire_mark;  /* tx->bytes_sent at the previous update */
  uint64_t video_acc;  /* video bytes since the last sample */
} zc_rate_budget_t;

void zc_rate_budget_init(zc_rate_budget_t *rb, const zc_video_tx_t *tx, uint32_t link_bps);
uint32_t zc_rate_budget_update(zc_rate_budget_t *rb, const zc_video_tx_t *tx,
                               size_t video_bytes);

int zc_video_rx_init(zc_video_rx_t *rx, size_t max_frame_bytes);

/**
 * Switches the receiver to ordered delivery with retransmission requests.
 * zc_video_rx_feed then only takes datagrams in (it returns 0 or an error);
 * frames come out of zc_video_rx_next, and the caller sends what
 * zc_video_rx_build_nack produces back to the sender.
 *  hold_us           how long a missing or incomplete frame is waited for
 *  nack_delay_us     age at which an incomplete frame is first asked for
 *  nack_interval_us  time between two requests for the same frame
 */
void zc_video_rx_set_ordered(zc_video_rx_t *rx, uint64_t hold_us,
                             uint64_t nack_delay_us, uint64_t nack_interval_us);

/** Current time, for the ordered mode timers. Call before feed/next/build_nack. */
void zc_video_rx_tick(zc_video_rx_t *rx, uint64_t now_us);

/** Ordered mode: next frame in id order, if ready. Returns 1 and fills the
 *  outputs (data in rx->frame_buf, valid until the next call), else 0. */
int zc_video_rx_next(zc_video_rx_t *rx, size_t *out_len, uint32_t *out_frame_id,
                     bool *out_keyframe, bool *out_fec_used);

/** Ordered mode: writes one retransmission request into buf (at least
 *  ZC_NACK_HDR_SZ + 2 * ZC_NACK_MAX_FRAGS bytes) and returns its size, or 0
 *  when nothing is due. Call until it returns 0. */
size_t zc_video_rx_build_nack(zc_video_rx_t *rx, uint8_t *buf, size_t cap);
void zc_video_rx_destroy(zc_video_rx_t *rx);

int zc_video_rx_feed(zc_video_rx_t *rx, const uint8_t *pkt, size_t pkt_len,
                     size_t *out_len, uint32_t *out_frame_id,
                     bool *out_keyframe, bool *out_fec_used);

/**
 * Like zc_video_rx_feed, but delivers single-datagram (total_frags==1, parity==0)
 * independent zcvid slices immediately even if reordered within a frame.
 * Such slices bypass frame tracking, so duplicated datagrams are delivered
 * twice: the caller deduplicates if its payload is not idempotent.
 * On return 1, *out_data points at the payload (a slice buffer or frame_buf),
 * valid until the next feed call.
 */
int zc_video_rx_feed_slice(zc_video_rx_t *rx, const uint8_t *pkt, size_t pkt_len,
                           const uint8_t **out_data, size_t *out_len,
                           uint32_t *out_frame_id, bool *out_keyframe,
                           bool *out_fec_used);

/**
 * Routes a zcvid video packet via zcrudp_zcvid_route_packet:
 *  - ZCRUDP_ZCVID_CHAN_RELIABLE_FEC -> FEC-protected zcrudp TX (INTRA / TILE_MV)
 *  - ZCRUDP_ZCVID_CHAN_UNRELIABLE_RIO -> direct Winsock RIO / unreliable TX (DELTA / DELTA_2X)
 */
int zc_video_tx_send_zcvid_packet(zc_video_tx_t *tx, uintptr_t udp_sock,
                                    const void *dst_addr, int dst_addr_len,
                                    uint32_t pkt_seq_id, const uint8_t *pkt,
                                    size_t pkt_len, uint64_t now_us,
                                    bool apply_impair);

#ifdef __cplusplus
}
#endif

#endif /* ZCRUDP_VIDEO_BRIDGE_H */
