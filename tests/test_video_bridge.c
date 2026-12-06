/*
 * Loopback tests for the video fragment bridge: fragmentation, Cauchy FEC
 * recovery (exact bytes and exact length), header validation and the
 * single-datagram slice path. No GPU required.
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET zc_sock_t;
typedef int zc_socklen_t;
#define ZC_INVALID_SOCK INVALID_SOCKET
#define zc_close_sock(s) closesocket(s)
#define zc_yield() Sleep(0)
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sched.h>
typedef int zc_sock_t;
typedef socklen_t zc_socklen_t;
#define ZC_INVALID_SOCK (-1)
#define zc_close_sock(s) close(s)
#define zc_yield() sched_yield()
#endif

#include "zcrudp_video_bridge.h"
#include "rudp_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      exit(1);                                                             \
    }                                                                      \
  } while (0)

#define MAX_PKTS 256
#define PKT_CAP (sizeof(zc_video_hdr_t) + ZC_FRAG_MTU)

static zc_sock_t g_rx_sock, g_tx_sock;
static struct sockaddr_in g_addr;
static zc_socklen_t g_addr_len;
static uint8_t g_pkts[MAX_PKTS][PKT_CAP];
static int g_pkt_lens[MAX_PKTS];

static uint64_t now_us(void) {
#ifdef _WIN32
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (uint64_t)((c.QuadPart * 1000000LL) / f.QuadPart);
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
#endif
}

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed) {
  for (size_t i = 0; i < len; ++i) {
    seed = seed * 1664525U + 1013904223U;
    buf[i] = (uint8_t)(seed >> 24);
  }
}

/* Reads exactly `expected` datagrams from the loopback socket. */
static void collect(int expected) {
  uint64_t deadline = now_us() + 2000000ULL;
  int got = 0;
  CHECK(expected <= MAX_PKTS);
  while (got < expected && now_us() < deadline) {
    int n = (int)recv(g_rx_sock, (char *)g_pkts[got], (int)PKT_CAP, 0);
    if (n > 0) {
      g_pkt_lens[got++] = n;
    } else {
      zc_yield();
    }
  }
  CHECK(got == expected);
}

static bool in_set(const uint16_t *set, size_t n, uint16_t v) {
  for (size_t i = 0; i < n; ++i) {
    if (set[i] == v) return true;
  }
  return false;
}

/*
 * Sends one frame with `fec` parity shards, withholds the fragments listed in
 * `drop` (wire fragment indices, parity = total_frags + p), feeds the rest in
 * reverse order and returns whether the frame was delivered intact.
 */
