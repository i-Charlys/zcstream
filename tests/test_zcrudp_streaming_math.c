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
#include <unistd.h>
typedef int zc_sock_t;
typedef socklen_t zc_socklen_t;
#define ZC_INVALID_SOCK (-1)
#define zc_close_sock(s) close(s)
#define zc_yield() sched_yield()
#endif

#include "zcrudp_video_bridge.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static zc_sock_t bind_loopback_nb(struct sockaddr_in *out_addr) {
  zc_sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert(s != ZC_INVALID_SOCK);
  memset(out_addr, 0, sizeof(*out_addr));
  out_addr->sin_family = AF_INET;
  out_addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  out_addr->sin_port = 0;
  assert(bind(s, (const struct sockaddr *)out_addr, sizeof(*out_addr)) == 0);
  zc_socklen_t alen = (zc_socklen_t)sizeof(*out_addr);
  assert(getsockname(s, (struct sockaddr *)out_addr, &alen) == 0);
#ifdef _WIN32
  u_long nb = 1;
  assert(ioctlsocket(s, FIONBIO, &nb) == 0);
#else
  int fl = fcntl(s, F_GETFL, 0);
  assert(fl >= 0 && fcntl(s, F_SETFL, fl | O_NONBLOCK) == 0);
#endif
  return s;
}

