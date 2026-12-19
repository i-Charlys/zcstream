#include "zc_periph.h"
#include "zc_pkt_zcv_validator.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifdef ZC_TEST_HAVE_WIN32_PIPELINE
#include "gpu_pipeline_win32.h"
#endif

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_input_wire_roundtrip(void) {
  zc_input_event_t ev;
  ev.kind = ZC_INPUT_KEY;
  ev.flags = (uint8_t)(ZC_INPUT_FLAG_DOWN | ZC_INPUT_FLAG_EXTENDED);
  ev.code = 0x48U; /* Arrow Up */
  ev.x = -123;
  ev.y = 45678;
  ev.seq = 0x12345678U;

  uint8_t buf[ZC_INPUT_PKT_SIZE];
  assert(zc_input_pack(&ev, buf) == (int)ZC_INPUT_PKT_SIZE);
  assert(memcmp(buf, ZC_INPUT_MAGIC, 4) == 0);

  zc_input_event_t dec;
  memset(&dec, 0, sizeof(dec));
  assert(zc_input_unpack(buf, sizeof(buf), &dec) == 0);
  assert(dec.kind == ev.kind);
  assert(dec.flags == ev.flags);
  assert(dec.code == ev.code);
  assert(dec.x == ev.x);
  assert(dec.y == ev.y);
  assert(dec.seq == ev.seq);

  /* Short or corrupted magic must fail */
  assert(zc_input_unpack(buf, ZC_INPUT_PKT_SIZE - 1U, &dec) < 0);
  buf[0] = 'X';
  assert(zc_input_unpack(buf, sizeof(buf), &dec) < 0);
}

static void test_gamepad_wire_roundtrip(void) {
  zc_gamepad_state_t gp;
  memset(&gp, 0, sizeof(gp));
  gp.index = 2U;
  gp.connected = 1U;
  gp.buttons = ZC_GP_A | ZC_GP_RIGHT_SHOULDER | ZC_GP_START;
  gp.lt = 200U;
  gp.rt = 99U;
  gp.lx = -18000;
  gp.ly = 31000;
  gp.rx = 1234;
  gp.ry = -4321;
  gp.seq = 777U;

  uint8_t buf[ZC_GAMEPAD_PKT_SIZE];
  assert(zc_gamepad_pack(&gp, buf) == (int)ZC_GAMEPAD_PKT_SIZE);

  zc_gamepad_state_t out;
  memset(&out, 0, sizeof(out));
  assert(zc_gamepad_unpack(buf, sizeof(buf), &out) == 0);
  assert(out.index == gp.index);
  assert(out.connected == 1U);
  assert(out.buttons == gp.buttons);
  assert(out.lt == 200U && out.rt == 99U);
  assert(out.lx == -18000 && out.ly == 31000);
  assert(out.rx == 1234 && out.ry == -4321);
  assert(out.seq == 777U);
}

static void test_scancode_mapping(void) {
  uint16_t set1 = 0, evdev = 0;
  bool ext = false;

  /* Letter W (evdev 17 -> Set 1 0x11, not extended) */
  assert(zc_scancode_evdev_to_set1(17U, &set1, &ext));
  assert(set1 == 0x11U && !ext);
  assert(zc_scancode_set1_to_evdev(set1, ext, &evdev) && evdev == 17U);

  /* Arrow Up (evdev 103 -> Set 1 0x48, extended) */
  assert(zc_scancode_evdev_to_set1(103U, &set1, &ext));
  assert(set1 == 0x48U && ext);
  assert(zc_scancode_set1_to_evdev(set1, ext, &evdev) && evdev == 103U);

  /* Left Meta (evdev 125 -> Set 1 0x5B, extended) */
  assert(zc_scancode_evdev_to_set1(125U, &set1, &ext));
  assert(set1 == 0x5BU && ext);
  assert(zc_scancode_set1_to_evdev(set1, ext, &evdev) && evdev == 125U);
}

static void test_adpcm_codec_and_ring(void) {
  int16_t src[ZC_AUDIO_FRAME_SAMPLES * 2U];
  int16_t dec[ZC_AUDIO_FRAME_SAMPLES * 2U];
  for (size_t i = 0; i < ZC_AUDIO_FRAME_SAMPLES; ++i) {
    double th = (double)i * (2.0 * 3.14159265 * 440.0 / 48000.0);
    src[i * 2U + 0U] = (int16_t)(12000.0 * sin(th));
    src[i * 2U + 1U] = (int16_t)(8000.0 * cos(th));
  }

  zc_adpcm_state_t enc_st[2];
  memset(enc_st, 0, sizeof(enc_st));
  uint8_t pkt[ZC_AUDIO_MAX_PKT_SIZE];
  int plen = zc_audio_encode_packet(ZC_AUDIO_OUT_MAGIC, 42U, 2U,
                                    ZC_AUDIO_FRAME_SAMPLES, src, enc_st, pkt,
                                    sizeof(pkt));
  assert(plen == 504);

  zc_audio_hdr_t hdr;
  memset(&hdr, 0, sizeof(hdr));
  int dsamples = zc_audio_decode_packet(pkt, (size_t)plen, &hdr, dec,
                                        ZC_AUDIO_FRAME_SAMPLES * 2U);
  assert(dsamples == (int)ZC_AUDIO_FRAME_SAMPLES);
  assert(hdr.seq == 42U && hdr.channels == 2U && hdr.sample_rate == 48000U);

  double err2 = 0.0;
  for (size_t i = 0; i < ZC_AUDIO_FRAME_SAMPLES * 2U; ++i) {
    double d = (double)src[i] - (double)dec[i];
    err2 += d * d;
  }
  double rmse = sqrt(err2 / (double)(ZC_AUDIO_FRAME_SAMPLES * 2U));
  assert(rmse < 600.0);

  zc_audio_ring_t *ring = (zc_audio_ring_t *)calloc(1, sizeof(*ring));
  assert(ring != NULL);
  zc_audio_ring_init(ring);
  assert(zc_audio_ring_available(ring) == 0U);
  assert(zc_audio_ring_push(ring, dec, ZC_AUDIO_FRAME_SAMPLES * 2U) ==
         ZC_AUDIO_FRAME_SAMPLES * 2U);
  assert(zc_audio_ring_available(ring) == ZC_AUDIO_FRAME_SAMPLES * 2U);

  int16_t popped[ZC_AUDIO_FRAME_SAMPLES * 2U];
  assert(zc_audio_ring_pop(ring, popped, ZC_AUDIO_FRAME_SAMPLES * 2U) ==
         ZC_AUDIO_FRAME_SAMPLES * 2U);
  assert(memcmp(popped, dec, sizeof(popped)) == 0);
  assert(zc_audio_ring_available(ring) == 0U);
  free(ring);
}

