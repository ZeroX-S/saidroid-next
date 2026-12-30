/*
 * egl-gpu-norm.c — Freestanding ARM64 Android EGL/GLES hardware string normalizer
 * and ANGLE Vulkan window-surface compatibility shim.
 *
 * 1. Normalizes virtualized/translation layer GL identification strings (ANGLE / Mesa /
 *    Turnip / Zink) to the underlying hardware GPU strings (matching SailDroid API 28's
 *    runtime-egl-host.c behavior) with zero LD_PRELOAD, zero glibc dependencies, and
 *    zero frame-rate overhead.
 * 2. Remaps multisampled EGL window/context configs (EGL_SAMPLES > 0) to their exact
 *    single-sampled sibling config (preserving R/G/B/A/Depth/Stencil bit widths) so
 *    apps requesting MSAA default framebuffers render full 32-bit color instead of
 *    black frames on ANGLE Vulkan Android swapchains (where MSAA swapchain resolve
 *    into linear DMA-BUF ANativeWindow buffers produces black output).
 * 3. Eliminates ANGLE's process-wide GlobalMutex vs Android BufferQueue/ConsumerBase
 *    AB-BA deadlock during concurrent `eglDestroySurface` + `SurfaceTexture.updateTexImage`
 *    (e.g. multi-threaded video players tearing down a surface while a GL filter thread
 *    updates a SurfaceTexture) via official `ANativeWindow_setPerformInterceptor`:
 *    defers `NATIVE_WINDOW_API_DISCONNECT` until immediately after ANGLE releases
 *    `GlobalMutex` / `GlobalSurfaceMutex`, before returning synchronously to the caller.
 * - Built as tiny DT_NEEDED shims (`libEGL_gpu.so`, `libGLESv2_gpu.so`,
 *   `libGLESv1_CM_gpu.so`) referencing the underlying ANGLE/Mesa vendor libraries.
 * - Zero hardcoded device, app, or GPU model names.
 */
#include <stddef.h>
#include <stdint.h>

#define GL_VENDOR 0x1F00U
#define GL_RENDERER 0x1F01U
#define GL_VERSION 0x1F02U
#define GL_SHADING_LANGUAGE_VERSION 0x8B8CU

#define EGL_ALPHA_SIZE 0x3021
#define EGL_BLUE_SIZE 0x3022
#define EGL_GREEN_SIZE 0x3023
#define EGL_RED_SIZE 0x3024
#define EGL_DEPTH_SIZE 0x3025
#define EGL_STENCIL_SIZE 0x3026
#define EGL_CONFIG_CAVEAT 0x3027
#define EGL_SAMPLES 0x3031
#define EGL_SAMPLE_BUFFERS 0x3032
#define EGL_SURFACE_TYPE 0x3033
#define EGL_NONE 0x3038
#define EGL_LUMINANCE_SIZE 0x303D
#define EGL_COLOR_BUFFER_TYPE 0x303F
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_VENDOR 0x3053

#define SD_RTLD_LOCAL 0
#define SD_RTLD_NOW 2

#ifndef SD_EGL_TEST_HOST
typedef struct {
  const char *dli_fname;
  void *dli_fbase;
  const char *dli_sname;
  void *dli_saddr;
} SdDlInfo;

extern void *dlopen(const char *filename, int flag);
extern void *dlsym(void *handle, const char *symbol);
extern int dladdr(const void *addr, SdDlInfo *info);
#endif

static size_t sd_strlen(const char *s) {
  size_t n = 0;
  if (!s) return 0;
  while (s[n]) ++n;
  return n;
}

#ifdef SD_EGL_ROLE_EGL
static int sd_strcmp(const char *a, const char *b) {
  if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
  while (*a && *a == *b) {
    ++a;
    ++b;
  }
  return (unsigned char)*a - (unsigned char)*b;
}
#endif

static int sd_strncmp(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (a[i] != b[i] || !a[i]) return (unsigned char)a[i] - (unsigned char)b[i];
  }
  return 0;
}

static const char *sd_strstr(const char *hay, const char *ndl) {
  if (!hay || !ndl) return NULL;
  size_t nl = sd_strlen(ndl);
  if (nl == 0) return hay;
  for (const char *p = hay; *p; ++p) {
    if (sd_strncmp(p, ndl, nl) == 0) return p;
  }
  return NULL;
}

static void sd_strcpy_cap(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  size_t i = 0;
  if (src) {
    while (src[i] && i + 1 < cap) {
      dst[i] = src[i];
      ++i;
    }
  }
  dst[i] = '\0';
}

/* Copy clean GPU hardware model token (e.g. "Adreno (TM) 7xx") stopping before
 * hex PCI/chip IDs "(0x...)" or Mesa/Turnip/ANGLE/Vulkan/Zink annotations. */
static void sd_copy_clean_gpu_token(const char *src, char *dst, size_t cap) {
  size_t out = 0;
  int depth = 0;
  for (const char *p = src; p && *p && out + 1 < cap; ++p) {
    if (*p == '(') {
      if (!sd_strncmp(p + 1, "0x", 2) || !sd_strncmp(p + 1, "0X", 2) ||
          !sd_strncmp(p + 1, "MESA", 4) || !sd_strncmp(p + 1, "Mesa", 4) ||
          !sd_strncmp(p + 1, "Turnip", 6) || !sd_strncmp(p + 1, "turnip", 6) ||
          !sd_strncmp(p + 1, "zink", 4) || !sd_strncmp(p + 1, "Zink", 4) ||
          !sd_strncmp(p + 1, "ANGLE", 5) || !sd_strncmp(p + 1, "LLVM", 4) ||
          !sd_strncmp(p + 1, "VK", 2)) {
        break;
      }
      depth++;
      dst[out++] = *p;
    } else if (*p == ')') {
      if (depth == 0) break;
      depth--;
      dst[out++] = *p;
    } else if (*p == ',' && depth == 0) {
      break;
    } else {
      dst[out++] = *p;
    }
  }
  while (out > 0 && (dst[out - 1] == ' ' || dst[out - 1] == '\t' || dst[out - 1] == ',')) {
    out--;
  }
  dst[out] = '\0';
}

