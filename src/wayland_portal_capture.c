/*
 * wayland_portal_capture.c - Wayland desktop capture via XDG Desktop Portal + PipeWire
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "wayland_portal_capture.h"
#include <stddef.h>

#ifdef ZC_HAVE_WAYLAND_PIPEWIRE

#include <dbus/dbus.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/debug/types.h>
#include <spa/pod/builder.h>

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct zc_wl_cap_s {
  uint32_t out_w;
  uint32_t out_h;
  uint32_t target_fps;

  pthread_t thread;
  bool thread_started;
  atomic_bool stop_flag;
  atomic_bool failed_flag;

  pthread_mutex_t frame_mu;
  uint8_t *latest_yuv;
  bool has_frame;
  uint32_t src_w;
  uint32_t src_h;
  uint32_t video_format;

  struct pw_main_loop *pw_loop;
  struct pw_stream *pw_stream;
  struct spa_hook stream_listener;
  struct spa_video_info_raw video_info;
};

static inline uint8_t wl_clamp_u8(int32_t v) {
  return (v < 0) ? 0U : (v > 255) ? 255U : (uint8_t)v;
}

static void wl_token_path(char *buf, size_t cap) {
  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  if (xdg && xdg[0]) {
    snprintf(buf, cap, "%s/zcstream/wayland_screencast_token", xdg);
  } else if (home && home[0]) {
    snprintf(buf, cap, "%s/.config/zcstream/wayland_screencast_token", home);
  } else {
    snprintf(buf, cap, "/tmp/zcstream_wayland_screencast_token");
  }
}

static bool wl_load_restore_token(char *out, size_t cap) {
  char path[512];
  wl_token_path(path, sizeof(path));
  FILE *fp = fopen(path, "r");
  if (!fp) return false;
  bool ok = false;
  if (fgets(out, (int)cap, fp)) {
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
      out[--n] = '\0';
    }
    ok = (n > 0);
  }
  fclose(fp);
  return ok;
}

static void wl_save_restore_token(const char *token) {
  if (!token || !token[0]) return;
  char path[512];
  wl_token_path(path, sizeof(path));
  char dir[512];
  snprintf(dir, sizeof(dir), "%s", path);
  char *slash = strrchr(dir, '/');
  if (slash) {
    *slash = '\0';
    (void)mkdir(dir, 0700);
  }
  FILE *fp = fopen(path, "w");
  if (fp) {
    fprintf(fp, "%s\n", token);
    fclose(fp);
  }
}

static void dbus_dict_append_string(DBusMessageIter *dict, const char *key, const char *val) {
  DBusMessageIter entry, var;
  dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
  dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
  dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &var);
  dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &val);
  dbus_message_iter_close_container(&entry, &var);
  dbus_message_iter_close_container(dict, &entry);
}

static void dbus_dict_append_u32(DBusMessageIter *dict, const char *key, uint32_t val) {
  DBusMessageIter entry, var;
  dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
  dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
  dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &var);
  dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &val);
  dbus_message_iter_close_container(&entry, &var);
  dbus_message_iter_close_container(dict, &entry);
}

static void dbus_dict_append_bool(DBusMessageIter *dict, const char *key, dbus_bool_t val) {
  DBusMessageIter entry, var;
  dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
  dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
  dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &var);
  dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &val);
  dbus_message_iter_close_container(&entry, &var);
  dbus_message_iter_close_container(dict, &entry);
}

static void build_req_path(DBusConnection *conn, const char *token, char *out, size_t cap) {
  const char *uniq = dbus_bus_get_unique_name(conn);
  char sender[128];
  size_t wi = 0;
  if (uniq) {
    const char *p = (uniq[0] == ':') ? (uniq + 1) : uniq;
    for (; *p && wi + 1 < sizeof(sender); ++p) {
      sender[wi++] = (*p == '.') ? '_' : *p;
    }
  }
  sender[wi] = '\0';
  snprintf(out, cap, "/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
}

static DBusMessage *wait_portal_response(zc_wl_cap_t *cap, DBusConnection *conn,
                                         const char *req_path, uint32_t *out_code) {
  while (!atomic_load_explicit(&cap->stop_flag, memory_order_acquire)) {
    if (!dbus_connection_read_write(conn, 50)) {
      return NULL;
    }
    DBusMessage *msg = NULL;
    while ((msg = dbus_connection_pop_message(conn)) != NULL) {
      if (dbus_message_is_signal(msg, "org.freedesktop.portal.Request", "Response")) {
        const char *mpath = dbus_message_get_path(msg);
        if (mpath && strcmp(mpath, req_path) == 0) {
          DBusMessageIter it;
          if (dbus_message_iter_init(msg, &it) &&
              dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_UINT32) {
            dbus_uint32_t code = 2;
            dbus_message_iter_get_basic(&it, &code);
            if (out_code) *out_code = (uint32_t)code;
            return msg;
          }
        }
      }
      dbus_message_unref(msg);
    }
  }
  return NULL;
}

static bool portal_add_match(DBusConnection *conn, const char *req_path, char *rule_out,
                             size_t rule_cap) {
  snprintf(rule_out, rule_cap,
           "type='signal',interface='org.freedesktop.portal.Request',member='Response',path='%s'",
           req_path);
  DBusError err;
  dbus_error_init(&err);
  dbus_bus_add_match(conn, rule_out, &err);
  dbus_connection_flush(conn);
  bool ok = !dbus_error_is_set(&err);
  dbus_error_free(&err);
  return ok;
}

static void portal_remove_match(DBusConnection *conn, const char *rule) {
  DBusError err;
  dbus_error_init(&err);
  dbus_bus_remove_match(conn, rule, &err);
  dbus_error_free(&err);
}

static bool portal_extract_string_field(DBusMessage *resp, const char *field_name,
                                        char *out, size_t cap) {
  DBusMessageIter it, dict, entry, var;
  if (!dbus_message_iter_init(resp, &it)) return false;
  if (!dbus_message_iter_next(&it)) return false;
  if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) return false;
  dbus_message_iter_recurse(&it, &dict);
  while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
    dbus_message_iter_recurse(&dict, &entry);
    const char *k = NULL;
    if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
      dbus_message_iter_get_basic(&entry, &k);
      if (k && strcmp(k, field_name) == 0 && dbus_message_iter_next(&entry) &&
          dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
        dbus_message_iter_recurse(&entry, &var);
        int vt = dbus_message_iter_get_arg_type(&var);
        if (vt == DBUS_TYPE_STRING || vt == DBUS_TYPE_OBJECT_PATH) {
          const char *v = NULL;
          dbus_message_iter_get_basic(&var, &v);
          if (v) {
            snprintf(out, cap, "%s", v);
            return true;
          }
        }
      }
    }
    dbus_message_iter_next(&dict);
  }
  return false;
}

static bool portal_extract_first_stream_node(DBusMessage *resp, uint32_t *out_node_id) {
  DBusMessageIter it, dict, entry, var, arr, st;
  if (!dbus_message_iter_init(resp, &it)) return false;
  if (!dbus_message_iter_next(&it)) return false;
  if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) return false;
  dbus_message_iter_recurse(&it, &dict);
  while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
    dbus_message_iter_recurse(&dict, &entry);
    const char *k = NULL;
    if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
      dbus_message_iter_get_basic(&entry, &k);
      if (k && strcmp(k, "streams") == 0 && dbus_message_iter_next(&entry) &&
          dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
        dbus_message_iter_recurse(&entry, &var);
        if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_ARRAY) {
          dbus_message_iter_recurse(&var, &arr);
          if (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
            dbus_message_iter_recurse(&arr, &st);
            if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_UINT32) {
              dbus_uint32_t nid = 0;
              dbus_message_iter_get_basic(&st, &nid);
              *out_node_id = (uint32_t)nid;
              return true;
            }
          }
        }
      }
    }
    dbus_message_iter_next(&dict);
  }
  return false;
}

static bool portal_negotiate_screencast(zc_wl_cap_t *cap, DBusConnection *conn,
                                        char *session_handle, size_t sess_cap,
                                        uint32_t *out_node_id, int *out_pw_fd) {
  unsigned long pid = (unsigned long)getpid();
  char tok[64], req_path[256], match_rule[384];
  DBusError err;

  /* 1. CreateSession */
  snprintf(tok, sizeof(tok), "zc_cr_%lu", pid);
  build_req_path(conn, tok, req_path, sizeof(req_path));
  if (!portal_add_match(conn, req_path, match_rule, sizeof(match_rule))) return false;

  DBusMessage *call = dbus_message_new_method_call(
      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.ScreenCast", "CreateSession");
  if (!call) {
    portal_remove_match(conn, match_rule);
    return false;
  }
  DBusMessageIter args, dict;
  dbus_message_iter_init_append(call, &args);
  dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &dict);
  dbus_dict_append_string(&dict, "handle_token", tok);
  char sess_tok[64];
  snprintf(sess_tok, sizeof(sess_tok), "zc_sess_%lu", pid);
  dbus_dict_append_string(&dict, "session_handle_token", sess_tok);
  dbus_message_iter_close_container(&args, &dict);

  dbus_error_init(&err);
  DBusMessage *reply = dbus_connection_send_with_reply_and_block(conn, call, 5000, &err);
  dbus_message_unref(call);
  if (!reply || dbus_error_is_set(&err)) {
    fprintf(stderr, "[CAPTURE] Wayland portal CreateSession failed: %s\n",
            dbus_error_is_set(&err) ? err.message : "no reply");
    dbus_error_free(&err);
    if (reply) dbus_message_unref(reply);
    portal_remove_match(conn, match_rule);
    return false;
  }
  dbus_message_unref(reply);

  uint32_t resp_code = 2;
  DBusMessage *resp = wait_portal_response(cap, conn, req_path, &resp_code);
  portal_remove_match(conn, match_rule);
  if (!resp || resp_code != 0 ||
      !portal_extract_string_field(resp, "session_handle", session_handle, sess_cap)) {
    if (resp) dbus_message_unref(resp);
    return false;
  }
  dbus_message_unref(resp);

  /* 2. SelectSources */
  snprintf(tok, sizeof(tok), "zc_sel_%lu", pid);
  build_req_path(conn, tok, req_path, sizeof(req_path));
  if (!portal_add_match(conn, req_path, match_rule, sizeof(match_rule))) return false;

  call = dbus_message_new_method_call(
      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.ScreenCast", "SelectSources");
  if (!call) {
    portal_remove_match(conn, match_rule);
    return false;
  }
  const char *sh = session_handle;
  dbus_message_iter_init_append(call, &args);
  dbus_message_iter_append_basic(&args, DBUS_TYPE_OBJECT_PATH, &sh);
  dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &dict);
  dbus_dict_append_string(&dict, "handle_token", tok);
  dbus_dict_append_u32(&dict, "types", 1U | 2U);       /* MONITOR | WINDOW */
  dbus_dict_append_bool(&dict, "multiple", FALSE);
  dbus_dict_append_u32(&dict, "cursor_mode", 2U);      /* Embedded cursor */
  dbus_dict_append_u32(&dict, "persist_mode", 2U);     /* Persist until revoked */
  char restore_tok[256];
  if (wl_load_restore_token(restore_tok, sizeof(restore_tok))) {
    dbus_dict_append_string(&dict, "restore_token", restore_tok);
  }
  dbus_message_iter_close_container(&args, &dict);

  dbus_error_init(&err);
  reply = dbus_connection_send_with_reply_and_block(conn, call, 5000, &err);
  dbus_message_unref(call);
  if (!reply || dbus_error_is_set(&err)) {
    fprintf(stderr, "[CAPTURE] Wayland portal SelectSources failed: %s\n",
            dbus_error_is_set(&err) ? err.message : "no reply");
    dbus_error_free(&err);
    if (reply) dbus_message_unref(reply);
    portal_remove_match(conn, match_rule);
    return false;
  }
  dbus_message_unref(reply);

  resp_code = 2;
  resp = wait_portal_response(cap, conn, req_path, &resp_code);
  portal_remove_match(conn, match_rule);
  if (!resp || resp_code != 0) {
    if (resp) dbus_message_unref(resp);
    return false;
  }
  dbus_message_unref(resp);

  /* 3. Start (may show compositor ScreenCast picker on first run) */
  snprintf(tok, sizeof(tok), "zc_st_%lu", pid);
  build_req_path(conn, tok, req_path, sizeof(req_path));
  if (!portal_add_match(conn, req_path, match_rule, sizeof(match_rule))) return false;

  call = dbus_message_new_method_call(
      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.ScreenCast", "Start");
  if (!call) {
    portal_remove_match(conn, match_rule);
    return false;
  }
  const char *parent_win = "";
  dbus_message_iter_init_append(call, &args);
  dbus_message_iter_append_basic(&args, DBUS_TYPE_OBJECT_PATH, &sh);
  dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &parent_win);
  dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &dict);
  dbus_dict_append_string(&dict, "handle_token", tok);
  dbus_message_iter_close_container(&args, &dict);

  dbus_error_init(&err);
  reply = dbus_connection_send_with_reply_and_block(conn, call, 5000, &err);
  dbus_message_unref(call);
  if (!reply || dbus_error_is_set(&err)) {
    fprintf(stderr, "[CAPTURE] Wayland portal Start failed: %s\n",
            dbus_error_is_set(&err) ? err.message : "no reply");
    dbus_error_free(&err);
    if (reply) dbus_message_unref(reply);
    portal_remove_match(conn, match_rule);
    return false;
  }
  dbus_message_unref(reply);

  resp_code = 2;
  resp = wait_portal_response(cap, conn, req_path, &resp_code);
  portal_remove_match(conn, match_rule);
  if (!resp || resp_code != 0) {
    if (resp_code == 1) {
      fprintf(stderr, "[CAPTURE] Wayland ScreenCast dialog cancelled by user.\n");
    }
    if (resp) dbus_message_unref(resp);
    return false;
  }

  char new_restore[256];
  if (portal_extract_string_field(resp, "restore_token", new_restore, sizeof(new_restore))) {
    wl_save_restore_token(new_restore);
  }
  bool got_node = portal_extract_first_stream_node(resp, out_node_id);
  dbus_message_unref(resp);
  if (!got_node) {
    fprintf(stderr, "[CAPTURE] Wayland portal returned no PipeWire stream.\n");
    return false;
  }

  /* 4. OpenPipeWireRemote */
  call = dbus_message_new_method_call(
      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote");
  if (!call) return false;
  dbus_message_iter_init_append(call, &args);
  dbus_message_iter_append_basic(&args, DBUS_TYPE_OBJECT_PATH, &sh);
  dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &dict);
  dbus_message_iter_close_container(&args, &dict);

  dbus_error_init(&err);
  reply = dbus_connection_send_with_reply_and_block(conn, call, 5000, &err);
  dbus_message_unref(call);
  if (!reply || dbus_error_is_set(&err)) {
    fprintf(stderr, "[CAPTURE] OpenPipeWireRemote failed: %s\n",
            dbus_error_is_set(&err) ? err.message : "no reply");
    dbus_error_free(&err);
    if (reply) dbus_message_unref(reply);
    return false;
  }
  int fd = -1;
  DBusMessageIter rit;
  if (dbus_message_iter_init(reply, &rit) &&
      dbus_message_iter_get_arg_type(&rit) == DBUS_TYPE_UNIX_FD) {
    dbus_message_iter_get_basic(&rit, &fd);
  }
  dbus_message_unref(reply);
  if (fd < 0) return false;
  *out_pw_fd = fd;
  return true;
}

