#include "zc_diag.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_redaction_patterns(void) {
  const char *src =
      "peer=192.168.1.42:9900 alt=[2001:db8::1]:4433 v6=fe80::1234 "
      "port=9900 psk=mySuperSecretKey pin: 482913 token=abc123XYZ "
      "secret=\"top secret\" ok=yes";
  char out[512];
  size_t n = zc_diag_redact_text(src, out, sizeof(out));
  assert(n == strlen(out));

  /* None of the sensitive literals may survive redaction. */
  assert(strstr(out, "192.168.1.42") == NULL);
  assert(strstr(out, "9900") == NULL);
  assert(strstr(out, "2001:db8::1") == NULL);
  assert(strstr(out, "4433") == NULL);
  assert(strstr(out, "fe80::1234") == NULL);
  assert(strstr(out, "mySuperSecretKey") == NULL);
  assert(strstr(out, "482913") == NULL);
  assert(strstr(out, "abc123XYZ") == NULL);
  assert(strstr(out, "top secret") == NULL);

  /* Expected redaction markers and non-sensitive tail remain intact. */
  assert(strstr(out, "[REDACTED_IP]") != NULL);
  assert(strstr(out, "[REDACTED_PORT]") != NULL);
  assert(strstr(out, "[REDACTED]") != NULL);
  assert(strstr(out, "ok=yes") != NULL);
}

static void test_format_and_truncation(void) {
  zc_diag_snapshot_t snap;
  memset(&snap, 0, sizeof(snap));
  snap.os_arch = "linux-x64";
  snap.backends = "zcvid";
  snap.simd_mode = "AVX2";
  snap.display_backend = "wayland-pipewire/x11";
  snap.audio_backend = "pulse-adpcm";
  snap.session_active = true;
  snap.session_codec = "zcvid";
  snap.width = 1920U;
  snap.height = 1080U;
  snap.fps = 120U;
  snap.mbps = 34.50;
  snap.rtt_ms = 2.75;
  snap.drops = 3ULL;
  snap.fec_recoveries = 7ULL;
  snap.capture_errors = 0ULL;
  snap.encode_errors = 1ULL;
  snap.net_errors = 2ULL;
  snap.audio_errors = 0ULL;
  snap.note = "connecting to 10.20.30.40:9900 with pin=778899";

  char full[1024];
  size_t n = zc_diag_format_snapshot(&snap, full, sizeof(full));
  assert(n > 0U && n < sizeof(full));
  assert(strstr(full, "OSArch: linux-x64\n") != NULL);
  assert(strstr(full, "Session: active\n") != NULL);
  assert(strstr(full, "Resolution: 1920x1080@120\n") != NULL);
  assert(strstr(full, "BitrateMbps: 34.50\n") != NULL);
  assert(strstr(full, "FECRecoveries: 7\n") != NULL);
  assert(strstr(full, "Errors: capture=0 encode=1 net=2 audio=0\n") != NULL);
  assert(strstr(full, "10.20.30.40") == NULL);
  assert(strstr(full, "778899") == NULL);
  assert(strstr(full, "[REDACTED_IP]") != NULL);
  assert(strstr(full, "[REDACTED]") != NULL);

  /* Truncation safety: tiny buffer is always NUL-terminated and in-bounds. */
  char tiny[16];
  memset(tiny, 'X', sizeof(tiny));
  size_t tn = zc_diag_format_snapshot(&snap, tiny, sizeof(tiny));
  assert(tn < sizeof(tiny));
  assert(tiny[sizeof(tiny) - 1U] == '\0' || strlen(tiny) == tn);

  /* NULL snapshot produces valid default output. */
  char def_buf[512];
  size_t dn = zc_diag_format_snapshot(NULL, def_buf, sizeof(def_buf));
  assert(dn > 0U && strstr(def_buf, "Session: idle\n") != NULL);
}

int main(void) {
  test_redaction_patterns();
  test_format_and_truncation();
  printf("test_diag passed.\n");
  return 0;
}
