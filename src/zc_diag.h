/*
 * zc_diag.h - Fixed-buffer redacted diagnostic snapshot formatter (--status).
 *
 * Strictly portable header-only ISO C11 (zero malloc, zero mutable globals).
 * Formats plain-text "Key: Value\n" output into a caller-provided stack buffer
 * with truncation safety and explicit redaction of IPv4, IPv6, port, and
 * secret/PIN/PSK/token values.
 */

#ifndef ZC_DIAG_H
#define ZC_DIAG_H

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  const char *os_arch;
  const char *backends;
  const char *simd_mode;
  const char *display_backend;
  const char *audio_backend;

  bool session_active;
  const char *session_codec;
  uint32_t width;
  uint32_t height;
  uint32_t fps;
  double mbps;
  double rtt_ms;
  uint64_t drops;
  uint64_t fec_recoveries;

  uint64_t capture_errors;
  uint64_t encode_errors;
  uint64_t net_errors;
  uint64_t audio_errors;

  const char *note; /* Optional context string; always redacted before output */
} zc_diag_snapshot_t;

static inline const char *zc_diag_default_os_arch(void) {
#if defined(_WIN32)
#  if defined(_M_ARM64) || defined(__aarch64__)
  return "windows-arm64";
#  else
  return "windows-x64";
#  endif
#elif defined(__APPLE__)
#  if defined(__aarch64__)
  return "macos-arm64";
#  else
  return "macos-x64";
#  endif
#elif defined(__linux__)
#  if defined(__aarch64__)
  return "linux-arm64";
#  elif defined(__x86_64__)
  return "linux-x64";
#  else
  return "linux-other";
#  endif
#else
  return "unknown";
#endif
}

static inline const char *zc_diag_default_simd(void) {
#if defined(__AVX2__)
  return "AVX2";
#elif defined(__ARM_NEON) || defined(__ARM_NEON__)
  return "NEON";
#elif defined(__SSE2__)
  return "SSE2";
#else
  return "SCALAR";
#endif
}

static inline bool zc_diag_append_str_(char *dst, size_t dst_cap, size_t *pos, const char *s) {
  if (!dst || dst_cap == 0U || !pos || !s) return false;
  while (*s != '\0') {
    if (*pos + 1U >= dst_cap) {
      dst[*pos] = '\0';
      return false;
    }
    dst[(*pos)++] = *s++;
  }
  dst[*pos] = '\0';
  return true;
}

static inline bool zc_diag_append_fmt_(char *dst, size_t dst_cap, size_t *pos,
                                       const char *fmt, ...) {
  if (!dst || dst_cap == 0U || !pos || !fmt) return false;
  if (*pos + 1U >= dst_cap) {
    dst[*pos] = '\0';
    return false;
  }
  size_t rem = dst_cap - *pos;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(dst + *pos, rem, fmt, ap);
  va_end(ap);
  if (n < 0) {
    dst[*pos] = '\0';
    return false;
  }
  if ((size_t)n >= rem) {
    *pos = dst_cap - 1U;
    dst[*pos] = '\0';
    return false;
  }
  *pos += (size_t)n;
  return true;
}

static inline bool zc_diag_is_word_char_(unsigned char c) {
  return isalnum(c) != 0 || c == '_' || c == '-';
}

static inline bool zc_diag_is_hex_(unsigned char c) {
  return isxdigit(c) != 0;
}

static inline bool zc_diag_match_ci_(const char *s, const char *kw, size_t *out_len) {
  size_t i = 0U;
  while (kw[i] != '\0') {
    if (s[i] == '\0') return false;
    if (tolower((unsigned char)s[i]) != tolower((unsigned char)kw[i])) return false;
    ++i;
  }
  if (out_len) *out_len = i;
  return true;
}

