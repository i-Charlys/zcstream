#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
typedef SOCKET zc_sock_t;
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#endif
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <unistd.h>
#include <time.h>
#include <sched.h>
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
typedef int zc_sock_t;
#endif

#include "zcrudp_video_bridge.h"
#include "zcvid_zcrudp_bridge.h"
#include "zcvid_vm_graph.h"
#include "zc_pkt_zcv_validator.h"
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
/* Winsock Registered I/O (RIO) ABI definitions (host OS layer) */
typedef struct RIO_BUFFERID_t *ZC_RIO_BUFFERID;
typedef struct RIO_CQ_t *ZC_RIO_CQ;
typedef struct RIO_RQ_t *ZC_RIO_RQ;

#ifndef WSA_FLAG_REGISTERED_IO
#define WSA_FLAG_REGISTERED_IO 0x100
#endif
#ifndef SIO_GET_MULTIPLE_EXTENSION_FUNCTION_POINTER
#define SIO_GET_MULTIPLE_EXTENSION_FUNCTION_POINTER _WSAIORW(IOC_WS2, 36)
#endif
#define ZC_RIO_MSG_DEFER       0x00000002
#define ZC_RIO_MSG_COMMIT_ONLY 0x00000008
#define ZC_RIO_INVALID_BUFID   ((ZC_RIO_BUFFERID)(ULONG_PTR)-1)

typedef struct {
  ZC_RIO_BUFFERID BufferId;
  ULONG Offset;
  ULONG Length;
} ZC_RIO_BUF;

typedef struct {
  LONG Status;
  ULONG BytesTransferred;
  ULONGLONG SocketContext;
  ULONGLONG RequestContext;
} ZC_RIORESULT;

typedef enum {
  ZC_RIO_EVENT_COMPLETION = 1,
  ZC_RIO_IOCP_COMPLETION = 2
} ZC_RIO_NOTIFICATION_COMPLETION_TYPE;

typedef struct {
  ZC_RIO_NOTIFICATION_COMPLETION_TYPE Type;
  union {
    struct { HANDLE EventHandle; BOOL NotifyReset; } Event;
    struct { HANDLE IocpHandle; PVOID CompletionKey; PVOID Overlapped; } Iocp;
  };
} ZC_RIO_NOTIFICATION_COMPLETION;

typedef struct {
  DWORD cbSize;
  BOOL (PASCAL *RIOReceive)(ZC_RIO_RQ, ZC_RIO_BUF *, ULONG, DWORD, PVOID);
  BOOL (PASCAL *RIOReceiveEx)(ZC_RIO_RQ, ZC_RIO_BUF *, ULONG, ZC_RIO_BUF *, ZC_RIO_BUF *, ZC_RIO_BUF *, ZC_RIO_BUF *, DWORD, PVOID);
  BOOL (PASCAL *RIOSend)(ZC_RIO_RQ, ZC_RIO_BUF *, ULONG, DWORD, PVOID);
  BOOL (PASCAL *RIOSendEx)(ZC_RIO_RQ, ZC_RIO_BUF *, ULONG, ZC_RIO_BUF *, ZC_RIO_BUF *, ZC_RIO_BUF *, ZC_RIO_BUF *, DWORD, PVOID);
  void (PASCAL *RIOCloseCompletionQueue)(ZC_RIO_CQ);
  ZC_RIO_CQ (PASCAL *RIOCreateCompletionQueue)(DWORD, ZC_RIO_NOTIFICATION_COMPLETION *);
  ZC_RIO_RQ (PASCAL *RIOCreateRequestQueue)(SOCKET, ULONG, ULONG, ULONG, ULONG, ZC_RIO_CQ, ZC_RIO_CQ, PVOID);
  ULONG (PASCAL *RIODequeueCompletion)(ZC_RIO_CQ, ZC_RIORESULT *, ULONG);
  void (PASCAL *RIODeregisterBuffer)(ZC_RIO_BUFFERID);
  INT (PASCAL *RIONotify)(ZC_RIO_CQ);
  ZC_RIO_BUFFERID (PASCAL *RIORegisterBuffer)(PCHAR, DWORD);
  BOOL (PASCAL *RIOResizeCompletionQueue)(ZC_RIO_CQ, DWORD);
  BOOL (PASCAL *RIOResizeRequestQueue)(ZC_RIO_RQ, DWORD, DWORD);
} ZC_RIO_FN;

typedef struct {
  ZC_RIO_FN fn;
  SOCKET sock;
  ZC_RIO_BUFFERID buf_id;
  ZC_RIO_CQ cq;
  ZC_RIO_RQ rq;
  uint32_t ring_cursor;
  uint32_t ring_cap;
  uint32_t inflight;
  bool deferred; /* Sends queued with RIO_MSG_DEFER awaiting a commit */
} zc_rio_state_t;

/* One RIO ring slot: header + payload rounded up to a cache line. */
#define ZC_RIO_SLOT_BYTES \
  ((uint32_t)((sizeof(zc_video_hdr_t) + ZC_FRAG_MTU + 63U) & ~(size_t)63U))
#define ZC_RIO_MAX_OUTSTANDING 8192U
#endif /* _WIN32 */

_Static_assert(sizeof(zc_video_hdr_t) == 16, "zc_video_hdr_t is a 16-byte wire header");

static uint32_t xorshift32(uint32_t *state) {
  uint32_t x = *state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x ? x : 0x12345678U;
  return x;
}

/* GF(2^8) with polynomial 0x11D (0x1D), matching zcrudp/src/nextgen.c */
static uint8_t gf256_mul_1d(uint8_t a, uint8_t b) {
  uint8_t p = 0U;
  for (unsigned i = 0U; i < 8U; ++i) {
    p ^= (b & 1U) ? a : 0U;
    uint8_t hi = (uint8_t)(a & 0x80U);
    a = (uint8_t)((uint8_t)(a << 1U) ^ (hi ? 0x1DU : 0U));
    b >>= 1U;
  }
  return p;
}

static uint8_t gf256_inv_1d(uint8_t a) {
  uint8_t r = 1U;
  uint8_t p = a;
  for (unsigned bit = 1U; bit < 8U; ++bit) {
    p = gf256_mul_1d(p, p);
    r = gf256_mul_1d(r, p);
  }
  return (a <= 1U) ? a : r;
}

/*
 * Extended Cauchy matrix: row 0 is all ones (plain XOR), row p >= 1 is
 * 1 / (x_p ^ y_i) with x_p = p + 1 in [2, 4] and y_i in [16, 254]. The two
 * sets are disjoint and the y_i are distinct for data indices less than
 * ZC_FEC_COLUMN_PERIOD apart, so any square submatrix over such columns is
 * invertible.
 */
static uint8_t cauchy_coeff(uint8_t parity_idx, uint16_t data_idx) {
  if (parity_idx == 0U) return 1U;
  uint8_t x = (uint8_t)(parity_idx + 1U);
  uint8_t y = (uint8_t)((data_idx % ZC_FEC_COLUMN_PERIOD) + 16U);
  return gf256_inv_1d((uint8_t)(x ^ y));
}

/* Length every data fragment must have, given the frame geometry. */
static uint16_t expected_frag_len(uint16_t frag_idx, uint16_t total_frags,
                                  uint16_t tail_len) {
  return (frag_idx + 1U == total_frags) ? tail_len : (uint16_t)ZC_FRAG_MTU;
}

int zc_video_tx_init(zc_video_tx_t *tx, size_t pool_pages,
                     uint32_t initial_bps, uint32_t min_bps,
                     uint32_t max_bps, uint8_t fec_shards,
                     const zc_net_impair_t *impair, uint64_t now_us) {
  if (!tx || pool_pages == 0 || pool_pages > RUDP_PAGE_POOL_PAGES) {
    return -1;
  }
  memset(tx, 0, sizeof(*tx));
  tx->pool_pages = pool_pages;
  tx->fec_shards = (fec_shards > ZC_MAX_PARITY_SHARDS) ? ZC_MAX_PARITY_SHARDS : fec_shards;
  tx->impair_rng = 0xCAFEBABEU;
  if (impair) {
    tx->impair = *impair;
  }
  size_t pool_bytes = pool_pages * RUDP_PAGE_SIZE;
  tx->pool_backing = (uint8_t *)zc_vm_os_reserve(pool_bytes);
  if (!tx->pool_backing) {
    return -1;
  }
  if (!zc_vm_os_commit(tx->pool_backing, pool_bytes, false)) {
    zc_vm_os_release(tx->pool_backing, pool_bytes);
    tx->pool_backing = NULL;
    return -1;
  }
#ifdef _WIN32
  /* Best effort: locking fails without a raised working-set quota. */
  (void)VirtualLock(tx->pool_backing, pool_bytes);
#else
  (void)mlock(tx->pool_backing, pool_bytes);
#endif

  if (rudp_page_pool_init(&tx->page_pool, tx->pool_backing, pool_pages) != 0 ||
      rudp_pacer_hull_init(&tx->pacer_hull, initial_bps / 8U, min_bps / 8U,
                           max_bps / 8U, 2000U, 30000000ULL,
                           now_us) != 0) {
#ifdef _WIN32
    (void)VirtualUnlock(tx->pool_backing, pool_bytes);
#else
    (void)munlock(tx->pool_backing, pool_bytes);
#endif
    zc_vm_os_release(tx->pool_backing, pool_bytes);
    tx->pool_backing = NULL;
    return -1;
  }
  (void)rudp_ge_init(&tx->ge_est, 0U);
  uint32_t link_Bps = max_bps / 8U;
  uint32_t video_Bps = initial_bps / 8U;
  if (video_Bps > link_Bps) video_Bps = link_Bps;
  uint32_t crit_Bps = (link_Bps > 500000U) ? 500000U : (link_Bps / 4U);
  rudp_sched_config_s scfg = {
      .link_rate_bps = link_Bps,
      .video_rate_bps = video_Bps,
      .wakeup_theta_us = 200U,
      .crit_burst_bytes = 256U,
      .crit_rate_bps = crit_Bps,
      .max_low_pkt_bytes = 1404U,
      .crit_reserve_bytes = 2808U,
      .max_tokens_bytes = 16384U,
  };
  tx->mixed_sched_ready = (rudp_mixed_sched_init(&tx->mixed_sched, &scfg, now_us) == 0);
  return 0;
}

void zc_video_tx_set_tx_seal(zc_video_tx_t *tx, zc_video_tx_seal_fn fn,
                             void *user_ctx) {
  if (!tx) return;
  tx->tx_seal_fn = fn;
  tx->tx_seal_ctx = user_ctx;
}