static bool roundtrip(zc_video_tx_t *tx, zc_video_rx_t *rx, uint32_t frame_id,
                      size_t len, uint8_t fec, const uint16_t *drop,
                      size_t num_drop) {
  static uint8_t frame[64 * ZC_FRAG_MTU];
  CHECK(len <= sizeof(frame));
  fill_pattern(frame, len, frame_id * 2654435761U + 1U);

  tx->fec_shards = fec;
  CHECK(zc_video_tx_send_frame(tx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               frame_id, frame, len, false, now_us(),
                               false) == 0);
  int total_frags = (int)((len + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU);
  int wire_pkts = total_frags + fec;
  collect(wire_pkts);

  bool delivered = false;
  for (int i = wire_pkts - 1; i >= 0; --i) {
    zc_video_hdr_t hdr;
    memcpy(&hdr, g_pkts[i], sizeof(hdr));
    if (in_set(drop, num_drop, hdr.frag_idx)) continue;

    size_t out_len = 0;
    uint32_t out_id = 0;
    bool kf = true, fec_used = false;
    int rc = zc_video_rx_feed(rx, g_pkts[i], (size_t)g_pkt_lens[i], &out_len,
                              &out_id, &kf, &fec_used);
    CHECK(rc == 0 || rc == 1);
    if (rc == 1) {
      CHECK(!delivered);
      CHECK(out_id == frame_id);
      CHECK(out_len == len);
      CHECK(memcmp(rx->frame_buf, frame, len) == 0);
      delivered = true;
    }
  }
  return delivered;
}

static void test_fec_recovery(zc_video_tx_t *tx, zc_video_rx_t *rx) {
  uint32_t id = 1;

  /* No loss, no parity; exact multiple of the fragment size and a 1-byte tail. */
  CHECK(roundtrip(tx, rx, id++, 3U * ZC_FRAG_MTU, 0, NULL, 0));
  CHECK(roundtrip(tx, rx, id++, 3U * ZC_FRAG_MTU + 1U, 0, NULL, 0));
  CHECK(roundtrip(tx, rx, id++, 1U, 0, NULL, 0));

  /* Lost LAST fragment: the short tail must come back with its true length. */
  const uint16_t last_of_5[] = {4};
  CHECK(roundtrip(tx, rx, id++, 4U * ZC_FRAG_MTU + 200U, 1, last_of_5, 1));

  /* Single-fragment frame rebuilt from its parity shard. */
  const uint16_t only[] = {0};
  CHECK(roundtrip(tx, rx, id++, 300U, 1, only, 1));

  /* Two losses 16 apart must have distinct coefficient columns. */
  const uint16_t apart16[] = {0, 16};
  CHECK(roundtrip(tx, rx, id++, 40U * ZC_FRAG_MTU + 7U, 2, apart16, 2));

  /* Four losses including the tail, using all four shards. */
  const uint16_t four[] = {0, 1, 17, 39};
  CHECK(roundtrip(tx, rx, id++, 40U * ZC_FRAG_MTU + 7U, 4, four, 4));

  /* Any subset of shards works: parity 0 and 2 are themselves lost. */
  const uint16_t mixed[] = {3, 9, 40, 42};
  CHECK(roundtrip(tx, rx, id++, 40U * ZC_FRAG_MTU + 7U, 4, mixed, 4));

  /* More losses than shards: the frame must not be delivered. */
  const uint16_t five[] = {0, 1, 2, 3, 4};
  CHECK(!roundtrip(tx, rx, id++, 40U * ZC_FRAG_MTU + 7U, 4, five, 5));

  /* ...and the receiver must recover cleanly on the next frame. */
  CHECK(roundtrip(tx, rx, id++, 2U * ZC_FRAG_MTU + 5U, 1, NULL, 0));
  printf("[TEST] FEC recovery, exact length and bytes... PASSED\n");
}

static void test_header_validation(zc_video_rx_t *rx) {
  uint8_t pkt[PKT_CAP];
  memset(pkt, 0xAB, sizeof(pkt));
  zc_video_hdr_t hdr;
  memset(&hdr, 0, sizeof(hdr));
  hdr.magic = ZC_VIDEO_MAGIC;
  hdr.tail_len = 100;
  hdr.frame_id = 1000;
  hdr.frag_idx = 0;
  hdr.total_frags = 2;
  hdr.payload_len = (uint16_t)ZC_FRAG_MTU;

#define FEED(h, len) (memcpy(pkt, &(h), sizeof(h)), \
                      zc_video_rx_feed(rx, pkt, (len), NULL, NULL, NULL, NULL))

  zc_video_hdr_t bad = hdr;
  CHECK(FEED(bad, sizeof(bad) - 1U) == -1); /* shorter than a header */
  CHECK(FEED(bad, sizeof(bad) + 10U) == -1); /* payload_len past the datagram */
  bad.magic = 0x1234;
  CHECK(FEED(bad, PKT_CAP) == -1);
  bad = hdr;
  bad.total_frags = 0;
  CHECK(FEED(bad, PKT_CAP) == -1);
  bad = hdr;
  bad.tail_len = 0;
  CHECK(FEED(bad, PKT_CAP) == -1);
  bad = hdr;
  bad.tail_len = (uint16_t)(ZC_FRAG_MTU + 1U);
  CHECK(FEED(bad, PKT_CAP) == -1);
  bad = hdr;
  bad.payload_len = 10; /* a non-final fragment must be full */
  CHECK(FEED(bad, PKT_CAP) == -1);

  CHECK(FEED(hdr, PKT_CAP) == 0); /* valid first fragment, frame pending */
  bad = hdr;
  bad.frag_idx = 1;
  bad.total_frags = 3; /* geometry differs from the frame in progress */
  CHECK(FEED(bad, PKT_CAP) == -1);
  bad = hdr;
  bad.frag_idx = 7; /* past the end of the frame */
  CHECK(FEED(bad, PKT_CAP) == -1);
  bad = hdr;
  bad.flags = ZC_VIDEO_FLAG_PARITY;
  bad.frag_idx = 2 + ZC_MAX_PARITY_SHARDS; /* parity shard out of range */
  CHECK(FEED(bad, PKT_CAP) == -1);
  bad = hdr;
  bad.frame_id = 1001;
  bad.total_frags = 128; /* exceeds rx->frame_cap (64 * ZC_FRAG_MTU) */
  CHECK(FEED(bad, PKT_CAP) == -2);

  hdr.frag_idx = 1;
  hdr.payload_len = 100;
  size_t out_len = 0;
  memcpy(pkt, &hdr, sizeof(hdr));
  CHECK(zc_video_rx_feed(rx, pkt, sizeof(hdr) + 100U, &out_len, NULL, NULL,
                         NULL) == 1);
  CHECK(out_len == ZC_FRAG_MTU + 100U);
#undef FEED
  printf("[TEST] Header validation... PASSED\n");
}