/* Match secret/port key prefixes at a word boundary, followed by '=' or ':' (or space for port). */
static inline bool zc_diag_match_key_value_(const char *src, size_t i,
                                            size_t *out_after_delim,
                                            bool *out_is_port) {
  static const char *const k_secret_keys[] = {
      "secret", "password", "passwd", "token", "apikey", "api_key", "api-key",
      "psk", "pin", "auth", "zpsync"
  };
  if (i > 0U && zc_diag_is_word_char_((unsigned char)src[i - 1U])) return false;

  for (size_t k = 0U; k < sizeof(k_secret_keys) / sizeof(k_secret_keys[0]); ++k) {
    size_t klen = 0U;
    if (!zc_diag_match_ci_(src + i, k_secret_keys[k], &klen)) continue;
    size_t p = i + klen;
    while (src[p] == ' ' || src[p] == '\t') ++p;
    if (src[p] == '=' || src[p] == ':') {
      ++p;
      while (src[p] == ' ' || src[p] == '\t') ++p;
      if (src[p] != '\0' && src[p] != '\n' && src[p] != '\r') {
        *out_after_delim = p;
        *out_is_port = false;
        return true;
      }
    }
  }

  size_t plen = 0U;
  if (zc_diag_match_ci_(src + i, "port", &plen)) {
    size_t p = i + plen;
    while (src[p] == ' ' || src[p] == '\t') ++p;
    if (src[p] == '=' || src[p] == ':' || (p > i + plen)) {
      if (src[p] == '=' || src[p] == ':') ++p;
      while (src[p] == ' ' || src[p] == '\t') ++p;
      size_t d = p;
      while (isdigit((unsigned char)src[d])) ++d;
      if (d > p && d - p <= 5U && !zc_diag_is_word_char_((unsigned char)src[d])) {
        *out_after_delim = p;
        *out_is_port = true;
        return true;
      }
    }
  }
  return false;
}

/* Match IPv4 literal (with optional :port). Returns length consumed or 0. */
static inline size_t zc_diag_match_ipv4_(const char *s, bool prev_is_word) {
  if (prev_is_word) return 0U;
  size_t p = 0U;
  for (int oct = 0; oct < 4; ++oct) {
    size_t start = p;
    unsigned int val = 0U;
    while (isdigit((unsigned char)s[p])) {
      val = val * 10U + (unsigned int)(s[p] - '0');
      ++p;
      if (p - start > 3U) return 0U;
    }
    if (p == start || val > 255U) return 0U;
    if (oct < 3) {
      if (s[p] != '.') return 0U;
      ++p;
    }
  }
  if (isdigit((unsigned char)s[p]) || s[p] == '.') return 0U;
  /* Consume optional :port suffix */
  if (s[p] == ':') {
    size_t q = p + 1U;
    while (isdigit((unsigned char)s[q])) ++q;
    if (q > p + 1U && q - (p + 1U) <= 5U) {
      p = q;
    }
  }
  return p;
}

/* Match IPv6 literal (bracketed [addr]:port or unbracketed with >=2 colons). */
static inline size_t zc_diag_match_ipv6_(const char *s, bool prev_is_word) {
  if (s[0] == '[') {
    size_t p = 1U;
    size_t colons = 0U;
    size_t hex_chars = 0U;
    while (s[p] != '\0' && s[p] != ']') {
      if (s[p] == ':') {
        ++colons;
      } else if (zc_diag_is_hex_((unsigned char)s[p]) || s[p] == '.' || s[p] == '%' ||
                 isalpha((unsigned char)s[p])) {
        if (zc_diag_is_hex_((unsigned char)s[p])) ++hex_chars;
      } else {
        return 0U;
      }
      ++p;
    }
    if (s[p] == ']' && colons >= 2U && (hex_chars > 0U || colons >= 2U)) {
      ++p;
      if (s[p] == ':') {
        size_t q = p + 1U;
        while (isdigit((unsigned char)s[q])) ++q;
        if (q > p + 1U && q - (p + 1U) <= 5U) p = q;
      }
      return p;
    }
    return 0U;
  }

  if (prev_is_word) return 0U;
  size_t p = 0U;
  size_t colons = 0U;
  size_t hex_chars = 0U;
  while (s[p] != '\0') {
    unsigned char c = (unsigned char)s[p];
    if (c == ':') {
      ++colons;
      ++p;
    } else if (zc_diag_is_hex_(c) || c == '.') {
      if (zc_diag_is_hex_(c)) ++hex_chars;
      ++p;
    } else {
      break;
    }
  }
  if (colons >= 2U && (hex_chars > 0U || strcmp(s, "::") == 0 ||
                       (p >= 2U && s[0] == ':' && s[1] == ':'))) {
    return p;
  }
  return 0U;
}

/* Redact IPv4, IPv6, port, and secret/PIN/PSK/token values from `src` into `dst`.
 * Always NUL-terminates `dst` when `dst_cap > 0`. Returns bytes written (excl. NUL). */
