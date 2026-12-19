#ifndef ZC_PERIPH_H
#define ZC_PERIPH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <stdatomic.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Wire Formats (Little-Endian, compact for RUDP/UDP low latency)
 * ========================================================================= */

#define ZC_INPUT_MAGIC "ZCI1"
#define ZC_INPUT_PKT_SIZE 20U

typedef enum {
  ZC_INPUT_KEY = 1,
  ZC_INPUT_MOUSE_ABS = 2,
  ZC_INPUT_MOUSE_REL = 3,
  ZC_INPUT_MOUSE_BTN = 4,
  ZC_INPUT_MOUSE_WHEEL = 5,
  ZC_INPUT_RELEASE_ALL = 6,
  ZC_INPUT_KEY_SYNC = 7,
  ZC_INPUT_UNICODE = 8,
  ZC_INPUT_PEN = 9
} zc_input_kind_t;

#define ZC_PEN_FLAG_IN_CONTACT 0x01U
#define ZC_PEN_FLAG_BARREL     0x02U
#define ZC_PEN_FLAG_ERASER     0x04U
#define ZC_PEN_FLAG_IN_RANGE   0x08U

#define ZC_INPUT_FLAG_DOWN 0x01U
#define ZC_INPUT_FLAG_EXTENDED 0x02U
#define ZC_INPUT_FLAG_HORIZ 0x02U

/* Modifier bitmask for ZC_INPUT_KEY_SYNC and tracker state */
#define ZC_MOD_LCTRL  (1U << 0) /* 0x1D, ext=0 */
#define ZC_MOD_RCTRL  (1U << 1) /* 0x1D, ext=1 */
#define ZC_MOD_LSHIFT (1U << 2) /* 0x2A, ext=0 */
#define ZC_MOD_RSHIFT (1U << 3) /* 0x36, ext=0 */
#define ZC_MOD_LALT   (1U << 4) /* 0x38, ext=0 */
#define ZC_MOD_RALT   (1U << 5) /* 0x38, ext=1 */
#define ZC_MOD_LWIN   (1U << 6) /* 0x5B, ext=1 */
#define ZC_MOD_RWIN   (1U << 7) /* 0x5C, ext=1 */

/* Self-injection tag written to Windows SendInput dwExtraInfo */
#define ZC_INPUT_EXTRA_INFO_TAG 0x5A43494EUL /* "ZCIN" */

#define ZC_MOUSE_BTN_LEFT 1U
#define ZC_MOUSE_BTN_RIGHT 2U
#define ZC_MOUSE_BTN_MIDDLE 3U
#define ZC_MOUSE_BTN_X1 4U
#define ZC_MOUSE_BTN_X2 5U

typedef struct {
  uint8_t kind;   /* zc_input_kind_t */
  uint8_t flags;  /* bit 0 = pressed/down, bit 1 = extended scancode / horiz wheel */
  uint16_t code;  /* AT Set 1 scancode (KEY) or ZC_MOUSE_BTN_* (BTN) */
  int32_t x;      /* ABS: 0..65535 normalized; REL: dx; WHEEL: hdelta */
  int32_t y;      /* ABS: 0..65535 normalized; REL: dy; WHEEL: vdelta (120/notch) */
  uint32_t seq;   /* Monotonic sender sequence */
} zc_input_event_t;

#define ZC_GAMEPAD_MAGIC "ZCGP"
#define ZC_GAMEPAD_PKT_SIZE 24U
#define ZC_MAX_GAMEPADS 4U

/* XInput-compatible button bitmask */
#define ZC_GP_DPAD_UP 0x0001U
#define ZC_GP_DPAD_DOWN 0x0002U
#define ZC_GP_DPAD_LEFT 0x0004U
#define ZC_GP_DPAD_RIGHT 0x0008U
#define ZC_GP_START 0x0010U
#define ZC_GP_BACK 0x0020U
#define ZC_GP_LEFT_THUMB 0x0040U
#define ZC_GP_RIGHT_THUMB 0x0080U
#define ZC_GP_LEFT_SHOULDER 0x0100U
#define ZC_GP_RIGHT_SHOULDER 0x0200U
#define ZC_GP_A 0x1000U
#define ZC_GP_B 0x2000U
#define ZC_GP_X 0x4000U
#define ZC_GP_Y 0x8000U