/* A lone slice arriving mid-reassembly must not disturb the pending frame. */
static void test_slice_does_not_clobber_frame(zc_video_tx_t *tx, zc_video_rx_t *rx) {
  static uint8_t frame[3 * ZC_FRAG_MTU];
  static uint8_t slice[500];
  fill_pattern(frame, sizeof(frame), 77U);
  fill_pattern(slice, sizeof(slice), 99U);

  tx->fec_shards = 0;
  CHECK(zc_video_tx_send_frame(tx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               5000, frame, sizeof(frame), false, now_us(),
                               false) == 0);
  CHECK(zc_video_tx_send_frame(tx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               5001, slice, sizeof(slice), false, now_us(),
                               false) == 0);
  collect(4);

  const int order[4] = {0, 3, 1, 2}; /* frag 0, the slice, frags 1 and 2 */
  bool got_slice = false, got_frame = false;
  for (int k = 0; k < 4; ++k) {
    int i = order[k];
    const uint8_t *data = NULL;
    size_t out_len = 0;
    uint32_t out_id = 0;
    int rc = zc_video_rx_feed_slice(rx, g_pkts[i], (size_t)g_pkt_lens[i], &data,
                                    &out_len, &out_id, NULL, NULL);
    if (rc != 1) continue;
    if (out_id == 5001) {
      CHECK(out_len == sizeof(slice) && memcmp(data, slice, sizeof(slice)) == 0);
      got_slice = true;
    } else {
      CHECK(out_id == 5000 && out_len == sizeof(frame));
      CHECK(memcmp(data, frame, sizeof(frame)) == 0);
      got_frame = true;
    }
  }
  CHECK(got_slice && got_frame);
  printf("[TEST] Slice during frame reassembly... PASSED\n");
}

static int test_seal_hook(void *user_ctx, const uint8_t *pt, size_t pt_len,
                          uint8_t *out_wire, size_t out_cap) {
  return rudp_crypto_seal((rudp_crypto_ctx_s *)user_ctx, NULL, 0, pt, pt_len,
                          out_wire, out_cap);
}

static void test_e2e_tx_seal_encryption(zc_video_tx_t *tx, zc_video_rx_t *rx) {
  uint8_t shared_key[RUDP_CRYPTO_KEY_BYTES];
  fill_pattern(shared_key, sizeof(shared_key), 0x4242U);
  rudp_crypto_ctx_s c_tx, c_rx;
  CHECK(rudp_crypto_init(&c_tx, shared_key, 0xCAFE1234ULL, 1U) == RUDP_OK);
  CHECK(rudp_crypto_init(&c_rx, shared_key, 0xCAFE1234ULL, 0U) == RUDP_OK);

  static uint8_t frame[3 * ZC_FRAG_MTU + 333U];
  fill_pattern(frame, sizeof(frame), 0x777U);

  zc_video_tx_set_tx_seal(tx, test_seal_hook, &c_tx);
  tx->fec_shards = 1U;
  CHECK(zc_video_tx_send_frame(tx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               6000U, frame, sizeof(frame), true, now_us(),
                               false) == 0);
  zc_video_tx_set_tx_seal(tx, NULL, NULL);

  int expected = 5; /* 4 data frags + 1 parity */
  int got = 0;
  bool delivered = false;
  uint64_t deadline = now_us() + 2000000ULL;
  while (got < expected && now_us() < deadline) {
    uint8_t wire[PKT_CAP + 64U];
    uint8_t plain[PKT_CAP];
    int n = (int)recv(g_rx_sock, (char *)wire, (int)sizeof(wire), 0);
    if (n > 0) {
      int plen = rudp_crypto_open(&c_rx, NULL, 0, wire, (size_t)n, plain, sizeof(plain));
      CHECK(plen > 0);
      got++;
      if (got == 1) continue; /* Drop first encrypted frag to exercise FEC recovery after decrypt */
      size_t out_len = 0;
      uint32_t out_id = 0;
      bool out_kf = false, out_fec = false;
      if (zc_video_rx_feed(rx, plain, (size_t)plen, &out_len, &out_id,
                           &out_kf, &out_fec) == 1) {
        CHECK(out_id == 6000U && out_len == sizeof(frame));
        CHECK(out_kf && out_fec);
        CHECK(memcmp(rx->frame_buf, frame, sizeof(frame)) == 0);
        delivered = true;
      }
    } else {
      zc_yield();
    }
  }
  CHECK(got == expected && delivered);
  rudp_crypto_wipe(&c_tx);
  rudp_crypto_wipe(&c_rx);
  printf("[TEST] E2E TX ChaCha20-Poly1305 seal + FEC recovery... PASSED\n");
}

typedef struct {
  uint64_t calls;
  uint32_t last_wait_us;
  uint64_t total_wait_us;
} test_pace_ctx_t;

