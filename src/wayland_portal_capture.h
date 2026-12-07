/*
 * wayland_portal_capture.h - Wayland desktop capture via XDG Desktop Portal + PipeWire
 *
 * Asynchronous, non-blocking capture backend for Linux Wayland compositors
 * (KDE Plasma KWin, GNOME Mutter, Hyprland, Sway, etc.).
 * Persists the portal restore_token so subsequent sessions connect without re-prompting.
 */
#ifndef ZC_WAYLAND_PORTAL_CAPTURE_H
#define ZC_WAYLAND_PORTAL_CAPTURE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct zc_wl_cap_s zc_wl_cap_t;

/* Start asynchronous XDG Desktop Portal ScreenCast + PipeWire capture.
 * Returns NULL if Wayland/Portal/PipeWire capture is unavailable or disabled. */
zc_wl_cap_t *zc_wl_cap_create(uint32_t out_w, uint32_t out_h, uint32_t target_fps);

/* Copy the most recent captured YCbCr444 frame (out_w * out_h * 3 bytes) into dst_yuv.
 * Returns true if a real desktop frame has been received, false while initializing. */
bool zc_wl_cap_copy_yuv(zc_wl_cap_t *cap, uint8_t *dst_yuv, uint32_t out_w, uint32_t out_h);

/* Returns true if the portal/PipeWire capture encountered a fatal error or user cancel. */
bool zc_wl_cap_has_failed(const zc_wl_cap_t *cap);

/* Stop capture thread and release PipeWire / D-Bus resources. */
void zc_wl_cap_destroy(zc_wl_cap_t *cap);

#ifdef __cplusplus
}
#endif

#endif /* ZC_WAYLAND_PORTAL_CAPTURE_H */

