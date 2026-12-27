/*
 * egl-gpu-norm.c — Freestanding ARM64 Android EGL/GLES hardware string normalizer.
 *
 * Normalizes virtualized/translation layer GL identification strings (ANGLE / Mesa /
 * Turnip / Zink) to the underlying hardware GPU strings (matching SailDroid API 28's
 * runtime-egl-host.c behavior) with zero LD_PRELOAD, zero glibc dependencies, and
 * zero frame-rate overhead:
 * - Built as tiny DT_NEEDED shims (`libEGL_gpu.so`, `libGLESv2_gpu.so`,
 *   `libGLESv1_CM_gpu.so`) referencing the underlying ANGLE/Mesa vendor libraries.
 * - All GLES draw/state/texture calls resolve directly in Bionic's linker from
 *   DT_NEEDED; only `glGetString`, `eglGetProcAddress("glGetString")`, and
 *   `eglQueryString(dpy, EGL_VENDOR)` pass through this normalizer.
 * - Zero hardcoded device or GPU model numbers: extracts hardware GPU identity
 *   dynamically from the driver's own renderer string.
 */
#include <stddef.h>
#include <stdint.h>

#define GL_VENDOR 0x1F00U
#define GL_RENDERER 0x1F01U
#define GL_VERSION 0x1F02U
#define GL_SHADING_LANGUAGE_VERSION 0x8B8CU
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

static sd_eglGetProcAddress_fn g_real_gpa = NULL;
static sd_eglQueryString_fn g_real_qs = NULL;
static sd_glGetString_fn g_real_gl_via_gpa = NULL;

static void sd_init_egl_ptrs(void) {
  if (__atomic_load_n(&g_real_gpa, __ATOMIC_ACQUIRE)) return;
  void *h = dlopen("libEGL_angle.so", SD_RTLD_NOW | SD_RTLD_LOCAL);
  if (!h) return;
  sd_eglGetProcAddress_fn gpa = (sd_eglGetProcAddress_fn)dlsym(h, "eglGetProcAddress");
  sd_eglQueryString_fn qs = (sd_eglQueryString_fn)dlsym(h, "eglQueryString");
  if (qs) __atomic_store_n(&g_real_qs, qs, __ATOMIC_RELEASE);
  if (gpa) __atomic_store_n(&g_real_gpa, gpa, __ATOMIC_RELEASE);
}

static const unsigned char *sd_glGetString_trampoline(unsigned int name) {
  sd_glGetString_fn fn = __atomic_load_n(&g_real_gl_via_gpa, __ATOMIC_ACQUIRE);
  if (!fn) {
    sd_init_egl_ptrs();
    sd_eglGetProcAddress_fn gpa = __atomic_load_n(&g_real_gpa, __ATOMIC_ACQUIRE);
    if (gpa) fn = (sd_glGetString_fn)gpa("glGetString");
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
  if (procname && sd_strcmp(procname, "glGetString") == 0) {
    return (void *)&sd_glGetString_trampoline;
  }
  sd_eglGetProcAddress_fn gpa = __atomic_load_n(&g_real_gpa, __ATOMIC_ACQUIRE);
  return gpa ? gpa(procname) : NULL;
}

__attribute__((visibility("default"))) const char *eglQueryString(void *dpy, int name) {
  sd_init_egl_ptrs();
  sd_eglQueryString_fn qs = __atomic_load_n(&g_real_qs, __ATOMIC_ACQUIRE);
  const char *raw = qs ? qs(dpy, name) : NULL;
  if (name == EGL_VENDOR && raw &&
      !sd_caller_is_system_compositor(__builtin_frame_address(0), __builtin_return_address(0)) &&
      (sd_strstr(raw, "Google") != NULL || sd_strstr(raw, "Mesa") != NULL)) {
    return "Android";
  }
  return raw;
}
#endif

#endif /* SD_EGL_TEST_HOST */