static void test_pace_wait_cb(void *user_ctx, uint32_t wait_us) {
  test_pace_ctx_t *p = (test_pace_ctx_t *)user_ctx;
  p->calls++;
  p->last_wait_us = wait_us;
  p->total_wait_us += wait_us;
  /* Consume a small slice (~300 us) to exercise elapsed-time deduction. */
  uint64_t t0 = now_us();
  while (now_us() - t0 < 300ULL) {
    zc_yield();
  }
}

static void test_pace_wait_callback(void) {
  zc_video_tx_t *ptx = (zc_video_tx_t *)calloc(1, sizeof(*ptx));
  CHECK(ptx != NULL);
  /* 2 Mbps = 250 KB/s: a 6-fragment (~7.2 KB) frame exceeds initial 2 ms burst
   * (~500 B) and triggers pacer wait windows. */
  CHECK(zc_video_tx_init(ptx, 32, 2000000U, 1000000U, 4000000U, 0, NULL,
                         now_us()) == 0);
  test_pace_ctx_t pctx = {0, 0, 0};
  zc_video_tx_set_pace_wait_cb(ptx, test_pace_wait_cb, &pctx);

  static uint8_t frame[5 * ZC_FRAG_MTU + 400U];
  fill_pattern(frame, sizeof(frame), 0x112233U);
  CHECK(zc_video_tx_send_frame(ptx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               7000U, frame, sizeof(frame), true, now_us(),
                               false) == 0);
  collect(6);

  CHECK(pctx.calls > 0U);
  CHECK(pctx.last_wait_us > 0U);
  CHECK(pctx.total_wait_us > 0U);
  CHECK(ptx->pace_wait_calls == pctx.calls);
  CHECK(ptx->send_errors == 0U);

  /* Unregistering the callback must stop further invocations. */
  uint64_t calls_before = ptx->pace_wait_calls;
  zc_video_tx_set_pace_wait_cb(ptx, NULL, NULL);
  CHECK(zc_video_tx_send_frame(ptx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               7001U, frame, 2U * ZC_FRAG_MTU, false, now_us(),
                               false) == 0);
  collect(2);
  CHECK(ptx->pace_wait_calls == calls_before);

  zc_video_tx_destroy(ptx);
  free(ptx);
  printf("[TEST] Productive pacer wait callback... PASSED\n");
}

static void test_tail_loss_probe(void) {
  zc_video_tx_t *ttx = (zc_video_tx_t *)calloc(1, sizeof(*ttx));
  zc_video_rx_t *trx = (zc_video_rx_t *)calloc(1, sizeof(*trx));
  CHECK(ttx && trx);
  CHECK(zc_video_tx_init(ttx, 64, 100000000U, 1000000U, 400000000U, 0, NULL,
                         now_us()) == 0);
  CHECK(zc_video_tx_enable_history(ttx, 16U) == 0);
  CHECK(zc_video_rx_init(trx, 64U * ZC_FRAG_MTU) == 0);

  /* Unknown frame returns 0 and does not increment tail_probes_sent. */
  CHECK(zc_video_tx_send_tail_probe(ttx, (uintptr_t)g_tx_sock, &g_addr,
                                    g_addr_len, 9999U, now_us(), false) == 0);
  CHECK(ttx->tail_probes_sent == 0U);

  static uint8_t frame[4 * ZC_FRAG_MTU + 317U];
  fill_pattern(frame, sizeof(frame), 0x55AA77U);
  CHECK(zc_video_tx_send_frame(ttx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               8000U, frame, sizeof(frame), true, now_us(),
                               false) == 0);
  collect(5);

  /* Feed fragments 0..3, dropping the last fragment (frag 4). */
  for (int i = 0; i < 5; ++i) {
    zc_video_hdr_t hdr;
    memcpy(&hdr, g_pkts[i], sizeof(hdr));
    if (hdr.frag_idx == 4U) continue;
    CHECK(zc_video_rx_feed(trx, g_pkts[i], (size_t)g_pkt_lens[i], NULL, NULL,
                           NULL, NULL) == 0);
  }
  CHECK(trx->frames_completed == 0U);

  /* Send Tail-Loss Probe for frame 8000 -> must retransmit only frag 4. */
  CHECK(zc_video_tx_send_tail_probe(ttx, (uintptr_t)g_tx_sock, &g_addr,
                                    g_addr_len, 8000U, now_us(), false) == 1);
  CHECK(ttx->tail_probes_sent == 1U);
  collect(1);

  zc_video_hdr_t tlp_hdr;
  memcpy(&tlp_hdr, g_pkts[0], sizeof(tlp_hdr));
  CHECK(tlp_hdr.frame_id == 8000U);
  CHECK(tlp_hdr.frag_idx == 4U);
  CHECK(tlp_hdr.total_frags == 5U);
  CHECK(tlp_hdr.payload_len == 317U);

  size_t out_len = 0;
  uint32_t out_id = 0;
  bool out_kf = false, out_fec = true;
  CHECK(zc_video_rx_feed(trx, g_pkts[0], (size_t)g_pkt_lens[0], &out_len,
                         &out_id, &out_kf, &out_fec) == 1);
  CHECK(out_id == 8000U && out_len == sizeof(frame));
  CHECK(out_kf && !out_fec);
  CHECK(memcmp(trx->frame_buf, frame, sizeof(frame)) == 0);

  /* Duplicate TLP after completion is silently deduplicated. */
  uint64_t dups_before = trx->dup_packets_ignored;
  CHECK(zc_video_tx_send_tail_probe(ttx, (uintptr_t)g_tx_sock, &g_addr,
                                    g_addr_len, 8000U, now_us(), false) == 1);
  CHECK(ttx->tail_probes_sent == 2U);
  collect(1);
  CHECK(zc_video_rx_feed(trx, g_pkts[0], (size_t)g_pkt_lens[0], NULL, NULL,
                         NULL, NULL) == 0);
  CHECK(trx->dup_packets_ignored == dups_before + 1U);
  CHECK(ttx->send_errors == 0U);

  zc_video_rx_destroy(trx);
  zc_video_tx_destroy(ttx);
  free(trx);
  free(ttx);
  printf("[TEST] Opportunistic Tail-Loss Probe (TLP)... PASSED\n");
}

