/* Unit test for egl-gpu-norm.c hardware GPU GL string normalizer (zero hardcoding). */
#define SD_EGL_TEST_HOST 1
#include "../egl-gpu-norm.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char *g_mock_v = "";
static const char *g_mock_r = "";
static const char *g_mock_ver = "";
static const char *g_mock_glsl = "";

static const unsigned char *mock_glGetString(unsigned int name) {
  if (name == GL_VENDOR) return (const unsigned char *)g_mock_v;
  if (name == GL_RENDERER) return (const unsigned char *)g_mock_r;
  if (name == GL_VERSION) return (const unsigned char *)g_mock_ver;
  if (name == GL_SHADING_LANGUAGE_VERSION) return (const unsigned char *)g_mock_glsl;
  return (const unsigned char *)"GL_EXT_sample";
}

static void reset_norm(void) {
  g_norm_state = 0;
  g_vendor[0] = g_renderer[0] = g_version[0] = g_glsl[0] = '\0';
}

typedef struct {
  int id;
  int r, g, b, a, d, s, sb, ms, rt, st, cbt, lum, cav;
} MockCfg;

static MockCfg g_mock_cfgs[] = {
    /* id=4: RGBA 8888 D24 S8 MS=0 (window+pbuffer, ES3) */
    {4, 8, 8, 8, 8, 24, 8, 0, 0, 0x45, 0x5, 0x308E, 0, EGL_NONE},
    /* id=5: RGBA 8888 D24 S8 MS=2 */
    {5, 8, 8, 8, 8, 24, 8, 1, 2, 0x45, 0x5, 0x308E, 0, EGL_NONE},
    /* id=13: RGBA 8888 D0 S8 MS=0 (HWUI) */
    {13, 8, 8, 8, 8, 0, 8, 0, 0, 0x45, 0x5, 0x308E, 0, EGL_NONE},
    /* id=18: RGBX 8880 D24 S8 MS=0 pbuffer-only (must NOT be chosen for window+pbuffer) */
    {18, 8, 8, 8, 0, 24, 8, 0, 0, 0x45, 0x1, 0x308E, 0, EGL_NONE},
    /* id=19: RGBX 8880 D24 S8 MS=0 (window+pbuffer, ES3) */
    {19, 8, 8, 8, 0, 24, 8, 0, 0, 0x45, 0x5, 0x308E, 0, EGL_NONE},
    /* id=20: RGBX 8880 D24 S8 MS=2 (window+pbuffer, ES3) */
    {20, 8, 8, 8, 0, 24, 8, 1, 2, 0x45, 0x5, 0x308E, 0, EGL_NONE},
    /* id=21: RGBX 8880 D24 S8 MS=4 */
    {21, 8, 8, 8, 0, 24, 8, 1, 4, 0x45, 0x5, 0x308E, 0, EGL_NONE},
    /* id=34: RGB 5650 D24 S8 MS=0 (must NOT be chosen for 8/8/8/0!) */
    {34, 5, 6, 5, 0, 24, 8, 0, 0, 0x45, 0x5, 0x308E, 0, EGL_NONE},
    /* id=99: Exotic 10-bit MS=2 with no MS=0 sibling (must fall back to original) */
    {99, 10, 10, 10, 2, 24, 8, 1, 2, 0x45, 0x5, 0x308E, 0, EGL_NONE},
};

static SdEGLBoolean mock_eglGetConfigs(SdEGLDisplay dpy, SdEGLConfig *cfgs, SdEGLint sz,
                                       SdEGLint *num) {
  (void)dpy;
  int total = (int)(sizeof(g_mock_cfgs) / sizeof(g_mock_cfgs[0]));
  int n = (cfgs && sz < total) ? sz : total;
  if (cfgs) {
    for (int i = 0; i < n; ++i) cfgs[i] = &g_mock_cfgs[i];
  }
  if (num) *num = n;
  return 1;
}