static void portal_close_session(DBusConnection *conn, const char *session_handle) {
  if (!conn || !session_handle || !session_handle[0]) return;
  DBusMessage *call = dbus_message_new_method_call(
      "org.freedesktop.portal.Desktop", session_handle,
      "org.freedesktop.portal.Session", "Close");
  if (!call) return;
  dbus_connection_send(conn, call, NULL);
  dbus_connection_flush(conn);
  dbus_message_unref(call);
}

static void on_pw_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
  zc_wl_cap_t *cap = (zc_wl_cap_t *)userdata;
  if (!param || id != SPA_PARAM_Format) return;
  if (spa_format_video_raw_parse(param, &cap->video_info) < 0) return;

  cap->src_w = cap->video_info.size.width;
  cap->src_h = cap->video_info.size.height;
  cap->video_format = cap->video_info.format;
  fprintf(stderr, "[CAPTURE] Wayland PipeWire stream active: %ux%u (fmt=%u -> %ux%u)\n",
          cap->src_w, cap->src_h, cap->video_format, cap->out_w, cap->out_h);

  uint8_t buf[512];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
  const struct spa_pod *params[1];
  params[0] = spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
      SPA_PARAM_BUFFERS_dataType,
      SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
  pw_stream_update_params(cap->pw_stream, params, 1);
}