typedef struct {
  uint8_t index;     /* 0..3 */
  uint8_t connected; /* 0 or 1 */
  uint16_t buttons;  /* ZC_GP_* bitmask */
  uint8_t lt;        /* 0..255 */
  uint8_t rt;        /* 0..255 */
  int16_t lx;        /* -32768..32767 */
  int16_t ly;
  int16_t rx;
  int16_t ry;
  uint32_t seq;
} zc_gamepad_state_t;

#define ZC_AUDIO_OUT_MAGIC "ZCA0"
#define ZC_AUDIO_MIC_MAGIC "ZCM0"
#define ZC_AUDIO_HDR_SIZE 16U
#define ZC_AUDIO_SAMPLE_RATE 48000U
#define ZC_AUDIO_FRAME_SAMPLES 480U /* 10 ms @ 48 kHz */
#define ZC_AUDIO_CODEC_ADPCM 1U
#define ZC_AUDIO_MAX_PKT_SIZE 1200U

typedef struct {
  char magic[4]; /* ZCA0 or ZCM0 */
  uint32_t seq;
  uint32_t sample_rate;
  uint8_t channels;        /* 1 or 2 */
  uint8_t codec;           /* ZC_AUDIO_CODEC_ADPCM */
  uint16_t samples_per_ch; /* typically 480 */
  uint16_t payload_bytes;  /* bytes following 16-byte header */
} zc_audio_hdr_t;

/* Pack / unpack helpers */
int zc_input_pack(const zc_input_event_t *ev, uint8_t out[ZC_INPUT_PKT_SIZE]);
int zc_input_unpack(const uint8_t *buf, size_t len, zc_input_event_t *out);

int zc_gamepad_pack(const zc_gamepad_state_t *gp, uint8_t out[ZC_GAMEPAD_PKT_SIZE]);
int zc_gamepad_unpack(const uint8_t *buf, size_t len, zc_gamepad_state_t *out);

#define ZC_RUMBLE_MAGIC "ZCRB"
#define ZC_RUMBLE_PKT_SIZE 8U

typedef struct {
  uint8_t index;       /* 0..3 */
  uint8_t left_motor;  /* 0..255 */
  uint8_t right_motor; /* 0..255 */
  uint8_t reserved;
} zc_rumble_event_t;

int zc_rumble_pack(const zc_rumble_event_t *rb, uint8_t out[ZC_RUMBLE_PKT_SIZE]);
int zc_rumble_unpack(const uint8_t *buf, size_t len, zc_rumble_event_t *out);

/* Scancode translation (Linux evdev <-> AT Set 1) */
bool zc_scancode_evdev_to_set1(uint16_t evdev, uint16_t *out_set1, bool *out_ext);
bool zc_scancode_set1_to_evdev(uint16_t set1, bool ext, uint16_t *out_evdev);

/* =========================================================================
 * Client-Side Key State Tracker & Coalescing Input Ring Buffer (static inline)
 * ========================================================================= */

typedef struct {
  uint8_t down_std[32]; /* 256-bit bitset for non-extended AT Set 1 scancodes 0x00..0xFF */
  uint8_t down_ext[32]; /* 256-bit bitset for 0xE0-extended scancodes 0x00..0xFF */
  uint8_t mouse_btns;   /* bits 1..5 for ZC_MOUSE_BTN_LEFT..X2 */
  uint32_t seq;
} zc_key_tracker_t;

static inline bool zc_kt_bit_get_(const uint8_t bits[32], uint8_t code) {
  return (bits[code >> 3] & (uint8_t)(1U << (code & 7U))) != 0U;
}

static inline void zc_kt_bit_set_(uint8_t bits[32], uint8_t code) {
  bits[code >> 3] |= (uint8_t)(1U << (code & 7U));
}

static inline void zc_kt_bit_clr_(uint8_t bits[32], uint8_t code) {
  bits[code >> 3] &= (uint8_t)~(1U << (code & 7U));
}

static inline uint32_t zc_kt_next_seq_(zc_key_tracker_t *kt) {
  if (++kt->seq == 0U) kt->seq = 1U;
  return kt->seq;
}

static inline void zc_key_tracker_init(zc_key_tracker_t *kt) {
  if (!kt) return;
  memset(kt, 0, sizeof(*kt));
}