static void test_p3_dual_socket_multipath_cauchy(void) {
#ifdef _WIN32
  WSADATA wsa;
  assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
  struct sockaddr_in rx_a1, rx_a2;
  zc_sock_t rx_s1 = bind_loopback_nb(&rx_a1);
  zc_sock_t rx_s2 = bind_loopback_nb(&rx_a2);
  zc_sock_t tx_s1 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  zc_sock_t tx_s2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert(tx_s1 != ZC_INVALID_SOCK && tx_s2 != ZC_INVALID_SOCK);

  zc_video_tx_t *tx = (zc_video_tx_t *)calloc(1, sizeof(*tx));
  zc_video_rx_t *rx = (zc_video_rx_t *)calloc(1, sizeof(*rx));
  assert(tx != NULL && rx != NULL);

  uint64_t t0 = 1000000ULL;
  assert(zc_video_tx_init(tx, 64U, 32000000U, 2000000U, 80000000U, 1U, NULL,
                          t0) == 0);
  assert(zc_video_rx_init(rx, 256U * 1024U) == 0);
  assert(zc_video_tx_enable_multipath(tx, (uintptr_t)tx_s2, &rx_a2,
                                      (int)sizeof(rx_a2), 4000000U,
                                      3000000U) == 0);
  /* Feed asymmetric RTT + Path 0 higher loss -> optimizer splits across both paths */
  for (uint32_t i = 0U; i < 8U; ++i) {
    zc_video_tx_mp_feedback(tx, 0U, 4U, (i % 3U == 0U), 100U + i);
    zc_video_tx_mp_feedback(tx, 1U, 8U, (i == 7U), 100U + i);
  }

  const size_t frame_len = 16U * ZC_FRAG_MTU;
  uint8_t *src_frame = (uint8_t *)malloc(frame_len);
  assert(src_frame != NULL);
  for (size_t i = 0U; i < frame_len; ++i) {
    src_frame[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
  }

  assert(zc_video_tx_send_frame(tx, (uintptr_t)tx_s1, &rx_a1,
                                (int)sizeof(rx_a1), 77U, src_frame, frame_len,
                                true, t0 + 10000ULL, false) == 0);
  assert(tx->mp_plans_computed >= 1ULL);
  assert(tx->mp_pkts_path1 > 0ULL && tx->mp_pkts_path2 > 0ULL);

  uint8_t pkt[2048];
  uint64_t rx1_cnt = 0, rx2_cnt = 0;
  bool dropped_one_p1 = false;
  bool delivered = false;

  for (int spin = 0; spin < 2000 && !delivered; ++spin) {
    int n1 = (int)recvfrom(rx_s1, (char *)pkt, (int)sizeof(pkt), 0, NULL, NULL);
    if (n1 > 0) {
      rx1_cnt++;
      if (!dropped_one_p1) {
        /* Deliberately drop 1 datagram on Path 0 to exercise cross-path FEC recovery */
        dropped_one_p1 = true;
      } else {
        size_t olen = 0;
        uint32_t ofid = 0;
        bool okf = false, ofec = false;
        int rc = zc_video_rx_feed(rx, pkt, (size_t)n1, &olen, &ofid, &okf, &ofec);
        if (rc == 1) {
          assert(ofid == 77U && olen == frame_len && ofec == true);
          assert(memcmp(rx->frame_buf, src_frame, frame_len) == 0);
          delivered = true;
        }
      }
    }
    int n2 = (int)recvfrom(rx_s2, (char *)pkt, (int)sizeof(pkt), 0, NULL, NULL);
    if (n2 > 0) {
      rx2_cnt++;
      size_t olen = 0;
      uint32_t ofid = 0;
      bool okf = false, ofec = false;
      int rc = zc_video_rx_feed(rx, pkt, (size_t)n2, &olen, &ofid, &okf, &ofec);
      if (rc == 1) {
        assert(ofid == 77U && olen == frame_len && ofec == true);
        assert(memcmp(rx->frame_buf, src_frame, frame_len) == 0);
        delivered = true;
      }
    }
    if (n1 <= 0 && n2 <= 0) {
      zc_yield();
    }
  }
  assert(rx1_cnt > 0 && rx2_cnt > 0);
  assert(delivered);

  free(src_frame);
  zc_video_rx_destroy(rx);
  zc_video_tx_destroy(tx);
  free(rx);
  free(tx);
  zc_close_sock(tx_s1);
  zc_close_sock(tx_s2);
  zc_close_sock(rx_s1);
  zc_close_sock(rx_s2);
#ifdef _WIN32
  WSACleanup();
#endif
}

int main(void) {
  zc_video_tx_t *tx = (zc_video_tx_t *)calloc(1, sizeof(*tx));
  assert(tx != NULL);
  uint64_t t0 = 1000000ULL;
  assert(zc_video_tx_init(tx, 64U, 20000000U, 2000000U, 80000000U, 2U, NULL,
                          t0) == 0);
  assert(tx->mixed_sched_ready);
  assert(zc_video_tx_mixed_sched_wc_delay_us(tx) < 1000ULL);

  /* P1: Linear +200 ppm OWD drift with zero standing queue */
  uint32_t base0 = 4000U;
  for (uint32_t i = 0U; i < 32U; ++i) {
    uint64_t now_us = t0 + (uint64_t)i * 100000ULL;
    uint32_t owd_us = base0 + (uint32_t)(((uint64_t)i * 100000ULL * 200ULL) / 1000000ULL);
    zc_video_tx_on_ack_at(tx, now_us, owd_us, 12000U, 0U);
    assert(tx->pacer_hull.hull.last_qdelay_us <= 200U);
  }

  /* P1 + P2: Sustained standing queue (+10000 us) + NACK burst estimation */
  uint32_t rate_before = tx->pacer_hull.base.rate_bytes_per_sec;
  uint64_t t_q = t0 + 32ULL * 100000ULL;
  for (uint32_t i = 0U; i < 16U; ++i) {
    uint64_t now_us = t_q + (uint64_t)i * 20000ULL;
    uint32_t drift = (uint32_t)(((now_us - t0) * 200ULL) / 1000000ULL);
    zc_video_tx_on_ack_at(tx, now_us, base0 + drift + 10000U, 6000U, 0U);
    assert(tx->pacer_hull.hull.last_qdelay_us >= 7000U);
  }
  assert(tx->pacer_hull.base.rate_bytes_per_sec < rate_before);

  zc_video_tx_on_nack(tx, 4U);
  assert(tx->ge_est.c_gb > 0ULL && tx->ge_est.c_bb > 0ULL);

  rudp_fec_alloc_plan_s plan;
  assert(zc_video_tx_recommend_fec(tx, 42U, 16U, 20000ULL, (1U << 30) / 100U,
                                   4U, &plan) == 0);
  assert(plan.frame_id == 42U && plan.r_parity > 0U && tx->ge_fec_allocs == 1ULL);
  assert((uint64_t)plan.media_budget_bps * (uint64_t)(plan.k_src + plan.r_parity) <=
         (uint64_t)plan.k_src * (uint64_t)tx->pacer_hull.base.rate_bytes_per_sec);

  rudp_fec_alloc_plan_s cl_plan;
  assert(zc_video_tx_recommend_fec_closed_loop(tx, 43U, 16U, 20000ULL,
                                               (1U << 30) / 100U, 4U,
                                               &cl_plan) == 0);
  assert(cl_plan.frame_id == 43U && cl_plan.k_src >= 1U && cl_plan.k_src <= 16U);

  /* P4: Critical HID packet remains dispatchable ahead of large video frame */
  assert(rudp_mixed_sched_submit_video_frame(&tx->mixed_sched, 1U, 16U, 1216U,
                                             2U, t_q + 500000ULL, t_q) == 0);
  assert(rudp_mixed_sched_enqueue_crit(&tx->mixed_sched, 128U) == 0);
  uint8_t cls = 99U;
  uint16_t bytes = 0U;
  assert(rudp_mixed_sched_dispatch_next(&tx->mixed_sched, t_q, &cls, &bytes) == 0);
  assert(cls == RUDP_PRIO_CRITICAL && bytes == 128U);

  zc_video_tx_destroy(tx);
  free(tx);
  test_p3_dual_socket_multipath_cauchy();
  printf("PASS: zcstream P1/P2/P3/P4 streaming integration\n");
  return 0;
}
