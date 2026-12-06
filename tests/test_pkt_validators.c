/*
 * test_pkt_validators.c - Problem #7 Adversarial Fuzz & Round-Trip Suite
 *                         for zcstream Certified Zero-Copy Validators
 *
 * Verifies:
 *   - 0 false rejections across valid video, NACK, input, gamepad, audio,
 *     clipboard, live control, and EC record header corpora
 *   - 100% rejection of malformed/truncated/corrupted/overflow packets
 *     (15,000+ adversarial fuzz cases) BEFORE mutating any receiver/unpack state
 */

#include "zc_pkt_zcv_validator.h"
#include "zcrudp_video_bridge.h"
#include "zc_periph.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t xorshift32_t(uint32_t *s) {
  uint32_t x = *s;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *s = x ? x : 0xA5A5A5A5U;
  return x;
}

static void wr16le(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void wr32le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
  p[2] = (uint8_t)((v >> 16) & 0xFFU);
  p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t test_video_fuzz(void) {
  uint32_t rng = 0x13572468U;
  uint32_t cases = 0U;

  zc_video_rx_t *rx = (zc_video_rx_t *)calloc(1, sizeof(*rx));
  assert(rx != NULL);
  assert(zc_video_rx_init(rx, 64U * ZC_FRAG_MTU) == 0);

  uint8_t pkt[sizeof(zc_video_hdr_t) + ZC_FRAG_MTU + 8U];

  /* 1. 2,000 valid data & parity packets -> 0 false rejections */
  for (uint32_t i = 0U; i < 2000U; ++i) {
    uint16_t total_frags = (uint16_t)(1U + (xorshift32_t(&rng) % 64U));
    uint16_t tail_len = (uint16_t)(1U + (xorshift32_t(&rng) % ZC_FRAG_MTU));
    bool is_parity = (xorshift32_t(&rng) & 3U) == 0U;
    uint8_t parity_cnt = is_parity ? (uint8_t)(1U + (xorshift32_t(&rng) % 4U))
                                   : (uint8_t)(xorshift32_t(&rng) % 5U);
    uint16_t frag_idx = is_parity
                            ? (uint16_t)(total_frags + (xorshift32_t(&rng) % parity_cnt))
                            : (uint16_t)(xorshift32_t(&rng) % total_frags);
    uint16_t plen = is_parity
                        ? ((total_frags > 1U) ? (uint16_t)ZC_FRAG_MTU : tail_len)
                        : ((frag_idx + 1U == total_frags) ? tail_len : (uint16_t)ZC_FRAG_MTU);
    uint8_t flags = (uint8_t)((xorshift32_t(&rng) & 1U) | (is_parity ? ZC_VIDEO_FLAG_PARITY : 0U));

    memset(pkt, 0x5A, sizeof(pkt));
    wr16le(pkt + 0, ZC_VIDEO_MAGIC);
    wr16le(pkt + 2, tail_len);
    wr32le(pkt + 4, 100U + i);
    wr16le(pkt + 8, frag_idx);
    wr16le(pkt + 10, total_frags);
    wr16le(pkt + 12, plen);
    pkt[14] = flags;
    pkt[15] = parity_cnt;

    assert(zc_pkt_zcv_validate_video_pkt(pkt, 16U + plen) == ZC_PKT_ZCV_OK);
    cases++;
  }

  /* 2. 3,000 adversarial corrupted/truncated/overflow packets -> 100% rejected, 0 RX state change */
  assert(zc_pkt_zcv_validate_video_pkt(NULL, 16U) == ZC_PKT_ZCV_ERR_NULL);
  cases++;
  for (uint32_t i = 0U; i < 3000U; ++i) {
    uint16_t total_frags = (uint16_t)(1U + (xorshift32_t(&rng) % 32U));
    uint16_t tail_len = (uint16_t)(1U + (xorshift32_t(&rng) % ZC_FRAG_MTU));
    uint16_t frag_idx = (uint16_t)(xorshift32_t(&rng) % total_frags);
    uint16_t plen = (frag_idx + 1U == total_frags) ? tail_len : (uint16_t)ZC_FRAG_MTU;
    memset(pkt, 0xCD, sizeof(pkt));
    wr16le(pkt + 0, ZC_VIDEO_MAGIC);
    wr16le(pkt + 2, tail_len);
    wr32le(pkt + 4, 5000U + i);
    wr16le(pkt + 8, frag_idx);
    wr16le(pkt + 10, total_frags);
    wr16le(pkt + 12, plen);
    pkt[14] = 0U;
    pkt[15] = 0U;
    size_t pkt_len = 16U + plen;

    uint32_t mode = i % 9U;
    if (mode == 0U) {
      pkt_len = xorshift32_t(&rng) % 16U; /* truncated header */
    } else if (mode == 1U) {
      pkt[0] ^= 0x01U; /* bad magic */
    } else if (mode == 2U) {
      wr16le(pkt + 2, 0U); /* tail_len == 0 */
    } else if (mode == 3U) {
      wr16le(pkt + 2, ZC_FRAG_MTU + 1U); /* tail_len > MTU */
    } else if (mode == 4U) {
      wr16le(pkt + 10, 0U); /* total_frags == 0 */
    } else if (mode == 5U) {
      wr16le(pkt + 8, total_frags + 4U); /* frag_idx OOB */
    } else if (mode == 6U) {
      pkt[14] |= 0x04U; /* invalid flag bit */
    } else if (mode == 7U) {
      pkt[15] = 5U; /* parity_count > 4 */
    } else {
      pkt_len = (pkt_len > 16U) ? (pkt_len - 1U) : (pkt_len + 1U); /* length mismatch */
    }

    assert(zc_pkt_zcv_validate_video_pkt(pkt, pkt_len) != ZC_PKT_ZCV_OK);
    uint64_t comp_before = rx->frames_completed;
    uint64_t drop_before = rx->frames_dropped;
    assert(zc_video_rx_feed(rx, pkt, pkt_len, NULL, NULL, NULL, NULL) == -1);
    assert(rx->frames_completed == comp_before);
    assert(rx->frames_dropped == drop_before);
    cases++;
  }

  for (uint32_t i = 0U; i < ZC_RX_SLOTS; ++i) {
    assert(rx->slots[i].used == false);
  }
  zc_video_rx_destroy(rx);
  free(rx);
  return cases;
}

static uint32_t test_nack_fuzz(void) {
  uint32_t rng = 0x24681357U;
  uint32_t cases = 0U;
  uint8_t buf[ZC_NACK_HDR_SZ + 2U * ZC_NACK_MAX_FRAGS + 16U];

  for (uint32_t i = 0U; i < 1500U; ++i) {
    uint16_t cnt = (i % 20U == 0U) ? 0U : (uint16_t)(1U + (xorshift32_t(&rng) % ZC_NACK_MAX_FRAGS));
    memcpy(buf, ZC_NACK_MAGIC, 4);
    wr32le(buf + 4, i);
    wr16le(buf + 8, cnt);
    for (uint16_t k = 0U; k < cnt; ++k) wr16le(buf + 10 + 2U * k, k);
    assert(zc_pkt_zcv_validate_nack(buf, 10U + 2U * cnt) == ZC_PKT_ZCV_OK);
    cases++;
  }

  assert(zc_pkt_zcv_validate_nack(NULL, 10U) == ZC_PKT_ZCV_ERR_NULL);
  cases++;
  for (uint32_t i = 0U; i < 1500U; ++i) {
    uint16_t cnt = (uint16_t)(1U + (xorshift32_t(&rng) % 256U));
    memcpy(buf, ZC_NACK_MAGIC, 4);
    wr32le(buf + 4, i);
    wr16le(buf + 8, cnt);
    size_t len = 10U + 2U * cnt;
    uint32_t mode = i % 4U;
    if (mode == 0U) len = xorshift32_t(&rng) % 10U;
    else if (mode == 1U) buf[3] ^= 0xFFU;
    else if (mode == 2U) wr16le(buf + 8, ZC_NACK_MAX_FRAGS + 1U + (i % 100U));
    else len = 10U + 2U * cnt - 1U;
    assert(zc_pkt_zcv_validate_nack(buf, len) != ZC_PKT_ZCV_OK);
    cases++;
  }
  return cases;
}

static uint32_t test_periph_fuzz(void) {
  uint32_t rng = 0xCAFE1234U;
  uint32_t cases = 0U;

  /* Input & Gamepad valid + adversarial */
  for (uint32_t i = 0U; i < 1000U; ++i) {
    zc_input_event_t ev;
    ev.kind = (uint8_t)(1U + (i % 5U));
    ev.flags = (uint8_t)(i & 3U);
    ev.code = (uint16_t)(i & 0xFFU);
    ev.x = (int32_t)xorshift32_t(&rng);
    ev.y = (int32_t)xorshift32_t(&rng);
    ev.seq = i;
    uint8_t ibuf[ZC_INPUT_PKT_SIZE + 4U];
    assert(zc_input_pack(&ev, ibuf) == (int)ZC_INPUT_PKT_SIZE);
    assert(zc_pkt_zcv_validate_input(ibuf, ZC_INPUT_PKT_SIZE) == ZC_PKT_ZCV_OK);
    zc_input_event_t dec;
    memset(&dec, 0xAA, sizeof(dec));
    assert(zc_input_unpack(ibuf, ZC_INPUT_PKT_SIZE, &dec) == 0);
    assert(dec.seq == ev.seq && dec.x == ev.x && dec.y == ev.y);
    cases++;

    /* Corrupt/truncate/oversize -> rejected without modifying sentinel */
    uint8_t bad_len_case = (uint8_t)(i % 3U);
    zc_input_event_t sentinel;
    memset(&sentinel, 0x55, sizeof(sentinel));
    dec = sentinel;
    if (bad_len_case == 0U) {
      assert(zc_input_unpack(ibuf, ZC_INPUT_PKT_SIZE - 1U, &dec) < 0);
    } else if (bad_len_case == 1U) {
      assert(zc_input_unpack(ibuf, ZC_INPUT_PKT_SIZE + 1U, &dec) < 0);
    } else {
      ibuf[i % 4U] ^= 0x01U;
      assert(zc_input_unpack(ibuf, ZC_INPUT_PKT_SIZE, &dec) < 0);
    }
    assert(memcmp(&dec, &sentinel, sizeof(dec)) == 0);
    cases++;

    zc_gamepad_state_t gp;
    memset(&gp, 0, sizeof(gp));
    gp.index = (uint8_t)(i & 3U);
    gp.connected = 1U;
    gp.buttons = (uint16_t)xorshift32_t(&rng);
    gp.lt = (uint8_t)i;
    gp.rt = (uint8_t)(i >> 2);
    gp.lx = (int16_t)xorshift32_t(&rng);
    gp.ly = (int16_t)xorshift32_t(&rng);
    gp.rx = (int16_t)xorshift32_t(&rng);
    gp.ry = (int16_t)xorshift32_t(&rng);
    gp.seq = i;
    uint8_t gbuf[ZC_GAMEPAD_PKT_SIZE + 4U];
    assert(zc_gamepad_pack(&gp, gbuf) == (int)ZC_GAMEPAD_PKT_SIZE);
    assert(zc_pkt_zcv_validate_gamepad(gbuf, ZC_GAMEPAD_PKT_SIZE) == ZC_PKT_ZCV_OK);
    zc_gamepad_state_t gp_dec;
    assert(zc_gamepad_unpack(gbuf, ZC_GAMEPAD_PKT_SIZE, &gp_dec) == 0);
    assert(gp_dec.seq == gp.seq && gp_dec.buttons == gp.buttons);
    cases++;

    zc_gamepad_state_t gp_sent;
    memset(&gp_sent, 0x77, sizeof(gp_sent));
    gp_dec = gp_sent;
    if (bad_len_case == 0U) {
      assert(zc_gamepad_unpack(gbuf, ZC_GAMEPAD_PKT_SIZE - 2U, &gp_dec) < 0);
    } else if (bad_len_case == 1U) {
      assert(zc_gamepad_unpack(gbuf, ZC_GAMEPAD_PKT_SIZE + 2U, &gp_dec) < 0);
    } else {
      gbuf[i % 4U] ^= 0x80U;
      assert(zc_gamepad_unpack(gbuf, ZC_GAMEPAD_PKT_SIZE, &gp_dec) < 0);
    }
    assert(memcmp(&gp_dec, &gp_sent, sizeof(gp_dec)) == 0);
    cases++;
  }

  /* Audio valid + adversarial */
  for (uint32_t i = 0U; i < 1000U; ++i) {
    uint8_t ch = (uint8_t)(1U + (i & 1U));
    uint16_t spc = (uint16_t)(16U + (i % 465U));
    int16_t pcm[ZC_AUDIO_FRAME_SAMPLES * 2U];
    int16_t dec_pcm[ZC_AUDIO_FRAME_SAMPLES * 2U];
    for (size_t s = 0U; s < (size_t)spc * ch; ++s) {
      pcm[s] = (int16_t)((int32_t)(xorshift32_t(&rng) & 0x7FFFU) - 16384);
    }
    zc_adpcm_state_t st[2];
    memset(st, 0, sizeof(st));
    uint8_t abuf[ZC_AUDIO_MAX_PKT_SIZE];
    const char *magic = (i & 2U) ? ZC_AUDIO_MIC_MAGIC : ZC_AUDIO_OUT_MAGIC;
    int plen = zc_audio_encode_packet(magic, i, ch, spc, pcm, st, abuf, sizeof(abuf));
    assert(plen > 0);
    assert(zc_pkt_zcv_validate_audio(abuf, (size_t)plen) == ZC_PKT_ZCV_OK);
    zc_audio_hdr_t ah;
    assert(zc_audio_decode_packet(abuf, (size_t)plen, &ah, dec_pcm, ZC_AUDIO_FRAME_SAMPLES * 2U) == (int)spc);
    cases++;

    uint32_t mode = i % 5U;
    if (mode == 0U) abuf[12] = 0U; /* channels=0 */
    else if (mode == 1U) abuf[12] = 3U; /* channels=3 */
    else if (mode == 2U) abuf[13] = 2U; /* bad codec */
    else if (mode == 3U) wr16le(abuf + 14, 0U); /* samples_per_ch=0 */
    else plen -= 1; /* truncated nibble stream */
    assert(zc_pkt_zcv_validate_audio(abuf, (size_t)plen) != ZC_PKT_ZCV_OK);
    assert(zc_audio_decode_packet(abuf, (size_t)plen, &ah, dec_pcm, ZC_AUDIO_FRAME_SAMPLES * 2U) < 0);
    cases++;
  }

  /* Clipboard valid + adversarial */
  for (uint32_t i = 0U; i < 1000U; ++i) {
    char txt[ZC_CLIPBOARD_MAX_BYTES + 1U];
    size_t tlen = (size_t)(i % (ZC_CLIPBOARD_MAX_BYTES + 1U));
    for (size_t k = 0U; k < tlen; ++k) txt[k] = (char)('A' + (k % 26U));
    txt[tlen] = '\0';
    uint8_t cbuf[ZC_CLIPBOARD_HDR_SIZE + ZC_CLIPBOARD_MAX_BYTES];
    int plen = zc_clipboard_pack(i, txt, tlen, cbuf, sizeof(cbuf));
    assert(plen == (int)(ZC_CLIPBOARD_HDR_SIZE + tlen));
    assert(zc_pkt_zcv_validate_clipboard(cbuf, (size_t)plen) == ZC_PKT_ZCV_OK);
    uint32_t out_seq = 0U;
    char out_txt[ZC_CLIPBOARD_MAX_BYTES + 1U];
    assert(zc_clipboard_unpack(cbuf, (size_t)plen, &out_seq, out_txt, sizeof(out_txt)) == (int)tlen);
    cases++;

    uint32_t mode = i % 3U;
    if (mode == 0U) wr16le(cbuf + 8, ZC_CLIPBOARD_MAX_BYTES + 1U);
    else if (mode == 1U) cbuf[0] = 'X';
    else if (plen > (int)ZC_CLIPBOARD_HDR_SIZE) plen -= 1;
    else plen = 5;
    assert(zc_pkt_zcv_validate_clipboard(cbuf, (size_t)plen) != ZC_PKT_ZCV_OK);
    assert(zc_clipboard_unpack(cbuf, (size_t)plen, &out_seq, out_txt, sizeof(out_txt)) < 0);
    cases++;
  }

  return cases;
}

static uint32_t test_live_ctrl_and_ec_fuzz(void) {
  uint32_t rng = 0xDEADBEEFU;
  uint32_t cases = 0U;

  static const struct {
    const char *tag;
    size_t min_len;
    bool exact;
  } ctrl_specs[] = {
      {"ZCHI", 8U, false},  {"ZCHB", 4U, true},  {"ZCBY", 4U, false},
      {"ZCSY", 4U, false},  {"ZCPG", 12U, false},{"ZCPN", 12U, false},
      {"ZCMO", 8U, false},  {"ZCAC", 12U, false},{"ZCEC", 8U, false},
      {"ZCPK", 12U, false}, {"ZCPM", 8U, false}
  };

  uint8_t buf[64];
  for (uint32_t i = 0U; i < 1800U; ++i) {
    size_t idx = i % (sizeof(ctrl_specs) / sizeof(ctrl_specs[0]));
    memset(buf, 0x11, sizeof(buf));
    memcpy(buf, ctrl_specs[idx].tag, 4);
    size_t vlen = ctrl_specs[idx].exact
                      ? ctrl_specs[idx].min_len
                      : (ctrl_specs[idx].min_len + (xorshift32_t(&rng) % 16U));
    assert(zc_pkt_zcv_validate_live_ctrl(buf, vlen) == ZC_PKT_ZCV_OK);
    cases++;

    /* Reject truncated or length-mismatched ZCHB or bad tag */
    if (ctrl_specs[idx].exact) {
      assert(zc_pkt_zcv_validate_live_ctrl(buf, 5U) != ZC_PKT_ZCV_OK);
      assert(zc_pkt_zcv_validate_live_ctrl(buf, 3U) != ZC_PKT_ZCV_OK);
    } else {
      assert(zc_pkt_zcv_validate_live_ctrl(buf, ctrl_specs[idx].min_len - 1U) != ZC_PKT_ZCV_OK);
    }
    buf[3] = '!';
    assert(zc_pkt_zcv_validate_live_ctrl(buf, vlen) == ZC_PKT_ZCV_ERR_BAD_MAGIC);
    cases += 2U;
  }
  assert(zc_pkt_zcv_validate_live_ctrl(NULL, 4U) == ZC_PKT_ZCV_ERR_NULL);
  cases++;

  /* EC packed records header valid + adversarial fuzz */
  uint8_t ecbuf[512];
  for (uint32_t i = 0U; i < 1500U; ++i) {
    uint32_t chunks = 1U + (xorshift32_t(&rng) % ZC_PKT_ZCV_EC_MAX_CHUNKS);
    bool tq_v4 = (i & 1U) != 0U;
    bool tq_zcrb = tq_v4 && ((i & 2U) != 0U);
    ecbuf[0] = (uint8_t)(chunks | (tq_zcrb ? 0x80U : 0U));
    uint32_t max_words = 0U;
    size_t data_bytes = 0U;
    for (uint32_t c = 0U; c < chunks; ++c) {
      uint32_t w = 2U * (1U + (xorshift32_t(&rng) % 16U));
      uint32_t b = 1U + (xorshift32_t(&rng) % 8U);
      wr32le(ecbuf + 1U + c * 8U, w);
      wr32le(ecbuf + 5U + c * 8U, b);
      max_words += w;
      data_bytes += b;
    }
    size_t total_len = 1U + (size_t)chunks * 8U + data_bytes;
    assert(total_len <= sizeof(ecbuf));
    assert(zc_pkt_zcv_validate_ec_records_hdr(ecbuf, total_len, max_words, tq_v4) == ZC_PKT_ZCV_OK);
    cases++;

    uint32_t mode = i % 6U;
    if (mode == 0U) {
      ecbuf[0] = 0U; /* chunks = 0 */
    } else if (mode == 1U) {
      ecbuf[0] = (uint8_t)(ZC_PKT_ZCV_EC_MAX_CHUNKS + 1U); /* chunks > 32 */
    } else if (mode == 2U) {
      ecbuf[0] |= 0x80U;
      tq_v4 = false; /* tq_zcrb && !tq_v4 */
    } else if (mode == 3U) {
      wr32le(ecbuf + 1U, 3U); /* odd words */
    } else if (mode == 4U) {
      max_words = (max_words > 0U) ? (max_words - 1U) : 0U; /* words > max_words */
    } else {
      total_len -= 1U; /* truncated data */
    }
    assert(zc_pkt_zcv_validate_ec_records_hdr(ecbuf, total_len, max_words, tq_v4) != ZC_PKT_ZCV_OK);
    cases++;
  }

  return cases;
}

static uint32_t test_new_parity_pkt_validators_fuzz(void) {
  uint32_t rng = 0x51A7BEEFU;
  uint32_t cases = 0U;

  /* 1. ZCRB (8 bytes exact, index 0..3) */
  for (uint32_t i = 0U; i < 400U; ++i) {
    uint8_t rb[12];
    memcpy(rb, "ZCRB", 4);
    rb[4] = (uint8_t)(i & 3U);
    rb[5] = (uint8_t)(xorshift32_t(&rng) & 0xFFU);
    rb[6] = (uint8_t)(xorshift32_t(&rng) & 0xFFU);
    rb[7] = 0U;
    assert(zc_pkt_zcv_validate_rumble(rb, 8U) == ZC_PKT_ZCV_OK);
    cases++;
    assert(zc_pkt_zcv_validate_rumble(rb, 7U) == ZC_PKT_ZCV_ERR_TRUNCATED);
    assert(zc_pkt_zcv_validate_rumble(rb, 9U) == ZC_PKT_ZCV_ERR_LENGTH_MISMATCH);
    rb[4] = 4U;
    assert(zc_pkt_zcv_validate_rumble(rb, 8U) == ZC_PKT_ZCV_ERR_BAD_FIELD);
    rb[4] = 0U;
    rb[0] = 'X';
    assert(zc_pkt_zcv_validate_rumble(rb, 8U) == ZC_PKT_ZCV_ERR_BAD_MAGIC);
    cases += 4U;
  }
  assert(zc_pkt_zcv_validate_rumble(NULL, 8U) == ZC_PKT_ZCV_ERR_NULL);
  cases++;

  /* 2. ZCCR (24B header + 0..1024B payload) */
  uint8_t *cur = (uint8_t *)malloc(24U + 1024U + 32U);
  assert(cur != NULL);
  for (uint32_t i = 0U; i < 600U; ++i) {
    uint16_t dlen = (uint16_t)(xorshift32_t(&rng) % 1025U);
    memset(cur, 0x33, 24U + dlen);
    memcpy(cur, "ZCCR", 4);
    wr32le(cur + 4U, i);
    wr16le(cur + 22U, dlen);
    assert(zc_pkt_zcv_validate_cursor(cur, 24U + (size_t)dlen) == ZC_PKT_ZCV_OK);
    cases++;
    if (dlen > 0U) {
      assert(zc_pkt_zcv_validate_cursor(cur, 24U + (size_t)dlen - 1U) == ZC_PKT_ZCV_ERR_TRUNCATED);
      cases++;
    }
    wr16le(cur + 22U, 1025U);
    assert(zc_pkt_zcv_validate_cursor(cur, 24U + 1025U) == ZC_PKT_ZCV_ERR_BAD_FIELD);
    cur[2] = '!';
    assert(zc_pkt_zcv_validate_cursor(cur, 24U + (size_t)dlen) == ZC_PKT_ZCV_ERR_BAD_MAGIC);
    cases += 2U;
  }
  assert(zc_pkt_zcv_validate_cursor(NULL, 24U) == ZC_PKT_ZCV_ERR_NULL);
  free(cur);
  cases++;

  /* 3. ZCC2 & ZCFT (16B header + 0..1024B chunk payload) */
  uint8_t *cb = (uint8_t *)malloc(16U + 1024U + 32U);
  assert(cb != NULL);
  for (uint32_t i = 0U; i < 800U; ++i) {
    const bool is_file = (i & 1U) != 0U;
    uint16_t clen = (uint16_t)(xorshift32_t(&rng) % 1025U);
    memset(cb, 0x55, 16U + clen);
    memcpy(cb, is_file ? "ZCFT" : "ZCC2", 4);
    wr32le(cb + 4U, i);
    wr32le(cb + 8U, (uint32_t)clen);
    wr16le(cb + 12U, clen);
    if (is_file) {
      assert(zc_pkt_zcv_validate_file_chunk(cb, 16U + (size_t)clen) == ZC_PKT_ZCV_OK);
      if (clen > 0U) assert(zc_pkt_zcv_validate_file_chunk(cb, 16U + (size_t)clen - 1U) == ZC_PKT_ZCV_ERR_TRUNCATED);
      wr16le(cb + 12U, 1025U);
      assert(zc_pkt_zcv_validate_file_chunk(cb, 16U + 1025U) == ZC_PKT_ZCV_ERR_BAD_FIELD);
      cb[0] = 'Q';
      assert(zc_pkt_zcv_validate_file_chunk(cb, 16U) == ZC_PKT_ZCV_ERR_BAD_MAGIC);
    } else {
      assert(zc_pkt_zcv_validate_clip_chunk(cb, 16U + (size_t)clen) == ZC_PKT_ZCV_OK);
      if (clen > 0U) assert(zc_pkt_zcv_validate_clip_chunk(cb, 16U + (size_t)clen - 1U) == ZC_PKT_ZCV_ERR_TRUNCATED);
      wr16le(cb + 12U, 1025U);
      assert(zc_pkt_zcv_validate_clip_chunk(cb, 16U + 1025U) == ZC_PKT_ZCV_ERR_BAD_FIELD);
      cb[0] = 'Q';
      assert(zc_pkt_zcv_validate_clip_chunk(cb, 16U) == ZC_PKT_ZCV_ERR_BAD_MAGIC);
    }
    cases += 4U;
  }
  assert(zc_pkt_zcv_validate_clip_chunk(NULL, 16U) == ZC_PKT_ZCV_ERR_NULL);
  assert(zc_pkt_zcv_validate_file_chunk(NULL, 16U) == ZC_PKT_ZCV_ERR_NULL);
  free(cb);
  cases += 2U;
  return cases;
}

int main(void) {
  uint32_t total = 0U;
  total += test_video_fuzz();
  total += test_nack_fuzz();
  total += test_periph_fuzz();
  total += test_live_ctrl_and_ec_fuzz();
  total += test_new_parity_pkt_validators_fuzz();
  assert(total >= 15000U);
  printf("test_pkt_validators: %u valid + adversarial fuzz cases PASSED (0 false rejections, 100%% malformed rejected)!\n",
         total);
  return 0;
}