static void test_clipboard_wire_roundtrip(void) {
  const char *msg = "Hello Parsec/Moonlight Killer — éàù UTF-8!";
  uint8_t pkt[ZC_CLIPBOARD_HDR_SIZE + ZC_CLIPBOARD_MAX_BYTES];
  int plen = zc_clipboard_pack(99U, msg, strlen(msg), pkt, sizeof(pkt));
  assert(plen == (int)(ZC_CLIPBOARD_HDR_SIZE + strlen(msg)));
  assert(memcmp(pkt, ZC_CLIPBOARD_MAGIC, 4) == 0);

  uint32_t seq = 0;
  char out[ZC_CLIPBOARD_MAX_BYTES + 1U];
  int dlen = zc_clipboard_unpack(pkt, (size_t)plen, &seq, out, sizeof(out));
  assert(dlen == (int)strlen(msg));
  assert(seq == 99U);
  assert(strcmp(out, msg) == 0);

  /* Truncated or bad magic must fail */
  assert(zc_clipboard_unpack(pkt, (size_t)plen - 1U, &seq, out, sizeof(out)) < 0);
  pkt[0] = 'X';
  assert(zc_clipboard_unpack(pkt, (size_t)plen, &seq, out, sizeof(out)) < 0);
}

static void test_device_enumeration_smoke(void) {
  FILE *tmp = tmpfile();
  if (tmp) {
    zc_periph_print_devices(tmp);
    rewind(tmp);
    char line[512];
    bool saw_display = false;
    bool saw_gpu = false;
    while (fgets(line, (int)sizeof(line), tmp)) {
      if (strncmp(line, "DISPLAY|", 8) == 0) saw_display = true;
      if (strncmp(line, "GPU|", 4) == 0) saw_gpu = true;
    }
    assert(saw_display);
    assert(saw_gpu);
    fclose(tmp);
  }
}

/* =========================================================================
 * M3 White-Box Peripheral & Keyboard Buffer Tests
 * ========================================================================= */

static void test_key_tracker_state_and_repeat(void) {
  zc_key_tracker_t kt;
  zc_key_tracker_init(&kt);
  zc_input_event_t ev;

  /* scancode == 0 and out-of-range scancode must be rejected */
  assert(!zc_key_tracker_on_key(&kt, 0U, false, true, &ev));
  assert(!zc_key_tracker_on_key(&kt, 0U, true, true, &ev));
  assert(!zc_key_tracker_on_key(&kt, 0x100U, false, true, &ev));

  /* Orphan UP before DOWN must be ignored */
  assert(!zc_key_tracker_on_key(&kt, 0x11U, false, false, &ev));
  assert(!zc_key_tracker_on_key(&kt, 0x1DU, true, false, &ev));

  /* Standard keys: W (0x11), LCtrl (0x1D), LShift (0x2A), RShift (0x36) */
  assert(zc_key_tracker_on_key(&kt, 0x11U, false, true, &ev));
  assert(ev.kind == ZC_INPUT_KEY && ev.code == 0x11U &&
         ev.flags == ZC_INPUT_FLAG_DOWN && ev.seq == 1U);
  assert(zc_key_tracker_on_key(&kt, 0x1DU, false, true, &ev));
  assert(zc_key_tracker_on_key(&kt, 0x2AU, false, true, &ev));
  assert(zc_key_tracker_on_key(&kt, 0x36U, false, true, &ev));

  /* Extended keys: RCtrl (0x1D|ext), RAlt (0x38|ext), LWin (0x5B|ext) */
  assert(zc_key_tracker_on_key(&kt, 0x1DU, true, true, &ev));
  assert((ev.flags & ZC_INPUT_FLAG_EXTENDED) != 0U);
  assert(zc_key_tracker_on_key(&kt, 0x38U, true, true, &ev));
  assert(zc_key_tracker_on_key(&kt, 0x5BU, true, true, &ev));

  uint32_t expected_mods = ZC_MOD_LCTRL | ZC_MOD_RCTRL | ZC_MOD_LSHIFT |
                           ZC_MOD_RSHIFT | ZC_MOD_RALT | ZC_MOD_LWIN;
  assert(zc_key_tracker_mod_mask(&kt) == expected_mods);

  /* Repeat DOWN deduplication */
  assert(!zc_key_tracker_on_key(&kt, 0x11U, false, true, &ev));
  assert(!zc_key_tracker_on_key(&kt, 0x1DU, false, true, &ev));
  assert(!zc_key_tracker_on_key(&kt, 0x1DU, true, true, &ev));
  assert(!zc_key_tracker_on_key(&kt, 0x5BU, true, true, &ev));

  /* 0x1D std (LCtrl) vs 0x1D ext (RCtrl) independence */
  assert(zc_key_tracker_on_key(&kt, 0x1DU, false, false, &ev));
  assert(ev.code == 0x1DU && ev.flags == 0U);
  assert((zc_key_tracker_mod_mask(&kt) & ZC_MOD_LCTRL) == 0U);
  assert((zc_key_tracker_mod_mask(&kt) & ZC_MOD_RCTRL) != 0U);
  /* Second UP on LCtrl is an orphan UP -> ignored */
  assert(!zc_key_tracker_on_key(&kt, 0x1DU, false, false, &ev));

  /* Release remaining keys and verify clean zero state */
  assert(zc_key_tracker_on_key(&kt, 0x1DU, true, false, &ev));
  assert(zc_key_tracker_on_key(&kt, 0x11U, false, false, &ev));
  assert(zc_key_tracker_on_key(&kt, 0x2AU, false, false, &ev));
  assert(zc_key_tracker_on_key(&kt, 0x36U, false, false, &ev));
  assert(zc_key_tracker_on_key(&kt, 0x38U, true, false, &ev));
  assert(zc_key_tracker_on_key(&kt, 0x5BU, true, false, &ev));
  assert(zc_key_tracker_mod_mask(&kt) == 0U);
}