static inline bool zc_key_tracker_on_key(zc_key_tracker_t *kt, uint16_t scancode,
                                         bool ext, bool down,
                                         zc_input_event_t *out_ev) {
  if (!kt || scancode == 0U || scancode > 0xFFU) return false;
  uint8_t sc = (uint8_t)scancode;
  uint8_t *bits = ext ? kt->down_ext : kt->down_std;
  bool was_down = zc_kt_bit_get_(bits, sc);
  if (down == was_down) return false;
  if (down) zc_kt_bit_set_(bits, sc);
  else zc_kt_bit_clr_(bits, sc);
  uint32_t seq = zc_kt_next_seq_(kt);
  if (out_ev) {
    memset(out_ev, 0, sizeof(*out_ev));
    out_ev->kind = ZC_INPUT_KEY;
    out_ev->flags = (uint8_t)((down ? ZC_INPUT_FLAG_DOWN : 0U) |
                              (ext ? ZC_INPUT_FLAG_EXTENDED : 0U));
    out_ev->code = scancode;
    out_ev->seq = seq;
  }
  return true;
}

static inline bool zc_key_tracker_on_mouse_btn(zc_key_tracker_t *kt, uint16_t btn,
                                               bool down,
                                               zc_input_event_t *out_ev) {
  if (!kt || btn < ZC_MOUSE_BTN_LEFT || btn > ZC_MOUSE_BTN_X2) return false;
  uint8_t bit = (uint8_t)(1U << btn);
  bool was_down = (kt->mouse_btns & bit) != 0U;
  if (down == was_down) return false;
  if (down) kt->mouse_btns |= bit;
  else kt->mouse_btns &= (uint8_t)~bit;
  uint32_t seq = zc_kt_next_seq_(kt);
  if (out_ev) {
    memset(out_ev, 0, sizeof(*out_ev));
    out_ev->kind = ZC_INPUT_MOUSE_BTN;
    out_ev->flags = (uint8_t)(down ? ZC_INPUT_FLAG_DOWN : 0U);
    out_ev->code = btn;
    out_ev->seq = seq;
  }
  return true;
}

static inline uint32_t zc_key_tracker_mod_mask(const zc_key_tracker_t *kt) {
  if (!kt) return 0U;
  uint32_t mask = 0U;
  if (zc_kt_bit_get_(kt->down_std, 0x1DU)) mask |= ZC_MOD_LCTRL;
  if (zc_kt_bit_get_(kt->down_ext, 0x1DU)) mask |= ZC_MOD_RCTRL;
  if (zc_kt_bit_get_(kt->down_std, 0x2AU)) mask |= ZC_MOD_LSHIFT;
  if (zc_kt_bit_get_(kt->down_std, 0x36U)) mask |= ZC_MOD_RSHIFT;
  if (zc_kt_bit_get_(kt->down_std, 0x38U)) mask |= ZC_MOD_LALT;
  if (zc_kt_bit_get_(kt->down_ext, 0x38U)) mask |= ZC_MOD_RALT;
  if (zc_kt_bit_get_(kt->down_ext, 0x5BU)) mask |= ZC_MOD_LWIN;
  if (zc_kt_bit_get_(kt->down_ext, 0x5CU)) mask |= ZC_MOD_RWIN;
  return mask;
}