static void on_pw_process(void *userdata) {
  zc_wl_cap_t *cap = (zc_wl_cap_t *)userdata;
  struct pw_buffer *b = NULL;
  struct pw_buffer *next = NULL;

  /* Drain to latest buffer for minimum latency */
  while ((next = pw_stream_dequeue_buffer(cap->pw_stream)) != NULL) {
    if (b) pw_stream_queue_buffer(cap->pw_stream, b);
    b = next;
  }
  if (!b) return;

  struct spa_buffer *sbuf = b->buffer;
  if (!sbuf || sbuf->n_datas == 0 || !sbuf->datas[0].data ||
      cap->src_w < 16U || cap->src_h < 16U) {
    pw_stream_queue_buffer(cap->pw_stream, b);
    return;
  }

  struct spa_data *d = &sbuf->datas[0];
  uint32_t stride = (d->chunk && d->chunk->stride > 0)
                        ? (uint32_t)d->chunk->stride
                        : (cap->src_w * 4U);
  uint32_t offset = d->chunk ? d->chunk->offset : 0U;
  uint32_t size = d->chunk ? d->chunk->size : 0U;
  if (size == 0U || offset + (uint64_t)stride * cap->src_h > d->maxsize) {
    pw_stream_queue_buffer(cap->pw_stream, b);
    return;
  }

  const uint8_t *base = (const uint8_t *)d->data + offset;
  bool is_rgb_order = (cap->video_format == SPA_VIDEO_FORMAT_RGBx ||
                       cap->video_format == SPA_VIDEO_FORMAT_RGBA);
  uint32_t sw = cap->src_w, sh = cap->src_h;
  uint32_t dw = cap->out_w, dh = cap->out_h;

  pthread_mutex_lock(&cap->frame_mu);
  if (cap->latest_yuv) {
    for (uint32_t dy = 0U; dy < dh; ++dy) {
      uint32_t sy = (uint32_t)(((uint64_t)dy * sh) / dh);
      const uint8_t *srow = base + (size_t)sy * stride;
      uint8_t *drow = cap->latest_yuv + (size_t)dy * dw * 3U;
      for (uint32_t dx = 0U; dx < dw; ++dx) {
        uint32_t sx = (uint32_t)(((uint64_t)dx * sw) / dw);
        const uint8_t *px = srow + (size_t)sx * 4U;
        int32_t r = is_rgb_order ? (int32_t)px[0] : (int32_t)px[2];
        int32_t g = (int32_t)px[1];
        int32_t bl = is_rgb_order ? (int32_t)px[2] : (int32_t)px[0];
        int32_t y  = (77 * r + 150 * g + 29 * bl + 128) >> 8;
        int32_t cb = ((-43 * r - 85 * g + 128 * bl + 128) >> 8) + 128;
        int32_t cr = ((128 * r - 107 * g - 21 * bl + 128) >> 8) + 128;
        drow[dx * 3U + 0U] = wl_clamp_u8(y);
        drow[dx * 3U + 1U] = wl_clamp_u8(cb);
        drow[dx * 3U + 2U] = wl_clamp_u8(cr);
      }
    }
    cap->has_frame = true;
  }
  pthread_mutex_unlock(&cap->frame_mu);

  pw_stream_queue_buffer(cap->pw_stream, b);
}