/* Strip "(ANGLE ...)", "(Mesa ...)", " Mesa...", " zink..." suffixes from GL version strings. */
static void sd_strip_wrapper_suffix(const char *src, char *dst, size_t cap, int trim_patch_zero) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  const char *cut = sd_strstr(src, " (ANGLE");
  if (!cut) cut = sd_strstr(src, " (Mesa");
  if (!cut) cut = sd_strstr(src, " Mesa");
  if (!cut) cut = sd_strstr(src, " zink");
  if (!cut) cut = sd_strstr(src, " ANGLE");
  size_t n = cut ? (size_t)(cut - src) : sd_strlen(src);
  if (n >= cap) n = cap - 1;
  for (size_t i = 0; i < n; ++i) dst[i] = src[i];
  while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t')) n--;
  /* "OpenGL ES 3.1.0" -> "OpenGL ES 3.1" for maximum Android app parser compatibility */
  if (trim_patch_zero && n >= 15 && !sd_strncmp(dst, "OpenGL ES ", 10) && dst[n - 2] == '.' &&
      dst[n - 1] == '0') {
    int dots = 0;
    for (size_t i = 10; i < n; ++i) {
      if (dst[i] == '.') dots++;
    }
    if (dots >= 2) n -= 2;
  }
  dst[n] = '\0';
}

static int sd_string_needs_norm(const char *s) {
  if (!s || !s[0]) return 0;
  return sd_strstr(s, "ANGLE") != NULL || sd_strstr(s, "Google Inc.") != NULL ||
         sd_strstr(s, "Turnip") != NULL || sd_strstr(s, "turnip") != NULL ||
         sd_strstr(s, "Mesa") != NULL || sd_strstr(s, "MESA") != NULL ||
         sd_strstr(s, "zink") != NULL || sd_strstr(s, "freedreno") != NULL;
}

typedef const unsigned char *(*sd_glGetString_fn)(unsigned int name);

static int g_norm_lock = 0;
static int g_norm_state = 0; /* 0=init, 1=passthrough, 2=normalized */
static char g_vendor[128];
static char g_renderer[128];
static char g_version[128];
static char g_glsl[128];

static void sd_spin_lock(int *lk) {
  while (__atomic_exchange_n(lk, 1, __ATOMIC_ACQUIRE) != 0) {
  }
}
static void sd_spin_unlock(int *lk) { __atomic_store_n(lk, 0, __ATOMIC_RELEASE); }

static void sd_append_str(char *dst, size_t cap, const char *suffix) {
  if (!dst || !suffix || cap == 0) return;
  size_t len = sd_strlen(dst);
  size_t i = 0;
  while (suffix[i] && len + 1 < cap) {
    dst[len++] = suffix[i++];
  }
  dst[len] = '\0';
}

static void sd_compute_normalized_strings(const char *rv, const char *rr, const char *rver,
                                          const char *rglsl) {
  int matched = 0;
  int is_qualcomm = 0;
  const char *tok = NULL;

  if (rr && (tok = sd_strstr(rr, "Adreno")) != NULL) {
    sd_strcpy_cap(g_vendor, sizeof(g_vendor), "Qualcomm");
    sd_copy_clean_gpu_token(tok, g_renderer, sizeof(g_renderer));
    is_qualcomm = 1;
    matched = (g_renderer[0] != '\0');
  } else if (rr && (tok = sd_strstr(rr, "Immortalis-")) != NULL) {
    sd_strcpy_cap(g_vendor, sizeof(g_vendor), "ARM");
    sd_copy_clean_gpu_token(tok, g_renderer, sizeof(g_renderer));
    matched = (g_renderer[0] != '\0');
  } else if (rr && (tok = sd_strstr(rr, "Mali-")) != NULL) {
    sd_strcpy_cap(g_vendor, sizeof(g_vendor), "ARM");
    sd_copy_clean_gpu_token(tok, g_renderer, sizeof(g_renderer));
    matched = (g_renderer[0] != '\0');
  } else if (rr && (tok = sd_strstr(rr, "PowerVR")) != NULL) {
    sd_strcpy_cap(g_vendor, sizeof(g_vendor), "Imagination Technologies");
    sd_copy_clean_gpu_token(tok, g_renderer, sizeof(g_renderer));
    matched = (g_renderer[0] != '\0');
  } else if (rv && !sd_strncmp(rv, "Google Inc. (", 13)) {
    sd_copy_clean_gpu_token(rv + 13, g_vendor, sizeof(g_vendor));
    if (rr) sd_strip_wrapper_suffix(rr, g_renderer, sizeof(g_renderer), 0);
    matched = (g_vendor[0] != '\0');
  }

  if (matched) {
    sd_strip_wrapper_suffix(rver, g_version, sizeof(g_version), 1);
    if (is_qualcomm && g_version[0] && !sd_strstr(g_version, "V@")) {
      /* Match modern Qualcomm driver version format (same as API 28 runtime-egl-host.c)
       * so Skia GrGLCaps does not fall back to legacy Adreno 3xx bug workarounds. */
      sd_append_str(g_version, sizeof(g_version), " V@0615.0");
    }
    sd_strip_wrapper_suffix(rglsl, g_glsl, sizeof(g_glsl), 0);
    __atomic_store_n(&g_norm_state, 2, __ATOMIC_RELEASE);
  } else {
    __atomic_store_n(&g_norm_state, 1, __ATOMIC_RELEASE);
  }
}

static const unsigned char *sd_normalize_gl_get_string(unsigned int name,
                                                       sd_glGetString_fn raw_fn) {
  if (!raw_fn) return NULL;
  const unsigned char *raw = raw_fn(name);
  if (!raw) return NULL;
  if (name != GL_VENDOR && name != GL_RENDERER && name != GL_VERSION &&
      name != GL_SHADING_LANGUAGE_VERSION) {
    return raw;
  }
  int st = __atomic_load_n(&g_norm_state, __ATOMIC_ACQUIRE);
  if (st == 0) {
    if (!sd_string_needs_norm((const char *)raw)) return raw;
    sd_spin_lock(&g_norm_lock);
    st = __atomic_load_n(&g_norm_state, __ATOMIC_RELAXED);
    if (st == 0) {
      const char *rv = (name == GL_VENDOR) ? (const char *)raw : (const char *)raw_fn(GL_VENDOR);
      const char *rr =
          (name == GL_RENDERER) ? (const char *)raw : (const char *)raw_fn(GL_RENDERER);
      const char *rver =
          (name == GL_VERSION) ? (const char *)raw : (const char *)raw_fn(GL_VERSION);
      const char *rglsl = (name == GL_SHADING_LANGUAGE_VERSION)
                              ? (const char *)raw
                              : (const char *)raw_fn(GL_SHADING_LANGUAGE_VERSION);
      sd_compute_normalized_strings(rv, rr, rver, rglsl);
      st = __atomic_load_n(&g_norm_state, __ATOMIC_RELAXED);
    }
    sd_spin_unlock(&g_norm_lock);
  }
  if (st != 2) return raw;
  if (name == GL_VENDOR && g_vendor[0]) return (const unsigned char *)g_vendor;
  if (name == GL_RENDERER && g_renderer[0]) return (const unsigned char *)g_renderer;
  if (name == GL_VERSION && g_version[0]) return (const unsigned char *)g_version;
  if (name == GL_SHADING_LANGUAGE_VERSION && g_glsl[0]) return (const unsigned char *)g_glsl;
  return raw;
}