static inline size_t zc_key_tracker_release_all(zc_key_tracker_t *kt,
                                                zc_input_event_t *out_evs,
                                                size_t max_evs) {
  if (!kt) return 0U;
  size_t count = 0U;
  bool had_any = false;

  for (size_t byte_i = 0U; byte_i < 32U; ++byte_i) {
    uint8_t b = kt->down_std[byte_i];
    if (b == 0U) continue;
    for (uint8_t bit = 0U; bit < 8U; ++bit) {
      if ((b & (uint8_t)(1U << bit)) == 0U) continue;
      uint16_t code = (uint16_t)(byte_i * 8U + bit);
      if (code == 0U) continue;
      had_any = true;
      if (out_evs && count < max_evs) {
        zc_input_event_t *ev = &out_evs[count++];
        memset(ev, 0, sizeof(*ev));
        ev->kind = ZC_INPUT_KEY;
        ev->flags = 0U;
        ev->code = code;
        ev->seq = zc_kt_next_seq_(kt);
      }
    }
  }

  for (size_t byte_i = 0U; byte_i < 32U; ++byte_i) {
    uint8_t b = kt->down_ext[byte_i];
    if (b == 0U) continue;
    for (uint8_t bit = 0U; bit < 8U; ++bit) {
      if ((b & (uint8_t)(1U << bit)) == 0U) continue;
      uint16_t code = (uint16_t)(byte_i * 8U + bit);
      if (code == 0U) continue;
      had_any = true;
      if (out_evs && count < max_evs) {
        zc_input_event_t *ev = &out_evs[count++];
        memset(ev, 0, sizeof(*ev));
        ev->kind = ZC_INPUT_KEY;
        ev->flags = ZC_INPUT_FLAG_EXTENDED;
        ev->code = code;
        ev->seq = zc_kt_next_seq_(kt);
      }
    }
  }

  for (uint16_t btn = ZC_MOUSE_BTN_LEFT; btn <= ZC_MOUSE_BTN_X2; ++btn) {
    if ((kt->mouse_btns & (uint8_t)(1U << btn)) == 0U) continue;
    had_any = true;
    if (out_evs && count < max_evs) {
      zc_input_event_t *ev = &out_evs[count++];
      memset(ev, 0, sizeof(*ev));
      ev->kind = ZC_INPUT_MOUSE_BTN;
      ev->flags = 0U;
      ev->code = btn;
      ev->seq = zc_kt_next_seq_(kt);
    }
  }

  if (had_any && out_evs && count < max_evs) {
    zc_input_event_t *ev = &out_evs[count++];
    memset(ev, 0, sizeof(*ev));
    ev->kind = ZC_INPUT_RELEASE_ALL;
    ev->seq = zc_kt_next_seq_(kt);
  }

  memset(kt->down_std, 0, sizeof(kt->down_std));
  memset(kt->down_ext, 0, sizeof(kt->down_ext));
  kt->mouse_btns = 0U;
  return count;
}

#define ZC_INPUT_RING_CAP 256U

/* Single-thread-owned bounded input ring buffer with move coalescing & keyboard priority */
typedef struct {
  zc_input_event_t items[ZC_INPUT_RING_CAP];
  uint32_t head;
  uint32_t tail;
  uint32_t count;
  uint64_t dropped_moves;
  uint64_t coalesced_moves;
} zc_input_ring_t;

static inline void zc_input_ring_init(zc_input_ring_t *r) {
  if (!r) return;
  memset(r, 0, sizeof(*r));
}

static inline void zc_input_ring_clear(zc_input_ring_t *r) {
  if (!r) return;
  r->head = 0U;
  r->tail = 0U;
  r->count = 0U;
}

static inline size_t zc_input_ring_count(const zc_input_ring_t *r) {
  return r ? (size_t)r->count : 0U;
}