static void on_pw_state_changed(void *userdata, enum pw_stream_state old_st,
                                enum pw_stream_state new_st, const char *err_msg) {
  (void)old_st;
  zc_wl_cap_t *cap = (zc_wl_cap_t *)userdata;
  if (new_st == PW_STREAM_STATE_ERROR) {
    fprintf(stderr, "[CAPTURE] PipeWire stream error: %s\n", err_msg ? err_msg : "unknown");
    atomic_store_explicit(&cap->failed_flag, true, memory_order_release);
    if (cap->pw_loop) pw_main_loop_quit(cap->pw_loop);
  }
}

static const struct pw_stream_events g_pw_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_pw_state_changed,
    .param_changed = on_pw_param_changed,
    .process = on_pw_process,
};

static void on_pw_stop_timer(void *userdata, uint64_t expirations) {
  (void)expirations;
  zc_wl_cap_t *cap = (zc_wl_cap_t *)userdata;
  if (atomic_load_explicit(&cap->stop_flag, memory_order_acquire) && cap->pw_loop) {
    pw_main_loop_quit(cap->pw_loop);
  }
}

static void *wl_cap_thread_main(void *arg) {
  zc_wl_cap_t *cap = (zc_wl_cap_t *)arg;

  DBusError err;
  dbus_error_init(&err);
  DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
  if (!conn || dbus_error_is_set(&err)) {
    fprintf(stderr, "[CAPTURE] Wayland D-Bus session unavailable: %s\n",
            dbus_error_is_set(&err) ? err.message : "unknown");
    dbus_error_free(&err);
    atomic_store_explicit(&cap->failed_flag, true, memory_order_release);
    return NULL;
  }
  dbus_connection_set_exit_on_disconnect(conn, FALSE);

  char session_handle[256] = "";
  uint32_t node_id = 0;
  int pw_fd = -1;
  if (!portal_negotiate_screencast(cap, conn, session_handle, sizeof(session_handle),
                                   &node_id, &pw_fd)) {
    portal_close_session(conn, session_handle);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    atomic_store_explicit(&cap->failed_flag, true, memory_order_release);
    return NULL;
  }

  if (atomic_load_explicit(&cap->stop_flag, memory_order_acquire)) {
    close(pw_fd);
    portal_close_session(conn, session_handle);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    return NULL;
  }

  pw_init(NULL, NULL);
  cap->pw_loop = pw_main_loop_new(NULL);
  if (!cap->pw_loop) {
    close(pw_fd);
    portal_close_session(conn, session_handle);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    atomic_store_explicit(&cap->failed_flag, true, memory_order_release);
    return NULL;
  }

  struct pw_loop *loop = pw_main_loop_get_loop(cap->pw_loop);
  struct pw_context *ctx = pw_context_new(loop, NULL, 0);
  struct pw_core *core = ctx ? pw_context_connect_fd(ctx, pw_fd, NULL, 0) : NULL;
  if (!core) {
    close(pw_fd);
    if (ctx) pw_context_destroy(ctx);
    pw_main_loop_destroy(cap->pw_loop);
    cap->pw_loop = NULL;
    portal_close_session(conn, session_handle);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    atomic_store_explicit(&cap->failed_flag, true, memory_order_release);
    return NULL;
  }

  struct pw_properties *props = pw_properties_new(
      PW_KEY_MEDIA_TYPE, "Video",
      PW_KEY_MEDIA_CATEGORY, "Capture",
      PW_KEY_MEDIA_ROLE, "Screen",
      NULL);
  cap->pw_stream = pw_stream_new(core, "zcstream-capture", props);
  if (cap->pw_stream) {
    pw_stream_add_listener(cap->pw_stream, &cap->stream_listener, &g_pw_stream_events, cap);

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const struct spa_pod *params[1];
    struct spa_rectangle def_rect = SPA_RECTANGLE(cap->out_w, cap->out_h);
    struct spa_rectangle min_rect = SPA_RECTANGLE(16, 16);
    struct spa_rectangle max_rect = SPA_RECTANGLE(7680, 4320);
    struct spa_fraction def_fps = SPA_FRACTION(cap->target_fps ? cap->target_fps : 60U, 1);
    struct spa_fraction min_fps = SPA_FRACTION(0, 1);
    struct spa_fraction max_fps = SPA_FRACTION(240, 1);

    params[0] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(
            5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def_rect, &min_rect, &max_rect),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps));

    struct spa_source *timer = pw_loop_add_timer(loop, on_pw_stop_timer, cap);
    if (timer) {
      struct timespec tv = {0, 50000000L}; /* 50 ms stop poll */
      pw_loop_update_timer(loop, timer, &tv, &tv, false);
    }

    int rc = pw_stream_connect(cap->pw_stream, PW_DIRECTION_INPUT, node_id,
                               PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                               params, 1);
    if (rc == 0) {
      pw_main_loop_run(cap->pw_loop);
    } else {
      fprintf(stderr, "[CAPTURE] pw_stream_connect failed (rc=%d)\n", rc);
      atomic_store_explicit(&cap->failed_flag, true, memory_order_release);
    }

    if (timer) pw_loop_destroy_source(loop, timer);
    pw_stream_destroy(cap->pw_stream);
    cap->pw_stream = NULL;
  }

  pw_core_disconnect(core);
  pw_context_destroy(ctx);
  pw_main_loop_destroy(cap->pw_loop);
  cap->pw_loop = NULL;

  portal_close_session(conn, session_handle);
  dbus_connection_close(conn);
  dbus_connection_unref(conn);
  return NULL;
}