static void test_key_tracker_release_all(void) {
  zc_key_tracker_t kt;
  zc_key_tracker_init(&kt);
  zc_input_event_t ev;

  assert(zc_key_tracker_on_key(&kt, 0x1DU, false, true, &ev)); /* LCtrl */
  assert(zc_key_tracker_on_key(&kt, 0x38U, false, true, &ev)); /* LAlt */
  assert(zc_key_tracker_on_key(&kt, 0x2AU, false, true, &ev)); /* LShift */
  assert(zc_key_tracker_on_key(&kt, 0x11U, false, true, &ev)); /* W */
  assert(zc_key_tracker_on_key(&kt, 0x38U, true, true, &ev));  /* RAlt(ext) */
  assert(zc_key_tracker_on_mouse_btn(&kt, ZC_MOUSE_BTN_LEFT, true, &ev));
  assert(zc_key_tracker_on_mouse_btn(&kt, ZC_MOUSE_BTN_RIGHT, true, &ev));
  /* Duplicate mouse btn DOWN must deduplicate */
  assert(!zc_key_tracker_on_mouse_btn(&kt, ZC_MOUSE_BTN_LEFT, true, &ev));

  assert(zc_key_tracker_mod_mask(&kt) ==
         (ZC_MOD_LCTRL | ZC_MOD_LALT | ZC_MOD_LSHIFT | ZC_MOD_RALT));

  zc_input_event_t rel[32];
  size_t n = zc_key_tracker_release_all(&kt, rel, 32U);
  /* 4 std keys + 1 ext key + 2 mouse btns + 1 trailing ZC_INPUT_RELEASE_ALL */
  assert(n == 8U);
  assert(zc_key_tracker_mod_mask(&kt) == 0U);

  int saw_w = 0, saw_lctrl = 0, saw_lalt = 0, saw_lshift = 0, saw_ralt = 0;
  int saw_mleft = 0, saw_mright = 0;
  for (size_t i = 0U; i < 7U; ++i) {
    assert((rel[i].flags & ZC_INPUT_FLAG_DOWN) == 0U);
    if (rel[i].kind == ZC_INPUT_KEY) {
      bool ext = (rel[i].flags & ZC_INPUT_FLAG_EXTENDED) != 0U;
      if (rel[i].code == 0x11U && !ext) saw_w++;
      else if (rel[i].code == 0x1DU && !ext) saw_lctrl++;
      else if (rel[i].code == 0x38U && !ext) saw_lalt++;
      else if (rel[i].code == 0x2AU && !ext) saw_lshift++;
      else if (rel[i].code == 0x38U && ext) saw_ralt++;
      else assert(0 && "unexpected KEYUP in release_all");
    } else if (rel[i].kind == ZC_INPUT_MOUSE_BTN) {
      if (rel[i].code == ZC_MOUSE_BTN_LEFT) saw_mleft++;
      else if (rel[i].code == ZC_MOUSE_BTN_RIGHT) saw_mright++;
      else assert(0 && "unexpected MOUSE_BTN UP in release_all");
    } else {
      assert(0 && "unexpected kind before trailing RELEASE_ALL");
    }
  }
  assert(saw_w == 1 && saw_lctrl == 1 && saw_lalt == 1 &&
         saw_lshift == 1 && saw_ralt == 1 && saw_mleft == 1 && saw_mright == 1);
  assert(rel[7].kind == ZC_INPUT_RELEASE_ALL);

  /* Idempotent on second call */
  assert(zc_key_tracker_release_all(&kt, rel, 32U) == 0U);
}

static void test_input_ring_coalesce_and_keyboard_priority(void) {
  zc_input_ring_t ring;
  zc_input_ring_init(&ring);
  zc_input_event_t ev, out;

  /* 1. Wrap-around over 600 push/pop cycles */
  for (uint32_t i = 1U; i <= 600U; ++i) {
    memset(&ev, 0, sizeof(ev));
    ev.kind = ZC_INPUT_KEY;
    ev.flags = ZC_INPUT_FLAG_DOWN;
    ev.code = (uint16_t)((i % 60U) + 1U);
    ev.seq = i;
    assert(zc_input_ring_push(&ring, &ev));
    assert(zc_input_ring_count(&ring) == 1U);
    assert(zc_input_ring_pop(&ring, &out));
    assert(out.seq == i && out.code == ev.code);
    assert(zc_input_ring_count(&ring) == 0U);
  }

  /* 2. Consecutive MOUSE_ABS coalescing */
  for (uint32_t i = 1U; i <= 5U; ++i) {
    memset(&ev, 0, sizeof(ev));
    ev.kind = ZC_INPUT_MOUSE_ABS;
    ev.x = (int32_t)(i * 1000U);
    ev.y = (int32_t)(i * 2000U);
    ev.seq = 1000U + i;
    assert(zc_input_ring_push(&ring, &ev));
  }
  assert(zc_input_ring_count(&ring) == 1U);
  assert(ring.coalesced_moves == 4U);
  assert(zc_input_ring_pop(&ring, &out));
  assert(out.kind == ZC_INPUT_MOUSE_ABS && out.x == 5000 && out.y == 10000 &&
         out.seq == 1005U);

  /* 3. Consecutive MOUSE_REL coalescing + clamping */
  int32_t rel_dx[4] = {10, 20, -5, 1};
  int32_t rel_dy[4] = {-5, 15, 3, 2};
  for (size_t i = 0U; i < 4U; ++i) {
    memset(&ev, 0, sizeof(ev));
    ev.kind = ZC_INPUT_MOUSE_REL;
    ev.x = rel_dx[i];
    ev.y = rel_dy[i];
    ev.seq = (uint32_t)(2000U + i);
    assert(zc_input_ring_push(&ring, &ev));
  }
  assert(zc_input_ring_count(&ring) == 1U);
  assert(zc_input_ring_pop(&ring, &out));
  assert(out.kind == ZC_INPUT_MOUSE_REL && out.x == 26 && out.y == 15 &&
         out.seq == 2003U);

  /* 4. Saturate all 256 slots with alternating MOUSE_ABS / MOUSE_REL,
   *    then verify subsequent ZC_INPUT_KEY and ZC_INPUT_RELEASE_ALL succeed! */
  zc_input_ring_clear(&ring);
  for (uint32_t i = 0U; i < ZC_INPUT_RING_CAP; ++i) {
    memset(&ev, 0, sizeof(ev));
    ev.kind = (i & 1U) ? ZC_INPUT_MOUSE_REL : ZC_INPUT_MOUSE_ABS;
    ev.x = (int32_t)i;
    ev.y = (int32_t)(i * 2U);
    ev.seq = 3000U + i;
    assert(zc_input_ring_push(&ring, &ev));
  }
  assert(zc_input_ring_count(&ring) == ZC_INPUT_RING_CAP);

  memset(&ev, 0, sizeof(ev));
  ev.kind = ZC_INPUT_KEY;
  ev.flags = ZC_INPUT_FLAG_DOWN;
  ev.code = 0x11U;
  ev.seq = 4001U;
  assert(zc_input_ring_push(&ring, &ev));

  memset(&ev, 0, sizeof(ev));
  ev.kind = ZC_INPUT_RELEASE_ALL;
  ev.seq = 4002U;
  assert(zc_input_ring_push(&ring, &ev));

  bool saw_key = false, saw_rel_all = false;
  while (zc_input_ring_pop(&ring, &out)) {
    if (out.kind == ZC_INPUT_KEY && out.seq == 4001U) saw_key = true;
    if (out.kind == ZC_INPUT_RELEASE_ALL && out.seq == 4002U) saw_rel_all = true;
  }
  assert(saw_key && saw_rel_all);

  /* 5. Saturate all 256 slots with discrete KEY events -> 257th push returns false
   *    without corrupting head/tail/count */
  zc_input_ring_clear(&ring);
  for (uint32_t i = 0U; i < ZC_INPUT_RING_CAP; ++i) {
    memset(&ev, 0, sizeof(ev));
    ev.kind = ZC_INPUT_KEY;
    ev.flags = (i & 1U) ? 0U : ZC_INPUT_FLAG_DOWN;
    ev.code = (uint16_t)((i % 80U) + 1U);
    ev.seq = 5000U + i;
    assert(zc_input_ring_push(&ring, &ev));
  }
  assert(zc_input_ring_count(&ring) == ZC_INPUT_RING_CAP);
  uint32_t saved_head = ring.head;
  uint32_t saved_tail = ring.tail;

  memset(&ev, 0, sizeof(ev));
  ev.kind = ZC_INPUT_KEY;
  ev.flags = ZC_INPUT_FLAG_DOWN;
  ev.code = 0x1EU;
  ev.seq = 9999U;
  assert(!zc_input_ring_push(&ring, &ev));
  assert(zc_input_ring_count(&ring) == ZC_INPUT_RING_CAP);
  assert(ring.head == saved_head && ring.tail == saved_tail);

  for (uint32_t i = 0U; i < ZC_INPUT_RING_CAP; ++i) {
    assert(zc_input_ring_pop(&ring, &out));
    assert(out.kind == ZC_INPUT_KEY && out.seq == 5000U + i);
  }
  assert(zc_input_ring_count(&ring) == 0U);
}

