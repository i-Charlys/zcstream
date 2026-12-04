/*
 * test_zcmath_integration.c - Verification & benchmark suite for zcmath engines
 *   1. Problem #2 (zcvid_packed_compact.h): Pause-free local-compaction TX
 *      retransmission arena (1000 variable-size frames, byte-exact resends,
 *      strict C11 aliasing & pause bound <= 32 KiB, 4x RAM reduction at 64 frames).
 *   2. Tool 5 (Brualdi-Lyapunov) + Tool 8 (U_G + R_2): Joint link-budget &
 *      graduated adaptive FEC controller across a 4-phase 40-second trace.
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
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
typedef int zc_sock_t;
typedef socklen_t zc_socklen_t;
#define ZC_INVALID_SOCK (-1)
#define zc_close_sock(s) close(s)
#define zc_yield() sched_yield()
#endif

#include "zc_math_link_ctrl.h"
#include "zcrudp_video_bridge.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      exit(1);                                                               \
    }                                                                        \
  } while (0)

static void fill_det_bytes(uint8_t *dst, size_t len, uint32_t frame_id) {
  uint32_t s = 0x9E3779B9U ^ (frame_id * 2654435761U);
  for (size_t i = 0; i < len; ++i) {
    s = s * 1664525U + 1013904223U;
    dst[i] = (uint8_t)(s >> 24);
  }
}

static void drain_udp(zc_sock_t rx_sock) {
  uint8_t tmp[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU];
  while (recv(rx_sock, (char *)tmp, (int)sizeof(tmp), 0) > 0) {
  }
}

static void test_compacting_history_arena(void) {
#ifdef _WIN32
  WSADATA wsa;
  CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
  zc_sock_t rx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  zc_sock_t tx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  CHECK(rx_sock != ZC_INVALID_SOCK && tx_sock != ZC_INVALID_SOCK);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(0);
  CHECK(bind(rx_sock, (const struct sockaddr *)&addr, sizeof(addr)) == 0);
  zc_socklen_t alen = (zc_socklen_t)sizeof(addr);
  CHECK(getsockname(rx_sock, (struct sockaddr *)&addr, &alen) == 0);

  int buf_sz = 4 * 1024 * 1024;
  setsockopt(rx_sock, SOL_SOCKET, SO_RCVBUF, (const char *)&buf_sz, sizeof(buf_sz));
  setsockopt(tx_sock, SOL_SOCKET, SO_SNDBUF, (const char *)&buf_sz, sizeof(buf_sz));
#ifdef _WIN32
  u_long nb = 1;
  ioctlsocket(rx_sock, FIONBIO, &nb);
#else
  int flags = fcntl(rx_sock, F_GETFL, 0);
  fcntl(rx_sock, F_SETFL, flags | O_NONBLOCK);
#endif

  zc_video_tx_t *tx = (zc_video_tx_t *)calloc(1, sizeof(*tx));
  zc_video_rx_t *rx = (zc_video_rx_t *)calloc(1, sizeof(*rx));
  uint8_t *scratch = (uint8_t *)malloc(512U * 1024U);
  uint8_t *expected = (uint8_t *)malloc(512U * 1024U);
  CHECK(tx && rx && scratch && expected);

  CHECK(zc_video_tx_init(tx, 512U, 2000000000U, 500000000U, 2000000000U, 0U,
                         NULL, 1000ULL) == 0);
  CHECK(zc_video_tx_enable_history(tx, 64U) == 0);
  CHECK(zc_video_rx_init(rx, 512U * 1024U) == 0);

  uint32_t live_b = 0U, cap_b = 0U;
  uint64_t max_pause = 0ULL, coalesced = 0ULL;
  zc_video_tx_history_stats(tx, &live_b, &cap_b, &max_pause, &coalesced);
  CHECK(cap_b == 8U * 1024U * 1024U); /* 8 MiB vs 32 MiB legacy = 4x RAM reduction */

  uint64_t now = 10000ULL;
  uint32_t verified_resends = 0U;
  for (uint32_t f = 0U; f < 1000U; ++f) {
    bool kf = (f % 50U) == 0U;
    size_t flen = kf ? 380000U : (14000U + ((f * 7919U) % 34000U));
    fill_det_bytes(scratch, flen, f);

    CHECK(zc_video_tx_send_frame(tx, (uintptr_t)tx_sock, &addr, (int)alen,
                                 f, scratch, flen, kf, now, false) == 0);
    drain_udp(rx_sock);
    CHECK(zc_pack_verify_invariants(&tx->history_arena));

    /* Every 25 frames, resend a frame still inside the 64-frame history and
     * reassemble it via zc_video_rx_feed to verify byte-exact fidelity. */
    if (f >= 20U && (f % 25U) == 0U) {
      uint32_t target_id = f - 10U;
      bool target_kf = (target_id % 50U) == 0U;
      size_t target_len = target_kf
                              ? 380000U
                              : (14000U + ((target_id * 7919U) % 34000U));
      fill_det_bytes(expected, target_len, target_id);
      rx->last_completed_frame_id = UINT32_MAX;
      rx->recent_count = 0U;
      int resent = zc_video_tx_resend(tx, (uintptr_t)tx_sock, &addr, (int)alen,
                                      target_id, NULL, 0U, now, false);
      CHECK(resent > 0);

      bool got_frame = false;
      size_t out_len = 0U;
      uint32_t out_fid = 0U;
      uint8_t pkt[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU];
      for (int spin = 0; spin < 2000 && !got_frame; ++spin) {
        int n = (int)recv(rx_sock, (char *)pkt, (int)sizeof(pkt), 0);
        if (n > 0) {
          int rc = zc_video_rx_feed(rx, pkt, (size_t)n, &out_len, &out_fid, NULL, NULL);
          if (rc == 1 && out_fid == target_id) got_frame = true;
        } else {
          zc_yield();
        }
      }
      CHECK(got_frame);
      CHECK(out_len == target_len);
      CHECK(memcmp(rx->frame_buf, expected, target_len) == 0);
      verified_resends++;
    }
    now += 16667ULL;
  }

  zc_video_tx_history_stats(tx, &live_b, &cap_b, &max_pause, &coalesced);
  CHECK(max_pause <= 32U * 1024U);
  CHECK(coalesced > 0ULL);
  CHECK(verified_resends >= 39U);

  /* Opportunistic Tail-Loss Probe (TLP) counter & wire behavior check */
  CHECK(tx->tail_probes_sent == 0ULL);
  drain_udp(rx_sock);
  int tlp_rc = zc_video_tx_send_tail_probe(tx, (uintptr_t)tx_sock, &addr,
                                           (int)alen, 999U, now, false);
  CHECK(tlp_rc == 1);
  CHECK(tx->tail_probes_sent == 1ULL);

  uint8_t tlp_pkt[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU];
  int tlp_n = -1;
  for (int spin = 0; spin < 1000; ++spin) {
    tlp_n = (int)recv(rx_sock, (char *)tlp_pkt, (int)sizeof(tlp_pkt), 0);
    if (tlp_n > 0) break;
    zc_yield();
  }
  CHECK(tlp_n >= (int)sizeof(zc_video_hdr_t));
  zc_video_hdr_t tlp_hdr;
  memcpy(&tlp_hdr, tlp_pkt, sizeof(tlp_hdr));
  CHECK(tlp_hdr.magic == ZC_VIDEO_MAGIC);
  CHECK(tlp_hdr.frame_id == 999U);
  CHECK(tlp_hdr.total_frags > 0U);
  CHECK(tlp_hdr.frag_idx == (uint16_t)(tlp_hdr.total_frags - 1U));
  CHECK(tlp_hdr.payload_len == tlp_hdr.tail_len);
  CHECK((tlp_hdr.flags & ZC_VIDEO_FLAG_PARITY) == 0U);

  /* Absent/evicted frame must return 0 and leave counter unchanged */
  CHECK(zc_video_tx_send_tail_probe(tx, (uintptr_t)tx_sock, &addr, (int)alen,
                                    0U, now, false) == 0);
  CHECK(tx->tail_probes_sent == 1ULL);

  printf("[BENCH #2 Arena] 1000 mixed frames | arena=%u KB (legacy 32768 KB, 4.0x RAM savings) | "
         "max_pause=%llu B (<=32768) | holes_coalesced=%llu | resends_verified=%u (byte-exact) | "
         "tlp_sent=%llu\n",
         (unsigned)(cap_b / 1024U), (unsigned long long)max_pause,
         (unsigned long long)coalesced, (unsigned)verified_resends,
         (unsigned long long)tx->tail_probes_sent);

  zc_video_rx_destroy(rx);
  zc_video_tx_destroy(tx);
  free(expected);
  free(scratch);
  free(rx);
  free(tx);
  zc_close_sock(tx_sock);
  zc_close_sock(rx_sock);