static inline size_t zc_diag_redact_text(const char *src, char *dst, size_t dst_cap) {
  if (!dst || dst_cap == 0U) return 0U;
  dst[0] = '\0';
  if (!src) return 0U;

  size_t i = 0U;
  size_t out = 0U;
  while (src[i] != '\0' && out + 1U < dst_cap) {
    bool prev_word = (i > 0U) && zc_diag_is_word_char_((unsigned char)src[i - 1U]);

    size_t val_start = 0U;
    bool is_port = false;
    if (zc_diag_match_key_value_(src, i, &val_start, &is_port)) {
      while (i < val_start && out + 1U < dst_cap) {
        dst[out++] = src[i++];
      }
      dst[out] = '\0';
      if (is_port) {
        (void)zc_diag_append_str_(dst, dst_cap, &out, "[REDACTED_PORT]");
        while (isdigit((unsigned char)src[i])) ++i;
      } else {
        (void)zc_diag_append_str_(dst, dst_cap, &out, "[REDACTED]");
        if (src[i] == '"' || src[i] == '\'') {
          char q = src[i++];
          while (src[i] != '\0' && src[i] != q) ++i;
          if (src[i] == q) ++i;
        } else {
          while (src[i] != '\0' && src[i] != ' ' && src[i] != '\t' &&
                 src[i] != '\n' && src[i] != '\r' && src[i] != ',' &&
                 src[i] != ';' && src[i] != '&') {
            ++i;
          }
        }
      }
      continue;
    }

    size_t ip6_len = zc_diag_match_ipv6_(src + i, prev_word);
    if (ip6_len > 0U) {
      (void)zc_diag_append_str_(dst, dst_cap, &out, "[REDACTED_IP]");
      i += ip6_len;
      continue;
    }

    size_t ip4_len = zc_diag_match_ipv4_(src + i, prev_word);
    if (ip4_len > 0U) {
      (void)zc_diag_append_str_(dst, dst_cap, &out, "[REDACTED_IP]");
      i += ip4_len;
      continue;
    }

    dst[out++] = src[i++];
  }

  dst[out] = '\0';
  return out;
}

/* Format a redacted plain-text "Key: Value\n" diagnostic snapshot.
 * Truncation-safe; always NUL-terminates `out` when `out_cap > 0`. */
static inline size_t zc_diag_format_snapshot(const zc_diag_snapshot_t *snap,
                                             char *out, size_t out_cap) {
  if (!out || out_cap == 0U) return 0U;
  out[0] = '\0';

  zc_diag_snapshot_t empty;
  memset(&empty, 0, sizeof(empty));
  if (!snap) snap = &empty;

  const char *os_arch = snap->os_arch ? snap->os_arch : zc_diag_default_os_arch();
  const char *backends = snap->backends ? snap->backends : "zcvid";
  const char *simd = snap->simd_mode ? snap->simd_mode : zc_diag_default_simd();
  const char *disp = snap->display_backend ? snap->display_backend : "unknown";
  const char *audio = snap->audio_backend ? snap->audio_backend : "adpcm";
  const char *codec = snap->session_codec ? snap->session_codec : "none";

  size_t pos = 0U;
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "OSArch: %s\n", os_arch);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "Backends: %s\n", backends);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "SIMD: %s\n", simd);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "DisplayBackend: %s\n", disp);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "AudioBackend: %s\n", audio);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "Session: %s\n",
                            snap->session_active ? "active" : "idle");
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "Codec: %s\n", codec);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "Resolution: %ux%u@%u\n",
                            (unsigned)snap->width, (unsigned)snap->height,
                            (unsigned)snap->fps);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "BitrateMbps: %.2f\n", snap->mbps);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "RTTMs: %.2f\n", snap->rtt_ms);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "Drops: %llu\n",
                            (unsigned long long)snap->drops);
  (void)zc_diag_append_fmt_(out, out_cap, &pos, "FECRecoveries: %llu\n",
                            (unsigned long long)snap->fec_recoveries);
  (void)zc_diag_append_fmt_(out, out_cap, &pos,
                            "Errors: capture=%llu encode=%llu net=%llu audio=%llu\n",
                            (unsigned long long)snap->capture_errors,
                            (unsigned long long)snap->encode_errors,
                            (unsigned long long)snap->net_errors,
                            (unsigned long long)snap->audio_errors);

  if (snap->note && snap->note[0] != '\0') {
    char redacted[512];
    (void)zc_diag_redact_text(snap->note, redacted, sizeof(redacted));
    (void)zc_diag_append_fmt_(out, out_cap, &pos, "Note: %s\n", redacted);
  }

  return pos;
}

#ifdef __cplusplus
}
#endif

#endif /* ZC_DIAG_H */