/* Returns 1 if DSO path belongs to Android's system Skia/HWUI/SurfaceFlinger
 * compositor (which must see raw ANGLE strings to select GrGLDriver::kANGLE),
 * 2 if it is an Android GL/EGL dispatch trampoline (keep walking stack),
 * or 0 if it is an application Java/JNI/native caller (normalize to hardware GPU). */
static int sd_classify_caller_dso(const char *path) {
  if (!path || !path[0]) return 0;
  if (sd_strstr(path, "libGLESv2.so") != NULL || sd_strstr(path, "libGLESv1_CM.so") != NULL ||
      sd_strstr(path, "libEGL.so") != NULL || sd_strstr(path, "libEGL_gpu.so") != NULL ||
      sd_strstr(path, "libGLESv2_gpu.so") != NULL ||
      sd_strstr(path, "libGLESv1_CM_gpu.so") != NULL) {
    return 2;
  }
  if (sd_strstr(path, "libhwui") != NULL || sd_strstr(path, "surfaceflinger") != NULL ||
      sd_strstr(path, "librenderengine") != NULL || sd_strstr(path, "libskia") != NULL ||
      sd_strstr(path, "libgui") != NULL || sd_strstr(path, "/vendor/lib64/egl/") != NULL ||
      sd_strstr(path, "/vendor/lib/egl/") != NULL ||
      sd_strstr(path, "libANGLE") != NULL) {
    return 1;
  }
  return 0;
}

#if defined(SD_EGL_ROLE_EGL) || defined(SD_EGL_TEST_HOST)
typedef unsigned int SdEGLBoolean;
typedef int SdEGLint;
typedef void *SdEGLDisplay;
typedef void *SdEGLConfig;
typedef void *SdEGLContext;
typedef void *SdEGLSurface;
typedef SdEGLBoolean (*sd_eglGetConfigs_fn)(SdEGLDisplay dpy, SdEGLConfig *configs,
                                            SdEGLint config_size, SdEGLint *num_config);
typedef SdEGLBoolean (*sd_eglGetConfigAttrib_fn)(SdEGLDisplay dpy, SdEGLConfig config,
                                                 SdEGLint attribute, SdEGLint *value);

#define SD_ANW_MAGIC 0x5f776e64U /* '_wnd' ANDROID_NATIVE_WINDOW_MAGIC */
#define SD_ANW_QUERY_VTABLE_OFFSET 0x90U /* offsetof(ANativeWindow, query) on LP64 ARM64 */
#define SD_NATIVE_WINDOW_QUEUES_TO_WINDOW_COMPOSER 10
#define SD_NATIVE_WINDOW_API_DISCONNECT 14
#define SD_DEFER_THREAD_SLOTS 32
#define SD_DEFER_QUEUE_CAP 8
#define SD_INPROC_SURF_SLOTS 16

typedef int (*sd_anw_query_fn)(const void *window, int what, int *value);
typedef int (*sd_anw_perform_fn)(void *window, int operation, __builtin_va_list args);
typedef int (*sd_anw_perform_interceptor_fn)(void *window, sd_anw_perform_fn perform, void *data,
                                             int operation, __builtin_va_list args);
typedef int (*sd_anw_set_perform_interceptor_fn)(void *window,
                                                 sd_anw_perform_interceptor_fn interceptor,
                                                 void *data);
typedef void (*sd_anw_ref_fn)(void *window);

typedef struct {
  void *window;
  sd_anw_perform_fn perform;
  int api;
} SdDeferredAnwDisconnect;

typedef struct {
  uintptr_t tid;
  int depth;
  int count;
  SdDeferredAnwDisconnect items[SD_DEFER_QUEUE_CAP];
} SdDeferThreadSlot;

static int g_defer_lock = 0;
static SdDeferThreadSlot g_defer_slots[SD_DEFER_THREAD_SLOTS];
static SdEGLSurface g_inproc_surfaces[SD_INPROC_SURF_SLOTS];
static unsigned int g_inproc_rr = 0;
static sd_anw_set_perform_interceptor_fn g_anw_set_perform_interceptor = NULL;
static sd_anw_ref_fn g_anw_acquire = NULL;
static sd_anw_ref_fn g_anw_release = NULL;
#ifdef SD_EGL_TEST_HOST
static sd_anw_query_fn g_test_anw_query_fn = NULL;
#endif

static sd_anw_query_fn sd_get_anw_query_fn(const void *win) {
  if (!win || *((const uint32_t *)win) != SD_ANW_MAGIC) return NULL;
#ifdef SD_EGL_TEST_HOST
  return g_test_anw_query_fn;
#else
  return *((const sd_anw_query_fn *)((const char *)win + SD_ANW_QUERY_VTABLE_OFFSET));
#endif
}

/* Detect in-process BufferQueue ANativeWindows (e.g. SurfaceTexture / TextureView where
 * NATIVE_WINDOW_QUEUES_TO_WINDOW_COMPOSER == 0, consumed in-process rather than by
 * SurfaceFlinger) so their first eglMakeCurrent switches them to non-blocking MAILBOX
 * (eglSwapInterval 0 -> BufferQueueProducer::setAsyncMode(true)), preventing producer
 * threads from deadlocking RenderThread while holding ANGLE's process-wide GlobalMutex. */
