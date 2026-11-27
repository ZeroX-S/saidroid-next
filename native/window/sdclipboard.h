#ifndef SAILDROID_CLIPBOARD_H
#define SAILDROID_CLIPBOARD_H

#include <jni.h>
#include <stdint.h>
#include <wayland-client.h>

void sd_clipboard_install(JNIEnv *e);
void sd_clipboard_bind_global(struct wl_registry *r, uint32_t name, const char *iface, uint32_t version);
void sd_clipboard_ensure_device(struct wl_display *dpy, struct wl_seat *seat, int has_keyboard);
void sd_clipboard_note_serial(uint32_t serial, int can_assert);
void sd_clipboard_note_focus(uint32_t serial, int focused);
void sd_clipboard_note_window_focus(int focused);
void sd_clipboard_pump(JNIEnv *env);
void sd_clipboard_shutdown(void);

#endif