typedef struct {
  zc_input_event_t evs[128];
  size_t count;
} dry_run_rec_t;

static void dry_run_recorder(const zc_input_event_t *ev, void *userdata) {
  dry_run_rec_t *rec = (dry_run_rec_t *)userdata;
  assert(rec != NULL && ev != NULL);
  if (rec->count < 128U) {
    rec->evs[rec->count++] = *ev;
  }
}

static void test_input_injector_dry_run_and_destroy_cleanup(void) {
  zc_input_injector_t *inj = zc_input_injector_create(0U, true, false);
  assert(inj != NULL);

  dry_run_rec_t rec;
  memset(&rec, 0, sizeof(rec));
  zc_input_injector_set_dry_run(inj, dry_run_recorder, &rec);

  zc_input_event_t ev;
  /* Press LCtrl (0x1D), LShift (0x2A), W (0x11), LWin (0x5B|ext),
   * VK_PAUSE (0x45 std), NumLock (0x45 ext), and MOUSE_BTN_LEFT */
  struct {
    uint8_t kind;
    uint8_t flags;
    uint16_t code;
    uint32_t seq;
  } downs[7] = {
    {ZC_INPUT_KEY, ZC_INPUT_FLAG_DOWN, 0x1DU, 1U},
    {ZC_INPUT_KEY, ZC_INPUT_FLAG_DOWN, 0x2AU, 2U},
    {ZC_INPUT_KEY, ZC_INPUT_FLAG_DOWN, 0x11U, 3U},
    {ZC_INPUT_KEY, (uint8_t)(ZC_INPUT_FLAG_DOWN | ZC_INPUT_FLAG_EXTENDED), 0x5BU, 4U},
    {ZC_INPUT_KEY, ZC_INPUT_FLAG_DOWN, 0x45U, 5U},
    {ZC_INPUT_KEY, (uint8_t)(ZC_INPUT_FLAG_DOWN | ZC_INPUT_FLAG_EXTENDED), 0x45U, 6U},
    {ZC_INPUT_MOUSE_BTN, ZC_INPUT_FLAG_DOWN, ZC_MOUSE_BTN_LEFT, 7U},
  };
  for (size_t i = 0U; i < 7U; ++i) {
    memset(&ev, 0, sizeof(ev));
    ev.kind = downs[i].kind;
    ev.flags = downs[i].flags;
    ev.code = downs[i].code;
    ev.seq = downs[i].seq;
    assert(zc_input_injector_apply_input(inj, &ev) == 0);
  }
  assert(zc_input_injector_active_key_count(inj) == 6U);
  assert(rec.count == 7U);

  /* Stale out-of-order seq (seq=5 <= last_discrete_seq=7) must be ignored */
  memset(&ev, 0, sizeof(ev));
  ev.kind = ZC_INPUT_KEY;
  ev.flags = 0U;
  ev.code = 0x11U;
  ev.seq = 5U;
  assert(zc_input_injector_apply_input(inj, &ev) == 0);
  assert(rec.count == 7U);
  assert(zc_input_injector_active_key_count(inj) == 6U);

  /* ZC_INPUT_KEY_SYNC clearing dropped LShift while keeping LCtrl + LWin */
  memset(&ev, 0, sizeof(ev));
  ev.kind = ZC_INPUT_KEY_SYNC;
  ev.x = (int32_t)(ZC_MOD_LCTRL | ZC_MOD_LWIN);
  ev.seq = 8U;
  assert(zc_input_injector_apply_input(inj, &ev) == 0);
  assert(rec.count == 8U);
  assert(rec.evs[7].kind == ZC_INPUT_KEY && rec.evs[7].code == 0x2AU &&
         rec.evs[7].flags == 0U);
  assert(zc_input_injector_active_key_count(inj) == 5U);

  /* Destroy must automatically emit KEYUP for all 5 remaining keys (Pause vs NumLock distinct) + mouse btn */
  size_t before_destroy = rec.count;
  zc_input_injector_destroy(inj);

  assert(rec.count == before_destroy + 6U);
  int up_w = 0, up_lctrl = 0, up_lwin = 0, up_pause = 0, up_numlock = 0, up_mleft = 0;
  for (size_t i = before_destroy; i < rec.count; ++i) {
    const zc_input_event_t *re = &rec.evs[i];
    assert((re->flags & ZC_INPUT_FLAG_DOWN) == 0U);
    if (re->kind == ZC_INPUT_KEY) {
      bool ext = (re->flags & ZC_INPUT_FLAG_EXTENDED) != 0U;
      if (re->code == 0x11U && !ext) up_w++;
      else if (re->code == 0x1DU && !ext) up_lctrl++;
      else if (re->code == 0x5BU && ext) up_lwin++;
      else if (re->code == 0x45U && !ext) up_pause++;
      else if (re->code == 0x45U && ext) up_numlock++;
      else assert(0 && "unexpected KEYUP during destroy cleanup");
    } else if (re->kind == ZC_INPUT_MOUSE_BTN) {
      if (re->code == ZC_MOUSE_BTN_LEFT) up_mleft++;
      else assert(0 && "unexpected MOUSE_BTN UP during destroy cleanup");
    } else {
      assert(0 && "unexpected event during destroy cleanup");
    }
  }
  assert(up_w == 1 && up_lctrl == 1 && up_lwin == 1 &&
         up_pause == 1 && up_numlock == 1 && up_mleft == 1);
}