static SdEGLBoolean mock_eglGetConfigAttrib(SdEGLDisplay dpy, SdEGLConfig cfg, SdEGLint attr,
                                            SdEGLint *val) {
  (void)dpy;
  if (!cfg || !val) return 0;
  const MockCfg *c = (const MockCfg *)cfg;
  switch (attr) {
    case EGL_RED_SIZE: *val = c->r; return 1;
    case EGL_GREEN_SIZE: *val = c->g; return 1;
    case EGL_BLUE_SIZE: *val = c->b; return 1;
    case EGL_ALPHA_SIZE: *val = c->a; return 1;
    case EGL_DEPTH_SIZE: *val = c->d; return 1;
    case EGL_STENCIL_SIZE: *val = c->s; return 1;
    case EGL_SAMPLE_BUFFERS: *val = c->sb; return 1;
    case EGL_SAMPLES: *val = c->ms; return 1;
    case EGL_RENDERABLE_TYPE: *val = c->rt; return 1;
    case EGL_SURFACE_TYPE: *val = c->st; return 1;
    case EGL_COLOR_BUFFER_TYPE: *val = c->cbt; return 1;
    case EGL_LUMINANCE_SIZE: *val = c->lum; return 1;
    case EGL_CONFIG_CAVEAT: *val = c->cav; return 1;
    default: *val = 0; return 1;
  }
}

typedef struct {
  uint32_t magic;
  int refcount;
  int angle_global_mutex_held;
  int disconnect_calls;
  int disconnect_saw_angle_lock;
  int last_disconnect_api;
  int other_perform_calls;
  int queues_to_composer;
  sd_anw_perform_interceptor_fn interceptor;
} MockAnw;

static int mock_anw_query(const void *w, int what, int *value) {
  const MockAnw *m = (const MockAnw *)w;
  if (what == SD_NATIVE_WINDOW_QUEUES_TO_WINDOW_COMPOSER) {
    *value = m->queues_to_composer;
    return 0;
  }
  return -22;
}

static int mock_anw_set_interceptor(void *w, sd_anw_perform_interceptor_fn ic, void *d) {
  (void)d;
  ((MockAnw *)w)->interceptor = ic;
  return 0;
}

static void mock_anw_acquire(void *w) { ((MockAnw *)w)->refcount++; }

static void mock_anw_release(void *w) { ((MockAnw *)w)->refcount--; }

static int mock_anw_passthrough_perform(void *w, int op, __builtin_va_list args) {
  MockAnw *m = (MockAnw *)w;
  if (op == SD_NATIVE_WINDOW_API_DISCONNECT) {
    int api = __builtin_va_arg(args, int);
    m->disconnect_calls++;
    m->last_disconnect_api = api;
    if (m->angle_global_mutex_held) m->disconnect_saw_angle_lock++;
    return 0;
  }
  m->other_perform_calls++;
  return 0;
}

static int mock_anw_dispatch_perform(MockAnw *m, int op, ...) {
  __builtin_va_list ap;
  __builtin_va_start(ap, op);
  int rc = m->interceptor ? m->interceptor(m, mock_anw_passthrough_perform, NULL, op, ap)
                          : mock_anw_passthrough_perform(m, op, ap);
  __builtin_va_end(ap);
  return rc;
}