void zc_video_tx_set_pace_wait_cb(zc_video_tx_t *tx, zc_video_pace_wait_fn fn,
                                  void *user_ctx) {
  if (!tx) return;
  tx->pace_wait_fn = fn;
  tx->pace_wait_ctx = user_ctx;
}

int zc_video_tx_enable_rio(zc_video_tx_t *tx, uintptr_t connected_udp_sock) {
#ifdef _WIN32
  if (!tx || !tx->pool_backing || tx->rio_state) return -1;
  SOCKET sock = (SOCKET)connected_udp_sock;
  GUID rio_guid = {0x8509e081, 0x96dd, 0x4005,
                   {0xb1, 0x65, 0x9e, 0x2e, 0xe8, 0xc7, 0x9e, 0x3f}};

  DWORD pool_bytes = (DWORD)(tx->pool_pages * RUDP_PAGE_SIZE);
  if (pool_bytes < 2U * ZC_RIO_SLOT_BYTES) return -1;

  zc_rio_state_t *rs = (zc_rio_state_t *)calloc(1, sizeof(*rs));
  if (!rs) return -1;

  DWORD bytes_ret = 0;
  if (WSAIoctl(sock, SIO_GET_MULTIPLE_EXTENSION_FUNCTION_POINTER,
               &rio_guid, sizeof(rio_guid), &rs->fn, sizeof(rs->fn),
               &bytes_ret, NULL, NULL) != 0) {
    free(rs);
    return -2;
  }

  rs->buf_id = rs->fn.RIORegisterBuffer((PCHAR)tx->pool_backing, pool_bytes);
  if (rs->buf_id == ZC_RIO_INVALID_BUFID) {
    free(rs);
    return -3;
  }

  rs->cq = rs->fn.RIOCreateCompletionQueue(2U * ZC_RIO_MAX_OUTSTANDING, NULL);
  if (!rs->cq) {
    rs->fn.RIODeregisterBuffer(rs->buf_id);
    free(rs);
    return -4;
  }

  rs->rq = rs->fn.RIOCreateRequestQueue(sock, 0, 1, ZC_RIO_MAX_OUTSTANDING, 1,
                                        rs->cq, rs->cq, NULL);
  if (!rs->rq) {
    rs->fn.RIOCloseCompletionQueue(rs->cq);
    rs->fn.RIODeregisterBuffer(rs->buf_id);
    free(rs);
    return -5;
  }

  rs->sock = sock;
  rs->ring_cap = pool_bytes;
  rs->ring_cursor = 0;
  tx->rio_state = rs;
  tx->rio_ready = true;
  return 0;
#else
  (void)tx;
  (void)connected_udp_sock;
  return -1;
#endif
}

#ifdef _WIN32
static void rio_reap(zc_video_tx_t *tx, zc_rio_state_t *rs) {
  ZC_RIORESULT results[256];
  ULONG done;
  while ((done = rs->fn.RIODequeueCompletion(rs->cq, results, 256)) > 0 &&
         done != (ULONG)-1 /* RIO_CORRUPT_CQ */) {
    for (ULONG i = 0; i < done; ++i) {
      if (results[i].Status != 0 && tx) {
        tx->send_errors++;
      }
    }
    rs->inflight = (rs->inflight >= done) ? (rs->inflight - done) : 0;
  }
  if (done == (ULONG)-1 && tx) {
    tx->send_errors++;
  }
}

/* Rings the kernel doorbell once for every send queued with RIO_MSG_DEFER. */
static void rio_commit(zc_video_tx_t *tx, zc_rio_state_t *rs) {
  if (rs->deferred) {
    if (!rs->fn.RIOSend(rs->rq, NULL, 0, ZC_RIO_MSG_COMMIT_ONLY, NULL)) {
      if (tx) tx->send_errors++;
    }
    rs->deferred = false;
  }
}
#endif /* _WIN32 */

void zc_video_tx_destroy(zc_video_tx_t *tx) {
  if (!tx) return;
  if (tx->history_arena_ready) {
    zc_pack_destroy(&tx->history_arena);
    tx->history_arena_ready = false;
  }
  if (tx->history) {
    free(tx->history);
    tx->history = NULL;
    tx->history_frames = 0;
  }
#ifdef _WIN32
  if (tx->rio_state) {
    zc_rio_state_t *rs = (zc_rio_state_t *)tx->rio_state;
    for (unsigned spin = 0; rs->inflight > 0 && spin < 20000U; ++spin) {
      rio_commit(tx, rs);
      rio_reap(tx, rs);
      if (rs->inflight == 0) break;
      SwitchToThread();
    }
    if (rs->sock != INVALID_SOCKET) {
      closesocket(rs->sock);
      rs->sock = INVALID_SOCKET;
    }
    if (rs->cq) {
      rio_reap(tx, rs);
      rs->fn.RIOCloseCompletionQueue(rs->cq);
    }
    if (rs->buf_id && rs->buf_id != ZC_RIO_INVALID_BUFID) {
      rs->fn.RIODeregisterBuffer(rs->buf_id);
    }
    free(rs);
    tx->rio_state = NULL;
    tx->rio_ready = false;
  }
  if (tx->pool_backing) {
    size_t pool_bytes = tx->pool_pages * RUDP_PAGE_SIZE;
    (void)VirtualUnlock(tx->pool_backing, pool_bytes);
    zc_vm_os_release(tx->pool_backing, pool_bytes);
    tx->pool_backing = NULL;
  }
#else
  if (tx->pool_backing) {
    size_t pool_bytes = tx->pool_pages * RUDP_PAGE_SIZE;
    (void)munlock(tx->pool_backing, pool_bytes);
    zc_vm_os_release(tx->pool_backing, pool_bytes);
    tx->pool_backing = NULL;
  }
#endif
}

#ifdef _WIN32
/* Copies one datagram into the registered ring and queues it (deferred). */
static bool rio_queue_datagram(zc_video_tx_t *tx, const uint8_t *hdr,
                               size_t hdr_len, const uint8_t *payload,
                               size_t payload_len) {
  zc_rio_state_t *rs = (zc_rio_state_t *)tx->rio_state;
  uint32_t pkt_bytes = (uint32_t)(hdr_len + payload_len);
  if (pkt_bytes == 0 || pkt_bytes > ZC_RIO_SLOT_BYTES) return false;

  /* A slot may be reused only once its send completed: keep the in-flight
   * window smaller than the ring and than the request queue. */
  uint32_t ring_slots = rs->ring_cap / ZC_RIO_SLOT_BYTES;
  uint32_t window = (ring_slots - 1U < ZC_RIO_MAX_OUTSTANDING)
      ? ring_slots - 1U : ZC_RIO_MAX_OUTSTANDING;
  for (unsigned spin = 0; rs->inflight >= window; ++spin) {
    rio_commit(tx, rs);
    rio_reap(tx, rs);
    if (rs->inflight < window) break;
    if (spin > 20000U) return false;
    SwitchToThread();
  }

  if (rs->ring_cursor + ZC_RIO_SLOT_BYTES > rs->ring_cap) rs->ring_cursor = 0;
  uint8_t *slot = tx->pool_backing + rs->ring_cursor;
  if (hdr_len) memcpy(slot, hdr, hdr_len);
  if (payload_len) memcpy(slot + hdr_len, payload, payload_len);

  ZC_RIO_BUF rb;
  rb.BufferId = rs->buf_id;
  rb.Offset = rs->ring_cursor;
  rb.Length = pkt_bytes;
  if (!rs->fn.RIOSend(rs->rq, &rb, 1, ZC_RIO_MSG_DEFER, NULL)) {
    rio_commit(tx, rs);
    return false;
  }

  rs->deferred = true;
  rs->inflight++;
  rs->ring_cursor += ZC_RIO_SLOT_BYTES;
  return true;
}
#endif /* _WIN32 */

/*
 * Single exit point to the OS for every datagram: header + payload through
 * RIO when enabled (Windows), scatter-gather WSASendTo (Windows) or sendmsg (POSIX).
 */
static bool tx_emit(zc_video_tx_t *tx, zc_sock_t sock, const struct sockaddr *dst,
                    int dst_len, const uint8_t *hdr, size_t hdr_len,
                    const uint8_t *payload, size_t payload_len) {
  bool ok = false;
  size_t wire_bytes = hdr_len + payload_len;
  if (tx->tx_seal_fn != NULL && !tx->rio_ready &&
      wire_bytes > 0U && wire_bytes <= sizeof(zc_video_hdr_t) + ZC_FRAG_MTU) {
    uint8_t pt_buf[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU];
    uint8_t sealed_buf[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU + 64U];
    if (hdr_len) memcpy(pt_buf, hdr, hdr_len);
    if (payload_len) memcpy(pt_buf + hdr_len, payload, payload_len);
    int slen = tx->tx_seal_fn(tx->tx_seal_ctx, pt_buf, wire_bytes,
                              sealed_buf, sizeof(sealed_buf));
    if (slen > 0) {
      wire_bytes = (size_t)slen;
#ifdef _WIN32
      ok = (dst != NULL && dst_len > 0)
               ? (sendto(sock, (const char *)sealed_buf, slen, 0, dst, dst_len) == slen)
               : (send(sock, (const char *)sealed_buf, slen, 0) == slen);
#else
      ok = (dst != NULL && dst_len > 0)
               ? (sendto(sock, sealed_buf, (size_t)slen, 0, dst, (socklen_t)dst_len) == (ssize_t)slen)
               : (send(sock, sealed_buf, (size_t)slen, 0) == (ssize_t)slen);
#endif
    }
  } else {
#ifdef _WIN32
    if (tx->rio_ready && sock == ((zc_rio_state_t *)tx->rio_state)->sock) {
      ok = rio_queue_datagram(tx, hdr, hdr_len, payload, payload_len);
    } else {
      WSABUF bufs[2];
      DWORD nbufs = 0;
      if (hdr_len) {
        bufs[nbufs].buf = (CHAR *)(uintptr_t)hdr;
        bufs[nbufs].len = (ULONG)hdr_len;
        nbufs++;
      }
      if (payload_len) {
        bufs[nbufs].buf = (CHAR *)(uintptr_t)payload;
        bufs[nbufs].len = (ULONG)payload_len;
        nbufs++;
      }
      DWORD sent = 0;
      ok = nbufs > 0 &&
           ((dst != NULL && dst_len > 0)
                ? WSASendTo(sock, bufs, nbufs, &sent, 0, dst, dst_len, NULL, NULL) == 0
                : WSASend(sock, bufs, nbufs, &sent, 0, NULL, NULL) == 0);
    }
#else
    struct iovec iov[2];
    size_t niov = 0;
    if (hdr_len) {
      iov[niov].iov_base = (void *)(uintptr_t)hdr;
      iov[niov].iov_len = hdr_len;
      niov++;
    }
    if (payload_len) {
      iov[niov].iov_base = (void *)(uintptr_t)payload;
      iov[niov].iov_len = payload_len;
      niov++;
    }
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_name = (void *)(uintptr_t)dst;
    msg.msg_namelen = (socklen_t)dst_len;
    msg.msg_iov = iov;
    msg.msg_iovlen = niov;
    ok = niov > 0 && sendmsg(sock, &msg, 0) >= 0;
#endif
  }
  if (ok) {
    tx->bytes_sent += wire_bytes;
    tx->packets_sent++;
  } else {
    tx->send_errors++;
  }
  return ok;
}