static void sd_track_inproc_surface_if_needed(SdEGLSurface surf, const void *win) {
  if (!surf || !win) return;
  sd_anw_query_fn qfn = sd_get_anw_query_fn(win);
  if (!qfn) return;
  int queues_to_composer = 1;
  if (qfn(win, SD_NATIVE_WINDOW_QUEUES_TO_WINDOW_COMPOSER, &queues_to_composer) != 0 ||
      queues_to_composer != 0) {
    return;
  }
  sd_spin_lock(&g_defer_lock);
  int slot = -1;
  for (int i = 0; i < SD_INPROC_SURF_SLOTS; ++i) {
    if (g_inproc_surfaces[i] == surf) {
      sd_spin_unlock(&g_defer_lock);
      return;
    }
    if (slot < 0 && g_inproc_surfaces[i] == NULL) slot = i;
  }
  if (slot < 0) {
    slot = (int)(g_inproc_rr++ % SD_INPROC_SURF_SLOTS);
  }
  g_inproc_surfaces[slot] = surf;
  sd_spin_unlock(&g_defer_lock);
}

static int sd_consume_inproc_surface(SdEGLSurface surf) {
  if (!surf) return 0;
  int found = 0;
  sd_spin_lock(&g_defer_lock);
  for (int i = 0; i < SD_INPROC_SURF_SLOTS; ++i) {
    if (g_inproc_surfaces[i] == surf) {
      g_inproc_surfaces[i] = NULL;
      found = 1;
    }
  }
  sd_spin_unlock(&g_defer_lock);
  return found;
}

static void sd_clear_all_inproc_surfaces(void) {
  sd_spin_lock(&g_defer_lock);
  for (int i = 0; i < SD_INPROC_SURF_SLOTS; ++i) {
    g_inproc_surfaces[i] = NULL;
  }
  sd_spin_unlock(&g_defer_lock);
}

static uintptr_t sd_current_tid(void) {
#if defined(__aarch64__) && !defined(__APPLE__)
  uintptr_t tp = 0;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
  return tp ? tp : 1U;
#elif defined(__aarch64__) && defined(__APPLE__)
  uintptr_t tp = 0;
  __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tp));
  return (tp & ~7UL) ? (tp & ~7UL) : 1U;
#else
  /* Host fallback for single/multi-threaded tests on non-ARM64 */
  static __thread char tl_anchor;
  return (uintptr_t)&tl_anchor;
#endif
}

static int sd_invoke_anw_perform(sd_anw_perform_fn fn, void *window, int operation, ...) {
  __builtin_va_list ap;
  __builtin_va_start(ap, operation);
  int rc = fn ? fn(window, operation, ap) : 0;
  __builtin_va_end(ap);
  return rc;
}

static void sd_anw_defer_begin(uintptr_t tid) {
  if (!tid) return;
  sd_spin_lock(&g_defer_lock);
  int free_idx = -1;
  for (int i = 0; i < SD_DEFER_THREAD_SLOTS; ++i) {
    if (g_defer_slots[i].tid == tid) {
      g_defer_slots[i].depth++;
      sd_spin_unlock(&g_defer_lock);
      return;
    }
    if (free_idx < 0 && g_defer_slots[i].tid == 0) free_idx = i;
  }
  if (free_idx >= 0) {
    g_defer_slots[free_idx].tid = tid;
    g_defer_slots[free_idx].depth = 1;
    g_defer_slots[free_idx].count = 0;
  }
  sd_spin_unlock(&g_defer_lock);
}

static void sd_anw_defer_end_and_flush(uintptr_t tid) {
  if (!tid) return;
  SdDeferredAnwDisconnect pending[SD_DEFER_QUEUE_CAP];
  int n = 0;
  sd_spin_lock(&g_defer_lock);
  for (int i = 0; i < SD_DEFER_THREAD_SLOTS; ++i) {
    if (g_defer_slots[i].tid == tid) {
      g_defer_slots[i].depth--;
      if (g_defer_slots[i].depth <= 0) {
        n = g_defer_slots[i].count;
        for (int k = 0; k < n; ++k) pending[k] = g_defer_slots[i].items[k];
        g_defer_slots[i].tid = 0;
        g_defer_slots[i].depth = 0;
        g_defer_slots[i].count = 0;
      }
      break;
    }
  }
  sd_spin_unlock(&g_defer_lock);

  /* Execute deferred NATIVE_WINDOW_API_DISCONNECT + decRef AFTER ANGLE has unlocked
   * GlobalMutex & GlobalSurfaceMutex so ConsumerBase::onBuffersReleased() never
   * inverts lock ordering against concurrent SurfaceTexture::updateTexImage(). */
  for (int i = 0; i < n; ++i) {
    (void)sd_invoke_anw_perform(pending[i].perform, pending[i].window,
                                SD_NATIVE_WINDOW_API_DISCONNECT, pending[i].api);
    if (g_anw_release) g_anw_release(pending[i].window);
  }
}

static int sd_anw_perform_interceptor(void *window, sd_anw_perform_fn perform, void *data,
                                      int operation, __builtin_va_list args) {
  (void)data;
  if (operation != SD_NATIVE_WINDOW_API_DISCONNECT) {
    return perform ? perform(window, operation, args) : 0;
  }
  uintptr_t tid = sd_current_tid();
  int deferred = 0;
  sd_spin_lock(&g_defer_lock);
  if (g_anw_acquire && g_anw_release) {
    for (int i = 0; i < SD_DEFER_THREAD_SLOTS; ++i) {
      if (g_defer_slots[i].tid == tid && g_defer_slots[i].depth > 0 &&
          g_defer_slots[i].count < SD_DEFER_QUEUE_CAP) {
        __builtin_va_list ap_copy;
        __builtin_va_copy(ap_copy, args);
        int api = __builtin_va_arg(ap_copy, int);
        __builtin_va_end(ap_copy);
        int idx = g_defer_slots[i].count++;
        g_defer_slots[i].items[idx].window = window;
        g_defer_slots[i].items[idx].perform = perform;
        g_defer_slots[i].items[idx].api = api;
        deferred = 1;
        break;
      }
    }
  }
  sd_spin_unlock(&g_defer_lock);
  if (deferred) {
    g_anw_acquire(window);
    return 0;
  }
  return perform ? perform(window, operation, args) : 0;
}