static inline bool zc_input_ring_push(zc_input_ring_t *r, const zc_input_event_t *ev) {
  if (!r || !ev) return false;

  /* Invariant 1 & 2: coalesce consecutive ABS or REL mouse moves at tail */
  if (r->count > 0U) {
    uint32_t prev_idx = (r->tail + ZC_INPUT_RING_CAP - 1U) & (ZC_INPUT_RING_CAP - 1U);
    zc_input_event_t *prev = &r->items[prev_idx];
    if (prev->kind == ZC_INPUT_MOUSE_ABS && ev->kind == ZC_INPUT_MOUSE_ABS) {
      *prev = *ev;
      r->coalesced_moves++;
      return true;
    }
    if (prev->kind == ZC_INPUT_MOUSE_REL && ev->kind == ZC_INPUT_MOUSE_REL) {
      int64_t sx = (int64_t)prev->x + (int64_t)ev->x;
      int64_t sy = (int64_t)prev->y + (int64_t)ev->y;
      if (sx > INT32_MAX) sx = INT32_MAX;
      if (sx < INT32_MIN) sx = INT32_MIN;
      if (sy > INT32_MAX) sy = INT32_MAX;
      if (sy < INT32_MIN) sy = INT32_MIN;
      prev->x = (int32_t)sx;
      prev->y = (int32_t)sy;
      prev->seq = ev->seq;
      r->coalesced_moves++;
      return true;
    }
  }

  /* Invariant 3: handle ring full without dropping discrete keyboard/button events */
  if (r->count == ZC_INPUT_RING_CAP) {
    if (ev->kind == ZC_INPUT_MOUSE_ABS || ev->kind == ZC_INPUT_MOUSE_REL ||
        ev->kind == ZC_INPUT_MOUSE_WHEEL) {
      r->dropped_moves++;
      return true;
    }
    uint32_t found = ZC_INPUT_RING_CAP;
    for (uint32_t i = 0U; i < r->count; ++i) {
      uint32_t idx = (r->head + i) & (ZC_INPUT_RING_CAP - 1U);
      uint8_t k = r->items[idx].kind;
      if (k == ZC_INPUT_MOUSE_ABS || k == ZC_INPUT_MOUSE_REL) {
        found = i;
        break;
      }
    }
    if (found == ZC_INPUT_RING_CAP) {
      return false; /* All 256 slots are discrete events; caller must flush and retry */
    }
    for (uint32_t j = found; j + 1U < r->count; ++j) {
      uint32_t dst_idx = (r->head + j) & (ZC_INPUT_RING_CAP - 1U);
      uint32_t src_idx = (r->head + j + 1U) & (ZC_INPUT_RING_CAP - 1U);
      r->items[dst_idx] = r->items[src_idx];
    }
    r->count--;
    r->tail = (r->head + r->count) & (ZC_INPUT_RING_CAP - 1U);
    r->dropped_moves++;
  }

  r->items[r->tail] = *ev;
  r->tail = (r->tail + 1U) & (ZC_INPUT_RING_CAP - 1U);
  r->count++;
  return true;
}

static inline bool zc_input_ring_pop(zc_input_ring_t *r, zc_input_event_t *out_ev) {
  if (!r || !out_ev || r->count == 0U) return false;
  *out_ev = r->items[r->head];
  r->head = (r->head + 1U) & (ZC_INPUT_RING_CAP - 1U);
  r->count--;
  return true;
}

/* =========================================================================
 * Lossy-Link Pointer Settle Retransmission State Machine (zero-malloc C11)
 * ========================================================================= */

#define ZC_POINTER_SETTLE_STEPS 5U
#define ZC_POINTER_SETTLE_JUMP_THRESHOLD 1000

typedef struct {
  bool active;
  bool has_last;
  bool is_jump;
  uint8_t step;
  int32_t x;
  int32_t y;
  int32_t last_x;
  int32_t last_y;
  uint64_t last_move_ms;
  uint64_t next_due_ms;
} zc_pointer_settle_t;

static inline uint64_t zc_pointer_settle_delay_ms_(bool is_jump, uint8_t step) {
  static const uint16_t k_normal_ms[ZC_POINTER_SETTLE_STEPS] = {9U, 22U, 48U, 100U, 185U};
  static const uint16_t k_jump_ms[ZC_POINTER_SETTLE_STEPS]   = {4U, 12U, 28U, 70U,  160U};
  if (step >= ZC_POINTER_SETTLE_STEPS) return 0ULL;
  return (uint64_t)(is_jump ? k_jump_ms[step] : k_normal_ms[step]);
}

static inline void zc_pointer_settle_init(zc_pointer_settle_t *s) {
  if (!s) return;
  memset(s, 0, sizeof(*s));
}

static inline void zc_pointer_settle_cancel(zc_pointer_settle_t *s) {
  if (!s) return;
  s->active = false;
  s->step = 0U;
  s->next_due_ms = 0ULL;
}

static inline void zc_pointer_settle_on_move(zc_pointer_settle_t *s,
                                             int32_t x, int32_t y,
                                             uint64_t now_ms) {
  if (!s) return;
  bool is_jump = false;
  if (s->has_last) {
    int64_t dx = (int64_t)x - (int64_t)s->last_x;
    int64_t dy = (int64_t)y - (int64_t)s->last_y;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    if (dx > (int64_t)ZC_POINTER_SETTLE_JUMP_THRESHOLD ||
        dy > (int64_t)ZC_POINTER_SETTLE_JUMP_THRESHOLD) {
      is_jump = true;
    }
  }
  s->last_x = x;
  s->last_y = y;
  s->has_last = true;
  s->x = x;
  s->y = y;
  s->is_jump = is_jump;
  s->step = 0U;
  s->last_move_ms = now_ms;
  s->next_due_ms = now_ms + zc_pointer_settle_delay_ms_(is_jump, 0U);
  s->active = true;
}