static void tx_flush(zc_video_tx_t *tx) {
#ifdef _WIN32
  if (tx->rio_ready) {
    zc_rio_state_t *rs = (zc_rio_state_t *)tx->rio_state;
    rio_commit(tx, rs);
    rio_reap(tx, rs);
  }
#else
  (void)tx;
#endif
}

static uint64_t bridge_now_us(void) {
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

/* Refill tokens, pace when token-limited, and charge wire_bytes (including
 * parity shards and resends) against the SCReAM/L4S pacer budget. */
static void tx_pace_packet(zc_video_tx_t *tx, uint32_t wire_bytes,
                           uint64_t *cur_us) {
  if (!tx || wire_bytes == 0U || tx->pacer_hull.base.rate_bytes_per_sec == 0U) return;
  bool can = rudp_pacer_hull_refill_and_can_send(&tx->pacer_hull, *cur_us, wire_bytes);
  if (!can && !tx->pacer_hull.base.owd_initialized &&
      (uint64_t)tx->pacer_hull.base.inflight_bytes + wire_bytes >
          tx->pacer_hull.base.cwnd_bytes) {
    /* Callers without an ACK/OWD feedback loop cannot drain inflight_bytes. */
    tx->pacer_hull.base.inflight_bytes = 0U;
    can = rudp_pacer_hull_refill_and_can_send(&tx->pacer_hull, *cur_us, wire_bytes);
  }
  if (!can) {
    uint32_t wait_us = rudp_pacer_hull_next_wait_us(&tx->pacer_hull, wire_bytes);
    if (wait_us > 0U && wait_us != UINT32_MAX) {
      tx_flush(tx);
      if (wait_us > 50000U) wait_us = 50000U;
      uint64_t t0 = bridge_now_us();
      if (tx->pace_wait_fn != NULL && !tx->pace_wait_active) {
        tx->pace_wait_active = true;
        tx->pace_wait_fn(tx->pace_wait_ctx, wait_us);
        tx->pace_wait_calls++;
        tx->pace_wait_active = false;
      }
      uint64_t cb_elapsed = bridge_now_us() - t0;
      uint32_t rem_us = (cb_elapsed < wait_us) ? (uint32_t)(wait_us - cb_elapsed) : 0U;
      if (rem_us >= 2000U) {
#ifdef _WIN32
        Sleep(rem_us / 1000U);
#else
        struct timespec req;
        req.tv_sec = (time_t)(rem_us / 1000000U);
        req.tv_nsec = (long)((rem_us % 1000000U) * 1000U);
        nanosleep(&req, NULL);
#endif
      }
      while (bridge_now_us() - t0 < wait_us) {
#ifdef _WIN32
        YieldProcessor();
#else
        sched_yield();
#endif
      }
      uint64_t elapsed = bridge_now_us() - t0;
      *cur_us += (elapsed > 0U) ? elapsed : wait_us;
      (void)rudp_pacer_hull_refill_and_can_send(&tx->pacer_hull, *cur_us, wire_bytes);
    }
  }
  (void)rudp_pacer_hull_consume(&tx->pacer_hull, wire_bytes);
}

static void enqueue_delayed_pkt(zc_video_tx_t *tx, const zc_video_hdr_t *hdr,
                                const uint8_t *payload, uint64_t deliver_at_us) {
  for (size_t i = 0; i < ZC_NET_QUEUE_CAP; ++i) {
    if (!tx->queue[i].valid) {
      memcpy(tx->queue[i].data, hdr, sizeof(*hdr));
      memcpy(tx->queue[i].data + sizeof(*hdr), payload, hdr->payload_len);
      tx->queue[i].len = sizeof(*hdr) + hdr->payload_len;
      tx->queue[i].deliver_at_us = deliver_at_us;
      tx->queue[i].valid = true;
      return;
    }
  }
  tx->send_errors++; /* Delay queue full: the packet is lost for real. */
}

static bool impair_active(const zc_video_tx_t *tx) {
  return tx->impair.loss_pct > 0 || tx->impair.burst_prob_pct > 0 ||
         tx->impair.reorder_pct > 0 || tx->impair.dup_pct > 0 ||
         tx->impair.base_owd_us > 0 || tx->impair.jitter_us > 0;
}

static bool impair_roll(zc_video_tx_t *tx, int pct) {
  return pct > 0 && (int)(xorshift32(&tx->impair_rng) % 100U) < pct;
}

static void emit_with_impair(zc_video_tx_t *tx, zc_sock_t sock,
                             const struct sockaddr *dst, int dst_len,
                             const zc_video_hdr_t *hdr, const uint8_t *payload,
                             uint64_t now_us, bool apply_impair) {
  bool is_fec = (hdr->flags & ZC_VIDEO_FLAG_PARITY) != 0;
  if (is_fec) tx->fec_packets_sent++;

  if (!apply_impair || !impair_active(tx)) {
    (void)tx_emit(tx, sock, dst, dst_len, (const uint8_t *)hdr, sizeof(*hdr),
                  payload, hdr->payload_len);
    return;
  }

  /* Gilbert-Elliott burst + random loss */
  bool drop = false;
  if (tx->burst_remaining > 0) {
    drop = true;
    tx->burst_remaining--;
  } else if (impair_roll(tx, tx->impair.burst_prob_pct)) {
    drop = true;
    tx->burst_remaining = (tx->impair.burst_len > 1) ? (tx->impair.burst_len - 1) : 0;
  } else if (impair_roll(tx, tx->impair.loss_pct)) {
    drop = true;
  }

  if (drop) {
    tx->packets_dropped_sim++;
    return;
  }

  uint64_t delay = tx->impair.base_owd_us;
  if (tx->impair.jitter_us > 0) {
    delay += xorshift32(&tx->impair_rng) % (tx->impair.jitter_us + 1U);
  }
  if (impair_roll(tx, tx->impair.reorder_pct)) {
    delay += 3500U + (xorshift32(&tx->impair_rng) % 4000U);
    tx->packets_reordered_sim++;
  }

  if (delay == 0) {
    (void)tx_emit(tx, sock, dst, dst_len, (const uint8_t *)hdr, sizeof(*hdr),
                  payload, hdr->payload_len);
  } else {
    enqueue_delayed_pkt(tx, hdr, payload, now_us + delay);
  }

  if (impair_roll(tx, tx->impair.dup_pct)) {
    tx->packets_duplicated_sim++;
    enqueue_delayed_pkt(tx, hdr, payload, now_us + delay + 200U);
  }
}

int zc_video_tx_flush_net(zc_video_tx_t *tx, uintptr_t udp_sock,
                          const void *dst_addr, int dst_addr_len,
                          uint64_t now_us) {
  if (!tx || (!dst_addr && dst_addr_len != 0)) return -1;
  zc_sock_t sock = (zc_sock_t)udp_sock;
  const struct sockaddr *dst = (const struct sockaddr *)dst_addr;
  int flushed = 0;

  for (size_t i = 0; i < ZC_NET_QUEUE_CAP; ++i) {
    if (tx->queue[i].valid && tx->queue[i].deliver_at_us <= now_us) {
      if (tx_emit(tx, sock, dst, dst_addr_len, tx->queue[i].data,
                  tx->queue[i].len, NULL, 0)) {
        flushed++;
      }
      tx->queue[i].valid = false;
    }
  }
  tx_flush(tx);
  return flushed;
}

int zc_video_tx_send_frame(zc_video_tx_t *tx, uintptr_t udp_sock,
                           const void *dst_addr, int dst_addr_len,
                           uint32_t frame_id, const uint8_t *bitstream,
                           size_t len, bool is_keyframe, uint64_t now_us,
                           bool apply_impair) {
  if (!tx || !bitstream || len == 0 || (!dst_addr && dst_addr_len != 0)) return -1;
  size_t frag_count = (len + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU;
  if (frag_count > ZC_MAX_FRAGS_PER_FRAME) return -1;
  if (tx->history && tx->history_arena_ready &&
      len <= (size_t)(tx->history_arena.capacity_bytes - 128U)) {
    zc_tx_history_t *e = &tx->history[frame_id % tx->history_frames];
    if (e->valid && !zc_pack_handle_is_null(e->handle)) {
      zc_pack_delete(&tx->history_arena, e->handle);
      e->valid = false;
      e->handle = zc_pack_handle_null();
    }
    ZcPackHandle h = zc_pack_insert(&tx->history_arena,
                                    (uint16_t)(is_keyframe ? 1U : 0U),
                                    bitstream, (uint32_t)len, NULL, NULL, 0U);
    for (uint32_t ev = 0U; zc_pack_handle_is_null(h) && ev < tx->history_frames; ++ev) {
      int32_t oldest_idx = -1;
      int32_t max_age = -1;
      for (uint32_t k = 0U; k < tx->history_frames; ++k) {
        if (!tx->history[k].valid || zc_pack_handle_is_null(tx->history[k].handle)) continue;
        int32_t age = (int32_t)(frame_id - tx->history[k].frame_id);
        if (oldest_idx < 0 || age > max_age) {
          max_age = age;
          oldest_idx = (int32_t)k;
        }
      }
      if (oldest_idx < 0) break;
      zc_pack_delete(&tx->history_arena, tx->history[oldest_idx].handle);
      tx->history[oldest_idx].valid = false;
      tx->history[oldest_idx].handle = zc_pack_handle_null();
      tx->history_evictions++;
      h = zc_pack_insert(&tx->history_arena,
                         (uint16_t)(is_keyframe ? 1U : 0U),
                         bitstream, (uint32_t)len, NULL, NULL, 0U);
    }
    if (!zc_pack_handle_is_null(h)) {
      e->handle = h;
      e->len = len;
      e->frame_id = frame_id;
      e->keyframe = is_keyframe;
      e->fec_shards = tx->fec_shards;
      e->valid = true;
    }
  }
  uint16_t total_frags = (uint16_t)frag_count;
  uint16_t tail_len = (uint16_t)(len - (size_t)(total_frags - 1U) * ZC_FRAG_MTU);
  /* Parity shards cover the longest fragment (shorter ones are zero-padded). */
  uint16_t parity_len = (total_frags > 1U) ? (uint16_t)ZC_FRAG_MTU : tail_len;

  zc_sock_t sock = (zc_sock_t)udp_sock;
  const struct sockaddr *dst = (const struct sockaddr *)dst_addr;
  uint64_t cur_us = now_us;

  uint8_t effective_fec = tx->fec_shards;
  bool use_mp_split = false;
  uint16_t mp_k1 = total_frags;
  uint16_t mp_r1 = 0U;
  if (tx->mp_enabled && tx->mp_dst2_len > 0) {
    rudp_mp_split_plan_s plan;
    memset(&plan, 0, sizeof(plan));
    int mp_rc = rudp_multipath_plan_cauchy_split(
        &tx->mp, 0U, 1U, total_frags, (uint16_t)ZC_MAX_PARITY_SHARDS,
        (uint16_t)(sizeof(zc_video_hdr_t) + ZC_FRAG_MTU), 12000ULL,
        tx->mp_rate1_bps, tx->mp_rate2_bps, (1U << 30) / 200U, 65536U / 8U,
        &plan);
    if (mp_rc == RUDP_OK && plan.feasible &&
        (uint32_t)plan.k1 + (uint32_t)plan.k2 == (uint32_t)total_frags) {
      uint16_t r_tot = (uint16_t)(plan.r1 + plan.r2);
      if (r_tot < (uint16_t)tx->fec_shards) {
        r_tot = (uint16_t)tx->fec_shards;
        if (plan.r1 + plan.r2 < r_tot) {
          plan.r1 = (uint16_t)(plan.r1 + (r_tot - (plan.r1 + plan.r2)));
        }
      }
      if (r_tot > ZC_MAX_PARITY_SHARDS) {
        uint16_t r1_scaled = (uint16_t)(((uint32_t)plan.r1 * ZC_MAX_PARITY_SHARDS) / r_tot);
        if (r1_scaled > ZC_MAX_PARITY_SHARDS) r1_scaled = ZC_MAX_PARITY_SHARDS;
        plan.r1 = r1_scaled;
        plan.r2 = (uint16_t)(ZC_MAX_PARITY_SHARDS - r1_scaled);
        r_tot = ZC_MAX_PARITY_SHARDS;
      }
      effective_fec = (uint8_t)r_tot;
      mp_k1 = plan.k1;
      mp_r1 = plan.r1;
      tx->mp_last_plan = plan;
      tx->mp_plans_computed++;
      use_mp_split = true;
    }
  }

  uint8_t parity_data[ZC_MAX_PARITY_SHARDS][ZC_FRAG_MTU];
  for (uint8_t p = 0; p < effective_fec; ++p) {
    memset(parity_data[p], 0, ZC_FRAG_MTU);
  }

  zc_video_hdr_t hdr;
  hdr.magic = ZC_VIDEO_MAGIC;
  hdr.tail_len = tail_len;
  hdr.frame_id = frame_id;
  hdr.total_frags = total_frags;
  hdr.parity_count = effective_fec;

  zc_sock_t sock2 = (zc_sock_t)tx->mp_sock2;
  const struct sockaddr *dst2 = (const struct sockaddr *)tx->mp_dst2;

  /* Data fragments point straight at the caller's bitstream (no staging copy
   * on the WSASendTo path; RIO copies once into its registered ring). */
  hdr.flags = is_keyframe ? ZC_VIDEO_FLAG_KEYFRAME : 0U;
  for (uint16_t i = 0; i < total_frags; ++i) {
    const uint8_t *src_slice = bitstream + (size_t)i * ZC_FRAG_MTU;
    uint16_t chunk = expected_frag_len(i, total_frags, tail_len);

    for (uint8_t p = 0; p < effective_fec; ++p) {
      rudp_gf256_xor_scaled(parity_data[p], src_slice, chunk, cauchy_coeff(p, i));
    }

    hdr.frag_idx = i;
    hdr.payload_len = chunk;
    tx_pace_packet(tx, (uint32_t)(sizeof(hdr) + hdr.payload_len), &cur_us);
    if (tx->mp_enabled && use_mp_split && i >= mp_k1) {
      emit_with_impair(tx, sock2, dst2, tx->mp_dst2_len, &hdr, src_slice,
                       cur_us, apply_impair);
      tx->mp_pkts_path2++;
    } else {
      emit_with_impair(tx, sock, dst, dst_addr_len, &hdr, src_slice, cur_us,
                       apply_impair);
      if (tx->mp_enabled) tx->mp_pkts_path1++;
    }
  }

  hdr.flags |= ZC_VIDEO_FLAG_PARITY;
  hdr.payload_len = parity_len;
  for (uint8_t p = 0; p < effective_fec; ++p) {
    hdr.frag_idx = (uint16_t)(total_frags + p);
    tx_pace_packet(tx, (uint32_t)(sizeof(hdr) + hdr.payload_len), &cur_us);
    if (tx->mp_enabled && (!use_mp_split || p >= mp_r1)) {
      emit_with_impair(tx, sock2, dst2, tx->mp_dst2_len, &hdr, parity_data[p],
                       cur_us, apply_impair);
      tx->mp_pkts_path2++;
    } else {
      emit_with_impair(tx, sock, dst, dst_addr_len, &hdr, parity_data[p],
                       cur_us, apply_impair);
      if (tx->mp_enabled) tx->mp_pkts_path1++;
    }
  }

  /* One kernel doorbell for the whole frame on the RIO path. */
  tx_flush(tx);
  return 0;
}

/* Bounded pause-free local-compaction TX history arena (zcmath Problem #2).
 * Tight flat memory (8 MiB at 64 frames vs 32 MiB legacy = 4x RAM reduction)
 * with <= 32 KiB bounded compaction slides and zero hot-path malloc/realloc. */
#define ZC_HISTORY_ARENA_MIN_BYTES (4U * 1024U * 1024U)
#define ZC_HISTORY_ARENA_MAX_BYTES (12U * 1024U * 1024U)
#define ZC_HISTORY_COMPACT_WINDOW  (32U * 1024U)

int zc_video_tx_enable_history(zc_video_tx_t *tx, uint32_t frames) {
  if (!tx || frames == 0 || tx->history) return -1;
  tx->history = (zc_tx_history_t *)calloc(frames, sizeof(zc_tx_history_t));
  if (!tx->history) return -1;
  tx->history_frames = frames;
  for (uint32_t i = 0; i < frames; ++i) {
    tx->history[i].handle = zc_pack_handle_null();
  }
  uint64_t cap64 = (uint64_t)frames * (128ULL * 1024ULL);
  if (cap64 < ZC_HISTORY_ARENA_MIN_BYTES) cap64 = ZC_HISTORY_ARENA_MIN_BYTES;
  if (cap64 > ZC_HISTORY_ARENA_MAX_BYTES) cap64 = ZC_HISTORY_ARENA_MAX_BYTES;
  ZcPackConfig cfg = zc_pack_default_config();
  cfg.capacity_bytes = (uint32_t)cap64;
  cfg.max_slots = frames + 16U;
  cfg.max_edges = 16U;
  cfg.window_bytes = ZC_HISTORY_COMPACT_WINDOW;
  cfg.hole_probe_limit = 8U;
  if (!zc_pack_init(&tx->history_arena, &cfg, NULL)) {
    free(tx->history);
    tx->history = NULL;
    tx->history_frames = 0;
    return -1;
  }
  tx->history_arena_ready = true;
  tx->history_evictions = 0ULL;
  return 0;
}

void zc_video_tx_history_stats(const zc_video_tx_t *tx,
                               uint32_t *out_live_bytes,
                               uint32_t *out_cap_bytes,
                               uint64_t *out_max_pause_bytes,
                               uint64_t *out_holes_coalesced) {
  if (!tx || !tx->history_arena_ready) {
    if (out_live_bytes) *out_live_bytes = 0U;
    if (out_cap_bytes) *out_cap_bytes = 0U;
    if (out_max_pause_bytes) *out_max_pause_bytes = 0ULL;
    if (out_holes_coalesced) *out_holes_coalesced = 0ULL;
    return;
  }
  ZcPackStats st = zc_pack_stats(&tx->history_arena);
  if (out_live_bytes) *out_live_bytes = st.live_bytes;
  if (out_cap_bytes) *out_cap_bytes = st.capacity_bytes;
  if (out_max_pause_bytes) *out_max_pause_bytes = st.max_compact_step_bytes;
  if (out_holes_coalesced) *out_holes_coalesced = st.holes_coalesced;
}

int zc_video_tx_resend(zc_video_tx_t *tx, uintptr_t udp_sock,
                       const void *dst_addr, int dst_addr_len,
                       uint32_t frame_id, const uint16_t *frags, uint16_t count,
                       uint64_t now_us, bool apply_impair) {
  if (!tx || (!dst_addr && dst_addr_len != 0) || !tx->history || !tx->history_arena_ready) {
    return 0;
  }
  const zc_tx_history_t *e = &tx->history[frame_id % tx->history_frames];
  if (!e->valid || e->frame_id != frame_id ||
      !zc_pack_is_alive(&tx->history_arena, e->handle)) {
    tx->resend_misses += (count > 0U) ? count : 1U;
    return 0;
  }
  const ZcPackSlot *sl = &tx->history_arena.slots[e->handle.slot];
  if (sl->byte_off < 0 || sl->payload_bytes < e->len) {
    tx->resend_misses += (count > 0U) ? count : 1U;
    return 0;
  }
  uint32_t p_off = zc_pack_payload_off((uint32_t)sl->byte_off, sl->out_degree);
  uint16_t total_frags = (uint16_t)((e->len + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU);
  uint16_t tail_len = (uint16_t)(e->len - (size_t)(total_frags - 1U) * ZC_FRAG_MTU);

  /* Same header as the first transmission: the receiver cannot tell them apart. */
  zc_video_hdr_t hdr;
  hdr.magic = ZC_VIDEO_MAGIC;
  hdr.tail_len = tail_len;
  hdr.frame_id = frame_id;
  hdr.total_frags = total_frags;
  hdr.parity_count = e->fec_shards;
  hdr.flags = e->keyframe ? ZC_VIDEO_FLAG_KEYFRAME : 0U;

  zc_sock_t sock = (zc_sock_t)udp_sock;
  const struct sockaddr *dst = (const struct sockaddr *)dst_addr;
  uint64_t cur_us = now_us;
  uint32_t n = (count > 0U) ? count : total_frags;
  int sent = 0;
  uint8_t frag_buf[ZC_FRAG_MTU];
  for (uint32_t k = 0; k < n; ++k) {
    uint16_t i = (count > 0U) ? frags[k] : (uint16_t)k;
    if (i >= total_frags) continue;
    hdr.frag_idx = i;
    hdr.payload_len = expected_frag_len(i, total_frags, tail_len);
    memcpy(frag_buf, tx->history_arena.data + p_off + (size_t)i * ZC_FRAG_MTU,
           hdr.payload_len);
    tx_pace_packet(tx, (uint32_t)(sizeof(hdr) + hdr.payload_len), &cur_us);
    emit_with_impair(tx, sock, dst, dst_addr_len, &hdr, frag_buf, cur_us, apply_impair);
    sent++;
  }
  tx->frags_resent += (uint64_t)sent;
  tx_flush(tx);
  return sent;
}

int zc_video_tx_send_tail_probe(zc_video_tx_t *tx, uintptr_t udp_sock,
                                const void *dst_addr, int dst_addr_len,
                                uint32_t frame_id, uint64_t now_us,
                                bool apply_impair) {
  if (!tx || (!dst_addr && dst_addr_len != 0) || !tx->history ||
      tx->history_frames == 0U || !tx->history_arena_ready) {
    return 0;
  }
  const zc_tx_history_t *e = &tx->history[frame_id % tx->history_frames];
  if (!e->valid || e->frame_id != frame_id || e->len == 0U ||
      !zc_pack_is_alive(&tx->history_arena, e->handle)) {
    return 0;
  }
  const ZcPackSlot *sl = &tx->history_arena.slots[e->handle.slot];
  if (sl->byte_off < 0 || sl->payload_bytes < e->len) {
    return 0;
  }
  uint32_t p_off = zc_pack_payload_off((uint32_t)sl->byte_off, sl->out_degree);
  uint16_t total_frags = (uint16_t)((e->len + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU);
  if (total_frags == 0U) return 0;
  uint16_t last_idx = (uint16_t)(total_frags - 1U);
  uint16_t tail_len = (uint16_t)(e->len - (size_t)last_idx * ZC_FRAG_MTU);

  zc_video_hdr_t hdr;
  hdr.magic = ZC_VIDEO_MAGIC;
  hdr.tail_len = tail_len;
  hdr.frame_id = frame_id;
  hdr.frag_idx = last_idx;
  hdr.total_frags = total_frags;
  hdr.payload_len = tail_len;
  hdr.flags = e->keyframe ? ZC_VIDEO_FLAG_KEYFRAME : 0U;
  hdr.parity_count = e->fec_shards;

  uint8_t frag_buf[ZC_FRAG_MTU];
  memcpy(frag_buf, tx->history_arena.data + p_off + (size_t)last_idx * ZC_FRAG_MTU,
         tail_len);

  zc_sock_t sock = (zc_sock_t)udp_sock;
  const struct sockaddr *dst = (const struct sockaddr *)dst_addr;
  uint64_t cur_us = now_us;
  tx_pace_packet(tx, (uint32_t)(sizeof(hdr) + hdr.payload_len), &cur_us);
  emit_with_impair(tx, sock, dst, dst_addr_len, &hdr, frag_buf, cur_us, apply_impair);
  tx_flush(tx);
  tx->tail_probes_sent++;
  return 1;
}

void zc_video_tx_on_ack_at(zc_video_tx_t *tx, uint64_t now_us, uint32_t owd_us,
                           uint32_t acked_bytes, uint8_t ce_marked) {
  if (!tx) return;
  uint64_t sample_us = now_us;
  if (tx->pacer_hull.hull.initialized && sample_us < tx->pacer_hull.hull.last_t_us) {
    sample_us = tx->pacer_hull.hull.last_t_us;
  }
  (void)rudp_pacer_hull_on_owd(&tx->pacer_hull, sample_us, owd_us, acked_bytes,
                               ce_marked);
  uint32_t pkts = acked_bytes / ZC_FRAG_MTU;
  if (pkts == 0U) pkts = 1U;
  uint8_t state = ce_marked ? RUDP_ACKVEC_RECV_CE : RUDP_ACKVEC_RECV;
  while (pkts > 0U) {
    uint8_t chunk = (pkts > RUDP_ACKVEC_MAX_RUN_LEN)
                        ? (uint8_t)RUDP_ACKVEC_MAX_RUN_LEN
                        : (uint8_t)pkts;
    uint8_t run = rudp_ackvec_entry_make(state, chunk);
    (void)rudp_ge_ingest_runs(&tx->ge_est, &run, 1U, NULL, NULL);
    pkts -= chunk;
  }
}

void zc_video_tx_on_ack(zc_video_tx_t *tx, uint32_t owd_us,
                        uint32_t acked_bytes, uint8_t ce_marked) {
  if (!tx) return;
  zc_video_tx_on_ack_at(tx, bridge_now_us(), owd_us, acked_bytes, ce_marked);
}

void zc_video_tx_on_nack(zc_video_tx_t *tx, uint32_t lost_frags) {
  if (!tx || lost_frags == 0U) return;
  uint32_t rem = lost_frags;
  while (rem > 0U) {
    uint8_t chunk = (rem > RUDP_ACKVEC_MAX_RUN_LEN)
                        ? (uint8_t)RUDP_ACKVEC_MAX_RUN_LEN
                        : (uint8_t)rem;
    uint8_t run = rudp_ackvec_entry_make(RUDP_ACKVEC_LOST, chunk);
    (void)rudp_ge_ingest_runs(&tx->ge_est, &run, 1U, NULL, NULL);
    rem -= chunk;
  }
  if (tx->mixed_sched_ready && tx->mixed_sched.video.active) {
    uint16_t delta = (lost_frags > (uint32_t)UINT16_MAX)
                         ? UINT16_MAX
                         : (uint16_t)lost_frags;
    (void)rudp_mixed_sched_report_video_loss(&tx->mixed_sched, delta);
  }
}

int zc_video_tx_recommend_fec(zc_video_tx_t *tx, uint32_t frame_id,
                              uint16_t k_src, uint64_t rem_deadline_us,
                              uint32_t target_fail_q30, uint16_t max_r,
                              rudp_fec_alloc_plan_s *out_plan) {
  if (!tx || !out_plan) return -1;
  uint32_t pacer_bps = tx->pacer_hull.base.rate_bytes_per_sec;
  if (pacer_bps == 0U) return -1;
  int rc = rudp_fec_allocate_frame(
      &tx->ge_est, frame_id, k_src, (uint16_t)(sizeof(zc_video_hdr_t) + ZC_FRAG_MTU),
      rem_deadline_us, pacer_bps, target_fail_q30, max_r, out_plan);
  if (rc == 0) tx->ge_fec_allocs++;
  return rc;
}

int zc_video_tx_recommend_fec_closed_loop(zc_video_tx_t *tx, uint32_t frame_id,
                                          uint16_t k_src,
                                          uint64_t rem_deadline_us,
                                          uint32_t target_fail_q30,
                                          uint16_t max_r,
                                          rudp_fec_alloc_plan_s *out_plan) {
  if (!tx || !out_plan) return -1;
  uint32_t pacer_bps = tx->pacer_hull.base.rate_bytes_per_sec;
  if (pacer_bps == 0U) return -1;
  int rc = rudp_fec_allocate_frame_closed_loop(
      &tx->ge_est, frame_id, k_src, (uint16_t)(sizeof(zc_video_hdr_t) + ZC_FRAG_MTU),
      rem_deadline_us, pacer_bps, target_fail_q30, max_r, out_plan);
  if (rc == 0) tx->ge_fec_allocs++;
  return rc;
}

int zc_video_tx_enable_multipath(zc_video_tx_t *tx, uintptr_t sock2,
                                 const void *dst2_addr, int dst2_len,
                                 uint32_t rate1_bps, uint32_t rate2_bps) {
  if (!tx || !dst2_addr || dst2_len <= 0 ||
      dst2_len > (int)sizeof(tx->mp_dst2)) {
    return -1;
  }
  if (rudp_multipath_init(&tx->mp, 0x5A56U, RUDP_MP_ECF_SPRAY) != RUDP_OK ||
      rudp_multipath_add_path(&tx->mp, 0U, 4U, 1U) != RUDP_OK ||
      rudp_multipath_add_path(&tx->mp, 1U, 2U, 2U) != RUDP_OK) {
    return -1;
  }
  /* Seed nominal RTTs so first frame plan works before live feedback arrives. */
  (void)rudp_multipath_on_feedback(&tx->mp, 0U, 4U, false, 1U);
  (void)rudp_multipath_on_feedback(&tx->mp, 1U, 8U, false, 1U);
  tx->mp_sock2 = sock2;
  memcpy(tx->mp_dst2, dst2_addr, (size_t)dst2_len);
  tx->mp_dst2_len = dst2_len;
  uint32_t r1 = rate1_bps ? rate1_bps : tx->pacer_hull.base.rate_bytes_per_sec;
  if (r1 == 0U) r1 = 3125000U;
  uint32_t r2 = rate2_bps ? rate2_bps : (r1 / 2U);
  if (r2 == 0U) r2 = 1250000U;
  tx->mp_rate1_bps = r1;
  tx->mp_rate2_bps = r2;
  tx->mp_enabled = true;
  return 0;
}

void zc_video_tx_mp_feedback(zc_video_tx_t *tx, uint8_t path_id,
                             uint32_t rtt_ms, bool lost, uint32_t now_ms) {
  if (!tx || !tx->mp_enabled) return;
  (void)rudp_multipath_on_feedback(&tx->mp, path_id, rtt_ms, lost, now_ms);
}

uint64_t zc_video_tx_mixed_sched_wc_delay_us(const zc_video_tx_t *tx) {
  if (!tx || !tx->mixed_sched_ready) return UINT64_MAX;
  return rudp_mixed_sched_wc_delay_us(&tx->mixed_sched.cfg);
}

void zc_rate_budget_init(zc_rate_budget_t *rb, const zc_video_tx_t *tx, uint32_t link_bps) {
  if (!rb) return;
  rb->link_bps = link_bps;
  rb->ratio_q16 = 1U << 16;
  rb->wire_mark = tx ? tx->bytes_sent : 0U;
  rb->video_acc = 0;
}

uint32_t zc_rate_budget_update(zc_rate_budget_t *rb, const zc_video_tx_t *tx,
                               size_t video_bytes) {
  if (!rb || !tx) return 0;
  rb->video_acc += video_bytes;
  uint64_t wire = tx->bytes_sent - rb->wire_mark;
  /* A sample once enough has gone out to mean something (about 16 KB):
   * small frames alone are mostly header. */
  if (wire >= 16384U && rb->video_acc > 0U) {
    uint64_t r = (rb->video_acc << 16) / wire;
    if (r > (1U << 16)) r = 1U << 16;
    if (r < (1U << 14)) r = 1U << 14; /* never below a quarter */
    rb->ratio_q16 = (uint32_t)(((uint64_t)rb->ratio_q16 * 7U + r) / 8U);
    rb->wire_mark = tx->bytes_sent;
    rb->video_acc = 0;
  }
  return (uint32_t)(((uint64_t)rb->link_bps * rb->ratio_q16) >> 16);
}

#define ZC_RX_SLOT_COMMIT ((size_t)1024U * 1024U)

int zc_video_rx_init(zc_video_rx_t *rx, size_t max_frame_bytes) {
  if (!rx || max_frame_bytes == 0) return -1;
  memset(rx, 0, sizeof(*rx));
  rx->last_completed_frame_id = UINT32_MAX;
  rx->frame_cap = max_frame_bytes;
  size_t ps = zc_vm_os_page_size();
  size_t slot_reserve = zc_vm_align_up(max_frame_bytes, ps);
  size_t c0_raw = (ZC_RX_SLOT_COMMIT < max_frame_bytes) ? ZC_RX_SLOT_COMMIT : max_frame_bytes;
  size_t c0 = zc_vm_align_up(c0_raw, ps);
  if (c0 > slot_reserve) c0 = slot_reserve;
  rx->slot_reserve = slot_reserve;
  rx->slot_retain_bytes = c0;

  for (uint32_t i = 0; i < ZC_RX_SLOTS; ++i) {
    zc_video_rx_slot_t *s = &rx->slots[i];
    /* Reserve address space only; slots 1..31 start at 0 committed bytes. */
    s->buf = (uint8_t *)zc_vm_os_reserve(slot_reserve);
    s->buf_committed = 0U;
    s->parity_buf = (uint8_t *)malloc(ZC_MAX_PARITY_SHARDS * ZC_FRAG_MTU);
    s->frag_lens = (uint16_t *)malloc(ZC_MAX_FRAGS_PER_FRAME * sizeof(uint16_t));
    s->frag_present = (uint8_t *)malloc(ZC_MAX_FRAGS_PER_FRAME);
    if (!s->buf || !s->parity_buf || !s->frag_lens || !s->frag_present) {
      zc_video_rx_destroy(rx);
      return -1;
    }
  }
  /* Slot 0 is what callers read before any frame completed. */
  if (c0 > 0U) {
    if (!zc_vm_os_commit(rx->slots[0].buf, c0, false)) {
      zc_video_rx_destroy(rx);
      return -1;
    }
    memset(rx->slots[0].buf, 0, c0_raw);
    rx->slots[0].buf_committed = c0;
  }
  for (uint32_t i = 0; i < ZC_RX_SLOTS; ++i) {
    memset(rx->slots[i].parity_buf, 0, ZC_MAX_PARITY_SHARDS * ZC_FRAG_MTU);
    memset(rx->slots[i].frag_lens, 0, ZC_MAX_FRAGS_PER_FRAME * sizeof(uint16_t));
    memset(rx->slots[i].frag_present, 0, ZC_MAX_FRAGS_PER_FRAME);
  }
  rx->frame_buf = rx->slots[0].buf;
  return 0;
}

void zc_video_rx_destroy(zc_video_rx_t *rx) {
  if (!rx) return;
  size_t rel_bytes = rx->slot_reserve ? rx->slot_reserve
                                      : zc_vm_align_up(rx->frame_cap, zc_vm_os_page_size());
  for (uint32_t i = 0; i < ZC_RX_SLOTS; ++i) {
    zc_video_rx_slot_t *s = &rx->slots[i];
    if (s->buf) zc_vm_os_release(s->buf, rel_bytes);
    free(s->parity_buf);
    free(s->frag_lens);
    free(s->frag_present);
    memset(s, 0, sizeof(*s));
  }
  rx->frame_buf = NULL;
}

static void rx_decommit_slot_excess(zc_video_rx_t *rx, zc_video_rx_slot_t *s,
                                    size_t retain_bytes) {
  if (!rx || !s || !s->buf || s->buf == rx->frame_buf) return;
  size_t ps = zc_vm_os_page_size();
  size_t retain_aligned = zc_vm_align_up(retain_bytes, ps);
  if (retain_aligned > rx->slot_reserve) retain_aligned = rx->slot_reserve;
  if (s->buf_committed > retain_aligned) {
    size_t decommit_bytes = s->buf_committed - retain_aligned;
    if (zc_vm_os_decommit(s->buf + retain_aligned, decommit_bytes)) {
      s->buf_committed = retain_aligned;
      rx->vm_decommits++;
      rx->vm_decommit_bytes += (uint64_t)decommit_bytes;
    }
  }
}

/* Gives up on whatever the slot holds. */
static void rx_release_slot(zc_video_rx_t *rx, zc_video_rx_slot_t *s) {
  /* total_frags == 0: a frame known only by the gap it left. */
  if (s->used && (s->total_frags == 0U || s->received_data_frags < s->total_frags)) {
    rx->frames_dropped++;
  }
  s->used = false;
  rx_decommit_slot_excess(rx, s, rx->slot_retain_bytes);
}

static bool rx_start_frame(zc_video_rx_t *rx, zc_video_rx_slot_t *s,
                           const zc_video_hdr_t *hdr) {
  size_t ps = zc_vm_os_page_size();
  size_t step = zc_vm_align_up(256U * 1024U, ps);
  size_t need = (size_t)hdr->total_frags * ZC_FRAG_MTU;
  if (need > rx->frame_cap) need = rx->frame_cap;
  size_t need_aligned = zc_vm_align_up(need, step);
  if (need_aligned > rx->slot_reserve) need_aligned = rx->slot_reserve;

  if (need_aligned > s->buf_committed) {
    size_t delta = need_aligned - s->buf_committed;
    if (!zc_vm_os_commit(s->buf + s->buf_committed, delta, false)) return false;
    s->buf_committed = need_aligned;
  } else if (need_aligned <= rx->slot_retain_bytes &&
             s->buf_committed > rx->slot_retain_bytes) {
    rx_decommit_slot_excess(rx, s, rx->slot_retain_bytes);
  }
  s->used = true;
  s->complete = false;
  s->fec_used = false;
  s->frame_id = hdr->frame_id;
  s->total_frags = hdr->total_frags;
  s->tail_len = hdr->tail_len;
  s->received_data_frags = 0;
  s->flags = hdr->flags & ZC_VIDEO_FLAG_KEYFRAME;
  s->parity_received_count = 0;
  s->highest_frag_seen = 0;
  memset(s->parity_present, 0, sizeof(s->parity_present));
  memset(s->parity_lens, 0, sizeof(s->parity_lens));
  memset(s->frag_present, 0, hdr->total_frags);
  memset(s->frag_lens, 0, hdr->total_frags * sizeof(uint16_t));
  memset(s->xor_acc, 0, sizeof(s->xor_acc));
  return true;
}

static bool rx_recently_delivered(const zc_video_rx_t *rx, uint32_t frame_id) {
  for (uint32_t i = 0; i < rx->recent_count; ++i) {
    if (rx->recent_ids[i] == frame_id) return true;
  }
  return false;
}

/* The slot reassembling this frame, a new one for it, or NULL when the
 * datagram belongs to a frame older than everything in reassembly. */
static zc_video_rx_slot_t *rx_slot_for(zc_video_rx_t *rx, const zc_video_hdr_t *hdr) {
  zc_video_rx_slot_t *free_slot = NULL, *oldest = NULL;
  for (uint32_t i = 0; i < ZC_RX_SLOTS; ++i) {
    zc_video_rx_slot_t *s = &rx->slots[i];
    if (!s->used) {
      /* Never overwrite the buffer the caller still holds in rx->frame_buf. */
      if (s->buf != rx->frame_buf && !free_slot) free_slot = s;
      continue;
    }
    if (s->frame_id == hdr->frame_id) {
      if (s->total_frags == 0U) {
        /* Known so far only as a gap: this is its first datagram. */
        uint64_t first_us = s->first_us, last_nack_us = s->last_nack_us;
        uint64_t last_rx_us = s->last_rx_us;
        if (!rx_start_frame(rx, s, hdr)) return NULL;
        s->first_us = first_us;
        s->last_nack_us = last_nack_us;
        s->last_rx_us = last_rx_us;
      }
      return s;
    }
    if (s->buf != rx->frame_buf &&
        (!oldest || (int32_t)(s->frame_id - oldest->frame_id) < 0)) {
      oldest = s;
    }
  }
  if (!free_slot) {
    if (!oldest || (int32_t)(hdr->frame_id - oldest->frame_id) <= 0) return NULL;
    rx_release_slot(rx, oldest);
    free_slot = oldest;
  }
  if (!rx_start_frame(rx, free_slot, hdr)) return NULL;
  free_slot->first_us = rx->now_us;
  free_slot->last_rx_us = 0;
  free_slot->complete_us = 0;
  free_slot->last_nack_us = 0;
  return free_slot;
}

static void xor_bytes_inplace(uint8_t *dst, const uint8_t *src, size_t len) {
  size_t i = 0;
  for (; i + 8U <= len; i += 8U) {
    uint64_t a, b;
    memcpy(&a, dst + i, 8U);
    memcpy(&b, src + i, 8U);
    a ^= b;
    memcpy(dst + i, &a, 8U);
  }
  for (; i < len; ++i) {
    dst[i] ^= src[i];
  }
}

/* Solve m x m linear system over GF(2^8) to recover up to 4 erased fragments */
static bool rx_recover_cauchy(zc_video_rx_slot_t *rx, size_t frame_cap) {
  uint16_t missing[ZC_MAX_PARITY_SHARDS];
  uint8_t m = 0;
  for (uint16_t i = 0; i < rx->total_frags; ++i) {
    if (!rx->frag_present[i]) {
      if (m >= ZC_MAX_PARITY_SHARDS) return false;
      missing[m++] = i;
    }
  }
  if (m == 0) return true;
  if (rx->parity_received_count < m) return false;

  /* Fast path: single erasure with XOR parity shard 0 present.
   * Recover in O(1) directly from pre-accumulated xor_acc ^ parity_buf[0]
   * without rescanning all total_frags fragments from RAM. */
  if (m == 1U && rx->parity_present[0]) {
    uint16_t idx = missing[0];
    uint16_t flen = expected_frag_len(idx, rx->total_frags, rx->tail_len);
    if ((size_t)idx * ZC_FRAG_MTU + flen > frame_cap) return false;
    uint8_t *dst = rx->buf + (size_t)idx * ZC_FRAG_MTU;
    const uint8_t *p0 = rx->parity_buf;
    size_t k = 0;
    for (; k + 8U <= flen; k += 8U) {
      uint64_t a, b;
      memcpy(&a, rx->xor_acc + k, 8U);
      memcpy(&b, p0 + k, 8U);
      a ^= b;
      memcpy(dst + k, &a, 8U);
    }
    for (; k < flen; ++k) {
      dst[k] = (uint8_t)(rx->xor_acc[k] ^ p0[k]);
    }
    rx->frag_present[idx] = 1;
    rx->frag_lens[idx] = flen;
    rx->received_data_frags++;
    return true;
  }

  uint8_t p_used[ZC_MAX_PARITY_SHARDS];
  uint8_t pc = 0;
  for (uint8_t p = 0; p < ZC_MAX_PARITY_SHARDS && pc < m; ++p) {
    if (rx->parity_present[p]) p_used[pc++] = p;
  }
  if (pc < m) return false;

  /* Every stored parity shard was validated to this length on arrival. */
  uint16_t rec_len = (rx->total_frags > 1U) ? (uint16_t)ZC_FRAG_MTU : rx->tail_len;

  uint8_t mat[ZC_MAX_PARITY_SHARDS][ZC_MAX_PARITY_SHARDS];
  uint8_t rhs[ZC_MAX_PARITY_SHARDS][ZC_FRAG_MTU];

  for (uint8_t r = 0; r < m; ++r) {
    uint8_t p = p_used[r];
    memcpy(rhs[r], rx->parity_buf + (size_t)p * ZC_FRAG_MTU, rec_len);
    for (uint16_t i = 0; i < rx->total_frags; ++i) {
      if (rx->frag_present[i]) {
        uint8_t c = cauchy_coeff(p, i);
        rudp_gf256_xor_scaled(rhs[r], rx->buf + (size_t)i * ZC_FRAG_MTU,
                              rx->frag_lens[i], c);
      }
    }
    for (uint8_t c = 0; c < m; ++c) {
      mat[r][c] = cauchy_coeff(p, missing[c]);
    }
  }

  /* Gauss-Jordan elimination in GF(2^8) */
  for (uint8_t col = 0; col < m; ++col) {
    uint8_t piv = col;
    while (piv < m && mat[piv][col] == 0U) piv++;
    if (piv == m) return false;
    if (piv != col) {
      for (uint8_t c = 0; c < m; ++c) {
        uint8_t tmp = mat[col][c];
        mat[col][c] = mat[piv][c];
        mat[piv][c] = tmp;
      }
      for (uint16_t k = 0; k < rec_len; ++k) {
        uint8_t tmp = rhs[col][k];
        rhs[col][k] = rhs[piv][k];
        rhs[piv][k] = tmp;
      }
    }
    uint8_t inv = gf256_inv_1d(mat[col][col]);
    for (uint8_t c = 0; c < m; ++c) mat[col][c] = gf256_mul_1d(mat[col][c], inv);
    for (uint16_t k = 0; k < rec_len; ++k) rhs[col][k] = gf256_mul_1d(rhs[col][k], inv);

    for (uint8_t r = 0; r < m; ++r) {
      if (r != col && mat[r][col] != 0U) {
        uint8_t factor = mat[r][col];
        for (uint8_t c = 0; c < m; ++c) {
          mat[r][c] ^= gf256_mul_1d(factor, mat[col][c]);
        }
        rudp_gf256_xor_scaled(rhs[r], rhs[col], rec_len, factor);
      }
    }
  }

  /* Check every destination before touching the frame: recovery is all or
   * nothing. The true fragment length comes from the frame geometry, not
   * from the zero-padded parity length. */
  for (uint8_t r = 0; r < m; ++r) {
    uint16_t flen = expected_frag_len(missing[r], rx->total_frags, rx->tail_len);
    if ((size_t)missing[r] * ZC_FRAG_MTU + flen > frame_cap) return false;
  }
  for (uint8_t r = 0; r < m; ++r) {
    uint16_t idx = missing[r];
    uint16_t flen = expected_frag_len(idx, rx->total_frags, rx->tail_len);
    memcpy(rx->buf + (size_t)idx * ZC_FRAG_MTU, rhs[r], flen);
    rx->frag_present[idx] = 1;
    rx->frag_lens[idx] = flen;
    rx->received_data_frags++;
  }
  return true;
}

/* Parses and sanity-checks one datagram header via certified Lean 4 validator. */
static bool rx_parse_hdr(const uint8_t *pkt, size_t pkt_len, zc_video_hdr_t *hdr) {
  if (!hdr) return false;
  if (zc_pkt_zcv_validate_video_pkt(pkt, pkt_len) != ZC_PKT_ZCV_OK) return false;
  memcpy(hdr, pkt, sizeof(*hdr));
  return true;
}

void zc_video_rx_set_ordered(zc_video_rx_t *rx, uint64_t hold_us,
                             uint64_t nack_delay_us, uint64_t nack_interval_us) {
  if (!rx) return;
  rx->ordered = true;
  rx->allow_out_of_order = false;
  rx->hold_us = hold_us;
  rx->nack_delay_us = nack_delay_us;
  rx->nack_interval_us = nack_interval_us;
}

void zc_video_rx_tick(zc_video_rx_t *rx, uint64_t now_us) {
  if (rx) rx->now_us = now_us;
}

static zc_video_rx_slot_t *rx_find_slot(zc_video_rx_t *rx, uint32_t frame_id) {
  for (uint32_t i = 0; i < ZC_RX_SLOTS; ++i) {
    if (rx->slots[i].used && rx->slots[i].frame_id == frame_id) return &rx->slots[i];
  }
  return NULL;
}

/* Ordered mode: a datagram of frame_id shows that the frames between the
 * last one delivered and it exist. Those nothing was received of get a slot
 * without geometry, so that they are waited for and asked for too. */
static void rx_note_gap(zc_video_rx_t *rx, uint32_t frame_id) {
  if (rx->last_completed_frame_id == UINT32_MAX) return;
  int32_t ahead = (int32_t)(frame_id - rx->last_completed_frame_id);
  if (ahead <= 1 || ahead > 8) return; /* further apart: not worth holding for */
  for (uint32_t id = rx->last_completed_frame_id + 1U; id != frame_id; ++id) {
    if (rx_find_slot(rx, id)) continue;
    zc_video_rx_slot_t *fs = NULL;
    for (uint32_t i = 0; i < ZC_RX_SLOTS && !fs; ++i) {
      if (!rx->slots[i].used && rx->slots[i].buf != rx->frame_buf) fs = &rx->slots[i];
    }
    if (!fs) return;
    fs->used = true;
    fs->complete = false;
    fs->fec_used = false;
    fs->frame_id = id;
    fs->total_frags = 0;
    fs->received_data_frags = 0;
    fs->first_us = rx->now_us;
    fs->last_rx_us = 0;
    fs->complete_us = 0;
    fs->last_nack_us = 0;
  }
}

int zc_video_rx_next(zc_video_rx_t *rx, size_t *out_len, uint32_t *out_frame_id,
                     bool *out_keyframe, bool *out_fec_used) {
  if (!rx || !rx->ordered) return 0;
  for (;;) {
    zc_video_rx_slot_t *o = NULL;
    for (uint32_t i = 0; i < ZC_RX_SLOTS; ++i) {
      zc_video_rx_slot_t *s = &rx->slots[i];
      if (s->used && (!o || (int32_t)(s->frame_id - o->frame_id) < 0)) o = s;
    }
    if (!o) return 0;
    if (!o->complete) {
      /* The oldest frame is still short: everything waits for it, until
       * it has been given its time. */
      /* Counted from its last datagram: a large frame paced out at the
       * link rate legitimately takes longer than hold_us to arrive. */
      uint64_t since = (o->last_rx_us > o->first_us) ? o->last_rx_us : o->first_us;
      if (rx->now_us - since < rx->hold_us) return 0;
      rx_release_slot(rx, o);
      if (rx->last_completed_frame_id == UINT32_MAX ||
          (int32_t)(o->frame_id - rx->last_completed_frame_id) > 0) {
        rx->last_completed_frame_id = o->frame_id;
      }
      continue;
    }
    rx->frames_completed++;
    if (out_len) *out_len = (size_t)(o->total_frags - 1U) * ZC_FRAG_MTU + o->tail_len;
    if (out_frame_id) *out_frame_id = o->frame_id;
    if (out_keyframe) *out_keyframe = (o->flags & ZC_VIDEO_FLAG_KEYFRAME) != 0;
    if (out_fec_used) *out_fec_used = o->fec_used;
    uint8_t *prev_frame_buf = rx->frame_buf;
    rx->frame_buf = o->buf;
    o->used = false;
    if (prev_frame_buf && prev_frame_buf != rx->frame_buf) {
      for (uint32_t si = 0; si < ZC_RX_SLOTS; ++si) {
        if (rx->slots[si].buf == prev_frame_buf && !rx->slots[si].used) {
          rx_decommit_slot_excess(rx, &rx->slots[si], rx->slot_retain_bytes);
          break;
        }
      }
    }
    rx->recent_ids[rx->recent_pos] = o->frame_id;
    rx->recent_pos = (rx->recent_pos + 1U) % ZC_RX_RECENT;
    if (rx->recent_count < ZC_RX_RECENT) rx->recent_count++;
    rx->last_completed_frame_id = o->frame_id;
    return 1;
  }
}

size_t zc_video_rx_build_nack(zc_video_rx_t *rx, uint8_t *buf, size_t cap) {
  if (!rx || !rx->ordered || !buf || cap < ZC_NACK_HDR_SZ + 2U * ZC_NACK_MAX_FRAGS) return 0;
  for (uint32_t i = 0; i < ZC_RX_SLOTS; ++i) {
    zc_video_rx_slot_t *s = &rx->slots[i];
    if (!s->used || s->complete) continue;
    if (s->last_nack_us != 0 &&
        (rx->now_us < s->last_nack_us || rx->now_us - s->last_nack_us < rx->nack_interval_us)) {
      continue;
    }

    bool before_delay = (rx->now_us < s->first_us) || (rx->now_us - s->first_us < rx->nack_delay_us);
    bool early_nack = false;
    uint16_t upto = s->total_frags;

    if (before_delay) {
      if (s->total_frags == 0U || s->highest_frag_seen < ZC_EARLY_NACK_GAP) continue;
      uint16_t early_upto = (uint16_t)(s->highest_frag_seen - (ZC_EARLY_NACK_GAP - 1U));
      if (early_upto > s->total_frags) early_upto = s->total_frags;
      bool gap = false;
      for (uint16_t f = 0; f < early_upto && !gap; ++f) gap = !s->frag_present[f];
      if (!gap) continue;
      upto = early_upto;
      early_nack = true;
    } else {
      /* The sender paces a frame out at the link rate, so fragments past the
       * highest one seen may simply not have been sent yet. While the frame
       * keeps arriving, only the fragments it skipped are missing (reordering
       * aside); once it has been silent for nack_delay_us, everything still
       * absent is: the tail was lost, or the whole frame. */
      uint64_t last = (s->last_rx_us > s->first_us) ? s->last_rx_us : s->first_us;
      bool stalled = (rx->now_us >= last) && (rx->now_us - last >= rx->nack_delay_us);
      if (!stalled) {
        if (s->total_frags == 0U || s->highest_frag_seen == 0U) continue;
        upto = (s->highest_frag_seen < s->total_frags) ? s->highest_frag_seen : s->total_frags;
        bool gap = false;
        for (uint16_t f = 0; f < upto && !gap; ++f) gap = !s->frag_present[f];
        if (!gap) continue;
      }
    }

    uint16_t count = 0;
    uint8_t *o = buf + ZC_NACK_HDR_SZ;
    if (s->total_frags != 0U) {
      for (uint16_t f = 0; f < upto; ++f) {
        if (s->frag_present[f]) continue;
        if (count == ZC_NACK_MAX_FRAGS) {
          count = 0; /* too many to list: the whole frame */
          break;
        }
        memcpy(o + (size_t)count * 2U, &f, 2);
        count++;
      }
    }
    memcpy(buf, ZC_NACK_MAGIC, 4);
    memcpy(buf + 4, &s->frame_id, 4);
    memcpy(buf + 8, &count, 2);
    s->last_nack_us = rx->now_us ? rx->now_us : 1U;
    rx->nacks_built++;
    if (early_nack) rx->early_nacks_built++;
    return ZC_NACK_HDR_SZ + (size_t)count * 2U;
  }
  return 0;
}

int zc_video_rx_feed(zc_video_rx_t *rx, const uint8_t *pkt, size_t pkt_len,
                     size_t *out_len, uint32_t *out_frame_id,
                     bool *out_keyframe, bool *out_fec_used) {
  if (!rx || !pkt) return -1;
  zc_video_hdr_t hdr;
  if (!rx_parse_hdr(pkt, pkt_len, &hdr)) return -1;
  size_t total_frame_bytes = (size_t)(hdr.total_frags - 1U) * ZC_FRAG_MTU + hdr.tail_len;
  if (total_frame_bytes > rx->frame_cap) return -2;

  if (rx_recently_delivered(rx, hdr.frame_id)) {
    rx->dup_packets_ignored++;
    return 0;
  }
  if (!rx->allow_out_of_order && rx->last_completed_frame_id != UINT32_MAX &&
      (int32_t)(hdr.frame_id - rx->last_completed_frame_id) <= 0) {
    return 0;
  }

  if (rx->ordered) rx_note_gap(rx, hdr.frame_id);
  zc_video_rx_slot_t *s = rx_slot_for(rx, &hdr);
  if (!s) return 0;
  if (s->complete) {
    rx->dup_packets_ignored++;
    return 0;
  }

  /* All datagrams of a frame must agree on its geometry. */
  if (hdr.total_frags != s->total_frags || hdr.tail_len != s->tail_len) {
    return -1;
  }

  s->last_rx_us = rx->now_us ? rx->now_us : 1U;
  if (hdr.frag_idx < s->highest_frag_seen) {
    rx->ooo_packets_seen++;
  } else {
    s->highest_frag_seen = hdr.frag_idx;
  }

  const uint8_t *payload = pkt + sizeof(hdr);

  if (hdr.flags & ZC_VIDEO_FLAG_PARITY) {
    uint16_t parity_len = (s->total_frags > 1U) ? (uint16_t)ZC_FRAG_MTU : s->tail_len;
    if (hdr.frag_idx < hdr.total_frags ||
        hdr.frag_idx - hdr.total_frags >= ZC_MAX_PARITY_SHARDS ||
        hdr.payload_len != parity_len) {
      return -1;
    }
    uint16_t p = (uint16_t)(hdr.frag_idx - hdr.total_frags);
    if (s->parity_present[p]) {
      rx->dup_packets_ignored++;
    } else {
      memcpy(s->parity_buf + (size_t)p * ZC_FRAG_MTU, payload, hdr.payload_len);
      s->parity_lens[p] = hdr.payload_len;
      s->parity_present[p] = 1;
      s->parity_received_count++;
    }
  } else {
    if (hdr.frag_idx >= s->total_frags ||
        hdr.payload_len != expected_frag_len(hdr.frag_idx, s->total_frags,
                                             s->tail_len)) {
      return -1;
    }
    if (s->frag_present[hdr.frag_idx]) {
      rx->dup_packets_ignored++;
    } else {
      size_t dst_off = (size_t)hdr.frag_idx * ZC_FRAG_MTU;
      if (dst_off + hdr.payload_len > rx->frame_cap) return -2;
      memcpy(s->buf + dst_off, payload, hdr.payload_len);
      xor_bytes_inplace(s->xor_acc, payload, hdr.payload_len);
      s->frag_present[hdr.frag_idx] = 1;
      s->frag_lens[hdr.frag_idx] = hdr.payload_len;
      s->received_data_frags++;
    }
  }

  bool fec_used = false;
  if (s->received_data_frags < s->total_frags) {
    uint16_t missing_cnt = (uint16_t)(s->total_frags - s->received_data_frags);
    if (missing_cnt > s->parity_received_count || !rx_recover_cauchy(s, rx->frame_cap)) {
      return 0;
    }
    rx->frames_fec_recovered++;
    fec_used = true;
  }

  if (rx->ordered) {
    s->complete = true;
    s->fec_used = fec_used;
    s->complete_us = rx->now_us;
    return 0; /* handed out by zc_video_rx_next */
  }

  rx->frames_completed++;
  if (out_len) {
    *out_len = (size_t)(s->total_frags - 1U) * ZC_FRAG_MTU + s->tail_len;
  }
  if (out_frame_id) *out_frame_id = s->frame_id;
  if (out_keyframe) *out_keyframe = (s->flags & ZC_VIDEO_FLAG_KEYFRAME) != 0;
  if (out_fec_used) *out_fec_used = fec_used;

  uint8_t *prev_frame_buf = rx->frame_buf;
  rx->frame_buf = s->buf;
  s->used = false;
  if (prev_frame_buf && prev_frame_buf != rx->frame_buf) {
    for (uint32_t si = 0; si < ZC_RX_SLOTS; ++si) {
      if (rx->slots[si].buf == prev_frame_buf && !rx->slots[si].used) {
        rx_decommit_slot_excess(rx, &rx->slots[si], rx->slot_retain_bytes);
        break;
      }
    }
  }
  rx->recent_ids[rx->recent_pos] = s->frame_id;
  rx->recent_pos = (rx->recent_pos + 1U) % ZC_RX_RECENT;
  if (rx->recent_count < ZC_RX_RECENT) rx->recent_count++;
  if (rx->last_completed_frame_id == UINT32_MAX ||
      (int32_t)(s->frame_id - rx->last_completed_frame_id) > 0) {
    rx->last_completed_frame_id = s->frame_id;
  }
  if (!rx->allow_out_of_order) {
    /* Older frames can no longer be delivered in order. */
    for (uint32_t i = 0; i < ZC_RX_SLOTS; ++i) {
      zc_video_rx_slot_t *o = &rx->slots[i];
      if (o->used && (int32_t)(o->frame_id - rx->last_completed_frame_id) < 0) {
        rx_release_slot(rx, o);
      }
    }
  }
  return 1;
}

int zc_video_tx_send_zcvid_packet(zc_video_tx_t *tx, uintptr_t udp_sock,
                                    const void *dst_addr, int dst_addr_len,
                                    uint32_t pkt_seq_id, const uint8_t *pkt,
                                    size_t pkt_len, uint64_t now_us,
                                    bool apply_impair) {
  if (!tx || !pkt || pkt_len == 0) return -1;
  bool reliable = zcrudp_zcvid_route_packet(pkt, pkt_len) ==
                  ZCRUDP_ZCVID_CHAN_RELIABLE_FEC;
  /* INTRA / TILE_MV always get at least one parity shard; DELTA gets none. */
  uint8_t saved_fec = tx->fec_shards;
  tx->fec_shards = reliable ? ((saved_fec > 0) ? saved_fec : 1U) : 0U;
  int rc = zc_video_tx_send_frame(tx, udp_sock, dst_addr, dst_addr_len,
                                  pkt_seq_id, pkt, pkt_len, reliable, now_us,
                                  apply_impair);
  tx->fec_shards = saved_fec;
  return rc;
}

int zc_video_rx_feed_slice(zc_video_rx_t *rx, const uint8_t *pkt, size_t pkt_len,
                           const uint8_t **out_data, size_t *out_len,
                           uint32_t *out_frame_id, bool *out_keyframe,
                           bool *out_fec_used) {
  if (!rx || !pkt || !out_data) return -1;
  zc_video_hdr_t hdr;
  if (!rx_parse_hdr(pkt, pkt_len, &hdr)) return -1;
  size_t total_frame_bytes = (size_t)(hdr.total_frags - 1U) * ZC_FRAG_MTU + hdr.tail_len;
  if (total_frame_bytes > rx->frame_cap) return -2;
  if (hdr.total_frags == 1U && hdr.parity_count == 0U &&
      !(hdr.flags & ZC_VIDEO_FLAG_PARITY)) {
    if (hdr.frag_idx != 0U || hdr.payload_len != hdr.tail_len) return -1;
    /* Not frame_buf: a multi-fragment frame may be mid-reassembly there. */
    memcpy(rx->slice_buf, pkt + sizeof(zc_video_hdr_t), hdr.payload_len);
    *out_data = rx->slice_buf;
    if (out_len) *out_len = hdr.payload_len;
    if (out_frame_id) *out_frame_id = hdr.frame_id;
    if (out_keyframe) *out_keyframe = (hdr.flags & ZC_VIDEO_FLAG_KEYFRAME) != 0;
    if (out_fec_used) *out_fec_used = false;
    return 1;
  }
  int rc = zc_video_rx_feed(rx, pkt, pkt_len, out_len, out_frame_id,
                            out_keyframe, out_fec_used);
  *out_data = rx->frame_buf; /* the completed frame's buffer when rc == 1 */
  return rc;
}