static void test_input_new_kinds_validator_compat(void) {
  zc_input_event_t ev;
  uint8_t pkt[ZC_INPUT_PKT_SIZE];
  zc_input_event_t dec;

  memset(&ev, 0, sizeof(ev));
  ev.kind = ZC_INPUT_RELEASE_ALL;
  ev.seq = 4242U;
  assert(zc_input_pack(&ev, pkt) == (int)ZC_INPUT_PKT_SIZE);
  assert(zc_pkt_zcv_validate_input(pkt, sizeof(pkt)) == ZC_PKT_ZCV_OK);
  memset(&dec, 0, sizeof(dec));
  assert(zc_input_unpack(pkt, sizeof(pkt), &dec) == 0);
  assert(dec.kind == ZC_INPUT_RELEASE_ALL && dec.flags == 0U &&
         dec.code == 0U && dec.x == 0 && dec.y == 0 && dec.seq == 4242U);

  memset(&ev, 0, sizeof(ev));
  ev.kind = ZC_INPUT_KEY_SYNC;
  ev.x = (int32_t)(ZC_MOD_LCTRL | ZC_MOD_RALT | ZC_MOD_LWIN);
  ev.seq = 4243U;
  assert(zc_input_pack(&ev, pkt) == (int)ZC_INPUT_PKT_SIZE);
  assert(zc_pkt_zcv_validate_input(pkt, sizeof(pkt)) == ZC_PKT_ZCV_OK);
  memset(&dec, 0, sizeof(dec));
  assert(zc_input_unpack(pkt, sizeof(pkt), &dec) == 0);
  assert(dec.kind == ZC_INPUT_KEY_SYNC &&
         dec.x == (int32_t)(ZC_MOD_LCTRL | ZC_MOD_RALT | ZC_MOD_LWIN) &&
         dec.seq == 4243U);
}

#if defined(_WIN32) && defined(ZC_TEST_HAVE_WIN32_PIPELINE)
typedef struct {
  zc_input_event_t evs[128];
  size_t count;
  uint32_t hotkey_count;
  gpu_hotkey_action_t last_hotkey;
} win32_wnd_rec_t;

static void win32_test_input_cb(const zc_input_event_t *ev, void *ud) {
  win32_wnd_rec_t *r = (win32_wnd_rec_t *)ud;
  if (r && ev && r->count < 128U) {
    r->evs[r->count++] = *ev;
  }
}

static void win32_test_hotkey_cb(gpu_hotkey_action_t action, uint32_t arg, void *ud) {
  (void)arg;
  win32_wnd_rec_t *r = (win32_wnd_rec_t *)ud;
  if (r) {
    r->hotkey_count++;
    r->last_hotkey = action;
  }
}

static BOOL CALLBACK enum_thread_find_zcwnd(HWND hwnd, LPARAM lp) {
  char cls[64];
  if (GetClassNameA(hwnd, cls, (int)sizeof(cls)) > 0 &&
      strcmp(cls, "ZCRUDPStreamWnd") == 0) {
    *(HWND *)lp = hwnd;
    return FALSE;
  }
  return TRUE;
}

static LPARAM make_wm_key_lp(uint16_t sc, bool ext, bool down) {
  LPARAM lp = 1L | ((LPARAM)(sc & 0xFFU) << 16);
  if (ext) lp |= (1L << 24);
  if (!down) lp |= (1L << 30) | (1L << 31);
  return lp;
}