zc_wl_cap_t *zc_wl_cap_create(uint32_t out_w, uint32_t out_h, uint32_t target_fps) {
  const char *wdisp = getenv("WAYLAND_DISPLAY");
  if (!wdisp || !wdisp[0] || out_w < 16U || out_h < 16U) return NULL;

  zc_wl_cap_t *cap = (zc_wl_cap_t *)calloc(1, sizeof(*cap));
  if (!cap) return NULL;
  cap->out_w = out_w;
  cap->out_h = out_h;
  cap->target_fps = target_fps ? target_fps : 60U;
  cap->latest_yuv = (uint8_t *)malloc((size_t)out_w * (size_t)out_h * 3U);
  if (!cap->latest_yuv) {
    free(cap);
    return NULL;
  }
  atomic_init(&cap->stop_flag, false);
  atomic_init(&cap->failed_flag, false);
  pthread_mutex_init(&cap->frame_mu, NULL);

  if (pthread_create(&cap->thread, NULL, wl_cap_thread_main, cap) != 0) {
    pthread_mutex_destroy(&cap->frame_mu);
    free(cap->latest_yuv);
    free(cap);
    return NULL;
  }
  cap->thread_started = true;
  return cap;
}

bool zc_wl_cap_copy_yuv(zc_wl_cap_t *cap, uint8_t *dst_yuv, uint32_t out_w, uint32_t out_h) {
  if (!cap || !dst_yuv || out_w != cap->out_w || out_h != cap->out_h) return false;
  bool ok = false;
  pthread_mutex_lock(&cap->frame_mu);
  if (cap->has_frame && cap->latest_yuv) {
    memcpy(dst_yuv, cap->latest_yuv, (size_t)out_w * (size_t)out_h * 3U);
    ok = true;
  }
  pthread_mutex_unlock(&cap->frame_mu);
  return ok;
}