static void test_early_nack_gap(zc_video_tx_t *tx) {
  zc_video_rx_t *orx = (zc_video_rx_t *)calloc(1, sizeof(*orx));
  CHECK(orx != NULL);
  CHECK(zc_video_rx_init(orx, 64U * ZC_FRAG_MTU) == 0);
  /* 100 ms nack_delay_us, 10 ms nack_interval_us */
  zc_video_rx_set_ordered(orx, 500000ULL, 100000ULL, 10000ULL);

  static uint8_t frame[7 * ZC_FRAG_MTU + 123U];
  fill_pattern(frame, sizeof(frame), 0xABCDEFU);
  tx->fec_shards = 0;
  CHECK(zc_video_tx_send_frame(tx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               9000U, frame, sizeof(frame), false, now_us(),
                               false) == 0);
  collect(8);

  /* Index packets by frag_idx for deterministic ordering. */
  int by_idx[8];
  for (int i = 0; i < 8; ++i) by_idx[i] = -1;
  for (int i = 0; i < 8; ++i) {
    zc_video_hdr_t h;
    memcpy(&h, g_pkts[i], sizeof(h));
    CHECK(h.frag_idx < 8U);
    by_idx[h.frag_idx] = i;
  }

  uint8_t nack_buf[ZC_NACK_HDR_SZ + 2U * ZC_NACK_MAX_FRAGS];
  uint64_t t = 1000000ULL;

  /* Feed frag 0, skip frag 1, feed frag 2 and frag 3 (2-packet reorder). */
  zc_video_rx_tick(orx, t);
  CHECK(zc_video_rx_feed(orx, g_pkts[by_idx[0]], (size_t)g_pkt_lens[by_idx[0]],
                         NULL, NULL, NULL, NULL) == 0);
  t += 500ULL;
  zc_video_rx_tick(orx, t);
  CHECK(zc_video_rx_feed(orx, g_pkts[by_idx[2]], (size_t)g_pkt_lens[by_idx[2]],
                         NULL, NULL, NULL, NULL) == 0);
  CHECK(zc_video_rx_build_nack(orx, nack_buf, sizeof(nack_buf)) == 0U);

  t += 500ULL;
  zc_video_rx_tick(orx, t);
  CHECK(zc_video_rx_feed(orx, g_pkts[by_idx[3]], (size_t)g_pkt_lens[by_idx[3]],
                         NULL, NULL, NULL, NULL) == 0);
  /* 2-packet reorder (highest=3, missing=1 -> gap 2 < ZC_EARLY_NACK_GAP): no NACK. */
  CHECK(zc_video_rx_build_nack(orx, nack_buf, sizeof(nack_buf)) == 0U);
  CHECK(orx->early_nacks_built == 0U && orx->nacks_built == 0U);

  /* Feed frag 4 (highest=4, missing=1 <= 4 - 3 -> gap >= 3, only 1.5 ms << 100 ms). */
  t += 500ULL;
  zc_video_rx_tick(orx, t);
  CHECK(zc_video_rx_feed(orx, g_pkts[by_idx[4]], (size_t)g_pkt_lens[by_idx[4]],
                         NULL, NULL, NULL, NULL) == 0);
  size_t nlen = zc_video_rx_build_nack(orx, nack_buf, sizeof(nack_buf));
  CHECK(nlen == ZC_NACK_HDR_SZ + 2U);
  CHECK(memcmp(nack_buf, ZC_NACK_MAGIC, 4) == 0);
  uint32_t nack_fid = 0;
  uint16_t nack_cnt = 0, nack_frag = 0;
  memcpy(&nack_fid, nack_buf + 4, 4);
  memcpy(&nack_cnt, nack_buf + 8, 2);
  memcpy(&nack_frag, nack_buf + 10, 2);
  CHECK(nack_fid == 9000U && nack_cnt == 1U && nack_frag == 1U);
  CHECK(orx->early_nacks_built == 1U && orx->nacks_built == 1U);

  /* Rate-limited by nack_interval_us right after firing. */
  CHECK(zc_video_rx_build_nack(orx, nack_buf, sizeof(nack_buf)) == 0U);

  /* Deliver missing frag 1 and remaining frags 5, 6, 7 -> complete byte-exact frame. */
  const int rest[] = {1, 5, 6, 7};
  for (size_t k = 0; k < 4U; ++k) {
    t += 500ULL;
    zc_video_rx_tick(orx, t);
    int idx = by_idx[rest[k]];
    CHECK(zc_video_rx_feed(orx, g_pkts[idx], (size_t)g_pkt_lens[idx], NULL,
                           NULL, NULL, NULL) == 0);
  }
  size_t out_len = 0;
  uint32_t out_id = 0;
  CHECK(zc_video_rx_next(orx, &out_len, &out_id, NULL, NULL) == 1);
  CHECK(out_id == 9000U && out_len == sizeof(frame));
  CHECK(memcmp(orx->frame_buf, frame, sizeof(frame)) == 0);

  zc_video_rx_destroy(orx);
  free(orx);
  printf("[TEST] Early-NACK on sequence gap >= %u... PASSED\n",
         (unsigned)ZC_EARLY_NACK_GAP);
}