static void sd_maybe_attach_anw_interceptor(void *win) {
  if (!win || !g_anw_set_perform_interceptor || !g_anw_acquire || !g_anw_release) return;
  if (*((const uint32_t *)win) != SD_ANW_MAGIC) return;
  (void)g_anw_set_perform_interceptor(win, &sd_anw_perform_interceptor, NULL);
}

/* Map a multisampled EGLConfig (EGL_SAMPLES > 0 || EGL_SAMPLE_BUFFERS > 0) to its
 * exact single-sampled sibling config (same R/G/B/A/Depth/Stencil/ColorBufferType,
 * compatible RenderableType/SurfaceType bitmasks, EGL_SAMPLES == 0).
 * Non-MSAA configs and EGL_NO_CONFIG_KHR (NULL) return immediately untouched. */
static SdEGLConfig sd_resolve_single_sample_config(SdEGLDisplay dpy, SdEGLConfig cfg,
                                                   sd_eglGetConfigs_fn get_configs,
                                                   sd_eglGetConfigAttrib_fn get_attrib) {
  if (!cfg || !get_configs || !get_attrib) return cfg;
  SdEGLint req_samples = 0, req_sb = 0;
  if (!get_attrib(dpy, cfg, EGL_SAMPLES, &req_samples)) return cfg;
  (void)get_attrib(dpy, cfg, EGL_SAMPLE_BUFFERS, &req_sb);
  if (req_samples <= 0 && req_sb <= 0) return cfg;

  SdEGLint req_r = 0, req_g = 0, req_b = 0, req_a = 0, req_d = 0, req_s = 0;
  SdEGLint req_rt = 0, req_st = 0, req_cbt = 0, req_lum = 0, req_cav = EGL_NONE;
  get_attrib(dpy, cfg, EGL_RED_SIZE, &req_r);
  get_attrib(dpy, cfg, EGL_GREEN_SIZE, &req_g);
  get_attrib(dpy, cfg, EGL_BLUE_SIZE, &req_b);
  get_attrib(dpy, cfg, EGL_ALPHA_SIZE, &req_a);
  get_attrib(dpy, cfg, EGL_DEPTH_SIZE, &req_d);
  get_attrib(dpy, cfg, EGL_STENCIL_SIZE, &req_s);
  get_attrib(dpy, cfg, EGL_RENDERABLE_TYPE, &req_rt);
  get_attrib(dpy, cfg, EGL_SURFACE_TYPE, &req_st);
  get_attrib(dpy, cfg, EGL_COLOR_BUFFER_TYPE, &req_cbt);
  get_attrib(dpy, cfg, EGL_LUMINANCE_SIZE, &req_lum);
  get_attrib(dpy, cfg, EGL_CONFIG_CAVEAT, &req_cav);

  SdEGLConfig all[128];
  SdEGLint count = 0;
  if (!get_configs(dpy, all, 128, &count) || count <= 0) return cfg;
  if (count > 128) count = 128;

  SdEGLConfig best = NULL;
  int best_score = -1;
  for (SdEGLint i = 0; i < count; ++i) {
    SdEGLConfig c = all[i];
    SdEGLint ms = 0, sb = 0;
    if (!get_attrib(dpy, c, EGL_SAMPLES, &ms)) continue;
    (void)get_attrib(dpy, c, EGL_SAMPLE_BUFFERS, &sb);
    if (ms != 0 || sb != 0) continue;

    SdEGLint r = 0, g = 0, b = 0, a = 0, d = 0, s = 0;
    SdEGLint rt = 0, st = 0, cbt = 0, lum = 0, cav = EGL_NONE;
    get_attrib(dpy, c, EGL_RED_SIZE, &r);
    get_attrib(dpy, c, EGL_GREEN_SIZE, &g);
    get_attrib(dpy, c, EGL_BLUE_SIZE, &b);
    get_attrib(dpy, c, EGL_ALPHA_SIZE, &a);
    if (r != req_r || g != req_g || b != req_b || a != req_a) continue;

    get_attrib(dpy, c, EGL_COLOR_BUFFER_TYPE, &cbt);
    get_attrib(dpy, c, EGL_LUMINANCE_SIZE, &lum);
    if (cbt != req_cbt || lum != req_lum) continue;

    get_attrib(dpy, c, EGL_RENDERABLE_TYPE, &rt);
    get_attrib(dpy, c, EGL_SURFACE_TYPE, &st);
    if ((rt & req_rt) != req_rt || (st & req_st) != req_st) continue;

    get_attrib(dpy, c, EGL_DEPTH_SIZE, &d);
    get_attrib(dpy, c, EGL_STENCIL_SIZE, &s);
    if (d < req_d || s < req_s) continue;

    get_attrib(dpy, c, EGL_CONFIG_CAVEAT, &cav);
    int score = 0;
    if (d == req_d) score += 8;
    if (s == req_s) score += 4;
    if (cav == req_cav) score += 2;
    else if (cav == EGL_NONE) score += 1;

    if (score > best_score) {
      best_score = score;
      best = c;
      if (score == 14) break; /* exact match on all attributes */
    }
  }
  return best ? best : cfg;
}
#endif

#ifndef SD_EGL_TEST_HOST
/* Walk ARM64 frame pointer chain past Android's libGLESv2.so trampoline (`blr`)
 * to identify whether the real caller is Android Skia/HWUI/SurfaceFlinger or an app. */
static int sd_caller_is_system_compositor(void *fp, void *ret0) {
  void *addrs[4];
  int n = 0;
  if (ret0) addrs[n++] = ret0;
  uintptr_t cur = (uintptr_t)fp;
  for (int i = 0; i < 3 && cur >= 0x10000UL && (cur & 0x7UL) == 0; ++i) {
    uintptr_t next = ((const uintptr_t *)cur)[0];
    uintptr_t lr = ((const uintptr_t *)cur)[1];
    if (lr >= 0x10000UL && n < 4) addrs[n++] = (void *)lr;
    if (next <= cur || (next - cur) > 65536UL) break;
    cur = next;
  }
  for (int i = 0; i < n; ++i) {
    SdDlInfo info;
    info.dli_fname = NULL;
    if (!dladdr(addrs[i], &info) || !info.dli_fname) continue;
    int cls = sd_classify_caller_dso(info.dli_fname);
    if (cls == 2) continue; /* dispatch trampoline; inspect caller frame */
    return cls == 1;
  }
  return 0;
}
#endif

