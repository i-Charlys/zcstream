#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#else
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

#include "gpu_pipeline_win32.h"
#include "zcrudp_video_bridge.h"
#include "zc_diag.h"
#include "zc_math_link_ctrl.h"
#include "zc_pkt_zcv_validator.h"
#include "zc_transfer_pacer.h"
#include "zpsync.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
typedef SOCKET zc_sock_t;
typedef int zc_socklen_t;
#define ZC_INVALID_SOCK INVALID_SOCKET
#define zc_closesocket(s) closesocket(s)
#define zc_sock_err() WSAGetLastError()
#ifndef WSA_FLAG_REGISTERED_IO
#define WSA_FLAG_REGISTERED_IO 0x100
#endif

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

typedef HANDLE(WINAPI *pfn_av_set_mm_t)(LPCSTR, LPDWORD);
typedef BOOL(WINAPI *pfn_av_revert_mm_t)(HANDLE);

static HMODULE g_avrt_dll = NULL;
static HANDLE g_mmcss_task = NULL;

static void enable_low_latency_thread(void) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  g_avrt_dll = LoadLibraryA("avrt.dll");
  if (g_avrt_dll) {
    pfn_av_set_mm_t fn = (pfn_av_set_mm_t)(void *)GetProcAddress(g_avrt_dll, "AvSetMmThreadCharacteristicsA");
    if (fn) {
      DWORD task_idx = 0;
      g_mmcss_task = fn("Games", &task_idx);
    }
  }
}

static void disable_low_latency_thread(void) {
  if (g_mmcss_task && g_avrt_dll) {
    pfn_av_revert_mm_t fn = (pfn_av_revert_mm_t)(void *)GetProcAddress(g_avrt_dll, "AvRevertMmThreadCharacteristics");
    if (fn) fn(g_mmcss_task);
    g_mmcss_task = NULL;
  }
  if (g_avrt_dll) {
    FreeLibrary(g_avrt_dll);
    g_avrt_dll = NULL;
  }
}

static volatile LONG g_running = 1;
static inline bool stream_keep_running(void) {
  return InterlockedCompareExchange(&g_running, 1, 1) == 1;
}
#else
typedef int zc_sock_t;
typedef socklen_t zc_socklen_t;
#define ZC_INVALID_SOCK (-1)
#define zc_closesocket(s) close(s)
#define zc_sock_err() errno

static void enable_low_latency_thread(void) {}
static void disable_low_latency_thread(void) {}
static volatile sig_atomic_t g_running = 1;
static inline bool stream_keep_running(void) {
  return g_running != 0;
}
static void zc_sleep_us(uint64_t us) {
  struct timespec ts;
  ts.tv_sec = (time_t)(us / 1000000ULL);
  ts.tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
  nanosleep(&ts, NULL);
}
static int zc_set_nonblock(zc_sock_t s) {
  int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return -1;
  return fcntl(s, F_SETFL, flags | O_NONBLOCK);
}
#endif

static FILE *g_log_file = NULL;

static void log_init(const char *role_name) {
#ifdef _WIN32
  char path[MAX_PATH];
  DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    char *slash = strrchr(path, '\\');
    if (!slash) slash = strrchr(path, '/');
    if (slash) {
      *(slash + 1) = '\0';
    } else {
      path[0] = '\0';
    }
  } else {
    path[0] = '\0';
  }
  char log_path[MAX_PATH];
  snprintf(log_path, sizeof(log_path), "%szcrudp_stream_%s.log", path, role_name);
#else
  char path[1024];
  path[0] = '\0';
#ifdef __linux__
  ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
  if (n > 0) {
    path[n] = '\0';
    char *slash = strrchr(path, '/');
    if (slash) *(slash + 1) = '\0';
    else path[0] = '\0';
  }
#endif
  char log_path[1200];
  snprintf(log_path, sizeof(log_path), "%szcrudp_stream_%s.log", path, role_name);
#endif
  g_log_file = fopen(log_path, "w");
  if (g_log_file) {
    gpu_pipeline_set_log_file(g_log_file);
    fprintf(g_log_file, "=== log started (%s) ===\n", role_name);
    fflush(g_log_file);
  }
}

static void log_out(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  fflush(stdout);
  if (g_log_file) {
    va_list ap2;
    va_start(ap2, fmt);
    vfprintf(g_log_file, fmt, ap2);
    va_end(ap2);
    fflush(g_log_file);
  }
}

static void log_err(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fflush(stderr);
  if (g_log_file) {
    va_list ap2;
    va_start(ap2, fmt);
    vfprintf(g_log_file, fmt, ap2);
    va_end(ap2);
    fflush(g_log_file);
  }
}

static bool g_stdin_is_pipe = false;

static void stdin_quit_feed_bytes(const char *buf, size_t len) {
  static char line_buf[128];
  static size_t line_len = 0U;
  for (size_t i = 0U; i < len; ++i) {
    char ch = buf[i];
    if (ch == '\n' || ch == '\r') {
      line_buf[line_len] = '\0';
      if (strcmp(line_buf, "QUIT") == 0) {
#ifdef _WIN32
        InterlockedExchange(&g_running, 0);
#else
        g_running = 0;
#endif
      }
      line_len = 0U;
    } else if (line_len + 1U < sizeof(line_buf)) {
      line_buf[line_len++] = ch;
    }
  }
}

static void poll_stdin_quit(void) {
  if (!g_stdin_is_pipe || !stream_keep_running()) return;
#ifdef _WIN32
  HANDLE h_in = GetStdHandle(STD_INPUT_HANDLE);
  if (h_in == NULL || h_in == INVALID_HANDLE_VALUE) return;
  for (;;) {
    DWORD avail = 0;
    if (!PeekNamedPipe(h_in, NULL, 0, NULL, &avail, NULL)) {
      if (GetLastError() == ERROR_BROKEN_PIPE) {
        InterlockedExchange(&g_running, 0);
      }
      break;
    }
    if (avail == 0) break;
    char tmp[128];
    DWORD to_read = (avail < sizeof(tmp)) ? avail : (DWORD)sizeof(tmp);
    DWORD nr = 0;
    if (!ReadFile(h_in, tmp, to_read, &nr, NULL)) {
      if (GetLastError() == ERROR_BROKEN_PIPE) {
        InterlockedExchange(&g_running, 0);
      }
      break;
    }
    if (nr == 0) {
      InterlockedExchange(&g_running, 0);
      break;
    }
    stdin_quit_feed_bytes(tmp, (size_t)nr);
    if (!stream_keep_running()) break;
  }
#else
  for (;;) {
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 0) <= 0) break;
    if ((pfd.revents & (POLLERR | POLLHUP)) != 0 && (pfd.revents & POLLIN) == 0) {
      g_running = 0;
      break;
    }
    if ((pfd.revents & POLLIN) == 0) break;
    char tmp[128];
    ssize_t nr = read(STDIN_FILENO, tmp, sizeof(tmp));
    if (nr <= 0) {
      if (nr == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        g_running = 0;
      }
      break;
    }
    stdin_quit_feed_bytes(tmp, (size_t)nr);
    if (!stream_keep_running()) break;
  }
#endif
}

#ifdef _WIN32
static BOOL WINAPI on_console_ctrl(DWORD ctrl_type) {
  if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
      ctrl_type == CTRL_CLOSE_EVENT) {
    InterlockedExchange(&g_running, 0);
    return TRUE;
  }
  return FALSE;
}
#else
static void on_sig_int(int sig) {
  (void)sig;
  g_running = 0;
}
#endif

typedef enum {
  ROLE_NONE = 0,
  ROLE_SENDER = 1,
  ROLE_RECEIVER = 2
} stream_role_t;

typedef enum {
  CODEC_NVENC = 0,
  CODEC_ZCVID = 1,
  CODEC_PYROWAVE = 2,
  CODEC_HEVC = 3
} stream_codec_t;

static void print_usage(const char *exe) {
  printf("Usage: %s --role <sender|receiver> [options]\n"
         "  --role <sender|receiver>  Required role\n"
         "  --list-devices            Print detected monitors, audio devices, gamepads and exit\n"
         "  --status                  Print redacted diagnostic status snapshot and exit\n"
         "  --codec <nvenc|h264|hevc|zcvid|pyrowave> Video codec (default: zcvid)\n"
         "  --host <IPv4|auto>        Sender target IP or 'auto' standby; optional target IP on receiver\n"
         "  --port <port>             UDP port (default: 9900)\n"
         "  --width <px>              Frame width (default: 1920)\n"
         "  --height <px>             Frame height (default: 1080)\n"
         "  --fps <hz>                Target frame rate (default: 120)\n"
         "  --bitrate <Mbps>          Target bandwidth / pacing ceiling (0 = auto for zcvid/pyrowave, 25 nvenc/hevc)\n"
         "  --fec <0..4>              Cauchy GF(2^8) parity shards (default: 1)\n"
         "  --host2 <IPv4>            Secondary multipath UDP destination (sender P3 Cauchy split)\n"
         "  --port2 <port>            Secondary multipath UDP port (sender/receiver Path 2)\n"
         "  --bitrate2 <Mbps>         Secondary link bandwidth ceiling (Mbps, default: primary/2)\n"
         "  --frames <N>              Stop after N frames (default: 0 = continuous)\n"
         "  --no-rio                  Disable Winsock RIO on sender\n"
         "  --psk <secret>            Enable Direct-UDP ChaCha20-Poly1305 AEAD pre-shared key\n"
         "  --pin <digits>            Alias for --psk (pairing PIN code for LAN AEAD)\n"
         "  --pacing <ultra-low|balanced|smooth> RX hold/pacing preset (default: balanced)\n"
         "  --scale <fit|stretch|fill|integer> Viewport scaling mode (default: fit)\n"
         "  --vsync <off|on|adaptive> Presentation V-Sync mode (default: off)\n"
         "  --color-range <limited|full> Color range 16-235 vs 0-255 (default: limited)\n"
         "  --match-display           Temporarily match host display resolution/Hz to stream (auto-restored)\n"
         "  --virtual-display         Attach already-installed IDD virtual display if headless\n"
         "  --hw-cursor               Transmit remote cursor shape/position on separate ZCCR channel\n"
         "  --mute-host               Mute host speakers during stream (auto-restored on exit)\n"
         "  --aec                     Enable clean-room 64-tap NLMS acoustic echo cancellation\n"
         "  --immersive               Capture OS keys (Win, Alt+Tab) when receiver window has focus\n"
         "  --no-unicode              Disable UTF-16/IME Unicode fallback injection\n"
         "  --mouse-sens <float>      Relative mouse sensitivity multiplier (0.1..5.0, default: 1.0)\n"
         "  --natural-scroll          Invert vertical & horizontal mouse wheel direction\n"
         "  --swap-meta-ctrl          Swap Left Ctrl and Left Win/Meta keys on receiver\n"
         "  --max-clients <1..4>      Co-Play max simultaneous LAN receivers (default: 1)\n"
         "  --guest-input <allow|view-only> Default HID permission for Co-Play guests (default: allow)\n"
         "  --no-mdns                 Disable RFC 6762 _zcstream._udp.local mDNS LAN responder\n"
         "  --send-file <path>        Send a file (<=16 MB) to peer Downloads/zcstream_received\n"
         "  --hud / --no-hud          Enable/disable in-stream receiver telemetry HUD (default: on)\n"
         "  --display <idx>           Display index to capture on sender (default: 0)\n"
         "  --input / --no-input      Enable/disable keyboard & mouse forwarding (default: on)\n"
         "  --mouse-mode <abs|rel>    Initial receiver mouse mode (default: abs)\n"
         "  --gamepad / --no-gamepad  Enable/disable gamepad forwarding (default: on)\n"
         "  --audio / --no-audio      Enable/disable host system audio -> client (default: on)\n"
         "  --mic / --no-mic          Enable/disable client mic -> host playback (default: off)\n"
         "  --clipboard / --no-clipboard Enable/disable bidirectional clipboard sync (default: on)\n"
         "  --fullscreen / --no-fullscreen Start receiver window in borderless/WM fullscreen (default: off)\n"
         "  --no-beacon               Disable LAN auto-discovery beacon on sender control port\n"
         "  --zcmath / --no-zcmath    Enable/disable zcmath Brualdi-Lyapunov FEC/link ctrl (default: on)\n"
         "  --zcmath-rc / --no-zcmath-rc  Enable/disable Hahn-Weil causal Zcvid QP controller (default: off)\n"
         "  --audio-out <dev>         Audio output/loopback device id/index (default: default)\n"
         "  --audio-in <dev>          Microphone input device id/index (default: default)\n"
         "  --zpsync <secret>         Enable ZPSync P2P NAT traversal with shared secret\n"
         "  --zp-peer <ip>            Optional manual peer IPv4/IPv6 (skips DHT)\n"
         "  --zp-port <port>          Optional manual peer UDP port (0 = deterministic)\n"
         "  --zp-local-port <port>    Optional local UDP port override (0 = deterministic)\n"
         "  --zp-birthday             Force Birthday Paradox CGNAT spray\n"
         "  --zp-no-sentinel          Disable Layer-3 ICMP Sentinel\n"
         "  --sim-loss <pct>          Sender drops this share of its datagrams (test)\n"
         "  --sim-burst <pct> <len>   ... and starts bursts of <len> drops (test)\n"
         "  --help                    Show this help\n",
         exe);
}

typedef struct {
  uint32_t display_idx;
  bool input_enabled;
  bool mouse_relative;
  bool gamepad_enabled;
  bool audio_enabled;
  bool mic_enabled;
  bool clipboard_enabled;
  bool fullscreen;
  bool beacon_enabled;
  bool hud_enabled;
  bool zcmath_link_ctrl;
  bool zcmath_rc;
  const char *audio_out;
  const char *audio_in;
  const char *host2;
  uint16_t port2;
  uint32_t bitrate2_mbps;
  const char *psk;
  uint8_t pacing_mode; /* 0=balanced, 1=ultra-low, 2=smooth */
  zc_scale_mode_t scale_mode;
  zc_vsync_mode_t vsync_mode;
  bool full_range;
  bool match_display;
  bool virtual_display;
  bool hw_cursor;
  bool mute_host;
  bool aec_enabled;
  bool immersive;
  bool unicode_ime;
  float mouse_sens;
  bool natural_scroll;
  bool swap_meta_ctrl;
  uint8_t max_clients;
  bool guest_input;
  bool mdns_enabled;
  const char *send_file;
} periph_opts_t;

static const char *zc_host_os_arch(void) {
#if defined(_WIN32)
#if defined(__aarch64__) || defined(_M_ARM64)
  return "windows-arm64";
#else
  return "windows-x64";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
  return "macos-arm64";
#else
  return "macos-x64";
#endif
#else
#if defined(__aarch64__)
  return "linux-arm64";
#elif defined(__riscv)
  return "linux-riscv64";
#else
  return "linux-x64";
#endif
#endif
}

static const char *zc_codec_name_str(stream_codec_t c) {
  switch (c) {
    case CODEC_NVENC: return "nvenc";
    case CODEC_HEVC: return "hevc";
    case CODEC_PYROWAVE: return "pyrowave";
    default: return "zcvid";
  }
}

typedef struct {
  const char *secret;
  const char *peer_ip;
  uint16_t peer_port;
  uint16_t local_port;
  bool force_birthday;
  bool disable_sentinel;
} zpsync_stream_opts_t;

static const char *zp_nat_name(zpsync_nat_type_e nat) {
  switch (nat) {
    case ZPSYNC_NAT_OPEN_INTERNET: return "Open Internet";
    case ZPSYNC_NAT_CONE: return "Cone NAT";
    case ZPSYNC_NAT_SYMMETRIC: return "Symmetric NAT/CGNAT";
    default: return "Unknown";
  }
}

static void zp_stream_log_cb(const char *msg, void *user) {
  (void)user;
  log_out("[ZPSYNC] %s\n", msg);
}

static int zp_connect_peer(const zpsync_stream_opts_t *opts, zpsync_result_s *out_res) {
  zpsync_config_s cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.secret = (const uint8_t *)opts->secret;
  cfg.secret_len = strlen(opts->secret);
  cfg.manual_peer_ip = (opts->peer_ip && opts->peer_ip[0] != '\0') ? opts->peer_ip : NULL;
  cfg.manual_peer_port = opts->peer_port;
  cfg.local_port_override = opts->local_port;
  cfg.disable_sentinel = opts->disable_sentinel;
  cfg.force_birthday = opts->force_birthday;
  cfg.birthday_sockets = ZPSYNC_BIRTHDAY_DEFAULT_SOCKETS;
  cfg.dht_timeout_ms = 120000U;
  cfg.punch_timeout_ms = 15000U;
  cfg.log_cb = zp_stream_log_cb;
  cfg.log_user = NULL;

  log_out("[ZPSYNC] Connecting (%s)...\n",
          cfg.manual_peer_ip ? cfg.manual_peer_ip : "Mainline DHT + STUN");
  if (zpsync_connect(&cfg, out_res) != 0) {
    log_err("[ZPSYNC] Connection failed.\n");
    return -1;
  }
  log_out("[ZPSYNC] Connected! Path=%s | NAT=%s | Family=IPv%u | Session=0x%llx | Role=%s | Ports=%u->%u | RTT=%u ms | PFS=%s\n",
          zpsync_path_name(out_res->active_path),
          zp_nat_name(out_res->local_nat),
          (unsigned)out_res->family,
          (unsigned long long)out_res->session_id,
          out_res->local_is_initiator ? "Initiator" : "Responder",
          (unsigned)out_res->local_port,
          (unsigned)out_res->peer_port,
          (unsigned)out_res->rtt_ms,
          out_res->pfs_enabled ? "X25519" : "PSK");
  log_out("[ZPSYNC] E2E Crypto: %s\n", zpsync_suite_name(out_res->active_suite));
  return 0;
}

/* Thread-safe AEAD seal/open guard shared across video, control, HID and audio threads. */
typedef struct {
  bool active;
  rudp_crypto_ctx_s *ctx;
  uint64_t rx_auth_drops;
  bool have_hs_ctx;
  uint64_t zp_session_id;
  uint64_t zp_local_nonce;
  uint8_t zp_local_eph_pub[ZPSYNC_X25519_BYTES];
  uint64_t last_ack_echo_us;
#ifdef _WIN32
  CRITICAL_SECTION mu;
#else
  pthread_mutex_t mu;
#endif
} zp_crypto_guard_t;

static void zp_guard_init(zp_crypto_guard_t *g, bool active, rudp_crypto_ctx_s *ctx) {
  memset(g, 0, sizeof(*g));
  g->active = active;
  g->ctx = ctx;
#ifdef _WIN32
  InitializeCriticalSection(&g->mu);
#else
  pthread_mutex_init(&g->mu, NULL);
#endif
}

static void zp_guard_destroy(zp_crypto_guard_t *g) {
#ifdef _WIN32
  DeleteCriticalSection(&g->mu);
#else
  pthread_mutex_destroy(&g->mu);
#endif
}

static void zp_guard_lock(zp_crypto_guard_t *g) {
#ifdef _WIN32
  EnterCriticalSection(&g->mu);
#else
  pthread_mutex_lock(&g->mu);
#endif
}

static void zp_guard_unlock(zp_crypto_guard_t *g) {
#ifdef _WIN32
  LeaveCriticalSection(&g->mu);
#else
  pthread_mutex_unlock(&g->mu);
#endif
}

static int zp_tx_seal_cb(void *user_ctx, const uint8_t *pt, size_t pt_len,
                         uint8_t *out_wire, size_t out_cap) {
  zp_crypto_guard_t *g = (zp_crypto_guard_t *)user_ctx;
  if (!g || !g->active || !g->ctx) return -1;
  zp_guard_lock(g);
  int slen = rudp_crypto_seal(g->ctx, NULL, 0, pt, pt_len, out_wire, out_cap);
  zp_guard_unlock(g);
  return slen;
}

static int zp_send_pkt(zp_crypto_guard_t *g, zc_sock_t sock, bool connected,
                       const struct sockaddr_in *dst, const uint8_t *buf, size_t len) {
  if (sock == ZC_INVALID_SOCK || !buf || len == 0U) return -1;
  if (g && g->active && g->ctx) {
    if (len > 4200U) return -1;
    uint8_t wire[4200U + RUDP_CRYPTO_OVERHEAD_BYTES];
    zp_guard_lock(g);
    int slen = rudp_crypto_seal(g->ctx, NULL, 0, buf, len, wire, sizeof(wire));
    int rc = -1;
    if (slen > 0) {
      rc = (connected || !dst)
               ? send(sock, (const char *)wire, slen, 0)
               : sendto(sock, (const char *)wire, slen, 0,
                        (const struct sockaddr *)dst, (int)sizeof(*dst));
    }
    zp_guard_unlock(g);
    return rc;
  }
  if (connected || !dst) {
    return send(sock, (const char *)buf, (int)len, 0);
  }
  return sendto(sock, (const char *)buf, (int)len, 0,
                (const struct sockaddr *)dst, (int)sizeof(*dst));
}