int main(void) {
  /* Case 1: ANGLE + Turnip Vulkan on Qualcomm Adreno */
  reset_norm();
  g_mock_v = "Google Inc. (Qualcomm)";
  g_mock_r = "ANGLE (Qualcomm, Vulkan 1.4.335 (Turnip Adreno (TM) 700 (0x07000001)), turnip Mesa driver-25.99.99)";
  g_mock_ver = "OpenGL ES 3.1.0 (ANGLE 2.1.20440 git hash: 353815e0d958)";
  g_mock_glsl = "OpenGL ES GLSL ES 3.10 (ANGLE 2.1.20440)";

  assert(strcmp((const char *)sd_normalize_gl_get_string(GL_VENDOR, mock_glGetString), "Qualcomm") == 0);
  assert(strcmp((const char *)sd_normalize_gl_get_string(GL_RENDERER, mock_glGetString), "Adreno (TM) 700") == 0);
  assert(strcmp((const char *)sd_normalize_gl_get_string(GL_VERSION, mock_glGetString), "OpenGL ES 3.1 V@0615.0") == 0);
  assert(strcmp((const char *)sd_normalize_gl_get_string(GL_SHADING_LANGUAGE_VERSION, mock_glGetString),
                "OpenGL ES GLSL ES 3.10") == 0);

  /* Case 2: ANGLE + Panfrost/Mali */
  reset_norm();
  g_mock_v = "Google Inc. (ARM)";
  g_mock_r = "ANGLE (ARM, Vulkan 1.3 (Mali-G610 MC6 (0x1234)), Mesa)";
  g_mock_ver = "OpenGL ES 3.2.0 (ANGLE 2.1)";
  g_mock_glsl = "OpenGL ES GLSL ES 3.20 (ANGLE 2.1)";

  assert(strcmp((const char *)sd_normalize_gl_get_string(GL_VENDOR, mock_glGetString), "ARM") == 0);
  assert(strcmp((const char *)sd_normalize_gl_get_string(GL_RENDERER, mock_glGetString), "Mali-G610 MC6") == 0);
  assert(strcmp((const char *)sd_normalize_gl_get_string(GL_VERSION, mock_glGetString), "OpenGL ES 3.2") == 0);

  /* Case 3: Already clean native vendor string passes through untouched */
  reset_norm();
  g_mock_v = "VendorCorp";
  g_mock_r = "NativeGPU X1";
  g_mock_ver = "OpenGL ES 3.2 V@0530.0";
  g_mock_glsl = "OpenGL ES GLSL ES 3.20";
  assert(strcmp((const char *)sd_normalize_gl_get_string(GL_RENDERER, mock_glGetString), "NativeGPU X1") == 0);

  /* Case 4: Caller DSO classification (system Skia/HWUI compositor vs app JNI/native) */
  assert(sd_classify_caller_dso("/system/lib64/libGLESv2.so") == 2);
  assert(sd_classify_caller_dso("/system/lib64/libEGL.so") == 2);
  assert(sd_classify_caller_dso("/system/lib64/libhwui.so") == 1);
  assert(sd_classify_caller_dso("/system/bin/surfaceflinger") == 1);
  assert(sd_classify_caller_dso("/system/lib64/libandroid_runtime.so") == 0);
  assert(sd_classify_caller_dso("/data/app/example/lib/arm64/libapp.so") == 0);

  /* Case 5: Single-sampled EGL config remap for ANGLE Vulkan swapchain compatibility */
  /* 5a: EGL_NO_CONFIG_KHR (NULL) & already non-MSAA configs pass through untouched */
  assert(sd_resolve_single_sample_config(NULL, NULL, mock_eglGetConfigs, mock_eglGetConfigAttrib) == NULL);
  assert(sd_resolve_single_sample_config(NULL, &g_mock_cfgs[2], mock_eglGetConfigs, mock_eglGetConfigAttrib) ==
         &g_mock_cfgs[2]);
  /* 5b: RGBX 8880 D24 S8 MS=2 (id=20) & MS=4 (id=21) -> exact 32-bit MS=0 sibling (id=19),
   *     skipping pbuffer-only id=18 and never degrading to 16-bit RGB565 id=34 */
  const MockCfg *r20 = (const MockCfg *)sd_resolve_single_sample_config(
      NULL, &g_mock_cfgs[5], mock_eglGetConfigs, mock_eglGetConfigAttrib);
  assert(r20 && r20->id == 19 && r20->ms == 0 && r20->r == 8 && r20->a == 0);
  const MockCfg *r21 = (const MockCfg *)sd_resolve_single_sample_config(
      NULL, &g_mock_cfgs[6], mock_eglGetConfigs, mock_eglGetConfigAttrib);
  assert(r21 && r21->id == 19 && r21->ms == 0);
  /* 5c: RGBA 8888 D24 S8 MS=2 (id=5) -> exact RGBA 8888 D24 S8 MS=0 sibling (id=4) */
  const MockCfg *r5 = (const MockCfg *)sd_resolve_single_sample_config(
      NULL, &g_mock_cfgs[1], mock_eglGetConfigs, mock_eglGetConfigAttrib);
  assert(r5 && r5->id == 4 && r5->ms == 0 && r5->a == 8);
  /* 5d: Exotic config with no MS=0 sibling gracefully returns original config */
  const MockCfg *r99 = (const MockCfg *)sd_resolve_single_sample_config(
      NULL, &g_mock_cfgs[8], mock_eglGetConfigs, mock_eglGetConfigAttrib);
  assert(r99 && r99->id == 99);

  /* Case 6: ANGLE eglDestroySurface vs ConsumerBase::onBuffersReleased AB-BA deadlock breaker */
  {
    g_anw_set_perform_interceptor = mock_anw_set_interceptor;
    g_anw_acquire = mock_anw_acquire;
    g_anw_release = mock_anw_release;

    MockAnw bad_win = {0x12345678U, 1, 0, 0, 0, 0, 0, 1, NULL};
    sd_maybe_attach_anw_interceptor(&bad_win);
    assert(bad_win.interceptor == NULL);

    MockAnw win = {SD_ANW_MAGIC, 1, 0, 0, 0, 0, 0, 1, NULL};
    sd_maybe_attach_anw_interceptor(&win);
    assert(win.interceptor == &sd_anw_perform_interceptor);

    /* Non-disconnect ops execute immediately even inside eglDestroySurface */
    uintptr_t tid = sd_current_tid();
    sd_anw_defer_begin(tid);
    sd_anw_defer_begin(tid); /* nested depth=2 */
    win.angle_global_mutex_held = 1;
    assert(mock_anw_dispatch_perform(&win, 13 /* NATIVE_WINDOW_API_CONNECT */, 1) == 0);
    assert(win.other_perform_calls == 1);

    /* NATIVE_WINDOW_API_DISCONNECT (14) during ANGLE lock MUST defer + hold extra ref */
    assert(mock_anw_dispatch_perform(&win, SD_NATIVE_WINDOW_API_DISCONNECT, 1) == 0);
    assert(win.disconnect_calls == 0);
    assert(win.refcount == 2);
    /* Simulate DestroySurfaceKHR's internal ANativeWindow_release() while ANGLE lock held */
    mock_anw_release(&win);
    assert(win.refcount == 1);

    /* Inner depth 2->1 must NOT flush while outer ANGLE call still holds mutex */
    sd_anw_defer_end_and_flush(tid);
    assert(win.disconnect_calls == 0 && win.refcount == 1);

    /* Outer ANGLE call unlocks GlobalMutex & GlobalSurfaceMutex, then depth 1->0 flushes */
    win.angle_global_mutex_held = 0;
    sd_anw_defer_end_and_flush(tid);
    assert(win.disconnect_calls == 1);
    assert(win.last_disconnect_api == 1);
    assert(win.disconnect_saw_angle_lock == 0);
    assert(win.refcount == 0);
  }

  /* Case 7: In-process BufferQueue (SurfaceTexture, queues_to_composer == 0) tracking for
   * non-blocking MAILBOX swapInterval=0, leaving SurfaceFlinger windows (qtc == 1) untouched */
  {
    g_test_anw_query_fn = mock_anw_query;
    sd_clear_all_inproc_surfaces();

    MockAnw sf_win = {SD_ANW_MAGIC, 1, 0, 0, 0, 0, 0, 1, NULL};
    MockAnw st_win = {SD_ANW_MAGIC, 1, 0, 0, 0, 0, 0, 0, NULL};
    void *sf_surf = (void *)(uintptr_t)0x1001;
    void *st_surf = (void *)(uintptr_t)0x1002;
    void *st_surf2 = (void *)(uintptr_t)0x1003;

    sd_track_inproc_surface_if_needed(sf_surf, &sf_win);
    assert(sd_consume_inproc_surface(sf_surf) == 0);

    sd_track_inproc_surface_if_needed(st_surf, &st_win);
    assert(sd_consume_inproc_surface(st_surf) == 1);
    /* Consumed once on first eglMakeCurrent so subsequent explicit app calls are respected */
    assert(sd_consume_inproc_surface(st_surf) == 0);

    sd_track_inproc_surface_if_needed(st_surf2, &st_win);
    sd_clear_all_inproc_surfaces();
    assert(sd_consume_inproc_surface(st_surf2) == 0);
  }

  printf("CONTAINER_EGL_GPU_NORM=PASS|adreno=ok|mali=ok|passthrough=ok|caller_filter=ok|msaa_remap=ok|anw_defer_disconnect=ok|inproc_async_swap=ok\n");
  return 0;
}