static void test_win32_wndproc_synthetic_sequence(void) {
  gpu_pipeline_t *p = NULL;
  gpu_pipeline_info_t info;
  memset(&info, 0, sizeof(info));
  int rc = gpu_pipeline_create_zcvid(&p, 320U, 240U, 60U, 6U, 4U, 256U, 128U, false, &info);
  if (rc != 0 || !p) {
    rc = gpu_pipeline_create(&p, 320U, 240U, 60U, 2000000U, false, &info);
  }
  if (rc != 0 || !p) {
    printf("  [SKIP] test_win32_wndproc_synthetic_sequence (no D3D11 adapter: rc=%d)\n", rc);
    return;
  }

  HWND hwnd = NULL;
  EnumThreadWindows(GetCurrentThreadId(), enum_thread_find_zcwnd, (LPARAM)&hwnd);
  assert(hwnd != NULL);
  assert(!IsWindowVisible(hwnd));

  win32_wnd_rec_t rec;
  memset(&rec, 0, sizeof(rec));
  gpu_pipeline_set_input_callback(p, win32_test_input_cb, &rec);
  gpu_pipeline_set_hotkey_callback(p, win32_test_hotkey_cb, &rec);
  assert(gpu_pipeline_pump_events(p) == true);

  /* 1. AltGr (LCtrl + RAlt same GetMessageTime) + LShift + Q must NOT quit */
  memset(&rec, 0, sizeof(rec));
  SendMessageA(hwnd, WM_KEYDOWN, VK_CONTROL, make_wm_key_lp(0x1DU, false, true));
  SendMessageA(hwnd, WM_KEYDOWN, VK_MENU,    make_wm_key_lp(0x38U, true, true));
  SendMessageA(hwnd, WM_KEYDOWN, VK_SHIFT,   make_wm_key_lp(0x2AU, false, true));
  SendMessageA(hwnd, WM_KEYDOWN, 'Q',        make_wm_key_lp(0x10U, false, true));
  assert(gpu_pipeline_pump_events(p) == true);

  bool saw_q_down = false;
  for (size_t i = 0U; i < rec.count; ++i) {
    if (rec.evs[i].kind == ZC_INPUT_KEY && rec.evs[i].code == 0x10U &&
        (rec.evs[i].flags & ZC_INPUT_FLAG_DOWN) != 0U) {
      saw_q_down = true;
    }
  }
  assert(saw_q_down);

  SendMessageA(hwnd, WM_KEYUP, 'Q',        make_wm_key_lp(0x10U, false, false));
  SendMessageA(hwnd, WM_KEYUP, VK_SHIFT,   make_wm_key_lp(0x2AU, false, false));
  SendMessageA(hwnd, WM_KEYUP, VK_MENU,    make_wm_key_lp(0x38U, true, false));
  SendMessageA(hwnd, WM_KEYUP, VK_CONTROL, make_wm_key_lp(0x1DU, false, false));
  assert(gpu_pipeline_pump_events(p) == true);
  assert(gpu_pipeline_get_mod_mask(p) == 0U);

  /* 2. Real Ctrl+Alt+Shift+M hotkey flushes release_all before toggling mouse_relative */
  memset(&rec, 0, sizeof(rec));
  assert(!gpu_pipeline_get_mouse_relative(p));
  SendMessageA(hwnd, WM_KEYDOWN, VK_CONTROL, make_wm_key_lp(0x1DU, false, true));
  SendMessageA(hwnd, WM_KEYDOWN, VK_MENU,    make_wm_key_lp(0x38U, false, true));
  SendMessageA(hwnd, WM_KEYDOWN, VK_SHIFT,   make_wm_key_lp(0x2AU, false, true));
  SendMessageA(hwnd, WM_KEYDOWN, 'M',        make_wm_key_lp(0x32U, false, true));
  bool toggled_on = gpu_pipeline_get_mouse_relative(p);
  /* Immediately disable mouse lock so cursor/ClipCursor is never left active */
  gpu_pipeline_set_mouse_relative(p, false);
  assert(toggled_on == true);
  assert(gpu_pipeline_get_mod_mask(p) == 0U);

  bool saw_rel_all = false;
  bool saw_m_forwarded = false;
  int rel_lctrl = 0, rel_lalt = 0, rel_lshift = 0;
  for (size_t i = 0U; i < rec.count; ++i) {
    if (rec.evs[i].kind == ZC_INPUT_RELEASE_ALL) saw_rel_all = true;
    if (rec.evs[i].kind == ZC_INPUT_KEY) {
      if (rec.evs[i].code == 0x32U) saw_m_forwarded = true;
      if ((rec.evs[i].flags & ZC_INPUT_FLAG_DOWN) == 0U) {
        if (rec.evs[i].code == 0x1DU) rel_lctrl++;
        if (rec.evs[i].code == 0x38U) rel_lalt++;
        if (rec.evs[i].code == 0x2AU) rel_lshift++;
      }
    }
  }
  assert(saw_rel_all && !saw_m_forwarded);
  assert(rel_lctrl == 1 && rel_lalt == 1 && rel_lshift == 1);

  SendMessageA(hwnd, WM_KEYUP, 'M',        make_wm_key_lp(0x32U, false, false));
  SendMessageA(hwnd, WM_KEYUP, VK_SHIFT,   make_wm_key_lp(0x2AU, false, false));
  SendMessageA(hwnd, WM_KEYUP, VK_MENU,    make_wm_key_lp(0x38U, false, false));
  SendMessageA(hwnd, WM_KEYUP, VK_CONTROL, make_wm_key_lp(0x1DU, false, false));
  assert(gpu_pipeline_pump_events(p) == true);

  /* 3. WM_KILLFOCUS drains release_all immediately */
  memset(&rec, 0, sizeof(rec));
  SendMessageA(hwnd, WM_KEYDOWN, VK_CONTROL, make_wm_key_lp(0x1DU, false, true));
  SendMessageA(hwnd, WM_KEYDOWN, 'W',        make_wm_key_lp(0x11U, false, true));
  SendMessageA(hwnd, WM_KILLFOCUS, 0, 0);
  assert(gpu_pipeline_get_mod_mask(p) == 0U);
  int kill_w_up = 0, kill_ctrl_up = 0, kill_rel_all = 0;
  for (size_t i = 0U; i < rec.count; ++i) {
    if (rec.evs[i].kind == ZC_INPUT_RELEASE_ALL) kill_rel_all++;
    if (rec.evs[i].kind == ZC_INPUT_KEY && (rec.evs[i].flags & ZC_INPUT_FLAG_DOWN) == 0U) {
      if (rec.evs[i].code == 0x11U) kill_w_up++;
      if (rec.evs[i].code == 0x1DU) kill_ctrl_up++;
    }
  }
  assert(kill_w_up == 1 && kill_ctrl_up == 1 && kill_rel_all == 1);

  /* 4. WM_QUIT in gpu_pipeline_pump_events still drains pending input_ring,
   *    and WM_CLOSE flushes release_all before PostQuitMessage */
  memset(&rec, 0, sizeof(rec));
  SendMessageA(hwnd, WM_KEYDOWN, 'W', make_wm_key_lp(0x11U, false, true));
  assert(rec.count == 0U); /* Buffered in input_ring prior to pump_events */
  PostMessageA(hwnd, WM_QUIT, 0, 0);
  assert(gpu_pipeline_pump_events(p) == false);
  assert(rec.count == 1U && rec.evs[0].kind == ZC_INPUT_KEY &&
         rec.evs[0].code == 0x11U && (rec.evs[0].flags & ZC_INPUT_FLAG_DOWN) != 0U);

  memset(&rec, 0, sizeof(rec));
  SendMessageA(hwnd, WM_CLOSE, 0, 0);
  int close_w_up = 0, close_rel_all = 0;
  for (size_t i = 0U; i < rec.count; ++i) {
    if (rec.evs[i].kind == ZC_INPUT_RELEASE_ALL) close_rel_all++;
    if (rec.evs[i].kind == ZC_INPUT_KEY && rec.evs[i].code == 0x11U &&
        (rec.evs[i].flags & ZC_INPUT_FLAG_DOWN) == 0U) {
      close_w_up++;
    }
  }
  assert(close_w_up == 1 && close_rel_all == 1);
  /* Drain the WM_QUIT posted by WM_CLOSE */
  MSG qmsg;
  while (PeekMessageA(&qmsg, NULL, WM_QUIT, WM_QUIT, PM_REMOVE)) {}

  gpu_pipeline_destroy(p);
}
#endif

static void test_dry_run_unicode_pen_cb(const zc_input_event_t *ev, void *ud) {
  int *cnt = (int *)ud;
  if (ev && (ev->kind == ZC_INPUT_UNICODE || ev->kind == ZC_INPUT_PEN)) (*cnt)++;
}