#ifndef SD_EGL_TEST_HOST

#ifdef SD_EGL_ROLE_GLES2
static sd_glGetString_fn g_real_gles2_get_string = NULL;

__attribute__((visibility("default"))) const unsigned char *glGetString(unsigned int name) {
  sd_glGetString_fn fn = __atomic_load_n(&g_real_gles2_get_string, __ATOMIC_ACQUIRE);
  if (!fn) {
    void *h = dlopen("libGLESv2_angle.so", SD_RTLD_NOW | SD_RTLD_LOCAL);
    if (h) fn = (sd_glGetString_fn)dlsym(h, "glGetString");
    if (fn) __atomic_store_n(&g_real_gles2_get_string, fn, __ATOMIC_RELEASE);
  }
  if (!fn) return NULL;
  if (sd_caller_is_system_compositor(__builtin_frame_address(0), __builtin_return_address(0))) {
    return fn(name);
  }
  return sd_normalize_gl_get_string(name, fn);
}
#endif

#ifdef SD_EGL_ROLE_GLES1
static sd_glGetString_fn g_real_gles1_get_string = NULL;

__attribute__((visibility("default"))) const unsigned char *glGetString(unsigned int name) {
  sd_glGetString_fn fn = __atomic_load_n(&g_real_gles1_get_string, __ATOMIC_ACQUIRE);
  if (!fn) {
    void *h = dlopen("libGLESv1_CM_angle.so", SD_RTLD_NOW | SD_RTLD_LOCAL);
    if (h) fn = (sd_glGetString_fn)dlsym(h, "glGetString");
    if (fn) __atomic_store_n(&g_real_gles1_get_string, fn, __ATOMIC_RELEASE);
  }
  if (!fn) return NULL;
  if (sd_caller_is_system_compositor(__builtin_frame_address(0), __builtin_return_address(0))) {
    return fn(name);
  }
  return sd_normalize_gl_get_string(name, fn);
}
#endif

#ifdef SD_EGL_ROLE_EGL
typedef void *(*sd_eglGetProcAddress_fn)(const char *procname);
typedef const char *(*sd_eglQueryString_fn)(void *dpy, int name);
typedef SdEGLContext (*sd_eglCreateContext_fn)(SdEGLDisplay dpy, SdEGLConfig cfg,
                                               SdEGLContext share, const SdEGLint *al);
typedef SdEGLSurface (*sd_eglCreateWindowSurface_fn)(SdEGLDisplay dpy, SdEGLConfig cfg, void *win,
                                                     const SdEGLint *al);
typedef SdEGLSurface (*sd_eglCreatePbufferSurface_fn)(SdEGLDisplay dpy, SdEGLConfig cfg,
                                                      const SdEGLint *al);
typedef SdEGLSurface (*sd_eglCreatePixmapSurface_fn)(SdEGLDisplay dpy, SdEGLConfig cfg, void *pix,
                                                     const SdEGLint *al);
typedef SdEGLSurface (*sd_eglCreatePbufferFromClientBuffer_fn)(SdEGLDisplay dpy,
                                                               unsigned int buftype, void *buf,
                                                               SdEGLConfig cfg, const SdEGLint *al);
typedef SdEGLSurface (*sd_eglCreatePlatformSurface_fn)(SdEGLDisplay dpy, SdEGLConfig cfg,
                                                       void *native_obj, const intptr_t *al);
typedef SdEGLSurface (*sd_eglCreatePlatformSurfaceEXT_fn)(SdEGLDisplay dpy, SdEGLConfig cfg,
                                                          void *native_obj, const SdEGLint *al);
typedef SdEGLBoolean (*sd_eglDestroySurface_fn)(SdEGLDisplay dpy, SdEGLSurface surface);
typedef SdEGLBoolean (*sd_eglMakeCurrent_fn)(SdEGLDisplay dpy, SdEGLSurface draw,
                                             SdEGLSurface read, SdEGLContext ctx);
typedef SdEGLBoolean (*sd_eglSwapInterval_fn)(SdEGLDisplay dpy, SdEGLint interval);
typedef SdEGLBoolean (*sd_eglTerminate_fn)(SdEGLDisplay dpy);
typedef SdEGLBoolean (*sd_eglReleaseThread_fn)(void);

static int g_egl_init_lock = 0;
static int g_egl_inited = 0;
static sd_eglGetProcAddress_fn g_real_gpa = NULL;
static sd_eglQueryString_fn g_real_qs = NULL;
static sd_eglGetConfigs_fn g_real_get_configs = NULL;
static sd_eglGetConfigAttrib_fn g_real_get_attrib = NULL;
static sd_eglCreateContext_fn g_real_create_ctx = NULL;
static sd_eglCreateWindowSurface_fn g_real_create_win = NULL;
static sd_eglCreatePbufferSurface_fn g_real_create_pbuf = NULL;
static sd_eglCreatePixmapSurface_fn g_real_create_pix = NULL;
static sd_eglCreatePbufferFromClientBuffer_fn g_real_create_pbuf_cb = NULL;
static sd_eglCreatePlatformSurface_fn g_real_create_plat_win = NULL;
static sd_eglCreatePlatformSurface_fn g_real_create_plat_pix = NULL;
static sd_eglCreatePlatformSurfaceEXT_fn g_real_create_plat_win_ext = NULL;
static sd_eglCreatePlatformSurfaceEXT_fn g_real_create_plat_pix_ext = NULL;
static sd_eglDestroySurface_fn g_real_destroy_surf = NULL;
static sd_eglMakeCurrent_fn g_real_make_current = NULL;
static sd_eglSwapInterval_fn g_real_swap_interval = NULL;
static sd_eglTerminate_fn g_real_terminate = NULL;
static sd_eglReleaseThread_fn g_real_release_thread = NULL;
static sd_glGetString_fn g_real_gl_via_gpa = NULL;