static inline void zc_pointer_settle_on_button(zc_pointer_settle_t *s) {
  zc_pointer_settle_cancel(s);
}

static inline void zc_pointer_settle_on_release_all(zc_pointer_settle_t *s) {
  zc_pointer_settle_cancel(s);
}

static inline void zc_pointer_settle_on_event(zc_pointer_settle_t *s,
                                              const zc_input_event_t *ev,
                                              uint64_t now_ms) {
  if (!s || !ev) return;
  switch (ev->kind) {
    case ZC_INPUT_MOUSE_ABS:
      zc_pointer_settle_on_move(s, ev->x, ev->y, now_ms);
      break;
    case ZC_INPUT_MOUSE_BTN:
      zc_pointer_settle_on_button(s);
      break;
    case ZC_INPUT_RELEASE_ALL:
      zc_pointer_settle_on_release_all(s);
      break;
    default:
      break;
  }
}

static inline bool zc_pointer_settle_next_due_ms(const zc_pointer_settle_t *s,
                                                 uint64_t *out_due_ms) {
  if (!s || !s->active) return false;
  if (out_due_ms) *out_due_ms = s->next_due_ms;
  return true;
}

static inline bool zc_pointer_settle_poll(zc_pointer_settle_t *s,
                                          uint64_t now_ms,
                                          int32_t *out_x,
                                          int32_t *out_y) {
  if (!s || !s->active || now_ms < s->next_due_ms) return false;
  if (out_x) *out_x = s->x;
  if (out_y) *out_y = s->y;
  s->step++;
  if (s->step >= ZC_POINTER_SETTLE_STEPS) {
    s->active = false;
    s->next_due_ms = 0ULL;
  } else {
    s->next_due_ms = s->last_move_ms + zc_pointer_settle_delay_ms_(s->is_jump, s->step);
  }
  return true;
}

/* =========================================================================
 * Audio Codec (IMA-ADPCM 48 kHz 16-bit) & Lock-Free SPSC PCM Ring Buffer
 * ========================================================================= */

typedef struct {
  int16_t prev_sample;
  uint8_t index;
  uint8_t reserved;
} zc_adpcm_state_t;

int zc_audio_encode_packet(const char magic[4], uint32_t seq, uint8_t channels,
                           uint16_t samples_per_ch, const int16_t *pcm,
                           zc_adpcm_state_t state[2], uint8_t *out_pkt,
                           size_t out_cap);

int zc_audio_decode_packet(const uint8_t *pkt, size_t pkt_len,
                           zc_audio_hdr_t *out_hdr, int16_t *out_pcm,
                           size_t max_samples_total);

#define ZC_AUDIO_RING_SAMPLES 16384U /* power of 2 (~170ms @ 48kHz stereo) */

typedef struct {
  int16_t data[ZC_AUDIO_RING_SAMPLES];
#ifdef _WIN32
  volatile long write_pos;
  volatile long read_pos;
#else
  _Atomic uint32_t write_pos;
  _Atomic uint32_t read_pos;
#endif
} zc_audio_ring_t;

void zc_audio_ring_init(zc_audio_ring_t *ring);
void zc_audio_ring_reset(zc_audio_ring_t *ring);
size_t zc_audio_ring_available(const zc_audio_ring_t *ring);
size_t zc_audio_ring_push(zc_audio_ring_t *ring, const int16_t *samples, size_t count);
size_t zc_audio_ring_pop(zc_audio_ring_t *ring, int16_t *out_samples, size_t count);

/* =========================================================================
 * Host Input / Gamepad Injector (Windows SendInput/ViGEm, Linux XTest/uinput)
 * ========================================================================= */

typedef struct zc_input_injector_s zc_input_injector_t;
typedef void (*zc_input_dry_run_cb_t)(const zc_input_event_t *ev, void *userdata);

zc_input_injector_t *zc_input_injector_create(uint32_t display_idx,
                                              bool enable_kb_mouse,
                                              bool enable_gamepad);