static void test_unicode_pen_rumble_aec_clip2_file_mdns(void) {
  /* 1. Unicode + Pen wire roundtrip & dry-run injection */
  int dry_cnt = 0;
  zc_input_injector_t *inj = zc_input_injector_create(0U, true, false);
  assert(inj != NULL);
  zc_input_injector_set_dry_run(inj, test_dry_run_unicode_pen_cb, &dry_cnt);
  zc_input_event_t u_ev;
  memset(&u_ev, 0, sizeof(u_ev));
  u_ev.kind = ZC_INPUT_UNICODE;
  u_ev.x = 0x1F680; /* emoji */
  u_ev.seq = 42U;
  uint8_t pkt[ZC_INPUT_PKT_SIZE];
  assert(zc_input_pack(&u_ev, pkt) == (int)ZC_INPUT_PKT_SIZE);
  assert(zc_pkt_zcv_validate_input(pkt, sizeof(pkt)) == ZC_PKT_ZCV_OK);
  zc_input_event_t u_dec;
  assert(zc_input_unpack(pkt, sizeof(pkt), &u_dec) == 0);
  assert(u_dec.kind == ZC_INPUT_UNICODE && u_dec.x == 0x1F680);
  assert(zc_input_injector_apply_input(inj, &u_dec) == 0);

  zc_input_event_t pen_ev;
  memset(&pen_ev, 0, sizeof(pen_ev));
  pen_ev.kind = ZC_INPUT_PEN;
  pen_ev.x = 32768;
  pen_ev.y = 16384;
  pen_ev.code = 512U;
  pen_ev.flags = ZC_PEN_FLAG_IN_RANGE | ZC_PEN_FLAG_IN_CONTACT | ZC_PEN_FLAG_BARREL;
  assert(zc_input_pack(&pen_ev, pkt) == (int)ZC_INPUT_PKT_SIZE);
  assert(zc_pkt_zcv_validate_input(pkt, sizeof(pkt)) == ZC_PKT_ZCV_OK);
  zc_input_event_t p_dec;
  assert(zc_input_unpack(pkt, sizeof(pkt), &p_dec) == 0);
  assert(p_dec.kind == ZC_INPUT_PEN && p_dec.code == 512U &&
         (p_dec.flags & ZC_PEN_FLAG_BARREL) != 0U);
  assert(zc_input_injector_apply_input(inj, &p_dec) == 0);
  assert(dry_cnt == 2);
  zc_input_injector_destroy(inj);

  /* 2. Rumble wire pack/unpack + validator */
  zc_rumble_event_t rb = {2U, 200U, 100U, 0U}, rb_dec;
  uint8_t rbuf[ZC_RUMBLE_PKT_SIZE];
  assert(zc_rumble_pack(&rb, rbuf) == (int)ZC_RUMBLE_PKT_SIZE);
  assert(zc_pkt_zcv_validate_rumble(rbuf, sizeof(rbuf)) == ZC_PKT_ZCV_OK);
  assert(zc_rumble_unpack(rbuf, sizeof(rbuf), &rb_dec) == 0);
  assert(rb_dec.index == 2U && rb_dec.left_motor == 200U && rb_dec.right_motor == 100U);
  rb.index = 5U;
  assert(zc_rumble_pack(&rb, rbuf) < 0);

  /* 3. Clean-room NLMS AEC reduces synthetic delayed echo */
  zc_aec_state_t aec;
  zc_aec_init(&aec, true);
  double in_energy = 0.0, out_energy = 0.0;
  for (int blk = 0; blk < 20; ++blk) {
    int16_t ref[240];
    int16_t mic[240];
    for (int n = 0; n < 240; ++n) {
      int t = blk * 240 + n;
      ref[n] = (int16_t)(6000.0 * sin(0.11 * (double)t) + 3000.0 * cos(0.27 * (double)t));
      int src_t = (t >= 6) ? (t - 6) : 0;
      int16_t echo = (int16_t)(0.5 * (6000.0 * sin(0.11 * (double)src_t) +
                                      3000.0 * cos(0.27 * (double)src_t)));
      mic[n] = echo;
      if (blk >= 10) in_energy += (double)echo * (double)echo;
    }
    zc_aec_push_ref_pcm(&aec, ref, 240U, 1U);
    zc_aec_process_mic_pcm(&aec, mic, 240U);
    if (blk >= 10) {
      for (int n = 0; n < 240; ++n) {
        out_energy += (double)mic[n] * (double)mic[n];
      }
    }
  }
  assert(out_energy < in_energy * 0.25);

  /* 4. Chunked clipboard ZCC2 roundtrip (4096 bytes) */
  char long_txt[4097];
  for (size_t i = 0; i < 4096U; ++i) long_txt[i] = (char)('A' + (i % 26U));
  long_txt[4096] = '\0';
  zc_clipboard_reasm_t creasm;
  memset(&creasm, 0, sizeof(creasm));
  const char *got_utf8 = NULL;
  size_t got_len = 0U;
  uint32_t got_seq = 0U;
  for (uint16_t ci = 3U;; --ci) {
    uint8_t cpkt[ZC_CLIP_CHUNK_HDR_SIZE + ZC_CLIP_CHUNK_MAX_PAYLOAD];
    int plen = zc_clipboard_pack_chunk(77U, 4096U, ci, 4U,
                                       long_txt + (size_t)ci * 1024U, 1024U,
                                       cpkt, sizeof(cpkt));
    assert(plen == (int)(ZC_CLIP_CHUNK_HDR_SIZE + 1024U));
    assert(zc_pkt_zcv_validate_clip_chunk(cpkt, (size_t)plen) == ZC_PKT_ZCV_OK);
    int r = zc_clipboard_reasm_feed(&creasm, cpkt, (size_t)plen, &got_seq, &got_utf8, &got_len);
    if (ci == 0U) {
      assert(r == 1 && got_seq == 77U && got_len == 4096U);
      assert(memcmp(got_utf8, long_txt, 4096U) == 0);
      break;
    } else {
      assert(r == 0);
    }
  }

  /* 5. Sandboxed File Transfer (ZCFT) name sanitization + reassembly */
  char clean_fn[128];
  assert(zc_file_sanitize_name("../../evil\\..\\sub/zcft_unit:test?.bin", clean_fn, sizeof(clean_fn)) == 0);
  assert(strstr(clean_fn, "..") == NULL && strchr(clean_fn, '/') == NULL && strchr(clean_fn, '\\') == NULL);
  const char *safe_name = "zcft_test_roundtrip.bin";
  uint8_t file_payload[2500];
  for (size_t i = 0; i < sizeof(file_payload); ++i) file_payload[i] = (uint8_t)((i * 37U) & 0xFFU);
  zc_file_rx_t frx;
  memset(&frx, 0, sizeof(frx));
  char saved_path[768] = {0};
  uint8_t fpkt[ZC_FILE_CHUNK_HDR_SIZE + ZC_FILE_CHUNK_MAX_PAYLOAD];
  int f0 = zc_file_pack_chunk(9U, (uint32_t)sizeof(file_payload), 0U, 4U,
                              (const uint8_t *)safe_name, (uint16_t)strlen(safe_name),
                              fpkt, sizeof(fpkt));
  assert(f0 > 0 && zc_pkt_zcv_validate_file_chunk(fpkt, (size_t)f0) == ZC_PKT_ZCV_OK);
  assert(zc_file_rx_feed(&frx, fpkt, (size_t)f0, ".", saved_path, sizeof(saved_path)) == 0);
  for (uint16_t ci = 1U; ci <= 3U; ++ci) {
    size_t off = (size_t)(ci - 1U) * 1024U;
    uint16_t cl = (uint16_t)((sizeof(file_payload) - off > 1024U) ? 1024U : (sizeof(file_payload) - off));
    int fn = zc_file_pack_chunk(9U, (uint32_t)sizeof(file_payload), ci, 4U,
                                file_payload + off, cl, fpkt, sizeof(fpkt));
    assert(fn > 0 && zc_pkt_zcv_validate_file_chunk(fpkt, (size_t)fn) == ZC_PKT_ZCV_OK);
    int r = zc_file_rx_feed(&frx, fpkt, (size_t)fn, ".", saved_path, sizeof(saved_path));
    if (ci < 3U) assert(r == 0);
    else assert(r == 1);
  }
  FILE *rf = fopen(saved_path, "rb");
  assert(rf != NULL);
  uint8_t readback[2500];
  assert(fread(readback, 1U, sizeof(readback), rf) == sizeof(file_payload));
  fclose(rf);
  assert(memcmp(readback, file_payload, sizeof(file_payload)) == 0);
  remove(saved_path);
  zc_file_rx_destroy(&frx);

  /* 6. Minimal RFC 6762 mDNS query/response roundtrip */
  uint8_t mq[128];
  int mql = zc_mdns_build_query(mq, sizeof(mq));
  assert(mql > 12 && zc_mdns_parse_query(mq, (size_t)mql) == 1);
  uint32_t ipv4_net = 0U;
  const uint8_t ipb[4] = {192U, 168U, 1U, 42U};
  memcpy(&ipv4_net, ipb, 4);
  uint8_t mr[512];
  int mrl = zc_mdns_build_response("gaming-rig", ipv4_net, 9900U, "codec=zcvid;fps=120", mr, sizeof(mr));
  assert(mrl > 24);
  assert(zc_mdns_parse_query(mr, (size_t)mrl) == 0);
  char out_name[64], out_ip[32], out_txt[128];
  uint16_t out_port = 0U;
  assert(zc_mdns_parse_response(mr, (size_t)mrl, out_name, sizeof(out_name),
                                out_ip, sizeof(out_ip), &out_port, out_txt, sizeof(out_txt)) == 0);
  assert(strcmp(out_name, "gaming-rig") == 0);
  assert(strcmp(out_ip, "192.168.1.42") == 0);
  assert(out_port == 9900U);
  assert(strstr(out_txt, "codec=zcvid") != NULL);
}