/* Receives next datagram; returns >0 plaintext length, 0 if discarded/handshake, -1 if socket empty/error. */
static int zp_recv_pkt(zp_crypto_guard_t *g, zc_sock_t sock, bool connected,
                       const uint8_t *zp_base_key, bool have_base_key,
                       struct sockaddr_in *out_src, zc_socklen_t *out_src_len,
                       uint8_t *out_buf, size_t out_cap) {
  uint8_t raw[4352];
  size_t raw_cap = (out_cap < sizeof(raw)) ? out_cap : sizeof(raw);
  zc_socklen_t sl = (zc_socklen_t)sizeof(*out_src);
  int rlen = connected
                 ? recv(sock, (char *)raw, (int)raw_cap, 0)
                 : recvfrom(sock, (char *)raw, (int)raw_cap, 0,
                            (struct sockaddr *)out_src, &sl);
  if (out_src_len) *out_src_len = sl;
  if (rlen <= 0) return -1;

  if (g && g->active && g->ctx) {
    if (!connected && rlen >= 7 && memcmp(raw, "ZCDISC?", 7) == 0 && (size_t)rlen <= out_cap) {
      memcpy(out_buf, raw, (size_t)rlen);
      return rlen;
    }
    zp_guard_lock(g);
    int plen = rudp_crypto_open(g->ctx, NULL, 0, raw, (size_t)rlen, out_buf, out_cap);
    zp_guard_unlock(g);
    if (plen >= 0) return plen;
    if (have_base_key && rlen == (int)ZPSYNC_HS_WIRE_BYTES) {
      zpsync_hs_msg_s hs_tmp;
      if (zpsync_hs_open(zp_base_key, raw, (size_t)rlen, &hs_tmp) == 0) {
        if (connected && g->have_hs_ctx &&
            hs_tmp.msg_type == ZPSYNC_HS_TYPE_SYN_ACK &&
            g->zp_session_id != 0ULL &&
            hs_tmp.session_id == g->zp_session_id) {
          uint64_t now_us = qpc_now_us();
          if (now_us - g->last_ack_echo_us >= 20000ULL) {
            uint8_t ack_nonce[ZPSYNC_NONCE_BYTES];
            if (zpsync_random_bytes(ack_nonce, sizeof(ack_nonce)) == 0) {
              zpsync_hs_msg_s ack_msg = {.msg_type = ZPSYNC_HS_TYPE_ACK,
                                         .flags = 0,
                                         .hop_epoch = 0,
                                         .session_id = g->zp_session_id,
                                         .peer_nonce = g->zp_local_nonce};
              memcpy(ack_msg.ephemeral_pub, g->zp_local_eph_pub,
                     ZPSYNC_X25519_BYTES);
              uint8_t ack_wire[ZPSYNC_HS_WIRE_BYTES];
              if (zpsync_hs_seal(zp_base_key, ack_nonce, &ack_msg, ack_wire,
                                 sizeof(ack_wire)) > 0) {
                (void)send(sock, (const char *)ack_wire, (int)ZPSYNC_HS_WIRE_BYTES,
                           0);
                g->last_ack_echo_us = now_us;
              }
            }
          }
        }
        return 0; /* discard residual handshake packet */
      }
    }
    /* Non-crypto plaintext fallback check: NEVER accept unencrypted video/control when ZPSync E2E is active. */
    g->rx_auth_drops++;
    return 0;
  }

  if ((size_t)rlen > out_cap) return 0;
  memcpy(out_buf, raw, (size_t)rlen);
  return rlen;
}

static gpu_pipeline_t *create_pipeline(stream_codec_t codec, uint32_t width,
                                       uint32_t height, uint32_t fps,
                                       uint32_t bitrate_bps, bool show_window,
                                       gpu_pipeline_info_t *info) {
  gpu_pipeline_t *gpu = NULL;
  int rc = 0;
  if (codec == CODEC_ZCVID) {
    rc = gpu_pipeline_create_zcvid(&gpu, width, height, fps, 6U, 4U, 256U,
                                     128U, show_window, info);
    if (rc == 0 && gpu) {
      gpu_pipeline_set_bitrate(gpu, bitrate_bps);
      gpu_pipeline_zcvid_set_packed(gpu, true);
    }
  } else if (codec == CODEC_PYROWAVE) {
    rc = gpu_pipeline_create_pyrowave(&gpu, width, height, fps, bitrate_bps,
                                      show_window, info);
  } else if (codec == CODEC_HEVC) {
    rc = gpu_pipeline_create_hevc(&gpu, width, height, fps, bitrate_bps, show_window, info);
  } else {
    rc = gpu_pipeline_create(&gpu, width, height, fps, bitrate_bps, show_window,
                             info);
  }
  if (rc != 0) {
    log_err("gpu_pipeline_create failed (%d)\n", rc);
    return NULL;
  }
  return gpu;
}

static inline void zc_atomic_store_bool_rel(
#ifdef _WIN32
    volatile LONG *flag,
#else
    bool *flag,
#endif
    bool val) {
#ifdef _WIN32
  MemoryBarrier();
  InterlockedExchange(flag, val ? 1L : 0L);
#else
  __atomic_store_n(flag, val, __ATOMIC_RELEASE);
#endif
}

static inline bool zc_atomic_load_bool_acq(
#ifdef _WIN32
    const volatile LONG *flag
#else
    const bool *flag
#endif
) {
#ifdef _WIN32
  bool v = InterlockedCompareExchange((volatile LONG *)flag, 0L, 0L) != 0L;
  MemoryBarrier();
  return v;
#else
  return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
#endif
}

static inline uint64_t zc_atomic_inc_u64(
#ifdef _WIN32
    volatile LONGLONG *v
#else
    uint64_t *v
#endif
) {
#ifdef _WIN32
  return (uint64_t)InterlockedIncrement64(v);
#else
  return __atomic_add_fetch(v, 1ULL, __ATOMIC_RELAXED);
#endif
}

static inline uint64_t zc_atomic_load_u64(
#ifdef _WIN32
    const volatile LONGLONG *v
#else
    const uint64_t *v
#endif
) {
#ifdef _WIN32
  return (uint64_t)InterlockedCompareExchange64((volatile LONGLONG *)v, 0LL, 0LL);
#else
  return __atomic_load_n(v, __ATOMIC_RELAXED);
#endif
}

static void zc_stream_send_clipboard(zp_crypto_guard_t *g, zc_sock_t sock,
                                      bool connected, const struct sockaddr_in *dst,
                                      uint32_t seq, const char *txt, size_t len) {
  if (!txt || len == 0U || sock == ZC_INVALID_SOCK) return;
  if (len <= ZC_CLIPBOARD_MAX_BYTES) {
    uint8_t cpkt[ZC_CLIPBOARD_HDR_SIZE + ZC_CLIPBOARD_MAX_BYTES];
    int cp_len = zc_clipboard_pack(seq, txt, len, cpkt, sizeof(cpkt));
    if (cp_len > 0) {
      (void)zp_send_pkt(g, sock, connected, dst, cpkt, (size_t)cp_len);
    }
    return;
  }
  if (len > ZC_CLIP_EXT_MAX_BYTES) len = ZC_CLIP_EXT_MAX_BYTES;
  uint16_t total_chunks = (uint16_t)((len + ZC_CLIP_CHUNK_MAX_PAYLOAD - 1U) /
                                     ZC_CLIP_CHUNK_MAX_PAYLOAD);
  if (total_chunks > 255U) total_chunks = 255U;
  for (uint16_t ci = 0U; ci < total_chunks; ++ci) {
    size_t off = (size_t)ci * ZC_CLIP_CHUNK_MAX_PAYLOAD;
    size_t rem = (len > off) ? (len - off) : 0U;
    uint16_t clen = (uint16_t)((rem > ZC_CLIP_CHUNK_MAX_PAYLOAD)
                                   ? ZC_CLIP_CHUNK_MAX_PAYLOAD
                                   : rem);
    uint8_t pkt[ZC_CLIP_CHUNK_HDR_SIZE + ZC_CLIP_CHUNK_MAX_PAYLOAD];
    int plen = zc_clipboard_pack_chunk(seq, (uint32_t)len, ci, total_chunks,
                                       txt + off, clen, pkt, sizeof(pkt));
    if (plen > 0) {
      (void)zp_send_pkt(g, sock, connected, dst, pkt, (size_t)plen);
    }
  }
}

static zc_transfer_pacer_t g_file_pacer = {0};

static void zc_stream_file_pace_chunk(size_t pkt_len) {
  if (pkt_len == 0U || g_file_pacer.rate_bytes_per_sec == 0ULL) return;
  uint64_t wait_ns = zc_transfer_pacer_reserve_ns(&g_file_pacer, pkt_len, qpc_now_us() * 1000ULL);
  while (wait_ns > 0ULL && stream_keep_running()) {
    uint64_t slice_ns = zc_transfer_pacer_abort_slice_ns(wait_ns);
#ifdef _WIN32
    DWORD ms = (DWORD)((slice_ns + 999999ULL) / 1000000ULL);
    Sleep(ms > 0U ? ms : 1U);
#else
    zc_sleep_us((slice_ns + 999ULL) / 1000ULL);
#endif
    wait_ns = (wait_ns > slice_ns) ? (wait_ns - slice_ns) : 0ULL;
  }
}

static int zc_stream_send_file(zp_crypto_guard_t *g, zc_sock_t sock, bool connected,
                               const struct sockaddr_in *dst, uint32_t transfer_id,
                               const char *path) {
  if (!path || !path[0] || sock == ZC_INVALID_SOCK) return -1;
  FILE *fp = fopen(path, "rb");
  if (!fp) return -1;
  if (fseek(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    return -1;
  }
  long fsz = ftell(fp);
  if (fsz < 0 || (uint64_t)fsz > ZC_FILE_MAX_BYTES || fseek(fp, 0, SEEK_SET) != 0) {
    fclose(fp);
    return -1;
  }
  uint32_t total_bytes = (uint32_t)fsz;
  char clean_name[256];
  if (zc_file_sanitize_name(path, clean_name, sizeof(clean_name)) != 0) {
    snprintf(clean_name, sizeof(clean_name), "file_%u.bin", (unsigned)transfer_id);
  }
  uint32_t n_data = (total_bytes + ZC_FILE_CHUNK_MAX_PAYLOAD - 1U) /
                    ZC_FILE_CHUNK_MAX_PAYLOAD;
  if (n_data == 0U) n_data = 1U;
  uint16_t total_chunks = (uint16_t)(1U + n_data);
  uint8_t pkt[ZC_FILE_CHUNK_HDR_SIZE + ZC_FILE_CHUNK_MAX_PAYLOAD];
  int p0 = zc_file_pack_chunk(transfer_id, total_bytes, 0U, total_chunks,
                              (const uint8_t *)clean_name,
                              (uint16_t)strlen(clean_name), pkt, sizeof(pkt));
  if (p0 > 0) {
    zc_stream_file_pace_chunk((size_t)p0);
    (void)zp_send_pkt(g, sock, connected, dst, pkt, (size_t)p0);
  }

  uint8_t buf[ZC_FILE_CHUNK_MAX_PAYLOAD];
  for (uint32_t di = 0U; di < n_data && stream_keep_running(); ++di) {
    size_t want = ZC_FILE_CHUNK_MAX_PAYLOAD;
    size_t off = (size_t)di * ZC_FILE_CHUNK_MAX_PAYLOAD;
    if (total_bytes == 0U) want = 0U;
    else if (off + want > total_bytes) want = total_bytes - off;
    size_t got = (want > 0U) ? fread(buf, 1U, want, fp) : 0U;
    int pn = zc_file_pack_chunk(transfer_id, total_bytes, (uint16_t)(1U + di),
                                total_chunks, buf, (uint16_t)got, pkt, sizeof(pkt));
    if (pn > 0) {
      zc_stream_file_pace_chunk((size_t)pn);
      (void)zp_send_pkt(g, sock, connected, dst, pkt, (size_t)pn);
    }
    if (g_file_pacer.rate_bytes_per_sec == 0ULL && (di & 15U) == 15U) {
#ifdef _WIN32
      Sleep(1);
#else
      zc_sleep_us(500ULL);
#endif
    }
  }
  fclose(fp);
  log_out("[FILE] Sent '%s' (%u bytes, %u chunks)\n",
          clean_name, (unsigned)total_bytes, (unsigned)total_chunks);
  return 0;
}

static size_t zc_pack_cursor_pkt(const zc_cursor_pkt_t *c, uint8_t *out, size_t cap) {
  if (!c || !out || c->data_len > 1024U || cap < 24U + (size_t)c->data_len) return 0U;
  memcpy(out, "ZCCR", 4);
  memcpy(out + 4, &c->seq, 4);
  memcpy(out + 8, &c->x, 4);
  memcpy(out + 12, &c->y, 4);
  memcpy(out + 16, &c->width, 2);
  memcpy(out + 18, &c->height, 2);
  out[20] = c->visible;
  out[21] = c->kind;
  memcpy(out + 22, &c->data_len, 2);
  if (c->data_len > 0U) memcpy(out + 24, c->data, c->data_len);
  return 24U + (size_t)c->data_len;
}

static bool zc_unpack_cursor_pkt(const uint8_t *buf, size_t len, zc_cursor_pkt_t *out) {
  if (!out || zc_pkt_zcv_validate_cursor(buf, len) != ZC_PKT_ZCV_OK) return false;
  memset(out, 0, sizeof(*out));
  memcpy(&out->seq, buf + 4, 4);
  memcpy(&out->x, buf + 8, 4);
  memcpy(&out->y, buf + 12, 4);
  memcpy(&out->width, buf + 16, 2);
  memcpy(&out->height, buf + 18, 2);
  out->visible = buf[20];
  out->kind = buf[21];
  memcpy(&out->data_len, buf + 22, 2);
  if (out->data_len > 0U) memcpy(out->data, buf + 24, out->data_len);
  return true;
}

static uint32_t zc_guess_local_ipv4(void) {
  zc_sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  uint32_t ip_net = htonl(0x7F000001U);
  if (s != ZC_INVALID_SOCK) {
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    dst.sin_addr.s_addr = htonl(0xC0000201U); /* TEST-NET-1, no packets sent */
    if (connect(s, (const struct sockaddr *)&dst, sizeof(dst)) == 0) {
      struct sockaddr_in loc;
      zc_socklen_t ll = (zc_socklen_t)sizeof(loc);
      if (getsockname(s, (struct sockaddr *)&loc, &ll) == 0 && loc.sin_addr.s_addr != 0U) {
        ip_net = loc.sin_addr.s_addr;
      }
    }
    zc_closesocket(s);
  }
  return ip_net;
}

static zc_sock_t zc_mdns_open_responder(void) {
  zc_sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s == ZC_INVALID_SOCK) return ZC_INVALID_SOCK;
  int reuse = 1;
  (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
  (void)setsockopt(s, SOL_SOCKET, SO_REUSEPORT, (const char *)&reuse, sizeof(reuse));
#endif
  struct sockaddr_in b;
  memset(&b, 0, sizeof(b));
  b.sin_family = AF_INET;
  b.sin_addr.s_addr = htonl(INADDR_ANY);
  b.sin_port = htons(5353U);
  if (bind(s, (const struct sockaddr *)&b, sizeof(b)) != 0) {
    zc_closesocket(s);
    return ZC_INVALID_SOCK;
  }
#ifdef IP_ADD_MEMBERSHIP
  struct ip_mreq mreq;
  memset(&mreq, 0, sizeof(mreq));
  inet_pton(AF_INET, "224.0.0.251", &mreq.imr_multiaddr);
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  (void)setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char *)&mreq, sizeof(mreq));
#endif
#ifdef _WIN32
  u_long nb = 1;
  ioctlsocket(s, FIONBIO, &nb);
#else
  zc_set_nonblock(s);
#endif
  return s;
}

/* What the receiver sends back on the control port (video port + 1):
 *   ZCSY                 its picture is out of sync: start an intra resync
 *   ZCEC [u32 words] [u32 caps]  it reads range-coded records, this many per
 *                        frame; caps bit 0: quarter-pel vectors, bit 1:
 *                        transform blocks, intra and inter (receivers that predate a feature
 *                        do not set its bit, and the sender leaves it off)
 *   ZCAC [u32 fid][u32 bytes]  ack/OWD feedback for the SCReAM/L4S pacer
 *   ZCNK id count idx..  fragments of a frame it is still missing */
typedef struct {
  zc_sock_t ctrl_sock;
  zc_sock_t tx_sock;
  zc_sock_t audio_tx_sock;
  zc_video_tx_t *tx;
  gpu_pipeline_t *gpu;
  struct sockaddr_in dst_addr;
  stream_codec_t codec;
  bool apply_impair;
  bool use_connected_sock;
  bool auto_listen;
  bool client_attached;
  bool peer_detached;
  uint64_t last_client_activity_us;
#ifdef _WIN32
  volatile LONG client_attached_atomic;
#else
  bool client_attached_atomic;
#endif
  zp_crypto_guard_t *zp_guard;
  bool peer_reads_ec;
  uint32_t peer_caps;
  uint32_t resync_kf_frames;
  uint64_t frame_send_us[256];
  uint64_t nacks_received;
  uint64_t resyncs;
  /* Adaptive FEC: legacy binary trigger when zcmath link ctrl is disabled,
   * or zcmath Brualdi-Lyapunov + Tool 8 U_G graduated equilibrium when on. */
  uint8_t fec_cfg;
  uint64_t last_loss_us;
  zc_math_link_ctrl_t math_ctrl;
  uint64_t math_wire_mark;
  uint64_t math_video_acc;
  bool math_rc_enabled;
  uint16_t last_k_src;
  uint64_t frame_period_us;
  uint32_t ge_media_budget_bps;
  /* Peripherals (HID/Gamepad/Mic injection & loopback audio counters) */
  zc_input_injector_t *inj;
  zc_audio_ring_t *mic_ring;
  uint64_t hid_events_rx;
  uint64_t gp_updates_rx;
#ifdef _WIN32
  volatile LONGLONG audio_pkts_tx;
#else
  uint64_t audio_pkts_tx;
#endif
  uint64_t mic_pkts_rx;
  /* Clipboard sync + LAN auto-discovery beacon */
  bool clipboard_enabled;
  bool beacon_enabled;
  bool zp_have_base_key;
  uint8_t zp_base_key[ZPSYNC_KEY_BYTES];
  uint16_t video_port;
  uint32_t width;
  uint32_t height;
  uint32_t fps;
  uint32_t clip_seq;
  uint64_t last_clip_poll_us;
  char *last_clip_ext;
  zc_clipboard_reasm_t clip_rx;
  zc_file_rx_t file_rx;
  zc_sock_t mdns_sock;
  bool mdns_enabled;
  bool lan_aead;
  uint8_t lan_key[RUDP_CRYPTO_KEY_BYTES];
  uint8_t max_clients;
  bool guest_input_default;
  struct {
    struct sockaddr_in addr;
    bool active;
    bool can_input;
    uint64_t last_seen_us;
    rudp_crypto_ctx_s rx_crypto;
  } guests[4];
  uint64_t rumble_tx;
  uint64_t cursor_tx;
  uint64_t files_rx;
} sender_ctrl_t;

static void sender_send_all_peers(sender_ctrl_t *c, zc_sock_t sock,
                                  const uint8_t *buf, size_t len) {
  if (!c || sock == ZC_INVALID_SOCK || !buf || len == 0U) return;
  if (c->use_connected_sock || c->max_clients <= 1U) {
    (void)zp_send_pkt(c->zp_guard, sock, c->use_connected_sock, &c->dst_addr, buf, len);
    return;
  }
  bool any_guest = false;
  for (uint8_t s = 0U; s < c->max_clients && s < 4U; ++s) {
    if (c->guests[s].active) {
      any_guest = true;
      (void)zp_send_pkt(c->zp_guard, sock, false, &c->guests[s].addr, buf, len);
    }
  }
  if (!any_guest && c->client_attached) {
    (void)zp_send_pkt(c->zp_guard, sock, false, &c->dst_addr, buf, len);
  }
}