static void sd_init_egl_ptrs(void) {
  if (__atomic_load_n(&g_egl_inited, __ATOMIC_ACQUIRE)) return;
  sd_spin_lock(&g_egl_init_lock);
  if (!__atomic_load_n(&g_egl_inited, __ATOMIC_RELAXED)) {
    void *nw = dlopen("libnativewindow.so", SD_RTLD_NOW | SD_RTLD_LOCAL);
    if (nw) {
      g_anw_set_perform_interceptor = (sd_anw_set_perform_interceptor_fn)dlsym(
          nw, "ANativeWindow_setPerformInterceptor");
      g_anw_acquire = (sd_anw_ref_fn)dlsym(nw, "ANativeWindow_acquire");
      g_anw_release = (sd_anw_ref_fn)dlsym(nw, "ANativeWindow_release");
    }
    void *h = dlopen("libEGL_angle.so", SD_RTLD_NOW | SD_RTLD_LOCAL);
    if (h) {
      g_real_gpa = (sd_eglGetProcAddress_fn)dlsym(h, "eglGetProcAddress");
      g_real_qs = (sd_eglQueryString_fn)dlsym(h, "eglQueryString");
      g_real_get_configs = (sd_eglGetConfigs_fn)dlsym(h, "eglGetConfigs");
      g_real_get_attrib = (sd_eglGetConfigAttrib_fn)dlsym(h, "eglGetConfigAttrib");
      g_real_create_ctx = (sd_eglCreateContext_fn)dlsym(h, "eglCreateContext");
      g_real_create_win = (sd_eglCreateWindowSurface_fn)dlsym(h, "eglCreateWindowSurface");
      g_real_create_pbuf = (sd_eglCreatePbufferSurface_fn)dlsym(h, "eglCreatePbufferSurface");
      g_real_create_pix = (sd_eglCreatePixmapSurface_fn)dlsym(h, "eglCreatePixmapSurface");
      g_real_create_pbuf_cb =
          (sd_eglCreatePbufferFromClientBuffer_fn)dlsym(h, "eglCreatePbufferFromClientBuffer");
      g_real_create_plat_win =
          (sd_eglCreatePlatformSurface_fn)dlsym(h, "eglCreatePlatformWindowSurface");
      g_real_create_plat_pix =
          (sd_eglCreatePlatformSurface_fn)dlsym(h, "eglCreatePlatformPixmapSurface");
      g_real_destroy_surf = (sd_eglDestroySurface_fn)dlsym(h, "eglDestroySurface");
      g_real_make_current = (sd_eglMakeCurrent_fn)dlsym(h, "eglMakeCurrent");
      g_real_swap_interval = (sd_eglSwapInterval_fn)dlsym(h, "eglSwapInterval");
      g_real_terminate = (sd_eglTerminate_fn)dlsym(h, "eglTerminate");
      g_real_release_thread = (sd_eglReleaseThread_fn)dlsym(h, "eglReleaseThread");
      if (g_real_gpa) {
        g_real_create_plat_win_ext =
            (sd_eglCreatePlatformSurfaceEXT_fn)g_real_gpa("eglCreatePlatformWindowSurfaceEXT");
        g_real_create_plat_pix_ext =
            (sd_eglCreatePlatformSurfaceEXT_fn)g_real_gpa("eglCreatePlatformPixmapSurfaceEXT");
      }
      __atomic_store_n(&g_egl_inited, 1, __ATOMIC_RELEASE);
    }
  }
  sd_spin_unlock(&g_egl_init_lock);
}

static SdEGLConfig sd_remap_cfg(SdEGLDisplay dpy, SdEGLConfig cfg) {
  return sd_resolve_single_sample_config(dpy, cfg, g_real_get_configs, g_real_get_attrib);
}

__attribute__((visibility("default"))) SdEGLContext eglCreateContext(SdEGLDisplay dpy,
                                                                     SdEGLConfig cfg,
                                                                     SdEGLContext share,
                                                                     const SdEGLint *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_ctx) return NULL;
  return g_real_create_ctx(dpy, sd_remap_cfg(dpy, cfg), share, al);
}

__attribute__((visibility("default"))) SdEGLSurface eglCreateWindowSurface(SdEGLDisplay dpy,
                                                                           SdEGLConfig cfg,
                                                                           void *win,
                                                                           const SdEGLint *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_win) return NULL;
  sd_maybe_attach_anw_interceptor(win);
  SdEGLSurface surf = g_real_create_win(dpy, sd_remap_cfg(dpy, cfg), win, al);
  sd_track_inproc_surface_if_needed(surf, win);
  return surf;
}

__attribute__((visibility("default"))) SdEGLSurface eglCreatePbufferSurface(SdEGLDisplay dpy,
                                                                            SdEGLConfig cfg,
                                                                            const SdEGLint *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_pbuf) return NULL;
  return g_real_create_pbuf(dpy, sd_remap_cfg(dpy, cfg), al);
}

__attribute__((visibility("default"))) SdEGLSurface eglCreatePixmapSurface(SdEGLDisplay dpy,
                                                                           SdEGLConfig cfg,
                                                                           void *pix,
                                                                           const SdEGLint *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_pix) return NULL;
  return g_real_create_pix(dpy, sd_remap_cfg(dpy, cfg), pix, al);
}

__attribute__((visibility("default"))) SdEGLSurface eglCreatePbufferFromClientBuffer(
    SdEGLDisplay dpy, unsigned int buftype, void *buf, SdEGLConfig cfg, const SdEGLint *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_pbuf_cb) return NULL;
  return g_real_create_pbuf_cb(dpy, buftype, buf, sd_remap_cfg(dpy, cfg), al);
}

__attribute__((visibility("default"))) SdEGLSurface eglCreatePlatformWindowSurface(
    SdEGLDisplay dpy, SdEGLConfig cfg, void *native_win, const intptr_t *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_plat_win) return NULL;
  sd_maybe_attach_anw_interceptor(native_win);
  SdEGLSurface surf = g_real_create_plat_win(dpy, sd_remap_cfg(dpy, cfg), native_win, al);
  sd_track_inproc_surface_if_needed(surf, native_win);
  return surf;
}

__attribute__((visibility("default"))) SdEGLSurface eglCreatePlatformPixmapSurface(
    SdEGLDisplay dpy, SdEGLConfig cfg, void *native_pix, const intptr_t *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_plat_pix) return NULL;
  return g_real_create_plat_pix(dpy, sd_remap_cfg(dpy, cfg), native_pix, al);
}

__attribute__((visibility("default"))) SdEGLBoolean eglDestroySurface(SdEGLDisplay dpy,
                                                                      SdEGLSurface surface) {
  sd_init_egl_ptrs();
  if (!g_real_destroy_surf) return 0;
  (void)sd_consume_inproc_surface(surface);
  uintptr_t tid = sd_current_tid();
  sd_anw_defer_begin(tid);
  SdEGLBoolean rc = g_real_destroy_surf(dpy, surface);
  sd_anw_defer_end_and_flush(tid);
  return rc;
}