bool zc_wl_cap_has_failed(const zc_wl_cap_t *cap) {
  return cap ? atomic_load_explicit(&cap->failed_flag, memory_order_acquire) : true;
}

void zc_wl_cap_destroy(zc_wl_cap_t *cap) {
  if (!cap) return;
  atomic_store_explicit(&cap->stop_flag, true, memory_order_release);
  if (cap->thread_started) {
    pthread_join(cap->thread, NULL);
    cap->thread_started = false;
  }
  pthread_mutex_destroy(&cap->frame_mu);
  free(cap->latest_yuv);
  free(cap);
}

#else /* !ZC_HAVE_WAYLAND_PIPEWIRE */

zc_wl_cap_t *zc_wl_cap_create(uint32_t out_w, uint32_t out_h, uint32_t target_fps) {
  (void)out_w; (void)out_h; (void)target_fps;
  return NULL;
}

bool zc_wl_cap_copy_yuv(zc_wl_cap_t *cap, uint8_t *dst_yuv, uint32_t out_w, uint32_t out_h) {
  (void)cap; (void)dst_yuv; (void)out_w; (void)out_h;
  return false;
}

bool zc_wl_cap_has_failed(const zc_wl_cap_t *cap) {
  (void)cap;
  return true;
}

void zc_wl_cap_destroy(zc_wl_cap_t *cap) {
  (void)cap;
}

#endif /* ZC_HAVE_WAYLAND_PIPEWIRE */