static void sender_fanout_guests_video(sender_ctrl_t *c, uint32_t frame_id,
                                       const uint8_t *bs, size_t bs_len, bool kf) {
  if (!c || c->use_connected_sock || c->max_clients <= 1U || !bs || bs_len == 0U) return;
  uint16_t total_frags = (uint16_t)((bs_len + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU);
  if (total_frags == 0U) return;
  uint16_t tail_len = (uint16_t)(bs_len - (size_t)(total_frags - 1U) * ZC_FRAG_MTU);
  uint8_t frag_pkt[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU];
  for (uint8_t s = 1U; s < c->max_clients && s < 4U; ++s) {
    if (!c->guests[s].active) continue;
    for (uint16_t fi = 0U; fi < total_frags; ++fi) {
      uint16_t plen = (fi + 1U == total_frags) ? tail_len : (uint16_t)ZC_FRAG_MTU;
      zc_video_hdr_t hdr;
      hdr.magic = ZC_VIDEO_MAGIC;
      hdr.tail_len = tail_len;
      hdr.frame_id = frame_id;
      hdr.frag_idx = fi;
      hdr.total_frags = total_frags;
      hdr.payload_len = plen;
      hdr.flags = kf ? ZC_VIDEO_FLAG_KEYFRAME : 0U;
      hdr.parity_count = 0U;
      memcpy(frag_pkt, &hdr, sizeof(hdr));
      memcpy(frag_pkt + sizeof(hdr), bs + (size_t)fi * ZC_FRAG_MTU, plen);
      (void)zp_send_pkt(c->zp_guard, c->tx_sock, false, &c->guests[s].addr,
                        frag_pkt, sizeof(hdr) + plen);
    }
  }
}

static int sender_find_or_add_guest(sender_ctrl_t *c, const struct sockaddr_in *src,
                                    uint16_t rx_port, bool add_if_new) {
  if (!c || !src) return -1;
  uint16_t target_port_n = rx_port ? htons(rx_port) : src->sin_port;
  for (int i = 0; i < (int)c->max_clients && i < 4; ++i) {
    if (c->guests[i].active &&
        c->guests[i].addr.sin_addr.s_addr == src->sin_addr.s_addr &&
        c->guests[i].addr.sin_port == target_port_n) {
      return i;
    }
  }
  if (rx_port == 0U && !add_if_new) {
    for (int i = 0; i < (int)c->max_clients && i < 4; ++i) {
      if (c->guests[i].active &&
          c->guests[i].addr.sin_addr.s_addr == src->sin_addr.s_addr) {
        return i;
      }
    }
  }
  if (!add_if_new) return -1;
  for (int i = 0; i < (int)c->max_clients && i < 4; ++i) {
    if (!c->guests[i].active) {
      c->guests[i].addr = *src;
      c->guests[i].addr.sin_port = target_port_n;
      c->guests[i].active = true;
      c->guests[i].can_input = (i == 0) ? true : c->guest_input_default;
      c->guests[i].last_seen_us = qpc_now_us();
      if (c->lan_aead) {
        (void)rudp_crypto_init(&c->guests[i].rx_crypto, c->lan_key,
                               0x5A434C414E50534BULL, 1U);
      }
      return i;
    }
  }
  return -1;
}

static void sender_rumble_cb(const zc_rumble_event_t *rb, void *ud) {
  sender_ctrl_t *c = (sender_ctrl_t *)ud;
  if (!c || !rb || c->tx_sock == ZC_INVALID_SOCK ||
      !zc_atomic_load_bool_acq(&c->client_attached_atomic)) {
    return;
  }
  uint8_t pkt[ZC_RUMBLE_PKT_SIZE];
  if (zc_rumble_pack(rb, pkt) != (int)ZC_RUMBLE_PKT_SIZE) return;
  const struct sockaddr_in *dst = &c->dst_addr;
  if (!c->use_connected_sock && rb->index < 4U && c->guests[rb->index].active) {
    dst = &c->guests[rb->index].addr;
  }
  (void)zp_send_pkt(c->zp_guard, c->tx_sock, c->use_connected_sock, dst, pkt, sizeof(pkt));
  c->rumble_tx++;
}

#define ZCVID_FEC_QUIET_US 2000000ULL

static void sender_note_loss(sender_ctrl_t *c, uint32_t lost_frags) {
  uint64_t now_us = qpc_now_us();
  c->last_loss_us = now_us;
  zc_video_tx_on_nack(c->tx, lost_frags);
  zc_video_tx_mp_feedback(c->tx, 0U, 10U, true, (uint32_t)(now_us / 1000ULL));
  if (c->math_ctrl.enabled) {
    zc_math_link_ctrl_on_nack(&c->math_ctrl, lost_frags, now_us);
    return;
  }
  if (c->tx->fec_shards != c->fec_cfg) {
    c->tx->fec_shards = c->fec_cfg;
    log_out("[SENDER] loss reported: FEC on (%u parity shard%s per frame)\n",
            (unsigned)c->fec_cfg, c->fec_cfg > 1U ? "s" : "");
  }
}

static void sender_fec_tick(sender_ctrl_t *c, size_t video_bytes_sent) {
  if (c->math_ctrl.enabled) {
    uint64_t now_us = qpc_now_us();
    c->math_video_acc += (uint64_t)video_bytes_sent;
    uint64_t wire_delta = (c->tx->bytes_sent >= c->math_wire_mark)
                              ? (c->tx->bytes_sent - c->math_wire_mark)
                              : 0ULL;
    uint8_t next_fec = c->tx->fec_shards;
    (void)zc_math_link_ctrl_step(&c->math_ctrl, now_us, c->tx->packets_sent,
                                 wire_delta, c->math_video_acc, &next_fec);
    if (c->tx->ge_est.total_pkts >= 16ULL) {
      rudp_fec_alloc_plan_s ge_plan;
      uint16_t k_src = c->last_k_src ? c->last_k_src : 16U;
      uint64_t ddl = c->frame_period_us ? c->frame_period_us : 8333ULL;
      if (zc_video_tx_recommend_fec_closed_loop(c->tx, 0U, k_src, ddl,
                                                1073742U /* 1e-3 */,
                                                ZC_MAX_PARITY_SHARDS,
                                                &ge_plan) == 0) {
        if (c->tx->ge_est.p_loss_ppm > 0U && ge_plan.r_parity > next_fec) {
          uint16_t cap = c->math_ctrl.fec_max;
          if (cap > ZC_MAX_PARITY_SHARDS) cap = ZC_MAX_PARITY_SHARDS;
          next_fec = (uint8_t)((ge_plan.r_parity <= cap) ? ge_plan.r_parity : cap);
        }
        if (ge_plan.media_budget_bps > 0U &&
            ge_plan.media_budget_bps <= (UINT32_MAX / 8U)) {
          c->ge_media_budget_bps = ge_plan.media_budget_bps * 8U;
        }
      }
    }
    if (wire_delta >= 4096ULL) {
      c->math_wire_mark = c->tx->bytes_sent;
      c->math_video_acc = 0ULL;
    }
    if (next_fec != c->tx->fec_shards) {
      c->tx->fec_shards = next_fec;
      log_out("[ZCMATH] FEC -> %u/%u shards (loss=%.2f%%, U_G certs=%llu)\n",
              (unsigned)next_fec, (unsigned)c->math_ctrl.fec_max,
              c->math_ctrl.loss_ewma * 100.0,
              (unsigned long long)c->math_ctrl.ug_cert_total);
    }
    return;
  }
  if (c->tx->fec_shards != 0U && qpc_now_us() - c->last_loss_us > ZCVID_FEC_QUIET_US) {
    c->tx->fec_shards = 0U;
    log_out("[SENDER] no loss for %llu s: FEC off\n",
            (unsigned long long)(ZCVID_FEC_QUIET_US / 1000000ULL));
  }
}

static void sender_audio_pkt_cb(const uint8_t *pkt, size_t pkt_len, void *ud) {
  sender_ctrl_t *c = (sender_ctrl_t *)ud;
  if (!c || c->audio_tx_sock == ZC_INVALID_SOCK ||
      !zc_atomic_load_bool_acq(&c->client_attached_atomic)) {
    return;
  }
  sender_send_all_peers(c, c->audio_tx_sock, pkt, pkt_len);
  (void)zc_atomic_inc_u64(&c->audio_pkts_tx);
}

static void sender_poll_ctrl(sender_ctrl_t *c) {
  if (!c->use_connected_sock && c->beacon_enabled && c->mdns_enabled &&
      c->mdns_sock != ZC_INVALID_SOCK) {
    uint8_t mbuf[1500];
    struct sockaddr_in msrc;
    zc_socklen_t mlen_addr = (zc_socklen_t)sizeof(msrc);
    int mr = recvfrom(c->mdns_sock, (char *)mbuf, sizeof(mbuf), 0,
                      (struct sockaddr *)&msrc, &mlen_addr);
    if (mr > 0 && zc_mdns_parse_query(mbuf, (size_t)mr) == 1) {
      char hname[64] = "zcstream-host";
      (void)gethostname(hname, sizeof(hname) - 1U);
      hname[sizeof(hname) - 1U] = '\0';
      char txt[128];
      snprintf(txt, sizeof(txt), "codec=%s;res=%ux%u;fps=%u",
               zc_codec_name_str(c->codec), (unsigned)c->width,
               (unsigned)c->height, (unsigned)c->fps);
      uint8_t rsp[512];
      int rlen = zc_mdns_build_response(hname, zc_guess_local_ipv4(),
                                        c->video_port, txt, rsp, sizeof(rsp));
      if (rlen > 0) {
        struct sockaddr_in mdst;
        memset(&mdst, 0, sizeof(mdst));
        mdst.sin_family = AF_INET;
        mdst.sin_port = htons(5353U);
        inet_pton(AF_INET, "224.0.0.251", &mdst.sin_addr);
        (void)sendto(c->mdns_sock, (const char *)rsp, rlen, 0,
                     (const struct sockaddr *)&mdst, (int)sizeof(mdst));
      }
    }
  }
  if (c->ctrl_sock == ZC_INVALID_SOCK) return;
  uint8_t cbuf[4352];
  bool sync_req = false;
  for (;;) {
    if (c->use_connected_sock) {
#ifdef _WIN32
      WSAPOLLFD pfd = {0};
      pfd.fd = c->ctrl_sock;
      pfd.events = POLLRDNORM;
      if (WSAPoll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLRDNORM)) break;
#else
      struct pollfd pfd;
      pfd.fd = c->ctrl_sock;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) break;
#endif
    }
    struct sockaddr_in src_addr;
    memset(&src_addr, 0, sizeof(src_addr));
    zc_socklen_t src_len = (zc_socklen_t)sizeof(src_addr);
    int clen = -1;
    if (!c->use_connected_sock && c->lan_aead && c->max_clients > 1U) {
      uint8_t raw[4352];
      zc_socklen_t sl = (zc_socklen_t)sizeof(src_addr);
      int rlen = recvfrom(c->ctrl_sock, (char *)raw, sizeof(raw), 0,
                          (struct sockaddr *)&src_addr, &sl);
      src_len = sl;
      if (rlen < 0) break;
      if (rlen >= 7 && memcmp(raw, "ZCDISC?", 7) == 0 && (size_t)rlen <= sizeof(cbuf)) {
        memcpy(cbuf, raw, (size_t)rlen);
        clen = rlen;
      } else {
        int slot = sender_find_or_add_guest(c, &src_addr, 0U, false);
        if (slot >= 1) {
          clen = rudp_crypto_open(&c->guests[slot].rx_crypto, NULL, 0,
                                  raw, (size_t)rlen, cbuf, sizeof(cbuf));
        } else {
          zp_guard_lock(c->zp_guard);
          clen = rudp_crypto_open(c->zp_guard->ctx, NULL, 0,
                                  raw, (size_t)rlen, cbuf, sizeof(cbuf));
          zp_guard_unlock(c->zp_guard);
        }
        if (clen < 0) {
          c->zp_guard->rx_auth_drops++;
          continue;
        }
      }
    } else {
      clen = zp_recv_pkt(c->zp_guard, c->ctrl_sock, c->use_connected_sock,
                         c->zp_base_key, c->zp_have_base_key,
                         &src_addr, &src_len, cbuf, sizeof(cbuf));
    }
    if (clen < 0) break;
    if (clen < 4) continue;
    if (!c->use_connected_sock && c->beacon_enabled && clen >= 7 &&
        memcmp(cbuf, "ZCDISC?", 7) == 0 && src_len == (zc_socklen_t)sizeof(src_addr)) {
      char hname[96] = "zcstream-host";
      if (gethostname(hname, sizeof(hname) - 1U) != 0 || hname[0] == '\0') {
        snprintf(hname, sizeof(hname), "zcstream-host");
      }
      hname[sizeof(hname) - 1U] = '\0';
      for (char *q = hname; *q; ++q) {
        if (*q == '|' || *q == '\r' || *q == '\n') *q = '_';
      }
      char rsp[256];
      int rlen = snprintf(rsp, sizeof(rsp), "ZCHOST|%s|%s|%s|%u|%u|%u|%u",
                          hname, zc_host_os_arch(), zc_codec_name_str(c->codec),
                          (unsigned)c->width, (unsigned)c->height,
                          (unsigned)c->fps, (unsigned)c->video_port);
      if (rlen > 0 && rlen < (int)sizeof(rsp)) {
        sendto(c->ctrl_sock, rsp, rlen, 0, (const struct sockaddr *)&src_addr, (int)src_len);
      }
      continue;
    }
    if (!c->use_connected_sock && memcmp(cbuf, "ZCHI", 4) == 0 &&
        zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK &&
        src_len == (zc_socklen_t)sizeof(src_addr)) {
      uint16_t rx_port = 0;
      memcpy(&rx_port, cbuf + 4, 2);
      if (rx_port == 0U) rx_port = c->video_port;
      int gslot = sender_find_or_add_guest(c, &src_addr, rx_port, true);
      if (gslot >= 0) {
        c->guests[gslot].last_seen_us = qpc_now_us();
      }
      if (gslot <= 0) {
        c->dst_addr = src_addr;
        c->dst_addr.sin_port = htons(rx_port);
      }
      c->last_client_activity_us = qpc_now_us();
      if (!c->client_attached) {
        c->client_attached = true;
        zc_atomic_store_bool_rel(&c->client_attached_atomic, true);
        c->resync_kf_frames = 4U;
        if (c->codec == CODEC_ZCVID) gpu_pipeline_zcvid_request_keyframe(c->gpu);
        char ip_s[64] = "client";
        inet_ntop(AF_INET, &src_addr.sin_addr, ip_s, sizeof(ip_s));
        log_out("[SENDER] Client #%d attached: %s:%u%s\n",
                (gslot >= 0) ? (gslot + 1) : 1, ip_s, (unsigned)rx_port,
                c->lan_aead ? " (ChaCha20-Poly1305)" : "");
      } else if (gslot > 0) {
        c->resync_kf_frames = 4U;
        if (c->codec == CODEC_ZCVID) gpu_pipeline_zcvid_request_keyframe(c->gpu);
      }
      (void)zp_send_pkt(c->zp_guard, c->ctrl_sock, false, &src_addr,
                        (const uint8_t *)"ZCHB", 4U);
      continue;
    }
    if (memcmp(cbuf, "ZCPK", 4) == 0 &&
        zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      c->last_client_activity_us = qpc_now_us();
      if (c->use_connected_sock) {
        (void)zp_send_pkt(c->zp_guard, c->ctrl_sock, true, NULL, cbuf, 12U);
      } else {
        (void)zp_send_pkt(c->zp_guard, c->ctrl_sock, false, &src_addr, cbuf, 12U);
      }
      continue;
    }
    if (memcmp(cbuf, "ZCPM", 4) == 0 &&
        zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      uint8_t slot = cbuf[4];
      bool allow = (cbuf[5] != 0U);
      if (slot > 0U && slot < 4U) {
        c->guests[slot].can_input = allow;
        log_out("[CO-PLAY] Guest #%u input -> %s\n", (unsigned)(slot + 1U),
                allow ? "ALLOW" : "VIEW-ONLY");
      }
      continue;
    }
    if (memcmp(cbuf, "ZCBY", 4) == 0 &&
        zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      int gslot = (!c->use_connected_sock && c->max_clients > 1U)
                      ? sender_find_or_add_guest(c, &src_addr, 0U, false)
                      : 0;
      if (gslot > 0) {
        c->guests[gslot].active = false;
        log_out("[CO-PLAY] Guest #%d detached\n", gslot + 1);
      } else if (c->auto_listen && c->client_attached) {
        c->client_attached = false;
        zc_atomic_store_bool_rel(&c->client_attached_atomic, false);
        for (int i = 0; i < 4; ++i) c->guests[i].active = false;
        if (c->inj) zc_input_injector_release_all(c->inj);
        log_out("[SENDER] Client detached — returning to standby\n");
      } else if (c->use_connected_sock && !c->peer_detached) {
        c->peer_detached = true;
        c->client_attached = false;
        zc_atomic_store_bool_rel(&c->client_attached_atomic, false);
        if (c->inj) zc_input_injector_release_all(c->inj);
        log_out("[SENDER] ZPSync peer detached (ZCBY) — stopping session\n");
      }
      continue;
    }
    if (memcmp(cbuf, "ZCPG", 4) == 0 &&
        zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      c->last_client_activity_us = qpc_now_us();
      memcpy(cbuf, "ZCPN", 4);
      if (c->use_connected_sock) {
        (void)zp_send_pkt(c->zp_guard, c->ctrl_sock, true, NULL, cbuf, 12U);
      } else {
        struct sockaddr_in pong_dst = src_addr;
        if (pong_dst.sin_family != AF_INET) {
          pong_dst = c->dst_addr;
        }
        (void)zp_send_pkt(NULL, c->ctrl_sock, false, &pong_dst, cbuf, 12U);
      }
      continue;
    }
    if (memcmp(cbuf, "ZCMO", 4) == 0 &&
        zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      uint32_t disp = 0U;
      memcpy(&disp, cbuf + 4, 4);
      c->last_client_activity_us = qpc_now_us();
      if (gpu_pipeline_switch_display(c->gpu, disp) == 0) {
        if (c->inj) zc_input_injector_set_display(c->inj, disp);
        c->resync_kf_frames = 4U;
        if (c->codec == CODEC_ZCVID) gpu_pipeline_zcvid_request_keyframe(c->gpu);
        log_out("[SENDER] Switched capture display to #%u\n", (unsigned)disp);
      }
      continue;
    }
    if (!c->client_attached) continue;
    if (memcmp(cbuf, ZC_CLIPBOARD_MAGIC, 4) == 0) {
      if (zc_pkt_zcv_validate_clipboard(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
        c->last_client_activity_us = qpc_now_us();
        if (c->clipboard_enabled && c->last_clip_ext) {
          uint32_t cseq = 0;
          char ctxt[ZC_CLIPBOARD_MAX_BYTES + 1U];
          if (zc_clipboard_unpack(cbuf, (size_t)clen, &cseq, ctxt, sizeof(ctxt)) >= 0 &&
              ctxt[0] != '\0' && strcmp(ctxt, c->last_clip_ext) != 0) {
            snprintf(c->last_clip_ext, ZC_CLIP_EXT_MAX_BYTES + 1U, "%s", ctxt);
            (void)zc_clipboard_set_text(ctxt);
          }
        }
      }
      continue;
    }
    if (memcmp(cbuf, ZC_CLIP_CHUNK_MAGIC, 4) == 0) {
      if (zc_pkt_zcv_validate_clip_chunk(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
        c->last_client_activity_us = qpc_now_us();
        if (c->clipboard_enabled && c->last_clip_ext) {
          uint32_t cseq = 0U;
          const char *ctxt = NULL;
          size_t clen_ext = 0U;
          if (zc_clipboard_reasm_feed(&c->clip_rx, cbuf, (size_t)clen,
                                      &cseq, &ctxt, &clen_ext) == 1 &&
              ctxt && ctxt[0] != '\0' && strcmp(ctxt, c->last_clip_ext) != 0) {
            snprintf(c->last_clip_ext, ZC_CLIP_EXT_MAX_BYTES + 1U, "%s", ctxt);
            (void)zc_clipboard_set_text(ctxt);
          }
        }
      }
      continue;
    }
    if (memcmp(cbuf, ZC_FILE_CHUNK_MAGIC, 4) == 0) {
      if (zc_pkt_zcv_validate_file_chunk(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
        c->last_client_activity_us = qpc_now_us();
        char saved[768];
        if (zc_file_rx_feed(&c->file_rx, cbuf, (size_t)clen, NULL, saved, sizeof(saved)) == 1) {
          c->files_rx++;
          log_out("[FILE] Received '%s'\n", saved);
        }
      }
      continue;
    }
    if (memcmp(cbuf, ZC_INPUT_MAGIC, 4) == 0) {
      if (zc_pkt_zcv_validate_input(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
        c->last_client_activity_us = qpc_now_us();
        int gslot = (!c->use_connected_sock && c->max_clients > 1U)
                        ? sender_find_or_add_guest(c, &src_addr, 0U, false)
                        : 0;
        if (gslot >= 0) c->guests[gslot].last_seen_us = qpc_now_us();
        bool allowed = (gslot <= 0) ? true : c->guests[gslot].can_input;
        zc_input_event_t ev;
        if (allowed && c->inj && zc_input_unpack(cbuf, (size_t)clen, &ev) == 0) {
          if (zc_input_injector_apply_input(c->inj, &ev) == 0) c->hid_events_rx++;
        }
      }
      continue;
    } else if (memcmp(cbuf, ZC_GAMEPAD_MAGIC, 4) == 0) {
      if (zc_pkt_zcv_validate_gamepad(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
        c->last_client_activity_us = qpc_now_us();
        int gslot = (!c->use_connected_sock && c->max_clients > 1U)
                        ? sender_find_or_add_guest(c, &src_addr, 0U, false)
                        : 0;
        if (gslot >= 0) c->guests[gslot].last_seen_us = qpc_now_us();
        zc_gamepad_state_t gp;
        if (c->inj && zc_gamepad_unpack(cbuf, (size_t)clen, &gp) == 0) {
          if (gslot > 0 && c->guests[gslot].can_input) gp.index = (uint8_t)gslot;
          if ((gslot <= 0 || c->guests[gslot].can_input) &&
              zc_input_injector_apply_gamepad(c->inj, &gp) == 0) {
            c->gp_updates_rx++;
          }
        }
      }
      continue;
    } else if (memcmp(cbuf, ZC_AUDIO_MIC_MAGIC, 4) == 0) {
      if (zc_pkt_zcv_validate_audio(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
        c->last_client_activity_us = qpc_now_us();
        if (c->mic_ring) {
          int16_t pcm[ZC_AUDIO_FRAME_SAMPLES * 2U];
          zc_audio_hdr_t ah;
          int n = zc_audio_decode_packet(cbuf, (size_t)clen, &ah, pcm,
                                         ZC_AUDIO_FRAME_SAMPLES * 2U);
          if (n > 0) {
            zc_audio_ring_push(c->mic_ring, pcm, (size_t)n * ah.channels);
            c->mic_pkts_rx++;
          }
        }
      }
      continue;
    }
    if (memcmp(cbuf, "ZCSY", 4) == 0 &&
        zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      c->last_client_activity_us = qpc_now_us();
      sync_req = true;
    } else if (memcmp(cbuf, "ZCAC", 4) == 0 &&
               zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      c->last_client_activity_us = qpc_now_us();
      uint32_t ack_fid = 0, ack_bytes = 0;
      memcpy(&ack_fid, cbuf + 4, 4);
      memcpy(&ack_bytes, cbuf + 8, 4);
      uint64_t sent_us = c->frame_send_us[ack_fid & 255U];
      uint64_t now_us = qpc_now_us();
      if (sent_us != 0ULL && now_us >= sent_us && ack_bytes > 0U) {
        uint32_t owd_us = (uint32_t)((now_us - sent_us) / 2ULL);
        if (owd_us == 0U) owd_us = 1U;
        zc_video_tx_on_ack_at(c->tx, now_us, owd_us, ack_bytes, 0U);
        uint32_t rtt_ms = (owd_us * 2U + 500U) / 1000U;
        if (rtt_ms == 0U) rtt_ms = 1U;
        zc_video_tx_mp_feedback(c->tx, 0U, rtt_ms, false,
                                (uint32_t)(now_us / 1000ULL));
        zc_math_link_ctrl_on_rtt(&c->math_ctrl, (double)owd_us / 500.0);
      }
    } else if (memcmp(cbuf, "ZCEC", 4) == 0 && c->codec == CODEC_ZCVID &&
               zc_pkt_zcv_validate_live_ctrl(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      c->last_client_activity_us = qpc_now_us();
      uint32_t limit = 0;
      memcpy(&limit, cbuf + 4, 4);
      gpu_pipeline_zcvid_set_entropy_limit(c->gpu, limit);
      uint32_t caps = 0;
      if (clen >= 12) memcpy(&caps, cbuf + 8, 4);
      if (caps != c->peer_caps) {
        uint32_t downgraded = c->peer_caps & ~caps;
        c->peer_caps = caps;
        gpu_pipeline_zcvid_set_qpel(c->gpu, (caps & 1U) != 0U);
        gpu_pipeline_zcvid_set_transform(c->gpu, (caps & 2U) != 0U);
        gpu_pipeline_zcvid_set_transform_inter(c->gpu, (caps & 2U) != 0U);
        gpu_pipeline_zcvid_set_dct8(c->gpu, (caps & 8U) != 0U);
        gpu_pipeline_zcvid_set_mv16(c->gpu, (caps & 16U) != 0U);
        gpu_pipeline_zcvid_set_zcrb(c->gpu, (caps & 32U) != 0U);
        /* Legacy receivers with bit 1 (transform) but without bit 2 (CABAC v3/v4)
         * still decode plain-packed class 8 cleanly when entropy coding is off. */
        bool allow_ec = ((caps & 2U) == 0U) || ((caps & 4U) != 0U);
        gpu_pipeline_zcvid_set_entropy(c->gpu, allow_ec);
        if (downgraded != 0U) {
          /* Any prior frames sent using a capability the peer lacks (e.g. DCT8 v4
           * to a legacy v3 peer) were rejected; force an immediate clean keyframe. */
          c->resync_kf_frames = 4U;
          gpu_pipeline_zcvid_request_keyframe(c->gpu);
        }
        log_out("[SENDER] receiver decodes quarter-pel: %s, transform: %s, tq-ec-v3: %s, dct8-v4: %s, mv16: %s, zcrb: %s\n",
                (caps & 1U) ? "on" : "off", (caps & 2U) ? "on" : "off",
                (caps & 4U) ? "on" : "off", (caps & 8U) ? "on" : "off",
                (caps & 16U) ? "on" : "off", (caps & 32U) ? "on" : "off");
      }
      if (!c->peer_reads_ec) {
        c->peer_reads_ec = true;
        bool allow_ec = ((caps & 2U) == 0U) || ((caps & 4U) != 0U);
        gpu_pipeline_zcvid_set_entropy(c->gpu, allow_ec);
        log_out("[SENDER] receiver accepts range-coded records: %s\n",
                allow_ec ? "enabled" : "plain-packed fallback (legacy peer)");
      }
    } else if (memcmp(cbuf, ZC_NACK_MAGIC, 4) == 0 &&
               zc_pkt_zcv_validate_nack(cbuf, (size_t)clen) == ZC_PKT_ZCV_OK) {
      c->last_client_activity_us = qpc_now_us();
      uint32_t frame_id = 0;
      uint16_t count = 0;
      memcpy(&frame_id, cbuf + 4, 4);
      memcpy(&count, cbuf + 8, 2);
      uint16_t frags[ZC_NACK_MAX_FRAGS];
      if (count > 0U) memcpy(frags, cbuf + ZC_NACK_HDR_SZ, (size_t)count * 2U);
      c->nacks_received++;
      sender_note_loss(c, count ? (uint32_t)count : 1U);
      /* No delay sample from a frame that needed a retransmission (Karn):
       * its ack comes after the recovery, which is not queueing delay. */
      c->frame_send_us[frame_id & 255U] = 0ULL;
      zc_video_tx_resend(c->tx, (uintptr_t)c->tx_sock,
                         c->use_connected_sock ? NULL : (const struct sockaddr *)&c->dst_addr,
                         c->use_connected_sock ? 0 : (int)sizeof(c->dst_addr),
                         frame_id, frags, count,
                         qpc_now_us(), c->apply_impair);
    }
  }
  if (sync_req) sender_note_loss(c, 1U);
  if (sync_req && c->codec == CODEC_ZCVID) {
    c->resyncs++;
    c->resync_kf_frames = 4U;
    gpu_pipeline_zcvid_request_keyframe(c->gpu);
  }
}

static void sender_pace_wait_cb(void *ud, uint32_t wait_us) {
  (void)wait_us;
  sender_ctrl_t *c = (sender_ctrl_t *)ud;
  if (c) sender_poll_ctrl(c);
}

static int run_sender(stream_codec_t codec, const char *host, uint16_t port,
                      uint32_t width, uint32_t height, uint32_t fps,
                      uint32_t bitrate_bps, uint8_t fec_shards,
                      uint64_t max_frames, bool use_rio,
                      const zc_net_impair_t *sim,
                      const zpsync_stream_opts_t *zp_opts,
                      const periph_opts_t *periph) {
  zc_display_guard_t disp_guard;
  memset(&disp_guard, 0, sizeof(disp_guard));
  uint32_t eff_display = periph->display_idx;
  if (periph->virtual_display) {
    if (zc_display_attach_virtual_if_present(&disp_guard, width, height, fps, &eff_display) == 0) {
      log_out("[DISPLAY] Virtual IDD display active at index %u (%ux%u@%uHz)\n",
              (unsigned)eff_display, (unsigned)width, (unsigned)height, (unsigned)fps);
    }
  }
  if (periph->match_display) {
    if (zc_display_match_resolution(&disp_guard, eff_display, width, height, fps) == 0) {
      log_out("[DISPLAY] Matched display #%u to %ux%u@%uHz (restores on exit)\n",
              (unsigned)eff_display, (unsigned)width, (unsigned)height, (unsigned)fps);
    }
  }
  gpu_pipeline_set_display_index(eff_display);
  {
    const char *no_wl = getenv("ZC_NO_WAYLAND_CAPTURE");
    gpu_pipeline_set_wayland_capture(!no_wl || no_wl[0] == '\0' || no_wl[0] == '0');
  }
  gpu_pipeline_info_t info;
  gpu_pipeline_t *gpu =
      create_pipeline(codec, width, height, fps, bitrate_bps, false, &info);
  if (!gpu) {
    zc_display_restore(&disp_guard);
    return 1;
  }
  if (periph->hw_cursor) {
    gpu_pipeline_set_separate_cursor(gpu, true);
  }

  bool zp_active = (zp_opts && zp_opts->secret && zp_opts->secret[0] != '\0');
  bool lan_aead = (!zp_active && periph->psk && periph->psk[0] != '\0');
  bool auto_listen = (!zp_active &&
                      (!host || host[0] == '\0' || strcmp(host, "auto") == 0 ||
                       strcmp(host, "listen") == 0 || strcmp(host, "0.0.0.0") == 0));
  zpsync_result_s zp_res;
  memset(&zp_res, 0, sizeof(zp_res));
  zp_crypto_guard_t zp_guard;
  zp_guard_init(&zp_guard, false, NULL);
  rudp_crypto_ctx_s lan_crypto;
  uint8_t lan_key[RUDP_CRYPTO_KEY_BYTES];
  memset(&lan_crypto, 0, sizeof(lan_crypto));
  memset(lan_key, 0, sizeof(lan_key));
  if (lan_aead) {
    if (zpsync_derive_session_key((const uint8_t *)periph->psk, strlen(periph->psk), lan_key) == 0 &&
        rudp_crypto_init(&lan_crypto, lan_key, 0x5A434C414E50534BULL, 1U) == 0) {
      zp_guard.active = true;
      zp_guard.ctx = &lan_crypto;
    } else {
      lan_aead = false;
    }
  }

  struct sockaddr_in dst_addr;
  memset(&dst_addr, 0, sizeof(dst_addr));
  zc_sock_t tx_sock = ZC_INVALID_SOCK;
  bool rio_enabled = false;

  if (zp_active) {
    if (zp_connect_peer(zp_opts, &zp_res) != 0) {
      zp_guard_destroy(&zp_guard);
      gpu_pipeline_destroy(gpu);
      return 1;
    }
    tx_sock = (zc_sock_t)zp_res.sock;
    zp_guard.active = true;
    zp_guard.ctx = &zp_res.crypto;
    zp_guard.have_hs_ctx = true;
    zp_guard.zp_session_id = zp_res.session_id;
    zp_guard.zp_local_nonce = zp_res.local_nonce;
    memcpy(zp_guard.zp_local_eph_pub, zp_res.local_eph_pub,
           ZPSYNC_X25519_BYTES);
    int sndbuf = 8 * 1024 * 1024;
    int rcvbuf = 8 * 1024 * 1024;
    setsockopt(tx_sock, SOL_SOCKET, SO_SNDBUF, (const char *)&sndbuf, sizeof(sndbuf));
    setsockopt(tx_sock, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
    use_rio = false;
  } else {
    dst_addr.sin_family = AF_INET;
    dst_addr.sin_port = htons(port);
    if (!auto_listen && inet_pton(AF_INET, host, &dst_addr.sin_addr) != 1) {
      fprintf(stderr, "Invalid --host IPv4 address: %s\n", host);
      zp_guard_destroy(&zp_guard);
      gpu_pipeline_destroy(gpu);
      return 1;
    }

#ifdef _WIN32
    if (use_rio && !auto_listen) {
      tx_sock = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0,
                           WSA_FLAG_REGISTERED_IO);
      if (tx_sock != ZC_INVALID_SOCK) {
        int sndbuf = 8 * 1024 * 1024;
        setsockopt(tx_sock, SOL_SOCKET, SO_SNDBUF, (const char *)&sndbuf,
                   sizeof(sndbuf));
        if (connect(tx_sock, (const struct sockaddr *)&dst_addr,
                    sizeof(dst_addr)) == 0) {
          rio_enabled = true;
        } else {
          zc_closesocket(tx_sock);
          tx_sock = ZC_INVALID_SOCK;
        }
      }
    }
#else
    (void)use_rio;
#endif
    if (tx_sock == ZC_INVALID_SOCK) {
      tx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      if (tx_sock == ZC_INVALID_SOCK) {
        fprintf(stderr, "socket() failed: %d\n", zc_sock_err());
        zp_guard_destroy(&zp_guard);
        gpu_pipeline_destroy(gpu);
        return 1;
      }
      int sndbuf = 8 * 1024 * 1024;
      setsockopt(tx_sock, SOL_SOCKET, SO_SNDBUF, (const char *)&sndbuf,
                 sizeof(sndbuf));
    }
  }

  zc_video_tx_t *tx = (zc_video_tx_t *)calloc(1, sizeof(*tx));
  zc_net_impair_t impair = *sim;
  const bool apply_impair = (impair.loss_pct > 0 || impair.burst_prob_pct > 0);
  if (!tx ||
      zc_video_tx_init(tx, RUDP_PAGE_POOL_PAGES, zc_pace_bps(bitrate_bps, ZC_PACE_HEADROOM),
                       bitrate_bps / 4U, zc_pace_bps(bitrate_bps, 2U * ZC_PACE_HEADROOM),
                       fec_shards, &impair,
                       qpc_now_us()) != 0) {
    fprintf(stderr, "zc_video_tx_init failed\n");
    free(tx);
    zp_guard_destroy(&zp_guard);
    if (zp_active) zpsync_close(&zp_res);
    else zc_closesocket(tx_sock);
    gpu_pipeline_destroy(gpu);
    return 1;
  }
  if (zp_active || lan_aead) {
    zc_video_tx_set_tx_seal(tx, zp_tx_seal_cb, &zp_guard);
  }

  zc_sock_t tx_sock2 = ZC_INVALID_SOCK;
  struct sockaddr_in dst_addr2;
  memset(&dst_addr2, 0, sizeof(dst_addr2));
  const char *mp_host2 = NULL;
  uint16_t mp_port2 = 0U;
  if (!zp_active && ((periph->host2 && periph->host2[0] != '\0') || periph->port2 > 0U)) {
    mp_host2 = (periph->host2 && periph->host2[0] != '\0') ? periph->host2 : host;
    mp_port2 = periph->port2 ? periph->port2 : (uint16_t)(port + 2U);
    dst_addr2.sin_family = AF_INET;
    dst_addr2.sin_port = htons(mp_port2);
    if (!auto_listen && mp_host2 &&
        inet_pton(AF_INET, mp_host2, &dst_addr2.sin_addr) == 1) {
      tx_sock2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      if (tx_sock2 != ZC_INVALID_SOCK) {
        int sndbuf2 = 8 * 1024 * 1024;
        setsockopt(tx_sock2, SOL_SOCKET, SO_SNDBUF, (const char *)&sndbuf2, sizeof(sndbuf2));
        uint32_t r1_Bps = bitrate_bps / 8U;
        uint32_t r2_Bps = (periph->bitrate2_mbps
                               ? periph->bitrate2_mbps * 1000000U
                               : bitrate_bps / 2U) / 8U;
        if (zc_video_tx_enable_multipath(tx, (uintptr_t)tx_sock2, &dst_addr2,
                                         (int)sizeof(dst_addr2), r1_Bps, r2_Bps) != 0) {
          zc_closesocket(tx_sock2);
          tx_sock2 = ZC_INVALID_SOCK;
        }
      }
    }
  }

#ifdef _WIN32
  if (rio_enabled) {
    if (zc_video_tx_enable_rio(tx, (uintptr_t)tx_sock) != 0) {
      rio_enabled = false;
      zc_closesocket(tx_sock);
      tx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      if (tx_sock == ZC_INVALID_SOCK) {
        log_err("fallback socket() failed: %d\n", zc_sock_err());
        zc_video_tx_destroy(tx);
        free(tx);
        gpu_pipeline_destroy(gpu);
        return 1;
      }
      int sndbuf = 8 * 1024 * 1024;
      setsockopt(tx_sock, SOL_SOCKET, SO_SNDBUF, (const char *)&sndbuf, sizeof(sndbuf));
    }
  }
#endif

  log_out("=== zcrudp_stream SENDER ===\n");
  if (zp_active) {
    log_out("Target   : ZPSync (%s, %u -> %u) | RIO=OFF | FEC=%u shards | E2E=%s\n",
            zpsync_path_name(zp_res.active_path), (unsigned)zp_res.local_port,
            (unsigned)zp_res.peer_port, (unsigned)fec_shards,
            zpsync_suite_name(zp_res.active_suite));
  } else if (auto_listen) {
    log_out("Target   : Standby/Auto (listen :%u, ctrl :%u) | RIO=OFF | FEC=%u shards\n",
            (unsigned)port, (unsigned)(port + 1U), (unsigned)fec_shards);
  } else {
    log_out("Target   : %s:%u | RIO=%s | FEC=%u shards\n", host, (unsigned)port,
            rio_enabled ? "ON" : "OFF", (unsigned)fec_shards);
  }
  log_out("Adapter  : %s\n", info.adapter_name);
  log_out("Encoder  : %s (%ux%u @ %u fps, %.1f Mbps)\n", info.encoder_name,
          width, height, fps, (double)bitrate_bps / 1e6);
  log_out("Capture  : %s\n",
#ifdef _WIN32
          info.using_desktop_dup ? "DXGI Desktop Duplication" : "Synthetic fallback"
#else
          info.using_desktop_dup ? "X11 Desktop Capture" : "Synthetic fallback"
#endif
  );

  /* Lost fragments are sent again on request: keep ~0.5 s of frames (64 at
   * <=120 Hz, scaling up to 240 at 480 Hz so high-Hz NACKs never miss history). */
  uint32_t history_frames = (fps >= 128U) ? (fps / 2U) : 64U;
  if (history_frames > 256U) history_frames = 256U;
  if (zc_video_tx_enable_history(tx, history_frames) != 0) {
    log_err("retransmission history unavailable\n");
  }
  if (apply_impair) {
    log_out("Simulated: %d%% loss, %d%% bursts of %d\n", impair.loss_pct,
            impair.burst_prob_pct, impair.burst_len);
  }

  zc_sock_t ctrl_sock = ZC_INVALID_SOCK;
  if (zp_active) {
    ctrl_sock = tx_sock;
  } else if (port < 65535U) {
    ctrl_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (ctrl_sock != ZC_INVALID_SOCK) {
      struct sockaddr_in caddr;
      memset(&caddr, 0, sizeof(caddr));
      caddr.sin_family = AF_INET;
      caddr.sin_addr.s_addr = htonl(INADDR_ANY);
      caddr.sin_port = htons((uint16_t)(port + 1U));
      if (bind(ctrl_sock, (const struct sockaddr *)&caddr, sizeof(caddr)) == 0) {
#ifdef _WIN32
        u_long nb = 1;
        ioctlsocket(ctrl_sock, FIONBIO, &nb);
#else
        zc_set_nonblock(ctrl_sock);
#endif
      } else {
        zc_closesocket(ctrl_sock);
        ctrl_sock = ZC_INVALID_SOCK;
      }
    }
  }

  const uint64_t frame_period_us = 1000000ULL / (fps ? fps : 60U);
#ifdef _WIN32
  HANDLE pace_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_ALL_ACCESS);
#endif
  uint64_t next_tick_us = qpc_now_us();
  uint64_t last_report_us = next_tick_us;
  uint64_t frames_sent = 0;
  uint64_t last_frame_tx_end_us = 0ULL;
  uint64_t last_frame_sent_probed = 0ULL;
  size_t last_frame_len = 0; /* for the tail probe */
  uint64_t bytes_period = 0;
  uint64_t frames_period = 0;
  zc_rate_budget_t rate_budget;
  zc_rate_budget_init(&rate_budget, tx, bitrate_bps);

  sender_ctrl_t ctl;
  memset(&ctl, 0, sizeof(ctl));
  ctl.ctrl_sock = ctrl_sock;
  ctl.tx_sock = tx_sock;
  ctl.audio_tx_sock = ZC_INVALID_SOCK;
  ctl.tx = tx;
  ctl.gpu = gpu;
  ctl.dst_addr = dst_addr;
  ctl.codec = codec;
  ctl.apply_impair = apply_impair;
  ctl.use_connected_sock = zp_active;
  ctl.auto_listen = auto_listen;
  ctl.client_attached = !auto_listen;
  ctl.last_client_activity_us = qpc_now_us();
  zc_atomic_store_bool_rel(&ctl.client_attached_atomic, !auto_listen);
  ctl.zp_guard = &zp_guard;
  /* Unified Zcvid defaults: EC, quarter-pel MVs, 4x4/8x8 DCT8 transform RDO are
   * active from frame 0; a legacy peer announcing fewer ZCEC caps downgrades cleanly. */
  ctl.peer_reads_ec = (codec == CODEC_ZCVID);
  ctl.peer_caps = (codec == CODEC_ZCVID) ? (1U | 2U | 4U | 8U | 16U | 32U) : 0U;
  /* Parity only once losses show up (see sender_note_loss). */
  ctl.fec_cfg = tx->fec_shards;
  tx->fec_shards = 0U;
  zc_math_link_ctrl_init(&ctl.math_ctrl, bitrate_bps, ctl.fec_cfg,
                         periph->zcmath_link_ctrl, qpc_now_us());
  ctl.math_wire_mark = tx->bytes_sent;
  ctl.math_rc_enabled = (codec == CODEC_ZCVID) && periph->zcmath_rc;
  if (codec == CODEC_ZCVID) {
    gpu_pipeline_zcvid_set_hahn_weil_rc(gpu, periph->zcmath_rc);
  }
  ctl.clipboard_enabled = periph->clipboard_enabled;
  ctl.last_clip_ext = (char *)calloc(1, ZC_CLIP_EXT_MAX_BYTES + 1U);
  ctl.beacon_enabled = periph->beacon_enabled;
  ctl.mdns_enabled = periph->mdns_enabled;
  ctl.mdns_sock = (!zp_active && periph->beacon_enabled && periph->mdns_enabled)
                      ? zc_mdns_open_responder()
                      : ZC_INVALID_SOCK;
  ctl.lan_aead = lan_aead;
  if (lan_aead) memcpy(ctl.lan_key, lan_key, sizeof(lan_key));
  ctl.max_clients = (zp_active || periph->max_clients <= 1U)
                        ? 1U
                        : (periph->max_clients > 4U ? 4U : periph->max_clients);
  ctl.guest_input_default = periph->guest_input;
  if (!auto_listen && !zp_active) {
    ctl.guests[0].addr = dst_addr;
    ctl.guests[0].active = true;
    ctl.guests[0].can_input = true;
    ctl.guests[0].last_seen_us = qpc_now_us();
  }
  if (zp_active) {
    ctl.zp_have_base_key = (zpsync_derive_session_key((const uint8_t *)zp_opts->secret,
                                                      strlen(zp_opts->secret),
                                                      ctl.zp_base_key) == 0);
  }
  ctl.video_port = port;
  ctl.width = width;
  ctl.height = height;
  ctl.fps = fps;
  ctl.frame_period_us = 1000000ULL / (fps ? fps : 60U);
  if (tx->mp_enabled && mp_host2) {
    log_out("[SENDER] Multipath Path2=%s:%u (P3 Cauchy split active)\n",
            mp_host2, (unsigned)mp_port2);
  }
  zc_video_tx_set_pace_wait_cb(tx, sender_pace_wait_cb, &ctl);

  bool host_muted = false;
  if (periph->mute_host) {
    host_muted = (zc_audio_host_mute_push() == 0);
  }
  zc_audio_engine_t *audio_cap = NULL;
  zc_audio_engine_t *mic_play = NULL;
  zc_audio_ring_t *mic_ring = NULL;
  zc_aec_state_t sender_aec;
  memset(&sender_aec, 0, sizeof(sender_aec));
  if (periph->input_enabled || periph->gamepad_enabled) {
    ctl.inj = zc_input_injector_create(eff_display, periph->input_enabled,
                                       periph->gamepad_enabled);
    if (ctl.inj && periph->gamepad_enabled) {
      zc_input_injector_set_rumble_cb(ctl.inj, sender_rumble_cb, &ctl);
    }
  }
  if (periph->audio_enabled) {
    ctl.audio_tx_sock = zp_active ? tx_sock : socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (ctl.audio_tx_sock != ZC_INVALID_SOCK) {
      audio_cap = zc_audio_capture_start(true, 2U, periph->audio_out,
                                         ZC_AUDIO_OUT_MAGIC, sender_audio_pkt_cb,
                                         &ctl);
      if (audio_cap && periph->aec_enabled) {
        zc_aec_init(&sender_aec, true);
        zc_audio_engine_set_aec(audio_cap, &sender_aec);
      }
    }
  }
  if (periph->mic_enabled) {
    mic_ring = (zc_audio_ring_t *)calloc(1, sizeof(*mic_ring));
    if (mic_ring) {
      zc_audio_ring_init(mic_ring);
      ctl.mic_ring = mic_ring;
      mic_play = zc_audio_playback_start(1U, periph->audio_out, mic_ring);
    }
  }
  bool sender_file_sent = false;
  log_out("Periphs  : display=%u | input=%s | gamepad=%s | audio_out=%s (mute_host=%s) | mic_rx=%s | clipboard=%s | hw_cursor=%s | max_clients=%u | beacon=%s (mdns=%s) | aead=%s\n",
          (unsigned)eff_display,
          periph->input_enabled ? "ON" : "OFF",
          periph->gamepad_enabled ? "ON" : "OFF",
          periph->audio_enabled ? "ON" : "OFF",
          host_muted ? "ON" : "OFF",
          periph->mic_enabled ? "ON" : "OFF",
          periph->clipboard_enabled ? "ON" : "OFF",
          periph->hw_cursor ? "ON" : "OFF",
          (unsigned)ctl.max_clients,
          (!zp_active && periph->beacon_enabled) ? "ON" : "OFF",
          (ctl.mdns_sock != ZC_INVALID_SOCK) ? "ON" : "OFF",
          (zp_active || lan_aead) ? "ChaCha20-Poly1305" : "OFF");
  if (auto_listen) {
    log_out("[SENDER] Standby — waiting for client on UDP :%u (beacon %s)\n",
            (unsigned)port, periph->beacon_enabled ? "ON" : "OFF");
  }

  double enc_us_sum = 0.0;
  uint64_t enc_us_cnt = 0;
  uint32_t enc_fail_streak = 0;
  uint64_t last_auth_drops_tx = 0;
  bool was_attached = ctl.client_attached;
  for (uint32_t f = 0; stream_keep_running(); ++f) {
    poll_stdin_quit();
    if (!stream_keep_running()) break;
    if (max_frames > 0 && frames_sent >= max_frames) break;

    sender_poll_ctrl(&ctl);
    if (ctl.peer_detached) break;
    if (ctl.auto_listen && ctl.client_attached &&
        qpc_now_us() - ctl.last_client_activity_us > 5000000ULL) {
      ctl.client_attached = false;
      zc_atomic_store_bool_rel(&ctl.client_attached_atomic, false);
      for (int i = 0; i < 4; ++i) ctl.guests[i].active = false;
      if (ctl.inj) zc_input_injector_release_all(ctl.inj);
      log_out("[SENDER] Client idle timeout — returning to standby\n");
    }
    if (ctl.max_clients > 1U && ctl.client_attached) {
      uint64_t gnow = qpc_now_us();
      for (int gi = 1; gi < 4; ++gi) {
        if (ctl.guests[gi].active && gnow - ctl.guests[gi].last_seen_us > 5000000ULL) {
          ctl.guests[gi].active = false;
          log_out("[CO-PLAY] Guest #%d timed out\n", gi + 1);
        }
      }
    }
    if (!ctl.client_attached) {
      was_attached = false;
#ifdef _WIN32
      Sleep(5);
#else
      zc_sleep_us(5000ULL);
#endif
      continue;
    }
    if (!was_attached) {
      was_attached = true;
      next_tick_us = qpc_now_us();
      last_report_us = next_tick_us;
      frames_period = 0;
      bytes_period = 0;
    }

    const uint8_t *bs = NULL;
    size_t bs_len = 0;
    bool keyframe = false;
    double cap_us = 0.0, enc_us = 0.0;
    int erc = gpu_pipeline_capture_and_encode(gpu, f, &bs, &bs_len, &keyframe,
                                              &cap_us, &enc_us);
    if (erc == 0 && bs && bs_len > 0) {
      enc_fail_streak = 0;
      enc_us_sum += enc_us;
      enc_us_cnt++;
      uint64_t now_us = qpc_now_us();
      bool tx_kf = keyframe || (ctl.resync_kf_frames > 0U);
      if (ctl.resync_kf_frames > 0U) ctl.resync_kf_frames--;
      /* Transport ids count the frames actually sent: the receiver takes a
       * hole in them for a lost frame and waits for it. */
      int send_rc = zc_video_tx_send_frame(
          tx, (uintptr_t)tx_sock,
          zp_active ? NULL : (const struct sockaddr *)&ctl.dst_addr,
          zp_active ? 0 : (int)sizeof(ctl.dst_addr),
          (uint32_t)frames_sent, bs, bs_len,
          tx_kf, now_us, apply_impair);
      if (!zp_active && ctl.max_clients > 1U) {
        sender_fanout_guests_video(&ctl, (uint32_t)frames_sent, bs, bs_len, tx_kf);
      }
      if (send_rc != 0 && frames_sent == 0U) {
        log_err("[SENDER] zc_video_tx_send_frame failed (%d)\n", send_rc);
      }
      if (periph->hw_cursor) {
        zc_cursor_pkt_t cur_pkt;
        if (gpu_pipeline_poll_cursor_update(gpu, &cur_pkt)) {
          uint8_t cwire[24 + 1024];
          size_t cwlen = zc_pack_cursor_pkt(&cur_pkt, cwire, sizeof(cwire));
          if (cwlen > 0U) {
            sender_send_all_peers(&ctl, ctl.tx_sock, cwire, cwlen);
            ctl.cursor_tx++;
          }
        }
      }
      /* Stamped once the last datagram is out: the delay the pacer reacts
       * to must be the network's, not the time this frame waited in the
       * pacer itself. Counting that made a large frame look like
       * congestion, the rate was cut, frames waited longer still, and the
       * pacer throttled itself down to its minimum. */
      uint64_t tx_end_us = qpc_now_us();
      ctl.frame_send_us[frames_sent & 255U] = tx_end_us;
      last_frame_tx_end_us = tx_end_us;
      last_frame_len = bs_len;
      {
        uint16_t k_cur = (uint16_t)((bs_len + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU);
        ctl.last_k_src = k_cur ? k_cur : 1U;
      }
      frames_sent++;
      frames_period++;
      bytes_period += bs_len;
      sender_fec_tick(&ctl, bs_len);
      if (codec == CODEC_ZCVID || codec == CODEC_PYROWAVE) {
        /* The encoder gets what is left of the link once headers, parity
         * and retransmissions are paid for. */
        uint32_t enc_bps = zc_rate_budget_update(&rate_budget, tx, bs_len);
        if (ctl.math_ctrl.enabled && ctl.math_ctrl.cur_video_bps > 0U &&
            ctl.math_ctrl.cur_video_bps < enc_bps) {
          enc_bps = ctl.math_ctrl.cur_video_bps;
        }
        if (ctl.ge_media_budget_bps > 0U && ctl.ge_media_budget_bps < enc_bps) {
          enc_bps = ctl.ge_media_budget_bps;
        }
        gpu_pipeline_set_bitrate(gpu, enc_bps);
      }
    } else {
      enc_fail_streak++;
      if (enc_fail_streak == 1U || enc_fail_streak == 60U) {
        log_err("[SENDER] capture_and_encode failed (erc=%d, len=%zu, streak=%u)\n",
                erc, bs_len, (unsigned)enc_fail_streak);
      }
      if (max_frames > 0 && enc_fail_streak >= 300U) {
        log_err("[SENDER] aborting after %u consecutive encode failures\n",
                (unsigned)enc_fail_streak);
        break;
      }
      sender_fec_tick(&ctl, 0U);
    }

    if (ctl.clipboard_enabled && ctl.last_clip_ext) {
      uint64_t cnow = qpc_now_us();
      if (cnow - ctl.last_clip_poll_us >= 400000ULL) {
        ctl.last_clip_poll_us = cnow;
        char *ctxt = (char *)malloc(ZC_CLIP_EXT_MAX_BYTES + 1U);
        if (ctxt) {
          if (zc_clipboard_get_text(ctxt, ZC_CLIP_EXT_MAX_BYTES + 1U) > 0 &&
              strcmp(ctxt, ctl.last_clip_ext) != 0) {
            snprintf(ctl.last_clip_ext, ZC_CLIP_EXT_MAX_BYTES + 1U, "%s", ctxt);
            size_t cl = strlen(ctxt);
            if (ctl.max_clients > 1U && !ctl.use_connected_sock) {
              for (uint8_t s = 0U; s < ctl.max_clients && s < 4U; ++s) {
                if (ctl.guests[s].active) {
                  zc_stream_send_clipboard(ctl.zp_guard, ctl.tx_sock, false,
                                           &ctl.guests[s].addr, ctl.clip_seq + 1U, ctxt, cl);
                }
              }
              ctl.clip_seq++;
            } else {
              zc_stream_send_clipboard(ctl.zp_guard, ctl.tx_sock, ctl.use_connected_sock,
                                       &ctl.dst_addr, ++ctl.clip_seq, ctxt, cl);
            }
          }
          free(ctxt);
        }
      }
    }
    if (!sender_file_sent && periph->send_file && periph->send_file[0] != '\0') {
      sender_file_sent = true;
      (void)zc_stream_send_file(ctl.zp_guard, ctl.tx_sock, ctl.use_connected_sock,
                                &ctl.dst_addr, 1U, periph->send_file);
    }

    uint64_t now_us = qpc_now_us();
    if (now_us - last_report_us >= 1000000ULL) {
      double dt_s = (double)(now_us - last_report_us) / 1e6;
      double cur_fps = (double)frames_period / dt_s;
      double cur_mbps = ((double)bytes_period * 8.0) / (dt_s * 1e6);
      double avg_enc_us = enc_us_cnt ? (enc_us_sum / (double)enc_us_cnt) : 0.0;
      log_out("[SENDER] %.1f fps | %.2f Mbps | total=%llu frames | pkts=%llu | errs=%llu | "
              "nacks=%llu resent=%llu resyncs=%llu | enc_us=%.0f\n",
              cur_fps, cur_mbps, (unsigned long long)frames_sent,
              (unsigned long long)tx->packets_sent,
              (unsigned long long)tx->send_errors,
              (unsigned long long)ctl.nacks_received,
              (unsigned long long)tx->frags_resent,
              (unsigned long long)ctl.resyncs,
              avg_enc_us);
      enc_us_sum = 0.0;
      enc_us_cnt = 0;
      if (codec == CODEC_ZCVID) {
        uint64_t hf = 0, hm = 0, hmt = 0, hst = 0;
        gpu_pipeline_zcvid_hint_stats(gpu, &hf, &hm, &hmt, &hst);
        log_out("[SENDER] capture hints: %llu frames, %llu move rects, %llu moved tiles, %llu unchanged tiles\n",
                (unsigned long long)hf, (unsigned long long)hm, (unsigned long long)hmt,
                (unsigned long long)hst);
      }
      {
        uint32_t ar_live = 0U, ar_cap = 0U;
        uint64_t ar_pause = 0ULL, ar_coal = 0ULL;
        zc_video_tx_history_stats(tx, &ar_live, &ar_cap, &ar_pause, &ar_coal);
        uint64_t hw_f = 0ULL, hw_it = 0ULL, hw_mv = 0ULL, hw_ts = 0ULL, hw_ug = 0ULL;
        if (codec == CODEC_ZCVID) {
          gpu_pipeline_zcvid_hahn_weil_stats(gpu, &hw_f, &hw_it, &hw_mv, &hw_ts, &hw_ug);
        }
        log_out("[ZCMATH] link_eq=%llu ug_cert=%llu ug_hold=%llu lyap_viol=%llu fec=%u/%u "
                "arena=%u/%uKB max_pause=%lluB hw_rc=%s hw_ug=%llu pace_cb=%llu tlp=%llu\n",
                (unsigned long long)ctl.math_ctrl.eq_solves,
                (unsigned long long)ctl.math_ctrl.ug_cert_total,
                (unsigned long long)ctl.math_ctrl.ug_cert_hits,
                (unsigned long long)(ctl.math_ctrl.lyap_violations + hw_mv),
                (unsigned)tx->fec_shards, (unsigned)ctl.math_ctrl.fec_max,
                (unsigned)(ar_live / 1024U), (unsigned)(ar_cap / 1024U),
                (unsigned long long)ar_pause,
                ctl.math_rc_enabled ? "on" : "off",
                (unsigned long long)hw_ug,
                (unsigned long long)tx->pace_wait_calls,
                (unsigned long long)tx->tail_probes_sent);
      }
      log_out("[PERIPH] hid=%llu gp=%llu audio=%llu mic=%llu\n",
              (unsigned long long)ctl.hid_events_rx,
              (unsigned long long)ctl.gp_updates_rx,
              (unsigned long long)zc_atomic_load_u64(&ctl.audio_pkts_tx),
              (unsigned long long)ctl.mic_pkts_rx);
      if (tx->mp_enabled) {
        log_out("[MULTIPATH] p1_pkts=%llu p2_pkts=%llu plans=%llu split=(k1=%u r1=%u | k2=%u r2=%u)\n",
                (unsigned long long)tx->mp_pkts_path1,
                (unsigned long long)tx->mp_pkts_path2,
                (unsigned long long)tx->mp_plans_computed,
                (unsigned)tx->mp_last_plan.k1, (unsigned)tx->mp_last_plan.r1,
                (unsigned)tx->mp_last_plan.k2, (unsigned)tx->mp_last_plan.r2);
      }
      if (zp_guard.rx_auth_drops > last_auth_drops_tx) {
        uint64_t delta = zp_guard.rx_auth_drops - last_auth_drops_tx;
        last_auth_drops_tx = zp_guard.rx_auth_drops;
        log_out("[ZPSYNC] rx_auth_drops=%llu (+%llu/s)\n",
                (unsigned long long)last_auth_drops_tx,
                (unsigned long long)delta);
      }
      last_report_us = now_us;
      frames_period = 0;
      bytes_period = 0;
    }

    next_tick_us += frame_period_us;
    now_us = qpc_now_us();
    if (next_tick_us > now_us) {
      /* Retransmission requests are answered while waiting for the next
       * frame, not once per frame: that would add up to a frame period. */
      for (;;) {
        poll_stdin_quit();
        if (!stream_keep_running()) break;
        now_us = qpc_now_us();
        if (now_us >= next_tick_us) break;
        sender_poll_ctrl(&ctl);
        uint64_t rem = next_tick_us - now_us;
        if (frames_sent > 0ULL && last_frame_sent_probed != frames_sent &&
            now_us >= last_frame_tx_end_us &&
            now_us - last_frame_tx_end_us >= 1200ULL &&
            rem >= 1500ULL &&
            zc_math_link_ctrl_should_tail_probe(&ctl.math_ctrl, now_us)) {
          (void)zc_video_tx_send_tail_probe(
              tx, (uintptr_t)tx_sock,
              zp_active ? NULL : (const struct sockaddr *)&ctl.dst_addr,
              zp_active ? 0 : (int)sizeof(ctl.dst_addr),
              (uint32_t)(frames_sent - 1ULL), now_us, apply_impair);
          last_frame_sent_probed = frames_sent;
        }
#ifdef _WIN32
        if (pace_timer && rem > 600ULL) {
          uint64_t wait_us = (rem > 1000ULL) ? 500ULL : (rem - 350ULL);
          LARGE_INTEGER due;
          due.QuadPart = -(LONGLONG)(wait_us * 10ULL);
          if (SetWaitableTimer(pace_timer, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(pace_timer, INFINITE);
          }
        } else if (rem > 2000ULL) {
          Sleep(1);
        } else {
          YieldProcessor();
        }
#else
        if (rem > 600ULL) {
          uint64_t wait_us = (rem > 1000ULL) ? 450ULL : (rem - 300ULL);
          zc_sleep_us(wait_us);
        } else {
          sched_yield();
        }
#endif
      }
    } else if (now_us - next_tick_us > frame_period_us * 4ULL) {
      next_tick_us = now_us;
    }
  }
  if (ctl.inj) zc_input_injector_release_all(ctl.inj);
  if (ctl.client_attached) {
    uint64_t t0 = qpc_now_us();
    uint64_t linger_end = t0 + 200000ULL;
    uint32_t probes = 0;
    while (stream_keep_running() && qpc_now_us() < linger_end) {
      if (frames_sent > 0U && last_frame_len > 0U && probes < 3U &&
          qpc_now_us() >= t0 + 20000ULL * (probes + 1U)) {
        uint16_t last_frag = (uint16_t)((last_frame_len + ZC_FRAG_MTU - 1U) / ZC_FRAG_MTU - 1U);
        zc_video_tx_resend(tx, (uintptr_t)tx_sock,
                           zp_active ? NULL : (const struct sockaddr *)&ctl.dst_addr,
                           zp_active ? 0 : (int)sizeof(ctl.dst_addr),
                           (uint32_t)(frames_sent - 1U), &last_frag, 1U,
                           qpc_now_us(), apply_impair);
        probes++;
      }
      sender_poll_ctrl(&ctl);
#ifdef _WIN32
      Sleep(1);
#else
      zc_sleep_us(1000ULL);
#endif
    }
  }

  log_out("Sender stopped: %llu frames sent, %llu packets, %llu send errors, "
          "%llu dropped (simulated), %llu requests, %llu fragments resent, %llu resyncs.\n",
          (unsigned long long)frames_sent, (unsigned long long)tx->packets_sent,
          (unsigned long long)tx->send_errors,
          (unsigned long long)tx->packets_dropped_sim,
          (unsigned long long)ctl.nacks_received,
          (unsigned long long)tx->frags_resent, (unsigned long long)ctl.resyncs);

#ifdef _WIN32
  if (pace_timer) CloseHandle(pace_timer);
#endif
  if (host_muted) zc_audio_host_mute_restore();
  if (audio_cap) zc_audio_engine_stop(audio_cap);
  if (mic_play) zc_audio_engine_stop(mic_play);
  free(mic_ring);
  free(ctl.last_clip_ext);
  zc_file_rx_destroy(&ctl.file_rx);
  if (ctl.mdns_sock != ZC_INVALID_SOCK) zc_closesocket(ctl.mdns_sock);
  if (ctl.inj) {
    zc_input_injector_release_all(ctl.inj);
    zc_input_injector_destroy(ctl.inj);
  }
  if (!zp_active && ctl.audio_tx_sock != ZC_INVALID_SOCK) {
    zc_closesocket(ctl.audio_tx_sock);
  }
  bool had_rio = tx->rio_ready;
  zc_video_tx_destroy(tx);
  free(tx);
  zp_guard_destroy(&zp_guard);
  if (tx_sock2 != ZC_INVALID_SOCK) {
    zc_closesocket(tx_sock2);
  }
  if (zp_active) {
    zpsync_close(&zp_res);
  } else {
    if (ctrl_sock != ZC_INVALID_SOCK) zc_closesocket(ctrl_sock);
    if (!had_rio) zc_closesocket(tx_sock);
  }
  gpu_pipeline_destroy(gpu);
  zc_display_restore(&disp_guard);
  return 0;
}

typedef struct {
  zc_sock_t tx_sock;
  bool zp_active;
  zp_crypto_guard_t *zp_guard;
#ifdef _WIN32
  volatile LONG ready_to_send;
  volatile LONGLONG mic_tx;
#else
  bool ready_to_send;
  uint64_t mic_tx;
#endif
  struct sockaddr_in sender_addr;
  uint64_t hid_tx;
  uint32_t file_seq;
} receiver_periph_tx_t;

static void receiver_file_drop_cb(const char *path, void *ud) {
  receiver_periph_tx_t *rxp = (receiver_periph_tx_t *)ud;
  if (!rxp || !zc_atomic_load_bool_acq(&rxp->ready_to_send) || rxp->tx_sock == ZC_INVALID_SOCK) return;
  (void)zc_stream_send_file(rxp->zp_guard, rxp->tx_sock, rxp->zp_active,
                            &rxp->sender_addr, ++rxp->file_seq, path);
}

typedef struct {
  gpu_pipeline_t *gpu;
  bool hud_enabled;
  bool audio_muted;
  bool need_resync;
  int32_t pending_display;
  zc_audio_ring_t *audio_ring;
} receiver_hotkey_ctx_t;

static void receiver_hotkey_cb(gpu_hotkey_action_t action, uint32_t arg, void *ud) {
  receiver_hotkey_ctx_t *hk = (receiver_hotkey_ctx_t *)ud;
  if (!hk) return;
  if (action == ZC_HOTKEY_TOGGLE_HUD) {
    hk->hud_enabled = (arg != 0U);
    log_out("[RECEIVER] HUD overlay %s\n", hk->hud_enabled ? "ON" : "OFF");
  } else if (action == ZC_HOTKEY_REQUEST_RESYNC) {
    hk->need_resync = true;
    log_out("[RECEIVER] Manual keyframe resync requested\n");
  } else if (action == ZC_HOTKEY_TOGGLE_MUTE) {
    hk->audio_muted = !hk->audio_muted;
    if (hk->audio_muted && hk->audio_ring) {
      zc_audio_ring_reset(hk->audio_ring);
    }
    log_out("[RECEIVER] Audio %s\n", hk->audio_muted ? "muted" : "unmuted");
  } else if (action == ZC_HOTKEY_SWITCH_DISPLAY) {
    hk->pending_display = (int32_t)arg;
    log_out("[RECEIVER] Switching host display -> #%u\n", (unsigned)arg);
  }
}

static void receiver_input_cb(const zc_input_event_t *ev, void *ud) {
  receiver_periph_tx_t *rxp = (receiver_periph_tx_t *)ud;
  if (!rxp || !zc_atomic_load_bool_acq(&rxp->ready_to_send) || rxp->tx_sock == ZC_INVALID_SOCK) return;
  uint8_t pkt[ZC_INPUT_PKT_SIZE];
  if (zc_input_pack(ev, pkt) > 0) {
    (void)zp_send_pkt(rxp->zp_guard, rxp->tx_sock, rxp->zp_active,
                      &rxp->sender_addr, pkt, sizeof(pkt));
    rxp->hid_tx++;
  }
}

static void receiver_mic_cb(const uint8_t *pkt, size_t pkt_len, void *ud) {
  receiver_periph_tx_t *rxp = (receiver_periph_tx_t *)ud;
  if (!rxp || !zc_atomic_load_bool_acq(&rxp->ready_to_send) || rxp->tx_sock == ZC_INVALID_SOCK) return;
  (void)zp_send_pkt(rxp->zp_guard, rxp->tx_sock, rxp->zp_active,
                    &rxp->sender_addr, pkt, pkt_len);
  (void)zc_atomic_inc_u64(&rxp->mic_tx);
}

static int run_receiver(stream_codec_t codec, const char *host, uint16_t port,
                        uint32_t width, uint32_t height, uint32_t fps,
                        uint32_t bitrate_bps, uint64_t max_frames,
                        const zpsync_stream_opts_t *zp_opts,
                        const periph_opts_t *periph) {
  bool zp_active = (zp_opts && zp_opts->secret && zp_opts->secret[0] != '\0');
  bool lan_aead = (!zp_active && periph->psk && periph->psk[0] != '\0');
  zpsync_result_s zp_res;
  memset(&zp_res, 0, sizeof(zp_res));
  zp_crypto_guard_t zp_guard;
  zp_guard_init(&zp_guard, false, NULL);
  rudp_crypto_ctx_s lan_crypto;
  memset(&lan_crypto, 0, sizeof(lan_crypto));
  uint8_t zp_base_key[ZPSYNC_KEY_BYTES] = {0};
  if (zp_active) {
    (void)zpsync_derive_session_key((const uint8_t *)zp_opts->secret,
                                    strlen(zp_opts->secret), zp_base_key);
    if (zp_connect_peer(zp_opts, &zp_res) != 0) {
      zp_guard_destroy(&zp_guard);
      return 1;
    }
    if (!stream_keep_running()) {
      zp_guard_destroy(&zp_guard);
      zpsync_close(&zp_res);
      return 0;
    }
  } else if (lan_aead) {
    uint8_t lan_key[RUDP_CRYPTO_KEY_BYTES];
    if (zpsync_derive_session_key((const uint8_t *)periph->psk, strlen(periph->psk), lan_key) == 0 &&
        rudp_crypto_init(&lan_crypto, lan_key, 0x5A434C414E50534BULL, 0U) == 0) {
      zp_guard.active = true;
      zp_guard.ctx = &lan_crypto;
    } else {
      lan_aead = false;
    }
    memset(lan_key, 0, sizeof(lan_key));
  }

  gpu_pipeline_info_t info;
  gpu_pipeline_t *gpu =
      create_pipeline(codec, width, height, fps, bitrate_bps, true, &info);
  if (!gpu) {
    zp_guard_destroy(&zp_guard);
    if (zp_active) zpsync_close(&zp_res);
    return 1;
  }
  gpu_pipeline_set_scale_mode(gpu, periph->scale_mode);
  gpu_pipeline_set_vsync_mode(gpu, periph->vsync_mode);
  gpu_pipeline_set_full_range(gpu, periph->full_range);
  gpu_pipeline_set_input_tuning(gpu, periph->mouse_sens, periph->natural_scroll,
                                periph->swap_meta_ctrl, periph->unicode_ime);
  gpu_pipeline_set_immersive(gpu, periph->immersive);

  zc_sock_t rx_sock = ZC_INVALID_SOCK;
  if (zp_active) {
    rx_sock = (zc_sock_t)zp_res.sock;
    zp_guard.active = true;
    zp_guard.ctx = &zp_res.crypto;
    zp_guard.have_hs_ctx = true;
    zp_guard.zp_session_id = zp_res.session_id;
    zp_guard.zp_local_nonce = zp_res.local_nonce;
    memcpy(zp_guard.zp_local_eph_pub, zp_res.local_eph_pub,
           ZPSYNC_X25519_BYTES);
    int rcvbuf = 8 * 1024 * 1024;
    int sndbuf = 8 * 1024 * 1024;
    setsockopt(rx_sock, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
    setsockopt(rx_sock, SOL_SOCKET, SO_SNDBUF, (const char *)&sndbuf, sizeof(sndbuf));
  } else {
    rx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (rx_sock == ZC_INVALID_SOCK) {
      fprintf(stderr, "socket() failed: %d\n", zc_sock_err());
      zp_guard_destroy(&zp_guard);
      gpu_pipeline_destroy(gpu);
      return 1;
    }

    int rcvbuf = 8 * 1024 * 1024;
    setsockopt(rx_sock, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf,
               sizeof(rcvbuf));

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(port);
    if (bind(rx_sock, (const struct sockaddr *)&bind_addr, sizeof(bind_addr)) !=
        0) {
      fprintf(stderr, "bind(0.0.0.0:%u) failed: %d\n", (unsigned)port,
              zc_sock_err());
      zc_closesocket(rx_sock);
      zp_guard_destroy(&zp_guard);
      gpu_pipeline_destroy(gpu);
      return 1;
    }
  }

#ifdef _WIN32
  u_long nonblock = 1;
  ioctlsocket(rx_sock, FIONBIO, &nonblock);
#else
  zc_set_nonblock(rx_sock);
#endif

  zc_sock_t rx_sock2 = ZC_INVALID_SOCK;
  if (!zp_active && periph->port2 > 0U && periph->port2 != port) {
    rx_sock2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (rx_sock2 != ZC_INVALID_SOCK) {
      int rcvbuf2 = 8 * 1024 * 1024;
      setsockopt(rx_sock2, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf2, sizeof(rcvbuf2));
      struct sockaddr_in bind2;
      memset(&bind2, 0, sizeof(bind2));
      bind2.sin_family = AF_INET;
      bind2.sin_addr.s_addr = htonl(INADDR_ANY);
      bind2.sin_port = htons(periph->port2);
      if (bind(rx_sock2, (const struct sockaddr *)&bind2, sizeof(bind2)) == 0) {
#ifdef _WIN32
        u_long nb2 = 1;
        ioctlsocket(rx_sock2, FIONBIO, &nb2);
#else
        zc_set_nonblock(rx_sock2);
#endif
      } else {
        fprintf(stderr, "bind(0.0.0.0:%u) Path2 failed: %d\n",
                (unsigned)periph->port2, zc_sock_err());
        zc_closesocket(rx_sock2);
        rx_sock2 = ZC_INVALID_SOCK;
      }
    }
  }

  zc_video_rx_t *rx = (zc_video_rx_t *)calloc(1, sizeof(*rx));
  if (!rx || zc_video_rx_init(rx, 20 * 1024 * 1024) != 0) {
    fprintf(stderr, "zc_video_rx_init failed\n");
    free(rx);
    zp_guard_destroy(&zp_guard);
    if (zp_active) zpsync_close(&zp_res);
    else zc_closesocket(rx_sock);
    gpu_pipeline_destroy(gpu);
    return 1;
  }

  /* In-order delivery with fps-adaptive hold/NACK timings:
   *  - <=120 Hz: hold 100 ms, first NACK 3 ms, retry 10 ms
   *  - 240 Hz  : hold ~67 ms (~16 frames < 32 RX slots), NACK 2.1 ms, retry 8.3 ms
   *  - 480 Hz  : hold ~33 ms (~16 frames < 32 RX slots), NACK 1.0 ms, retry 4.2 ms */
  uint64_t frame_us = 1000000ULL / (fps ? fps : 60U);
  uint64_t rx_hold_us = frame_us * 16ULL;
  if (rx_hold_us > 100000ULL) rx_hold_us = 100000ULL;
  if (rx_hold_us < 25000ULL) rx_hold_us = 25000ULL;
  uint64_t rx_nack_delay_us = frame_us / 2ULL;
  if (rx_nack_delay_us > 3000ULL) rx_nack_delay_us = 3000ULL;
  if (rx_nack_delay_us < 1000ULL) rx_nack_delay_us = 1000ULL;
  uint64_t rx_nack_int_us = frame_us * 2ULL;
  if (rx_nack_int_us > 10000ULL) rx_nack_int_us = 10000ULL;
  if (rx_nack_int_us < 3000ULL) rx_nack_int_us = 3000ULL;
  if (periph->pacing_mode == 1U) { /* ultra-low */
    rx_hold_us = frame_us * 4ULL;
    if (rx_hold_us < 10000ULL) rx_hold_us = 10000ULL;
    rx_nack_delay_us = frame_us / 4ULL;
    if (rx_nack_delay_us < 500ULL) rx_nack_delay_us = 500ULL;
  } else if (periph->pacing_mode == 2U) { /* smooth */
    rx_hold_us = frame_us * 24ULL;
    if (rx_hold_us > 160000ULL) rx_hold_us = 160000ULL;
    if (rx_nack_int_us < 8000ULL) rx_nack_int_us = 8000ULL;
  }
  zc_video_rx_set_ordered(rx, rx_hold_us, rx_nack_delay_us, rx_nack_int_us);

  bool active_attach = (!zp_active && host && host[0] != '\0' &&
                        strcmp(host, "auto") != 0 && strcmp(host, "listen") != 0);
  struct sockaddr_in sender_addr;
  memset(&sender_addr, 0, sizeof(sender_addr));
  bool have_sender_addr = zp_active;
  if (active_attach && port < 65535U) {
    struct sockaddr_in dst_ctrl;
    memset(&dst_ctrl, 0, sizeof(dst_ctrl));
    dst_ctrl.sin_family = AF_INET;
    dst_ctrl.sin_port = htons((uint16_t)(port + 1U));
    if (inet_pton(AF_INET, host, &dst_ctrl.sin_addr) == 1) {
      sender_addr = dst_ctrl;
      have_sender_addr = true;
    } else {
      active_attach = false;
    }
  }

  log_out("=== zcrudp_stream RECEIVER ===\n");
  if (zp_active) {
    log_out("Listening: ZPSync (%s, %u <- %u) | E2E=%s\n",
            zpsync_path_name(zp_res.active_path), (unsigned)zp_res.local_port,
            (unsigned)zp_res.peer_port, zpsync_suite_name(zp_res.active_suite));
  } else if (active_attach) {
    log_out("Listening: 0.0.0.0:%u -> attaching host %s:%u\n",
            (unsigned)port, host, (unsigned)(port + 1U));
  } else {
    log_out("Listening: 0.0.0.0:%u\n", (unsigned)port);
  }
  if (rx_sock2 != ZC_INVALID_SOCK) {
    log_out("Multipath: Listening Path2 on UDP 0.0.0.0:%u\n",
            (unsigned)periph->port2);
  }
  log_out("Adapter  : %s\n", info.adapter_name);
  log_out("Decoder  : %s (%ux%u)\n", info.decoder_name, width, height);

  uint8_t pkt[4352];
  uint64_t frames_decoded = 0;
  uint64_t frames_period = 0;
  uint64_t bytes_period = 0;
  uint64_t pkts_period = 0;
  uint64_t pkts_path2_rx = 0;
  uint64_t rx_err_period = 0;
  uint64_t dec_fail_period = 0;
  bool seen_first_pkt = false;
  bool seen_first_frame = false;
  bool seen_first_dec = false;
  unsigned dec_fail_logs = 0;
  uint64_t last_report_us = qpc_now_us();
  uint64_t last_sync_req_us = 0;
  uint64_t last_caps_us = 0;
  uint64_t last_gp_hb_us = 0;
  uint64_t last_ping_us = 0;
  uint64_t last_attach_us = 0;
  uint64_t prev_drops = 0;
  uint64_t last_auth_drops_rx = 0;
  double live_rtt_ms =
      (zp_active && zp_res.rtt_ms > 0U && zp_res.rtt_ms < 2000U)
          ? (double)zp_res.rtt_ms
          : 0.0;
  bool need_sync = false;
  uint32_t last_rx_fid = 0; /* id of the last frame handed to the decoder */

  receiver_periph_tx_t rxp;
  memset(&rxp, 0, sizeof(rxp));
  rxp.zp_active = zp_active;
  rxp.zp_guard = &zp_guard;
  rxp.tx_sock = zp_active ? rx_sock : socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  rxp.sender_addr = sender_addr;
  zc_atomic_store_bool_rel(&rxp.ready_to_send, have_sender_addr);

  zc_gamepad_poller_t *gp_poller =
      periph->gamepad_enabled ? zc_gamepad_poller_create() : NULL;
  zc_audio_ring_t *audio_ring = NULL;
  zc_audio_engine_t *audio_play = NULL;
  if (periph->audio_enabled) {
    audio_ring = (zc_audio_ring_t *)calloc(1, sizeof(*audio_ring));
    if (audio_ring) {
      zc_audio_ring_init(audio_ring);
      audio_play = zc_audio_playback_start(2U, periph->audio_out, audio_ring);
    }
  }
  zc_audio_engine_t *mic_cap = NULL;
  zc_aec_state_t rx_aec;
  memset(&rx_aec, 0, sizeof(rx_aec));
  if (periph->mic_enabled) {
    mic_cap = zc_audio_capture_start(false, 1U, periph->audio_in,
                                     ZC_AUDIO_MIC_MAGIC, receiver_mic_cb, &rxp);
    if (mic_cap && periph->aec_enabled) {
      zc_aec_init(&rx_aec, true);
      zc_audio_engine_set_aec(mic_cap, &rx_aec);
    }
  }

  receiver_hotkey_ctx_t hk;
  memset(&hk, 0, sizeof(hk));
  hk.gpu = gpu;
  hk.hud_enabled = periph->hud_enabled;
  hk.pending_display = -1;
  hk.audio_ring = audio_ring;
  gpu_pipeline_set_hud_visible(gpu, periph->hud_enabled);
  gpu_pipeline_set_hotkey_callback(gpu, receiver_hotkey_cb, &hk);

  gpu_hud_stats_t hud_s;
  memset(&hud_s, 0, sizeof(hud_s));
  hud_s.width = width;
  hud_s.height = height;
  hud_s.e2e_encrypted = zp_guard.active;
  snprintf(hud_s.codec_name, sizeof(hud_s.codec_name), "%s",
           codec == CODEC_NVENC ? "H264"
           : (codec == CODEC_HEVC ? "HEVC"
           : (codec == CODEC_PYROWAVE ? "PYRO" : "ZCVID")));
  gpu_pipeline_set_hud_stats(gpu, &hud_s);

  if (periph->input_enabled) {
    gpu_pipeline_set_input_callback(gpu, receiver_input_cb, &rxp);
    gpu_pipeline_set_mouse_relative(gpu, periph->mouse_relative);
  }
  gpu_pipeline_set_file_drop_callback(gpu, receiver_file_drop_cb, &rxp);
  if (periph->fullscreen) {
    gpu_pipeline_set_fullscreen(gpu, true);
  }
  uint64_t gp_tx_cnt = 0;
  uint64_t audio_rx_cnt = 0;
  double dec_us_sum = 0.0;
  uint64_t dec_us_cnt = 0;
  char *rx_last_clip_ext = (char *)calloc(1, ZC_CLIP_EXT_MAX_BYTES + 1U);
  zc_clipboard_reasm_t rx_clip_rx;
  memset(&rx_clip_rx, 0, sizeof(rx_clip_rx));
  zc_file_rx_t rx_file_rx;
  memset(&rx_file_rx, 0, sizeof(rx_file_rx));
  bool rx_file_sent = false;
  uint32_t rx_clip_seq = 0;
  uint64_t last_rx_clip_poll_us = 0;
  uint64_t last_key_sync_us = 0;
  uint32_t prev_mod_mask = 0;
  log_out("Periphs  : input=%s (%s) | gamepad=%s | audio=%s | mic=%s (aec=%s) | clipboard=%s | fullscreen=%s | aead=%s\n",
          periph->input_enabled ? "ON" : "OFF",
          periph->mouse_relative ? "rel" : "abs",
          periph->gamepad_enabled ? "ON" : "OFF",
          periph->audio_enabled ? "ON" : "OFF",
          periph->mic_enabled ? "ON" : "OFF",
          periph->aec_enabled ? "ON" : "OFF",
          periph->clipboard_enabled ? "ON" : "OFF",
          periph->fullscreen ? "ON" : "OFF",
          zp_guard.active ? "ChaCha20-Poly1305" : "OFF");

  while (stream_keep_running()) {
    poll_stdin_quit();
    if (!stream_keep_running()) break;
    if (!gpu_pipeline_pump_events(gpu)) break;
    if (max_frames > 0 && frames_decoded >= max_frames) break;

    if (hk.need_resync) {
      need_sync = true;
      last_sync_req_us = 0ULL;
      hk.need_resync = false;
    }

    if (active_attach && (!seen_first_pkt || qpc_now_us() - last_attach_us >= 1500000ULL)) {
      uint64_t now_hi = qpc_now_us();
      if (!seen_first_pkt ? (now_hi - last_attach_us >= 200000ULL) : (now_hi - last_attach_us >= 1500000ULL)) {
        uint8_t hi_pkt[8];
        memcpy(hi_pkt, "ZCHI", 4);
        memcpy(hi_pkt + 4, &port, 2);
        memset(hi_pkt + 6, 0, 2);
        (void)zp_send_pkt(&zp_guard, rx_sock, false, &sender_addr, hi_pkt, sizeof(hi_pkt));
        last_attach_us = now_hi;
      }
    }

#ifdef _WIN32
    WSAPOLLFD pfds[2];
    memset(pfds, 0, sizeof(pfds));
    pfds[0].fd = rx_sock;
    pfds[0].events = POLLRDNORM;
    ULONG nfds = 1U;
    if (rx_sock2 != ZC_INVALID_SOCK) {
      pfds[1].fd = rx_sock2;
      pfds[1].events = POLLRDNORM;
      nfds = 2U;
    }
    int prc = WSAPoll(pfds, nfds, 1);
    bool readable = (prc > 0 && (pfds[0].revents & POLLRDNORM) != 0);
    bool readable2 = (prc > 0 && nfds > 1U && (pfds[1].revents & POLLRDNORM) != 0);
#else
    struct pollfd pfds[2];
    memset(pfds, 0, sizeof(pfds));
    pfds[0].fd = rx_sock;
    pfds[0].events = POLLIN;
    nfds_t nfds = 1U;
    if (rx_sock2 != ZC_INVALID_SOCK) {
      pfds[1].fd = rx_sock2;
      pfds[1].events = POLLIN;
      nfds = 2U;
    }
    int prc = poll(pfds, nfds, 1);
    bool readable = (prc > 0 && (pfds[0].revents & POLLIN) != 0);
    bool readable2 = (prc > 0 && nfds > 1U && (pfds[1].revents & POLLIN) != 0);
#endif
    zc_video_rx_tick(rx, qpc_now_us());
    if (readable2) {
      for (;;) {
        struct sockaddr_in src2;
        memset(&src2, 0, sizeof(src2));
        zc_socklen_t src2_len = (zc_socklen_t)sizeof(src2);
        int r2 = recvfrom(rx_sock2, (char *)pkt, sizeof(pkt), 0,
                          (struct sockaddr *)&src2, &src2_len);
        if (r2 < 0) break;
        if (r2 == 0) continue;
        pkts_period++;
        pkts_path2_rx++;
        if (zc_video_rx_feed(rx, pkt, (size_t)r2, NULL, NULL, NULL, NULL) < 0) {
          rx_err_period++;
        }
      }
    }
    if (readable) {
      for (;;) {
        struct sockaddr_in src_addr;
        memset(&src_addr, 0, sizeof(src_addr));
        zc_socklen_t src_len = (zc_socklen_t)sizeof(src_addr);
        int rlen = zp_recv_pkt(&zp_guard, rx_sock, zp_active, zp_base_key, zp_active,
                               &src_addr, &src_len, pkt, sizeof(pkt));
        if (rlen < 0) break;
        if (rlen == 0) continue;
        if (!zp_active && !have_sender_addr && src_len == (zc_socklen_t)sizeof(src_addr)) {
          bool valid_proto = (zc_pkt_zcv_validate_video_pkt(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK) ||
                             (zc_pkt_zcv_validate_audio(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK) ||
                             (zc_pkt_zcv_validate_clipboard(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK);
          if (valid_proto) {
            sender_addr = src_addr;
            sender_addr.sin_port = htons((uint16_t)(port + 1U));
            rxp.sender_addr = sender_addr;
            zc_atomic_store_bool_rel(&rxp.ready_to_send, true);
            have_sender_addr = true;
          }
        }
        if (rlen >= 4 && memcmp(pkt, "ZCHB", 4) == 0 &&
            zc_pkt_zcv_validate_live_ctrl(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK) {
          continue;
        }
        if (rlen >= 4 && memcmp(pkt, "ZCPK", 4) == 0 &&
            zc_pkt_zcv_validate_live_ctrl(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK) {
          continue;
        }
        if (rlen >= 4 && memcmp(pkt, ZC_RUMBLE_MAGIC, 4) == 0 &&
            zc_pkt_zcv_validate_rumble(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK) {
          zc_rumble_event_t rb;
          if (gp_poller && zc_rumble_unpack(pkt, (size_t)rlen, &rb) == 0) {
            (void)zc_gamepad_poller_set_rumble(gp_poller, rb.index, rb.left_motor, rb.right_motor);
          }
          continue;
        }
        if (rlen >= 24 && memcmp(pkt, "ZCCR", 4) == 0) {
          zc_cursor_pkt_t cur;
          if (zc_unpack_cursor_pkt(pkt, (size_t)rlen, &cur)) {
            gpu_pipeline_apply_remote_cursor(gpu, &cur);
          }
          continue;
        }
        if (rlen >= 4 && memcmp(pkt, "ZCPN", 4) == 0 &&
            zc_pkt_zcv_validate_live_ctrl(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK) {
          uint64_t ts_sent = 0ULL;
          memcpy(&ts_sent, pkt + 4, 8);
          uint64_t now_pn = qpc_now_us();
          if (now_pn >= ts_sent) {
            double s_rtt = (double)(now_pn - ts_sent) / 1000.0;
            if (s_rtt < 5000.0) {
              live_rtt_ms = (live_rtt_ms <= 0.0) ? s_rtt : (live_rtt_ms * 0.7 + s_rtt * 0.3);
            }
          }
          continue;
        }
        pkts_period++;
        if (!seen_first_pkt) {
          seen_first_pkt = true;
          log_out("[RECEIVER] first UDP packet received (%d bytes)\n", rlen);
        }
        if (rlen >= (int)ZC_CLIPBOARD_HDR_SIZE && memcmp(pkt, ZC_CLIPBOARD_MAGIC, 4) == 0) {
          if (periph->clipboard_enabled && rx_last_clip_ext) {
            uint32_t cseq = 0;
            char ctxt[ZC_CLIPBOARD_MAX_BYTES + 1U];
            if (zc_clipboard_unpack(pkt, (size_t)rlen, &cseq, ctxt, sizeof(ctxt)) >= 0 &&
                ctxt[0] != '\0' && strcmp(ctxt, rx_last_clip_ext) != 0) {
              snprintf(rx_last_clip_ext, ZC_CLIP_EXT_MAX_BYTES + 1U, "%s", ctxt);
              (void)zc_clipboard_set_text(ctxt);
            }
          }
          continue;
        }
        if (rlen >= (int)ZC_CLIP_CHUNK_HDR_SIZE && memcmp(pkt, ZC_CLIP_CHUNK_MAGIC, 4) == 0 &&
            zc_pkt_zcv_validate_clip_chunk(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK) {
          if (periph->clipboard_enabled && rx_last_clip_ext) {
            uint32_t cseq = 0U;
            const char *ctxt = NULL;
            size_t clen_ext = 0U;
            if (zc_clipboard_reasm_feed(&rx_clip_rx, pkt, (size_t)rlen,
                                        &cseq, &ctxt, &clen_ext) == 1 &&
                ctxt && ctxt[0] != '\0' && strcmp(ctxt, rx_last_clip_ext) != 0) {
              snprintf(rx_last_clip_ext, ZC_CLIP_EXT_MAX_BYTES + 1U, "%s", ctxt);
              (void)zc_clipboard_set_text(ctxt);
            }
          }
          continue;
        }
        if (rlen >= (int)ZC_FILE_CHUNK_HDR_SIZE && memcmp(pkt, ZC_FILE_CHUNK_MAGIC, 4) == 0 &&
            zc_pkt_zcv_validate_file_chunk(pkt, (size_t)rlen) == ZC_PKT_ZCV_OK) {
          char saved[768];
          if (zc_file_rx_feed(&rx_file_rx, pkt, (size_t)rlen, NULL, saved, sizeof(saved)) == 1) {
            log_out("[FILE] Received '%s'\n", saved);
          }
          continue;
        }
        if (rlen >= (int)ZC_AUDIO_HDR_SIZE && memcmp(pkt, ZC_AUDIO_OUT_MAGIC, 4) == 0) {
          if (audio_ring && !hk.audio_muted) {
            int16_t pcm[ZC_AUDIO_FRAME_SAMPLES * 2U];
            zc_audio_hdr_t ah;
            int ns = zc_audio_decode_packet(pkt, (size_t)rlen, &ah, pcm,
                                            ZC_AUDIO_FRAME_SAMPLES * 2U);
            if (ns > 0) {
              if (rx_aec.enabled) {
                zc_aec_push_ref_pcm(&rx_aec, pcm, (size_t)ns, ah.channels);
              }
              /* Low-latency cap: trim excess queued audio above ~40ms back to ~15ms. */
              if (zc_audio_ring_available(audio_ring) > 3840U) {
                int16_t trash[512];
                while (zc_audio_ring_available(audio_ring) > 1440U) {
                  if (zc_audio_ring_pop(audio_ring, trash, 512U) == 0U) break;
                }
              }
              zc_audio_ring_push(audio_ring, pcm, (size_t)ns * ah.channels);
              audio_rx_cnt++;
            }
          }
          continue;
        }
        if (zc_video_rx_feed(rx, pkt, (size_t)rlen, NULL, NULL, NULL, NULL) < 0) {
          rx_err_period++;
        }
      }
    }

    /* Frames come out in order; one that is missing is waited for while the
     * requests below get its fragments sent again. */
    uint32_t ack_bytes_pending = 0;
    uint32_t last_ack_fid = 0;
    for (;;) {
      size_t rx_len = 0;
      uint32_t rx_fid = 0;
      bool rx_kf = false, rx_fec = false;
      if (zc_video_rx_next(rx, &rx_len, &rx_fid, &rx_kf, &rx_fec) != 1) break;
      if (!seen_first_frame) {
        seen_first_frame = true;
        if (rx_fid > 0 && !rx_kf) need_sync = true;
        log_out("[RECEIVER] first frame assembled: id=%u len=%zu kf=%d fec=%d\n",
                rx_fid, rx_len, rx_kf ? 1 : 0, rx_fec ? 1 : 0);
      } else if (rx_kf) {
        need_sync = false;
      } else if (rx_fid != last_rx_fid + 1U) {
        /* A frame was skipped without being given up: lost whole before
         * the first delivery, or in a burst wider than the gap window of
         * zc_video_rx (8 frames). frames_dropped does not count it, yet
         * this frame is a delta on a picture the decoder does not have.
         * (Found by the TLA+ model, proofs/ZcTransport.tla.) */
        need_sync = true;
      }
      last_rx_fid = rx_fid;
      ack_bytes_pending += (uint32_t)rx_len;
      last_ack_fid = rx_fid;
      double dec_us = 0.0, prs_us = 0.0;
      int dec_rc = gpu_pipeline_decode_and_present(gpu, rx->frame_buf, rx_len,
                                                   &dec_us, &prs_us);
      if (dec_rc == 0) {
        dec_us_sum += dec_us;
        dec_us_cnt++;
        if (!seen_first_dec) {
          seen_first_dec = true;
          log_out("[RECEIVER] first frame decoded & presented (dec=%.0fus present=%.0fus)\n",
                  dec_us, prs_us);
        }
        frames_decoded++;
        frames_period++;
        bytes_period += rx_len;
        if (max_frames > 0 && frames_decoded >= max_frames) break;
      } else {
        dec_fail_period++;
        if (dec_fail_logs++ < 10) {
          log_err("[RECEIVER] decode_and_present rc=%d (id=%u len=%zu kf=%d)\n",
                  dec_rc, rx_fid, rx_len, rx_kf ? 1 : 0);
        }
      }
    }

    if (have_sender_addr && (zp_active || port < 65535U)) {
      uint64_t now_ctl = qpc_now_us();
      if (last_ping_us == 0ULL || now_ctl - last_ping_us >= 500000ULL) {
        uint8_t pg[12];
        memcpy(pg, "ZCPG", 4);
        memcpy(pg + 4, &now_ctl, 8);
        (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr, pg, sizeof(pg));
        last_ping_us = now_ctl;
      }
      if (hk.pending_display >= 0) {
        uint8_t mon_pkt[8];
        uint32_t d_idx = (uint32_t)hk.pending_display;
        memcpy(mon_pkt, "ZCMO", 4);
        memcpy(mon_pkt + 4, &d_idx, 4);
        (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr, mon_pkt, sizeof(mon_pkt));
        hk.pending_display = -1;
      }
      if (periph->clipboard_enabled && rx_last_clip_ext &&
          (now_ctl - last_rx_clip_poll_us >= 400000ULL)) {
        last_rx_clip_poll_us = now_ctl;
        char *ctxt = (char *)malloc(ZC_CLIP_EXT_MAX_BYTES + 1U);
        if (ctxt) {
          if (zc_clipboard_get_text(ctxt, ZC_CLIP_EXT_MAX_BYTES + 1U) > 0 &&
              strcmp(ctxt, rx_last_clip_ext) != 0) {
            snprintf(rx_last_clip_ext, ZC_CLIP_EXT_MAX_BYTES + 1U, "%s", ctxt);
            zc_stream_send_clipboard(&zp_guard, rx_sock, zp_active, &sender_addr,
                                     ++rx_clip_seq, ctxt, strlen(ctxt));
          }
          free(ctxt);
        }
      }
      if (!rx_file_sent && periph->send_file && periph->send_file[0] != '\0') {
        rx_file_sent = true;
        (void)zc_stream_send_file(&zp_guard, rx_sock, zp_active, &sender_addr,
                                  ++rxp.file_seq, periph->send_file);
      }
      if (ack_bytes_pending > 0U) {
        uint8_t ack_pkt[12];
        memcpy(ack_pkt, "ZCAC", 4);
        memcpy(ack_pkt + 4, &last_ack_fid, 4);
        memcpy(ack_pkt + 8, &ack_bytes_pending, 4);
        (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr, ack_pkt, 12U);
      }
      uint8_t nack[ZC_NACK_HDR_SZ + 2U * ZC_NACK_MAX_FRAGS];
      size_t nack_len;
      while ((nack_len = zc_video_rx_build_nack(rx, nack, sizeof(nack))) > 0) {
        (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr, nack, nack_len);
      }
      if (gp_poller && (zp_active || port < 65535U)) {
        zc_gamepad_state_t gps[ZC_MAX_GAMEPADS];
        bool chg[ZC_MAX_GAMEPADS];
        int active_gps = zc_gamepad_poller_poll(gp_poller, gps, chg);
        bool hb = (active_gps > 0 && (now_ctl - last_gp_hb_us >= 250000ULL));
        if (hb) last_gp_hb_us = now_ctl;
        for (uint32_t gi = 0; gi < ZC_MAX_GAMEPADS; ++gi) {
          if (chg[gi] || (hb && gps[gi].connected)) {
            uint8_t gpkt[ZC_GAMEPAD_PKT_SIZE];
            if (zc_gamepad_pack(&gps[gi], gpkt) > 0) {
              (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr, gpkt, sizeof(gpkt));
              gp_tx_cnt++;
            }
          }
        }
      }
      if (periph->input_enabled) {
        uint32_t cur_mods = gpu_pipeline_get_mod_mask(gpu);
        if ((cur_mods != 0U && (last_key_sync_us == 0ULL || now_ctl - last_key_sync_us >= 100000ULL)) ||
            (cur_mods == 0U && prev_mod_mask != 0U)) {
          zc_input_event_t sync_ev;
          memset(&sync_ev, 0, sizeof(sync_ev));
          sync_ev.kind = ZC_INPUT_KEY_SYNC;
          sync_ev.x = (int32_t)cur_mods;
          sync_ev.seq = 0U;
          uint8_t spkt[ZC_INPUT_PKT_SIZE];
          if (zc_input_pack(&sync_ev, spkt) > 0) {
            (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr, spkt, sizeof(spkt));
          }
          last_key_sync_us = now_ctl;
        }
        prev_mod_mask = cur_mods;
      }
      if (codec == CODEC_ZCVID) {
        /* Capability notice, repeated since it travels unprotected on Direct UDP:
         * range coding is understood, and this many record words per frame can be
         * decoded in time on this machine. */
        if (last_caps_us == 0 || now_ctl - last_caps_us >= 1000000ULL) {
          uint8_t caps[12];
          uint32_t budget = gpu_pipeline_zcvid_entropy_budget(gpu);
          uint32_t features = 1U | 2U | 4U | 8U | 16U | 32U; /* qpel, transform, CABAC v3, DCT8 v4, mv16, zcrb */
          memcpy(caps, "ZCEC", 4);
          memcpy(caps + 4, &budget, 4);
          memcpy(caps + 8, &features, 4);
          (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr, caps, 12U);
          last_caps_us = now_ctl;
        }
        /* A frame given up on leaves the decoder with a stale reference.
         * Keep retrying ZCSY periodically until a kf_burst keyframe arrives. */
        if (rx->frames_dropped > prev_drops) {
          need_sync = true;
          prev_drops = rx->frames_dropped;
        }
        if (need_sync && (last_sync_req_us == 0 || now_ctl - last_sync_req_us >= 150000ULL)) {
          for (int rep_i = 0; rep_i < 2; ++rep_i) {
            (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr,
                              (const uint8_t *)"ZCSY", 4U);
          }
          last_sync_req_us = now_ctl;
        }
      }
    }

    uint64_t now_us = qpc_now_us();
    if (now_us - last_report_us >= 1000000ULL) {
      double dt_s = (double)(now_us - last_report_us) / 1e6;
      double cur_fps = (double)frames_period / dt_s;
      double cur_mbps = ((double)bytes_period * 8.0) / (dt_s * 1e6);
      double avg_dec_us = dec_us_cnt ? (dec_us_sum / (double)dec_us_cnt) : 0.0;
      hud_s.fps = cur_fps;
      hud_s.mbps = cur_mbps;
      hud_s.rtt_ms = live_rtt_ms;
      hud_s.dec_us = avg_dec_us;
      hud_s.fec_recovered = rx->frames_fec_recovered;
      hud_s.frames_dropped = rx->frames_dropped;
      hud_s.mouse_locked = gpu_pipeline_get_mouse_relative(gpu);
      hud_s.audio_muted = hk.audio_muted;
      gpu_pipeline_set_hud_stats(gpu, &hud_s);
      log_out("[RECEIVER] %.1f fps | %.2f Mbps | decoded=%llu | fec_rec=%llu | dropped=%llu | requests=%llu | pkts=%llu | rx_err=%llu | dec_fail=%llu | dec_us=%.0f | rtt_ms=%.1f | early_nk=%llu\n",
              cur_fps, cur_mbps, (unsigned long long)frames_decoded,
              (unsigned long long)rx->frames_fec_recovered,
              (unsigned long long)rx->frames_dropped,
              (unsigned long long)rx->nacks_built,
              (unsigned long long)pkts_period,
              (unsigned long long)rx_err_period,
              (unsigned long long)dec_fail_period,
              avg_dec_us,
              live_rtt_ms,
              (unsigned long long)rx->early_nacks_built);
      dec_us_sum = 0.0;
      dec_us_cnt = 0;
      log_out("[PERIPH] hid=%llu gp=%llu audio=%llu mic=%llu\n",
              (unsigned long long)rxp.hid_tx,
              (unsigned long long)gp_tx_cnt,
              (unsigned long long)audio_rx_cnt,
              (unsigned long long)zc_atomic_load_u64(&rxp.mic_tx));
      if (rx_sock2 != ZC_INVALID_SOCK) {
        log_out("[MULTIPATH] pkts_p2=%llu\n", (unsigned long long)pkts_path2_rx);
      }
      if (zp_guard.rx_auth_drops > last_auth_drops_rx) {
        uint64_t delta = zp_guard.rx_auth_drops - last_auth_drops_rx;
        last_auth_drops_rx = zp_guard.rx_auth_drops;
        log_out("[ZPSYNC] rx_auth_drops=%llu (+%llu/s)\n",
                (unsigned long long)last_auth_drops_rx,
                (unsigned long long)delta);
      }
      last_report_us = now_us;
      frames_period = 0;
      bytes_period = 0;
      pkts_period = 0;
      rx_err_period = 0;
      dec_fail_period = 0;
    }
  }

  log_out("Receiver stopped: %llu frames decoded, %llu completed, %llu FEC recovered, %llu dropped.\n",
          (unsigned long long)frames_decoded,
          (unsigned long long)rx->frames_completed,
          (unsigned long long)rx->frames_fec_recovered,
          (unsigned long long)rx->frames_dropped);

  gpu_pipeline_flush_release_all(gpu);

  if (have_sender_addr) {
    zc_input_event_t rel_ev;
    memset(&rel_ev, 0, sizeof(rel_ev));
    rel_ev.kind = ZC_INPUT_RELEASE_ALL;
    rel_ev.seq = 0U;
    uint8_t rpkt[ZC_INPUT_PKT_SIZE];
    if (zc_input_pack(&rel_ev, rpkt) > 0) {
      for (int i = 0; i < 2; ++i) {
        (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr, rpkt, sizeof(rpkt));
      }
    }
    for (int i = 0; i < 3; ++i) {
      (void)zp_send_pkt(&zp_guard, rx_sock, zp_active, &sender_addr,
                        (const uint8_t *)"ZCBY", 4U);
    }
  }

  gpu_pipeline_set_file_drop_callback(gpu, NULL, NULL);
  gpu_pipeline_set_hotkey_callback(gpu, NULL, NULL);
  gpu_pipeline_set_input_callback(gpu, NULL, NULL);
  if (mic_cap) zc_audio_engine_stop(mic_cap);
  if (audio_play) zc_audio_engine_stop(audio_play);
  free(audio_ring);
  free(rx_last_clip_ext);
  zc_file_rx_destroy(&rx_file_rx);
  if (gp_poller) zc_gamepad_poller_destroy(gp_poller);
  if (!zp_active && rxp.tx_sock != ZC_INVALID_SOCK) zc_closesocket(rxp.tx_sock);

  zc_video_rx_destroy(rx);
  free(rx);
  zp_guard_destroy(&zp_guard);
  if (rx_sock2 != ZC_INVALID_SOCK) {
    zc_closesocket(rx_sock2);
  }
  if (zp_active) {
    zpsync_close(&zp_res);
  } else {
    zc_closesocket(rx_sock);
  }
  gpu_pipeline_destroy(gpu);
  return 0;
}

int main(int argc, char **argv) {
  stream_role_t role = ROLE_NONE;
  stream_codec_t codec = CODEC_ZCVID;
  const char *host = NULL;
  uint16_t port = 9900;
  uint32_t width = 1920;
  uint32_t height = 1080;
  uint32_t fps = 120;
  uint32_t bitrate_mbps = 0;
  uint8_t fec_shards = 1;
  uint64_t max_frames = 0;
  bool use_rio = true;
  zc_net_impair_t sim;
  memset(&sim, 0, sizeof(sim));
  zpsync_stream_opts_t zp_opts;
  memset(&zp_opts, 0, sizeof(zp_opts));
  periph_opts_t periph;
  memset(&periph, 0, sizeof(periph));
  periph.input_enabled = true;
  periph.gamepad_enabled = true;
  periph.audio_enabled = true;
  periph.mic_enabled = false;
  periph.clipboard_enabled = true;
  periph.fullscreen = false;
  periph.beacon_enabled = true;
  periph.hud_enabled = true;
  periph.zcmath_link_ctrl = true;
  periph.zcmath_rc = false;
  periph.audio_out = "default";
  periph.audio_in = "default";
  periph.unicode_ime = true;
  periph.mouse_sens = 1.0f;
  periph.max_clients = 1U;
  periph.guest_input = true;
  periph.mdns_enabled = true;
  bool list_devices = false;
  bool show_status = false;

  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      print_usage(argv[0]);
      return 0;
    } else if (strcmp(argv[i], "--list-devices") == 0) {
      list_devices = true;
    } else if (strcmp(argv[i], "--status") == 0) {
      show_status = true;
    } else if (strcmp(argv[i], "--display") == 0 && i + 1 < argc) {
      int d = atoi(argv[++i]);
      periph.display_idx = (d > 0) ? (uint32_t)d : 0U;
    } else if (strcmp(argv[i], "--input") == 0) {
      periph.input_enabled = true;
    } else if (strcmp(argv[i], "--no-input") == 0) {
      periph.input_enabled = false;
    } else if (strcmp(argv[i], "--mouse-mode") == 0 && i + 1 < argc) {
      const char *m = argv[++i];
      periph.mouse_relative = (strcmp(m, "rel") == 0);
    } else if (strcmp(argv[i], "--gamepad") == 0) {
      periph.gamepad_enabled = true;
    } else if (strcmp(argv[i], "--no-gamepad") == 0) {
      periph.gamepad_enabled = false;
    } else if (strcmp(argv[i], "--audio") == 0) {
      periph.audio_enabled = true;
    } else if (strcmp(argv[i], "--no-audio") == 0) {
      periph.audio_enabled = false;
    } else if (strcmp(argv[i], "--mic") == 0) {
      periph.mic_enabled = true;
    } else if (strcmp(argv[i], "--no-mic") == 0) {
      periph.mic_enabled = false;
    } else if (strcmp(argv[i], "--clipboard") == 0) {
      periph.clipboard_enabled = true;
    } else if (strcmp(argv[i], "--no-clipboard") == 0) {
      periph.clipboard_enabled = false;
    } else if (strcmp(argv[i], "--fullscreen") == 0) {
      periph.fullscreen = true;
    } else if (strcmp(argv[i], "--no-fullscreen") == 0) {
      periph.fullscreen = false;
    } else if (strcmp(argv[i], "--hud") == 0) {
      periph.hud_enabled = true;
    } else if (strcmp(argv[i], "--no-hud") == 0) {
      periph.hud_enabled = false;
    } else if (strcmp(argv[i], "--no-beacon") == 0) {
      periph.beacon_enabled = false;
    } else if (strcmp(argv[i], "--zcmath") == 0) {
      periph.zcmath_link_ctrl = true;
    } else if (strcmp(argv[i], "--no-zcmath") == 0) {
      periph.zcmath_link_ctrl = false;
    } else if (strcmp(argv[i], "--zcmath-rc") == 0 || strcmp(argv[i], "--hahn-weil") == 0) {
      periph.zcmath_rc = true;
    } else if (strcmp(argv[i], "--no-zcmath-rc") == 0) {
      periph.zcmath_rc = false;
    } else if (strcmp(argv[i], "--audio-out") == 0 && i + 1 < argc) {
      periph.audio_out = argv[++i];
    } else if (strcmp(argv[i], "--audio-in") == 0 && i + 1 < argc) {
      periph.audio_in = argv[++i];
    } else if (strcmp(argv[i], "--role") == 0 && i + 1 < argc) {
      const char *v = argv[++i];
      if (strcmp(v, "sender") == 0) role = ROLE_SENDER;
      else if (strcmp(v, "receiver") == 0) role = ROLE_RECEIVER;
      else {
        fprintf(stderr, "Unknown --role '%s'\n", v);
        return 1;
      }
    } else if (strcmp(argv[i], "--codec") == 0 && i + 1 < argc) {
      const char *v = argv[++i];
      if (strcmp(v, "nvenc") == 0 || strcmp(v, "h264") == 0) codec = CODEC_NVENC;
      else if (strcmp(v, "hevc") == 0 || strcmp(v, "h265") == 0) codec = CODEC_HEVC;
      else if (strcmp(v, "zcvid") == 0) codec = CODEC_ZCVID;
      else if (strcmp(v, "pyrowave") == 0) codec = CODEC_PYROWAVE;
      else {
        fprintf(stderr, "Unknown --codec '%s'\n", v);
        return 1;
      }
    } else if ((strcmp(argv[i], "--psk") == 0 || strcmp(argv[i], "--pin") == 0) && i + 1 < argc) {
      periph.psk = argv[++i];
    } else if (strcmp(argv[i], "--pacing") == 0 && i + 1 < argc) {
      const char *pm = argv[++i];
      if (strcmp(pm, "ultra-low") == 0) periph.pacing_mode = 1U;
      else if (strcmp(pm, "smooth") == 0) periph.pacing_mode = 2U;
      else periph.pacing_mode = 0U;
    } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
      const char *sm = argv[++i];
      if (strcmp(sm, "stretch") == 0) periph.scale_mode = ZC_SCALE_STRETCH;
      else if (strcmp(sm, "fill") == 0) periph.scale_mode = ZC_SCALE_FILL;
      else if (strcmp(sm, "integer") == 0) periph.scale_mode = ZC_SCALE_INTEGER;
      else periph.scale_mode = ZC_SCALE_FIT;
    } else if (strcmp(argv[i], "--vsync") == 0 && i + 1 < argc) {
      const char *vm = argv[++i];
      if (strcmp(vm, "on") == 0) periph.vsync_mode = ZC_VSYNC_ON;
      else if (strcmp(vm, "adaptive") == 0) periph.vsync_mode = ZC_VSYNC_ADAPTIVE;
      else periph.vsync_mode = ZC_VSYNC_OFF;
    } else if (strcmp(argv[i], "--color-range") == 0 && i + 1 < argc) {
      const char *cr = argv[++i];
      periph.full_range = (strcmp(cr, "full") == 0);
    } else if (strcmp(argv[i], "--match-display") == 0) {
      periph.match_display = true;
    } else if (strcmp(argv[i], "--virtual-display") == 0) {
      periph.virtual_display = true;
    } else if (strcmp(argv[i], "--hw-cursor") == 0) {
      periph.hw_cursor = true;
    } else if (strcmp(argv[i], "--mute-host") == 0) {
      periph.mute_host = true;
    } else if (strcmp(argv[i], "--aec") == 0) {
      periph.aec_enabled = true;
    } else if (strcmp(argv[i], "--immersive") == 0) {
      periph.immersive = true;
    } else if (strcmp(argv[i], "--no-unicode") == 0) {
      periph.unicode_ime = false;
    } else if (strcmp(argv[i], "--mouse-sens") == 0 && i + 1 < argc) {
      float ms = (float)atof(argv[++i]);
      if (ms < 0.1f) ms = 0.1f;
      if (ms > 5.0f) ms = 5.0f;
      periph.mouse_sens = ms;
    } else if (strcmp(argv[i], "--natural-scroll") == 0) {
      periph.natural_scroll = true;
    } else if (strcmp(argv[i], "--swap-meta-ctrl") == 0) {
      periph.swap_meta_ctrl = true;
    } else if (strcmp(argv[i], "--max-clients") == 0 && i + 1 < argc) {
      int mc = atoi(argv[++i]);
      if (mc < 1) mc = 1;
      if (mc > 4) mc = 4;
      periph.max_clients = (uint8_t)mc;
    } else if (strcmp(argv[i], "--guest-input") == 0 && i + 1 < argc) {
      const char *gi = argv[++i];
      periph.guest_input = (strcmp(gi, "view-only") != 0 && strcmp(gi, "off") != 0);
    } else if (strcmp(argv[i], "--no-mdns") == 0) {
      periph.mdns_enabled = false;
    } else if (strcmp(argv[i], "--send-file") == 0 && i + 1 < argc) {
      periph.send_file = argv[++i];
    } else if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
      host = argv[++i];
    } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
      port = (uint16_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--host2") == 0 && i + 1 < argc) {
      periph.host2 = argv[++i];
    } else if (strcmp(argv[i], "--port2") == 0 && i + 1 < argc) {
      periph.port2 = (uint16_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--bitrate2") == 0 && i + 1 < argc) {
      int v2 = atoi(argv[++i]);
      if (v2 < 0) v2 = 0;
      if (v2 > 4000) v2 = 4000;
      periph.bitrate2_mbps = (uint32_t)v2;
    } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
      width = (uint32_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
      height = (uint32_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
      int v = atoi(argv[++i]);
      fps = (v > 0) ? (uint32_t)v : 120U;
    } else if (strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc) {
      int v = atoi(argv[++i]);
      if (v < 0) v = 0;
      if (v > 4000) v = 4000;
      bitrate_mbps = (uint32_t)v;
    } else if (strcmp(argv[i], "--fec") == 0 && i + 1 < argc) {
      int f = atoi(argv[++i]);
      if (f < 0) f = 0;
      if (f > (int)ZC_MAX_PARITY_SHARDS) f = (int)ZC_MAX_PARITY_SHARDS;
      fec_shards = (uint8_t)f;
    } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
      max_frames = (uint64_t)strtoull(argv[++i], NULL, 10);
    } else if (strcmp(argv[i], "--no-rio") == 0) {
      use_rio = false;
    } else if (strcmp(argv[i], "--zpsync") == 0 && i + 1 < argc) {
      zp_opts.secret = argv[++i];
    } else if (strcmp(argv[i], "--zp-peer") == 0 && i + 1 < argc) {
      zp_opts.peer_ip = argv[++i];
    } else if (strcmp(argv[i], "--zp-port") == 0 && i + 1 < argc) {
      zp_opts.peer_port = (uint16_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--zp-local-port") == 0 && i + 1 < argc) {
      zp_opts.local_port = (uint16_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--zp-birthday") == 0) {
      zp_opts.force_birthday = true;
    } else if (strcmp(argv[i], "--zp-no-sentinel") == 0) {
      zp_opts.disable_sentinel = true;
    } else if (strcmp(argv[i], "--sim-loss") == 0 && i + 1 < argc) {
      sim.loss_pct = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--sim-burst") == 0 && i + 2 < argc) {
      sim.burst_prob_pct = atoi(argv[++i]);
      sim.burst_len = atoi(argv[++i]);
    } else {
      fprintf(stderr, "Unknown option: %s\n", argv[i]);
      print_usage(argv[0]);
      return 1;
    }
  }

  if (list_devices) {
    zc_periph_print_devices(stdout);
    return 0;
  }

  if (show_status) {
    zc_diag_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
#ifdef _WIN32
    snap.backends = "zcvid,h264,hevc,nvenc";
    snap.display_backend = "dxgi";
    snap.audio_backend = "wasapi-adpcm";
#else
    snap.backends = "zcvid";
#  ifdef ZC_HAVE_WAYLAND_PIPEWIRE
    snap.display_backend = "wayland-pipewire/x11";
#  else
    snap.display_backend = "x11/synthetic";
#  endif
    snap.audio_backend = "pulse-adpcm";
#endif
    snap.session_active = false;
    snap.session_codec = zc_codec_name_str(codec);
    snap.width = width;
    snap.height = height;
    snap.fps = fps;
    char buf[1024];
    (void)zc_diag_format_snapshot(&snap, buf, sizeof(buf));
    fputs(buf, stdout);
    return 0;
  }

  if (role == ROLE_NONE) {
    print_usage(argv[0]);
    return 1;
  }

  if (bitrate_mbps == 0) {
    if (codec == CODEC_ZCVID || codec == CODEC_PYROWAVE) {
      /* Self-adapting default from pixel rate:
       * ~26 Mbps (1080p60), ~45 Mbps (4K60), ~64 Mbps (2K240), ~70 Mbps (1080p480). */
      uint64_t px_per_sec = (uint64_t)width * (uint64_t)height * (uint64_t)(fps ? fps : 60U);
      uint64_t auto_mbps = 20ULL + px_per_sec / 20000000ULL;
      if (auto_mbps < 25ULL) auto_mbps = 25ULL;
      if (auto_mbps > 200ULL) auto_mbps = 200ULL;
      bitrate_mbps = (uint32_t)auto_mbps;
    } else {
      bitrate_mbps = 25U;
    }
  }

#ifdef _WIN32
  {
    HANDLE h_in = GetStdHandle(STD_INPUT_HANDLE);
    g_stdin_is_pipe = (h_in != NULL && h_in != INVALID_HANDLE_VALUE &&
                       GetFileType(h_in) == FILE_TYPE_PIPE);
  }
  SetConsoleCtrlHandler(on_console_ctrl, TRUE);
  timeBeginPeriod(1);
#else
  {
    struct stat st_in;
    g_stdin_is_pipe = (fstat(STDIN_FILENO, &st_in) == 0 && S_ISFIFO(st_in.st_mode));
  }
  {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig_int;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
  }
#endif
  enable_low_latency_thread();

#ifdef _WIN32
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    fprintf(stderr, "WSAStartup failed\n");
    timeEndPeriod(1);
    return 1;
  }
#endif

  log_init(role == ROLE_SENDER ? "sender" : "receiver");

  int rc = 0;
  if (role == ROLE_SENDER) {
    rc = run_sender(codec, host ? host : "127.0.0.1", port, width, height, fps,
                    bitrate_mbps * 1000000U, fec_shards, max_frames, use_rio, &sim,
                    &zp_opts, &periph);
  } else {
    rc = run_receiver(codec, host, port, width, height, fps, bitrate_mbps * 1000000U,
                      max_frames, &zp_opts, &periph);
  }

  gpu_pipeline_set_log_file(NULL);
  if (g_log_file) {
    fclose(g_log_file);
    g_log_file = NULL;
  }

#ifdef _WIN32
  WSACleanup();
#endif
  disable_low_latency_thread();
#ifdef _WIN32
  timeEndPeriod(1);
#endif
  return rc;
}