static void test_pointer_settle_retransmit(void) {
  zc_pointer_settle_t s;
  zc_pointer_settle_init(&s);
  uint64_t due = 0ULL;
  int32_t x = 0, y = 0;

  assert(!zc_pointer_settle_next_due_ms(&s, &due));
  assert(!zc_pointer_settle_poll(&s, 100ULL, &x, &y));

  /* Normal schedule: [9, 22, 48, 100, 185] ms */
  static const uint64_t k_norm[5] = {9ULL, 22ULL, 48ULL, 100ULL, 185ULL};
  zc_pointer_settle_on_move(&s, 1000, 2000, 1000ULL);
  for (int i = 0; i < 5; ++i) {
    assert(zc_pointer_settle_next_due_ms(&s, &due));
    assert(due == 1000ULL + k_norm[i]);
    assert(!zc_pointer_settle_poll(&s, 1000ULL + k_norm[i] - 1ULL, &x, &y));
    assert(zc_pointer_settle_poll(&s, 1000ULL + k_norm[i], &x, &y));
    assert(x == 1000 && y == 2000);
  }
  assert(!zc_pointer_settle_next_due_ms(&s, &due));
  assert(!zc_pointer_settle_poll(&s, 2000ULL, &x, &y));

  /* Large jump (delta > 1000): [4, 12, 28, 70, 160] ms */
  static const uint64_t k_jump[5] = {4ULL, 12ULL, 28ULL, 70ULL, 160ULL};
  zc_pointer_settle_on_move(&s, 2001, 2000, 3000ULL);
  assert(s.is_jump);
  for (int i = 0; i < 5; ++i) {
    assert(zc_pointer_settle_next_due_ms(&s, &due));
    assert(due == 3000ULL + k_jump[i]);
    assert(!zc_pointer_settle_poll(&s, 3000ULL + k_jump[i] - 1ULL, &x, &y));
    assert(zc_pointer_settle_poll(&s, 3000ULL + k_jump[i], &x, &y));
    assert(x == 2001 && y == 2000);
  }
  assert(!zc_pointer_settle_next_due_ms(&s, &due));

  /* New move resets schedule immediately; delta == 1000 is normal (not jump). */
  zc_pointer_settle_on_move(&s, 3001, 2000, 4000ULL);
  assert(!s.is_jump);
  assert(zc_pointer_settle_next_due_ms(&s, &due) && due == 4009ULL);
  zc_pointer_settle_on_move(&s, 3050, 2010, 4005ULL);
  assert(zc_pointer_settle_next_due_ms(&s, &due) && due == 4014ULL);

  /* Button event cancels pending settle immediately. */
  zc_input_event_t bev;
  memset(&bev, 0, sizeof(bev));
  bev.kind = ZC_INPUT_MOUSE_BTN;
  zc_pointer_settle_on_event(&s, &bev, 4006ULL);
  assert(!zc_pointer_settle_next_due_ms(&s, &due));
  assert(!zc_pointer_settle_poll(&s, 5000ULL, &x, &y));

  /* Release-all event cancels pending settle immediately. */
  zc_pointer_settle_on_move(&s, 3100, 2020, 5000ULL);
  assert(zc_pointer_settle_next_due_ms(&s, &due));
  zc_pointer_settle_on_release_all(&s);
  assert(!zc_pointer_settle_next_due_ms(&s, &due));
  assert(!zc_pointer_settle_poll(&s, 6000ULL, &x, &y));
}

int main(void) {
  test_input_wire_roundtrip();
  test_gamepad_wire_roundtrip();
  test_scancode_mapping();
  test_clipboard_wire_roundtrip();
  test_adpcm_codec_and_ring();
  test_device_enumeration_smoke();
  test_key_tracker_state_and_repeat();
  test_key_tracker_release_all();
  test_input_ring_coalesce_and_keyboard_priority();
  test_input_injector_dry_run_and_destroy_cleanup();
  test_input_new_kinds_validator_compat();
  test_unicode_pen_rumble_aec_clip2_file_mdns();
  test_pointer_settle_retransmit();
#if defined(_WIN32) && defined(ZC_TEST_HAVE_WIN32_PIPELINE)
  test_win32_wndproc_synthetic_sequence();
#endif
  printf("test_periph passed (wire + scancodes + clipboard + ADPCM + SPSC ring + enumeration + key_tracker + input_ring + injector dry_run + validator compat + pointer settle + win32 synthetic wndproc).\n");
  return 0;
}