void zc_input_injector_set_display(zc_input_injector_t *inj, uint32_t display_idx);
void zc_input_injector_destroy(zc_input_injector_t *inj);
int zc_input_injector_apply_input(zc_input_injector_t *inj, const zc_input_event_t *ev);
int zc_input_injector_apply_gamepad(zc_input_injector_t *inj, const zc_gamepad_state_t *gp);
void zc_input_injector_release_all(zc_input_injector_t *inj);
/* Returns number of currently depressed keys (std + ext) tracked by inj. */
size_t zc_input_injector_active_key_count(const zc_input_injector_t *inj);
void zc_input_injector_set_dry_run(zc_input_injector_t *inj,
                                   zc_input_dry_run_cb_t cb,
                                   void *userdata);
typedef void (*zc_rumble_cb_t)(const zc_rumble_event_t *rb, void *userdata);
void zc_input_injector_set_rumble_cb(zc_input_injector_t *inj,
                                     zc_rumble_cb_t cb,
                                     void *userdata);

/* =========================================================================
 * Client Gamepad Poller (Windows XInput, Linux /dev/input/js*)
 * ========================================================================= */

typedef struct zc_gamepad_poller_s zc_gamepad_poller_t;

zc_gamepad_poller_t *zc_gamepad_poller_create(void);
void zc_gamepad_poller_destroy(zc_gamepad_poller_t *poller);
int zc_gamepad_poller_poll(zc_gamepad_poller_t *poller,
                           zc_gamepad_state_t out_states[ZC_MAX_GAMEPADS],
                           bool out_changed[ZC_MAX_GAMEPADS]);
int zc_gamepad_poller_set_rumble(zc_gamepad_poller_t *poller,
                                 uint8_t index,
                                 uint8_t left_motor,
                                 uint8_t right_motor);

/* =========================================================================
 * Bidirectional Audio Capture & Playback Engine (WASAPI / PulseAudio)
 * ========================================================================= */

typedef struct zc_audio_engine_s zc_audio_engine_t;

typedef void (*zc_audio_pkt_cb_t)(const uint8_t *pkt, size_t pkt_len, void *userdata);

zc_audio_engine_t *zc_audio_capture_start(bool loopback,
                                          uint8_t channels,
                                          const char *device_id,
                                          const char magic[4],
                                          zc_audio_pkt_cb_t cb,
                                          void *userdata);

zc_audio_engine_t *zc_audio_playback_start(uint8_t channels,
                                           const char *device_id,
                                           zc_audio_ring_t *ring);

void zc_audio_engine_stop(zc_audio_engine_t *eng);

/* Clean-room NLMS Acoustic Echo Canceller (zero external SDK) */
#define ZC_AEC_TAPS 64U
#define ZC_AEC_REF_CAP 4096U

typedef struct {
  float weights[ZC_AEC_TAPS];
  float ref_hist[ZC_AEC_REF_CAP];
  uint32_t ref_write;
  uint32_t ref_read;
  bool enabled;
} zc_aec_state_t;

void zc_aec_init(zc_aec_state_t *aec, bool enable);
void zc_aec_push_ref_pcm(zc_aec_state_t *aec, const int16_t *pcm, size_t frames, uint8_t channels);
void zc_aec_process_mic_pcm(zc_aec_state_t *aec, int16_t *pcm, size_t samples_mono);
void zc_audio_engine_set_aec(zc_audio_engine_t *eng, zc_aec_state_t *aec);

/* Host speaker mute guard (unmuted automatically via atexit on disconnect/crash) */
int zc_audio_host_mute_push(void);
void zc_audio_host_mute_restore(void);

/* =========================================================================
 * Bidirectional Clipboard Sync (ZCCB <=1KB & Chunked ZCC2 <=64KB)
 * ========================================================================= */

#define ZC_CLIPBOARD_MAGIC "ZCCB"
#define ZC_CLIPBOARD_HDR_SIZE 10U
#define ZC_CLIPBOARD_MAX_BYTES 1024U
#define ZC_CLIP_CHUNK_MAGIC "ZCC2"
#define ZC_CLIP_CHUNK_HDR_SIZE 16U
#define ZC_CLIP_CHUNK_MAX_PAYLOAD 1024U
#define ZC_CLIP_EXT_MAX_BYTES 65536U