static void test_online_xor_fast_path(zc_video_tx_t *tx) {
  zc_video_rx_t *xrx = (zc_video_rx_t *)calloc(1, sizeof(*xrx));
  CHECK(xrx != NULL);
  CHECK(zc_video_rx_init(xrx, 64U * ZC_FRAG_MTU) == 0);

  /* Case 1: 20 fragments (19 full + 333-byte tail), missing middle frag 7,
   * with duplicate data packets injected before parity 0 to confirm duplicates
   * are NOT double-XORed into xor_acc. */
  static uint8_t frame[19 * ZC_FRAG_MTU + 333U];
  fill_pattern(frame, sizeof(frame), 0xFACE01U);
  tx->fec_shards = 1U;
  CHECK(zc_video_tx_send_frame(tx, (uintptr_t)g_tx_sock, &g_addr, g_addr_len,
                               10000U, frame, sizeof(frame), true, now_us(),
                               false) == 0);
  collect(21);

  bool delivered = false;
  int parity_idx = -1;
  for (int i = 0; i < 21; ++i) {
    zc_video_hdr_t h;
    memcpy(&h, g_pkts[i], sizeof(h));
    if (h.flags & ZC_VIDEO_FLAG_PARITY) {
      parity_idx = i;
      continue;
    }
    if (h.frag_idx == 7U) continue; /* drop middle fragment */
    CHECK(zc_video_rx_feed(xrx, g_pkts[i], (size_t)g_pkt_lens[i], NULL, NULL,
                           NULL, NULL) == 0);
    /* Re-feed frag 0 and frag 19 as duplicates to guard xor_acc idempotence. */
    if (h.frag_idx == 0U || h.frag_idx == 19U) {
      CHECK(zc_video_rx_feed(xrx, g_pkts[i], (size_t)g_pkt_lens[i], NULL, NULL,
                             NULL, NULL) == 0);
    }
  }
  CHECK(parity_idx >= 0 && xrx->dup_packets_ignored == 2U);
  size_t out_len = 0;
  uint32_t out_id = 0;
  bool out_kf = false, out_fec = false;
  CHECK(zc_video_rx_feed(xrx, g_pkts[parity_idx], (size_t)g_pkt_lens[parity_idx],
                         &out_len, &out_id, &out_kf, &out_fec) == 1);
  CHECK(out_id == 10000U && out_len == sizeof(frame) && out_kf && out_fec);
  CHECK(memcmp(xrx->frame_buf, frame, sizeof(frame)) == 0);
  delivered = true;
  CHECK(delivered);

  /* Case 2: Missing short non-8-byte-aligned tail (13 bytes) with parity 0. */
  const uint16_t drop_tail[] = {19};
  CHECK(roundtrip(tx, xrx, 10001U, 19U * ZC_FRAG_MTU + 13U, 1, drop_tail, 1));

  /* Case 3: Single-fragment non-8-byte-aligned frame (77 bytes) recovered from parity 0. */
  const uint16_t drop_only[] = {0};
  CHECK(roundtrip(tx, xrx, 10002U, 77U, 1, drop_only, 1));

  /* Case 4: Single erasure with parity 0 lost (falls back to Cauchy parity 1). */
  const uint16_t drop_p0_and_d3[] = {3, 20};
  CHECK(roundtrip(tx, xrx, 10003U, 19U * ZC_FRAG_MTU + 13U, 2, drop_p0_and_d3, 2));

  zc_video_rx_destroy(xrx);
  free(xrx);
  printf("[TEST] Online streaming XOR fast-path recovery... PASSED\n");
}

