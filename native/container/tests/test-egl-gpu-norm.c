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

  printf("CONTAINER_EGL_GPU_NORM=PASS|adreno=ok|mali=ok|passthrough=ok|caller_filter=ok\n");
  return 0;
}