typedef struct {
  uint32_t active_seq;
  uint32_t total_len;
  uint16_t total_chunks;
  uint16_t received_chunks;
  uint8_t chunk_seen[64];
  char buf[ZC_CLIP_EXT_MAX_BYTES + 1U];
} zc_clipboard_reasm_t;

int zc_clipboard_pack(uint32_t seq, const char *utf8, size_t len,
                      uint8_t *out_pkt, size_t out_cap);
int zc_clipboard_unpack(const uint8_t *pkt, size_t pkt_len,
                        uint32_t *out_seq, char *out_utf8, size_t out_cap);
int zc_clipboard_pack_chunk(uint32_t seq, uint32_t total_len,
                            uint16_t chunk_idx, uint16_t total_chunks,
                            const char *data, uint16_t chunk_len,
                            uint8_t *out_pkt, size_t out_cap);
int zc_clipboard_reasm_feed(zc_clipboard_reasm_t *r, const uint8_t *pkt, size_t pkt_len,
                            uint32_t *out_seq, const char **out_utf8, size_t *out_len);
int zc_clipboard_get_text(char *out_utf8, size_t out_cap);
int zc_clipboard_set_text(const char *utf8);

/* =========================================================================
 * Sandboxed File Transfer (ZCFT)
 * ========================================================================= */

#define ZC_FILE_CHUNK_MAGIC "ZCFT"
#define ZC_FILE_CHUNK_HDR_SIZE 16U
#define ZC_FILE_CHUNK_MAX_PAYLOAD 1024U
#define ZC_FILE_MAX_BYTES (16U * 1024U * 1024U)

typedef struct {
  uint32_t active_id;
  uint32_t total_bytes;
  uint16_t total_chunks;
  uint16_t received_chunks;
  uint8_t *data;
  size_t cap;
  uint8_t *chunk_seen;
  size_t seen_cap;
  char file_name[256];
} zc_file_rx_t;

int zc_file_sanitize_name(const char *raw_name, char *out_name, size_t out_cap);
int zc_file_pack_chunk(uint32_t transfer_id, uint32_t total_bytes,
                       uint16_t chunk_idx, uint16_t total_chunks,
                       const uint8_t *data, uint16_t chunk_len,
                       uint8_t *out_pkt, size_t out_cap);
void zc_file_rx_destroy(zc_file_rx_t *rx);
int zc_file_rx_feed(zc_file_rx_t *rx, const uint8_t *pkt, size_t pkt_len,
                    const char *dest_dir, char *out_saved_path, size_t out_path_cap);

/* =========================================================================
 * Host Display Resolution Matcher & Existing IDD Virtual Display Attacher
 * ========================================================================= */

typedef struct {
  bool active;
  uint32_t display_idx;
  char dev_name[64];
  uint32_t orig_w;
  uint32_t orig_h;
  uint32_t orig_hz;
  bool attached_virtual;
} zc_display_guard_t;

int zc_display_match_resolution(zc_display_guard_t *g, uint32_t display_idx,
                                uint32_t target_w, uint32_t target_h, uint32_t target_fps);
int zc_display_attach_virtual_if_present(zc_display_guard_t *g, uint32_t w,
                                         uint32_t h, uint32_t fps,
                                         uint32_t *out_display_idx);
void zc_display_restore(zc_display_guard_t *g);

/* =========================================================================
 * Minimal RFC 6762 mDNS Discovery Packet Helpers (_zcstream._udp.local)
 * ========================================================================= */

#define ZC_MDNS_SERVICE_FQDN "_zcstream._udp.local"

int zc_mdns_build_query(uint8_t *out, size_t out_cap);
int zc_mdns_parse_query(const uint8_t *pkt, size_t len);
int zc_mdns_build_response(const char *host_name, uint32_t ipv4_net_order,
                           uint16_t port, const char *txt_info,
                           uint8_t *out, size_t out_cap);
int zc_mdns_parse_response(const uint8_t *pkt, size_t len,
                           char *out_name, size_t name_cap,
                           char *out_ip, size_t ip_cap,
                           uint16_t *out_port,
                           char *out_txt, size_t txt_cap);

/* =========================================================================
 * Device Enumeration (--list-devices)
 * ========================================================================= */

void zc_periph_print_devices(FILE *out);

#ifdef __cplusplus
}
#endif

#endif /* ZC_PERIPH_H */