static size_t total_rx_committed_bytes(const zc_video_rx_t *rx) {
  size_t sum = 0U;
  for (uint32_t i = 0U; i < ZC_RX_SLOTS; ++i) {
    sum += rx->slots[i].buf_committed;
  }
  return sum;
}

static void feed_synth_frame(zc_video_rx_t *rx, uint32_t frame_id,
                             const uint8_t *data, size_t len, bool kf,
                             bool expect_complete) {
  uint16_t total_frags = (uint16_t)((len + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU);
  uint16_t tail_len = (uint16_t)(len - (size_t)(total_frags - 1U) * ZC_FRAG_MTU);
  uint8_t pkt[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU];
  for (uint16_t f = 0U; f < total_frags; ++f) {
    zc_video_hdr_t hdr;
    hdr.magic = ZC_VIDEO_MAGIC;
    hdr.tail_len = tail_len;
    hdr.frame_id = frame_id;
    hdr.frag_idx = f;
    hdr.total_frags = total_frags;
    hdr.payload_len = (f + 1U == total_frags) ? tail_len : (uint16_t)ZC_FRAG_MTU;
    hdr.flags = kf ? ZC_VIDEO_FLAG_KEYFRAME : 0U;
    hdr.parity_count = 0U;
    memcpy(pkt, &hdr, sizeof(hdr));
    memcpy(pkt + sizeof(hdr), data + (size_t)f * ZC_FRAG_MTU, hdr.payload_len);

    size_t out_len = 0U;
    uint32_t out_fid = 0U;
    bool out_kf = false;
    int rc = zc_video_rx_feed(rx, pkt, sizeof(hdr) + hdr.payload_len,
                              &out_len, &out_fid, &out_kf, NULL);
    if (f + 1U < total_frags) {
      CHECK(rc == 0);
    } else if (expect_complete) {
      CHECK(rc == 1);
      CHECK(out_fid == frame_id && out_len == len && out_kf == kf);
      CHECK(memcmp(rx->frame_buf, data, len) == 0);
    }
  }
}

static void test_vm_ring_commit_decommit(void) {
  const size_t max_4k_bytes = 8U * 1024U * 1024U; /* 8 MiB per slot = 256 MiB VA */
  zc_video_rx_t *vrx = (zc_video_rx_t *)calloc(1, sizeof(*vrx));
  uint8_t *kf_buf = (uint8_t *)malloc(4U * 1024U * 1024U);
  uint8_t *pf_buf = (uint8_t *)malloc(64U * 1024U);
  CHECK(vrx && kf_buf && pf_buf);
  CHECK(zc_video_rx_init(vrx, max_4k_bytes) == 0);

  /* At idle: slot 0 has slot_retain_bytes (1 MiB); slots 1..31 have 0 committed! */
  CHECK(vrx->slots[0].buf_committed == vrx->slot_retain_bytes);
  CHECK(vrx->slots[0].buf_committed >= 1024U * 1024U);
  for (uint32_t i = 1U; i < ZC_RX_SLOTS; ++i) {
    CHECK(vrx->slots[i].buf != NULL);
    CHECK(vrx->slots[i].buf_committed == 0U);
  }
  size_t idle_commit = total_rx_committed_bytes(vrx);
  CHECK(idle_commit == vrx->slot_retain_bytes);

  /* Feed 4 MiB 4K keyframes into multiple slots (1-frag partial across slots 1..4) */
  fill_pattern(kf_buf, 4U * 1024U * 1024U, 0x4B46U);
  fill_pattern(pf_buf, 64U * 1024U, 0x5046U);
  uint32_t total_kf_frags = (uint32_t)((4U * 1024U * 1024U + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU);
  uint16_t kf_tail = (uint16_t)(4U * 1024U * 1024U - (size_t)(total_kf_frags - 1U) * ZC_FRAG_MTU);
  for (uint32_t k = 1U; k <= 4U; ++k) {
    uint8_t pkt[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU];
    zc_video_hdr_t hdr;
    hdr.magic = ZC_VIDEO_MAGIC;
    hdr.tail_len = kf_tail;
    hdr.frame_id = k;
    hdr.frag_idx = 0U;
    hdr.total_frags = (uint16_t)total_kf_frags;
    hdr.payload_len = ZC_FRAG_MTU;
    hdr.flags = ZC_VIDEO_FLAG_KEYFRAME;
    hdr.parity_count = 0U;
    memcpy(pkt, &hdr, sizeof(hdr));
    memcpy(pkt + sizeof(hdr), kf_buf, ZC_FRAG_MTU);
    CHECK(zc_video_rx_feed(vrx, pkt, sizeof(hdr) + ZC_FRAG_MTU, NULL, NULL, NULL, NULL) == 0);
  }
  size_t burst_commit = total_rx_committed_bytes(vrx);
  CHECK(burst_commit >= 16U * 1024U * 1024U);

  /* Complete a 4 MiB keyframe on frame 10 -> drops older incomplete 1..4 and decommits excess! */
  feed_synth_frame(vrx, 10U, kf_buf, 4U * 1024U * 1024U, true, true);
  CHECK(vrx->vm_decommits > 0ULL);
  CHECK(vrx->vm_decommit_bytes > 0ULL);

  /* Deliver 36 small 64 KiB P-frames: frame 10's slot must shrink back to slot_retain_bytes */
  for (uint32_t f = 11U; f <= 46U; ++f) {
    feed_synth_frame(vrx, f, pf_buf, 64U * 1024U, false, true);
  }
  size_t post_p_commit = total_rx_committed_bytes(vrx);
  CHECK(post_p_commit < burst_commit);
  for (uint32_t i = 0U; i < ZC_RX_SLOTS; ++i) {
    CHECK(vrx->slots[i].buf_committed <= vrx->slot_retain_bytes);
  }

  /* Re-commit a subsequent 4 MiB keyframe after decommit to confirm zero-copy regrowth */
  feed_synth_frame(vrx, 47U, kf_buf, 4U * 1024U * 1024U, true, true);
  feed_synth_frame(vrx, 48U, pf_buf, 64U * 1024U, false, true);
  for (uint32_t i = 0U; i < ZC_RX_SLOTS; ++i) {
    if (vrx->slots[i].buf != vrx->frame_buf) {
      CHECK(vrx->slots[i].buf_committed <= vrx->slot_retain_bytes);
    }
  }

  printf("[TEST] Problem #1 VM ring commit/decommit (idle=%zu KB -> burst=%zu KB -> post-P=%zu KB, decommits=%llu)... PASSED\n",
         idle_commit / 1024U, burst_commit / 1024U, post_p_commit / 1024U,
         (unsigned long long)vrx->vm_decommits);

  zc_video_rx_destroy(vrx);
  free(pf_buf);
  free(kf_buf);
  free(vrx);
}

int main(void) {
#ifdef _WIN32
  WSADATA wsa;
  CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif

  g_rx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  g_tx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  CHECK(g_rx_sock != ZC_INVALID_SOCK && g_tx_sock != ZC_INVALID_SOCK);
  int rcvbuf = 1024 * 1024;
  setsockopt(g_rx_sock, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));

  memset(&g_addr, 0, sizeof(g_addr));
  g_addr.sin_family = AF_INET;
  g_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(bind(g_rx_sock, (struct sockaddr *)&g_addr, sizeof(g_addr)) == 0);
  g_addr_len = sizeof(g_addr);
  CHECK(getsockname(g_rx_sock, (struct sockaddr *)&g_addr, &g_addr_len) == 0);
#ifdef _WIN32
  u_long nonblock = 1;
  ioctlsocket(g_rx_sock, FIONBIO, &nonblock);
#else
  int flags = fcntl(g_rx_sock, F_GETFL, 0);
  CHECK(flags >= 0 && fcntl(g_rx_sock, F_SETFL, flags | O_NONBLOCK) == 0);
#endif

  zc_video_tx_t *tx = (zc_video_tx_t *)calloc(1, sizeof(*tx));
  zc_video_rx_t *rx = (zc_video_rx_t *)calloc(1, sizeof(*rx));
  CHECK(tx && rx);
  CHECK(zc_video_tx_init(tx, 64, 100000000U, 1000000U, 400000000U, 0, NULL,
                         now_us()) == 0);
  CHECK(zc_video_rx_init(rx, 64U * ZC_FRAG_MTU) == 0);

  test_fec_recovery(tx, rx);
  test_header_validation(rx);
  test_slice_does_not_clobber_frame(tx, rx);
  test_e2e_tx_seal_encryption(tx, rx);
  test_pace_wait_callback();
  test_tail_loss_probe();
  test_early_nack_gap(tx);
  test_online_xor_fast_path(tx);
  test_vm_ring_commit_decommit();
  CHECK(tx->send_errors == 0);

  zc_video_rx_destroy(rx);
  zc_video_tx_destroy(tx);
  free(rx);
  free(tx);
  zc_close_sock(g_rx_sock);
  zc_close_sock(g_tx_sock);
#ifdef _WIN32
  WSACleanup();
#endif
  printf("=== ALL VIDEO BRIDGE TESTS PASSED ===\n");
  return 0;
}