#ifdef _WIN32
  WSACleanup();
#endif
}

static void test_brualdi_link_controller(void) {
  zc_math_link_ctrl_t ctrl;
  const uint32_t link_bps = 40000000U; /* 40 Mbps */
  const uint8_t fec_max = 4U;
  zc_math_link_ctrl_init(&ctrl, link_bps, fec_max, true, 0ULL);

  uint8_t fec_phase[4] = {0};
  uint64_t parity_shards_zm = 0ULL;
  uint64_t parity_shards_legacy = 0ULL;
  uint64_t last_loss_legacy_us = 0ULL;
  bool legacy_fec_on = false;

  /* Simulate 40 seconds at 10 Hz steps (400 ticks, ~250 video packets/tick):
   *   0..9s   : Clean link (0% loss, 2 ms RTT)
   *   10..19s : Mild loss (~0.8% loss, 4 ms RTT) -> zcmath selects FEC=1 (vs legacy 4!)
   *   20..29s : Burst loss (~6.0% loss, 18 ms RTT spike) -> escalates to FEC>=3
   *   30..39s : Clean recovery (0% loss, 2 ms RTT) -> drops cleanly back to FEC=0
   */
  uint64_t total_pkts = 0ULL;
  for (uint32_t t = 0U; t < 400U; ++t) {
    uint64_t now_us = (uint64_t)t * 100000ULL;
    uint32_t phase = t / 100U;
    total_pkts += 250ULL;

    double rtt_ms = 2.0 + 0.1 * sin((double)t * 0.7);
    uint32_t lost = 0U;
    if (phase == 1U) {
      lost = 2U; /* 2 / 250 = 0.8% mild loss */
      rtt_ms = 4.0 + 0.15 * cos((double)t);
    } else if (phase == 2U) {
      lost = 16U; /* 16 / 266 ~ 6.0% heavy burst loss */
      rtt_ms = 18.0 + 1.5 * sin((double)t * 0.4);
    }

    zc_math_link_ctrl_on_rtt(&ctrl, rtt_ms);
    if (lost > 0U) {
      zc_math_link_ctrl_on_nack(&ctrl, lost, now_us);
      last_loss_legacy_us = now_us;
      legacy_fec_on = true;
    } else if (legacy_fec_on && now_us - last_loss_legacy_us > 2000000ULL) {
      legacy_fec_on = false;
    }

    uint8_t fec_out = 0U;
    uint32_t bps_out = zc_math_link_ctrl_step(&ctrl, now_us, total_pkts,
                                              500000ULL, 460000ULL, &fec_out);
    CHECK(bps_out >= link_bps / 4U && bps_out <= link_bps);
    if (t % 100U >= 30U) {
      fec_phase[phase] = fec_out;
    }
    if (t == 50U) {
      /* Clean link: zero tail probing */
      CHECK(!zc_math_link_ctrl_should_tail_probe(&ctrl, now_us));
    } else if (t == 150U) {
      /* Mild 0.8% loss + low RTT gradient: tail probing active */
      CHECK(ctrl.rtt_grad_ms < 8.0);
      CHECK(zc_math_link_ctrl_should_tail_probe(&ctrl, now_us));
    } else if (t == 280U) {
      /* Heavy RTT congestion spike (>= 12 ms): suppress tail probing */
      CHECK(ctrl.rtt_grad_ms >= 12.0);
      CHECK(!zc_math_link_ctrl_should_tail_probe(&ctrl, now_us));
    }
    parity_shards_zm += (uint64_t)fec_out;
    parity_shards_legacy += legacy_fec_on ? (uint64_t)fec_max : 0ULL;
  }

  /* Post-recovery clean link (> 4s after last loss) and guard edge cases */
  CHECK(!zc_math_link_ctrl_should_tail_probe(&ctrl, 40000000ULL));
  CHECK(!zc_math_link_ctrl_should_tail_probe(NULL, 40000000ULL));
  {
    zc_math_link_ctrl_t no_fec;
    zc_math_link_ctrl_init(&no_fec, link_bps, 0U, true, 0ULL);
    zc_math_link_ctrl_on_nack(&no_fec, 2U, 100000ULL);
    CHECK(!zc_math_link_ctrl_should_tail_probe(&no_fec, 200000ULL));
    zc_math_link_ctrl_t disabled;
    zc_math_link_ctrl_init(&disabled, link_bps, 4U, false, 0ULL);
    zc_math_link_ctrl_on_nack(&disabled, 2U, 100000ULL);
    CHECK(!zc_math_link_ctrl_should_tail_probe(&disabled, 200000ULL));
  }

  CHECK(ctrl.lyap_violations == 0ULL);
  CHECK(ctrl.ug_cert_total > 0ULL);
  CHECK(ctrl.ug_cert_hits > 0ULL);
  CHECK(fec_phase[0] == 0U);
  CHECK(fec_phase[1] == 1U);
  CHECK(fec_phase[2] >= 3U);
  CHECK(fec_phase[3] == 0U);
  CHECK(parity_shards_zm < parity_shards_legacy);

  double parity_saving_pct =
      100.0 * (double)(parity_shards_legacy - parity_shards_zm) /
      (double)parity_shards_legacy;
  printf("[BENCH Tool5/8 Link] 400 ticks (4 phases) | FEC=[%u,%u,%u,%u] | "
         "lyap_viol=%llu | ug_cert=%llu | ug_hold=%llu | parity_saved=%.1f%% vs binary legacy\n",
         (unsigned)fec_phase[0], (unsigned)fec_phase[1],
         (unsigned)fec_phase[2], (unsigned)fec_phase[3],
         (unsigned long long)ctrl.lyap_violations,
         (unsigned long long)ctrl.ug_cert_total,
         (unsigned long long)ctrl.ug_cert_hits,
         parity_saving_pct);
}

int main(void) {
  test_compacting_history_arena();
  test_brualdi_link_controller();
  printf("ALL test_zcmath_integration CHECKS PASSED\n");
  return 0;
}