__attribute__((visibility("default"))) SdEGLBoolean eglMakeCurrent(SdEGLDisplay dpy,
                                                                   SdEGLSurface draw,
                                                                   SdEGLSurface read,
                                                                   SdEGLContext ctx) {
  sd_init_egl_ptrs();
  if (!g_real_make_current) return 0;
  uintptr_t tid = sd_current_tid();
  sd_anw_defer_begin(tid);
  SdEGLBoolean rc = g_real_make_current(dpy, draw, read, ctx);
  if (rc && draw && ctx && g_real_swap_interval && sd_consume_inproc_surface(draw)) {
    (void)g_real_swap_interval(dpy, 0);
  }
  sd_anw_defer_end_and_flush(tid);
  return rc;
}

__attribute__((visibility("default"))) SdEGLBoolean eglTerminate(SdEGLDisplay dpy) {
  sd_init_egl_ptrs();
  if (!g_real_terminate) return 0;
  sd_clear_all_inproc_surfaces();
  uintptr_t tid = sd_current_tid();
  sd_anw_defer_begin(tid);
  SdEGLBoolean rc = g_real_terminate(dpy);
  sd_anw_defer_end_and_flush(tid);
  return rc;
}

__attribute__((visibility("default"))) SdEGLBoolean eglReleaseThread(void) {
  sd_init_egl_ptrs();
  if (!g_real_release_thread) return 0;
  uintptr_t tid = sd_current_tid();
  sd_anw_defer_begin(tid);
  SdEGLBoolean rc = g_real_release_thread();
  sd_anw_defer_end_and_flush(tid);
  return rc;
}

static SdEGLSurface sd_eglCreatePlatformWindowSurfaceEXT(SdEGLDisplay dpy, SdEGLConfig cfg,
                                                         void *native_win, const SdEGLint *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_plat_win_ext) return NULL;
  sd_maybe_attach_anw_interceptor(native_win);
  SdEGLSurface surf = g_real_create_plat_win_ext(dpy, sd_remap_cfg(dpy, cfg), native_win, al);
  sd_track_inproc_surface_if_needed(surf, native_win);
  return surf;
}

static SdEGLSurface sd_eglCreatePlatformPixmapSurfaceEXT(SdEGLDisplay dpy, SdEGLConfig cfg,
                                                         void *native_pix, const SdEGLint *al) {
  sd_init_egl_ptrs();
  if (!g_real_create_plat_pix_ext) return NULL;
  return g_real_create_plat_pix_ext(dpy, sd_remap_cfg(dpy, cfg), native_pix, al);
}

static const unsigned char *sd_glGetString_trampoline(unsigned int name) {
  sd_glGetString_fn fn = __atomic_load_n(&g_real_gl_via_gpa, __ATOMIC_ACQUIRE);
  if (!fn) {
    sd_init_egl_ptrs();
    if (g_real_gpa) fn = (sd_glGetString_fn)g_real_gpa("glGetString");
    if (fn) __atomic_store_n(&g_real_gl_via_gpa, fn, __ATOMIC_RELEASE);
  }
  if (!fn) return NULL;
  if (sd_caller_is_system_compositor(__builtin_frame_address(0), __builtin_return_address(0))) {
    return fn(name);
  }
  return sd_normalize_gl_get_string(name, fn);
}

__attribute__((visibility("default"))) void *eglGetProcAddress(const char *procname) {
  sd_init_egl_ptrs();
  if (procname) {
    if (sd_strcmp(procname, "glGetString") == 0) return (void *)&sd_glGetString_trampoline;
    if (sd_strcmp(procname, "eglCreateContext") == 0) return (void *)&eglCreateContext;
    if (sd_strcmp(procname, "eglCreateWindowSurface") == 0) return (void *)&eglCreateWindowSurface;
    if (sd_strcmp(procname, "eglDestroySurface") == 0) return (void *)&eglDestroySurface;
    if (sd_strcmp(procname, "eglMakeCurrent") == 0) return (void *)&eglMakeCurrent;
    if (sd_strcmp(procname, "eglTerminate") == 0) return (void *)&eglTerminate;
    if (sd_strcmp(procname, "eglReleaseThread") == 0) return (void *)&eglReleaseThread;
    if (sd_strcmp(procname, "eglCreatePbufferSurface") == 0) {
      return (void *)&eglCreatePbufferSurface;
    }
    if (sd_strcmp(procname, "eglCreatePixmapSurface") == 0) return (void *)&eglCreatePixmapSurface;
    if (sd_strcmp(procname, "eglCreatePbufferFromClientBuffer") == 0) {
      return (void *)&eglCreatePbufferFromClientBuffer;
    }
    if (sd_strcmp(procname, "eglCreatePlatformWindowSurface") == 0) {
      return (void *)&eglCreatePlatformWindowSurface;
    }
    if (sd_strcmp(procname, "eglCreatePlatformPixmapSurface") == 0) {
      return (void *)&eglCreatePlatformPixmapSurface;
    }
    if (sd_strcmp(procname, "eglCreatePlatformWindowSurfaceEXT") == 0 &&
        g_real_create_plat_win_ext) {
      return (void *)&sd_eglCreatePlatformWindowSurfaceEXT;
    }
    if (sd_strcmp(procname, "eglCreatePlatformPixmapSurfaceEXT") == 0 &&
        g_real_create_plat_pix_ext) {
      return (void *)&sd_eglCreatePlatformPixmapSurfaceEXT;
    }
  }
  return g_real_gpa ? g_real_gpa(procname) : NULL;
}

__attribute__((visibility("default"))) const char *eglQueryString(void *dpy, int name) {
  sd_init_egl_ptrs();
  const char *raw = g_real_qs ? g_real_qs(dpy, name) : NULL;
  if (name == EGL_VENDOR && raw &&
      !sd_caller_is_system_compositor(__builtin_frame_address(0), __builtin_return_address(0)) &&
      (sd_strstr(raw, "Google") != NULL || sd_strstr(raw, "Mesa") != NULL)) {
    return "Android";
  }
  return raw;
}
#endif

#endif /* SD_EGL_TEST_HOST */
