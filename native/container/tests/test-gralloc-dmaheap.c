/* Unit test for gralloc-dmaheap.c YCbCr offset-query (Mesa u_gralloc_fallback) vs
 * CPU-mapped lock_ycbcr contract across NV12, NV21, and YV12 (including 1920x1080). */
#define _GNU_SOURCE
#define SD_GRALLOC_TEST_HOST 1
#include "../gralloc-dmaheap.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  hw_device_t *raw_dev = NULL;
  assert(HMI.common.methods->open(&HMI.common, GRALLOC_HARDWARE_GPU0, &raw_dev) == 0);
  alloc_device_t *dev = (alloc_device_t *)raw_dev;

  /* 1. YCbCr_420_888 (NV12) 1920x1080: usage=0 MUST return relative offsets from 0 */
  buffer_handle_t h_nv12 = NULL;
  int stride = 0;
  assert(dev->alloc(dev, 1920, 1080, HAL_PIXEL_FORMAT_YCbCr_420_888, 0, &h_nv12, &stride) == 0);
  assert(stride == 1920);
  struct android_ycbcr q;
  assert(HMI.lock_ycbcr(&HMI, h_nv12, 0, 0, 0, 0, 0, &q) == 0);
  assert((uintptr_t)q.y == 0U);
  assert((uintptr_t)q.cb == 1920U * 1088U);
  assert((uintptr_t)q.cr == 1920U * 1088U + 1U);
  assert(q.ystride == 1920U && q.cstride == 1920U && q.chroma_step == 2U);
  assert(!is_handle_mapped(h_nv12));
  assert(HMI.unlock(&HMI, h_nv12) == 0);

  /* CPU SW_WRITE lock MUST return mapped pointers with identical relative offsets */
  struct android_ycbcr cpu;
  assert(HMI.lock_ycbcr(&HMI, h_nv12, GRALLOC_USAGE_SW_WRITE_MASK, 0, 0, 1920, 1080, &cpu) == 0);
  assert(cpu.y != NULL);
  assert((uint8_t *)cpu.cb - (uint8_t *)cpu.y == (ptrdiff_t)(uintptr_t)q.cb);
  assert((uint8_t *)cpu.cr - (uint8_t *)cpu.y == (ptrdiff_t)(uintptr_t)q.cr);
  ((uint8_t *)cpu.y)[0] = 0x51;
  ((uint8_t *)cpu.cb)[0] = 0x5A;
  ((uint8_t *)cpu.cr)[0] = 0xF0;
  assert(HMI.unlock(&HMI, h_nv12) == 0);
  assert(dev->free(dev, h_nv12) == 0);

  /* 2. YV12 across landscape, portrait, and non-128-aligned widths:
   *    - exact height (not 16-aligned) so gr_lock() matches lock_ycbcr()
   *    - ystride multiple of 128 so cstride = ystride/2 is always 64-byte aligned
   *      for linear GPU importers AND matches Android ALIGN(stride/2, 16). */
  const int yv12_cases[][2] = {
      {1920, 1080},
      {1282, 720},
      {1080, 1920},
      {540, 960},
      {544, 960},
      {1080, 1728},
      {720, 1280},
      {854, 480},
      {128, 128},
  };
  for (size_t i = 0; i < sizeof(yv12_cases) / sizeof(yv12_cases[0]); ++i) {
    int cw = yv12_cases[i][0];
    int ch = yv12_cases[i][1];
    buffer_handle_t h_yv12 = NULL;
    assert(dev->alloc(dev, cw, ch, HAL_PIXEL_FORMAT_YV12, 0, &h_yv12, &stride) == 0);
    assert(stride >= cw && (stride % 128) == 0);
    assert(HMI.lock_ycbcr(&HMI, h_yv12, 0, 0, 0, 0, 0, &q) == 0);
    assert((uintptr_t)q.y == 0U);
    assert(q.ystride == (size_t)stride);
    assert(q.cstride == (size_t)stride / 2U);
    assert((q.cstride % 64U) == 0U);
    assert(q.cstride == align_up(q.ystride / 2U, 16U));
    assert((uintptr_t)q.cr == (size_t)stride * (size_t)ch);
    assert(((uintptr_t)q.cr % 64U) == 0U);
    assert((uintptr_t)q.cb == (uintptr_t)q.cr + q.cstride * ((size_t)ch / 2U));
    assert(((uintptr_t)q.cb % 64U) == 0U);
    assert(q.chroma_step == 1U);
    void *raw_va = NULL;
    assert(HMI.lock(&HMI, h_yv12, GRALLOC_USAGE_SW_WRITE_MASK, 0, 0, cw, ch, &raw_va) == 0);
    assert(HMI.lock_ycbcr(&HMI, h_yv12, GRALLOC_USAGE_SW_READ_MASK, 0, 0, cw, ch, &cpu) == 0);
    assert(cpu.y == raw_va);
    assert((uint8_t *)cpu.cr == (uint8_t *)raw_va + (uintptr_t)q.cr);
    assert((uint8_t *)cpu.cb == (uint8_t *)raw_va + (uintptr_t)q.cb);
    assert(HMI.unlock(&HMI, h_yv12) == 0);
    assert(dev->free(dev, h_yv12) == 0);
  }

  /* 3. NV21 (YCrCb_420_SP) 128x128: V before U, chroma_step=2 */
  buffer_handle_t h_nv21 = NULL;
  assert(dev->alloc(dev, 128, 128, HAL_PIXEL_FORMAT_YCrCb_420_SP, 0, &h_nv21, &stride) == 0);
  assert(HMI.lock_ycbcr(&HMI, h_nv21, 0, 0, 0, 0, 0, &q) == 0);
  assert((uintptr_t)q.y == 0U);
  assert((uintptr_t)q.cr == 128U * 128U);
  assert((uintptr_t)q.cb == 128U * 128U + 1U);
  assert(q.chroma_step == 2U);
  assert(dev->free(dev, h_nv21) == 0);

  /* 4. 2-FD / 23-int zero-copy android_wlegl + Mesa Turnip u_gralloc_fallback ABI contract,
   *    including FramebufferSurface usage (0x1b00) linear usage normalization (0-byte offset). */
  const int fb_usages[] = {0x300, 0x1b00, 0x48001b00};
  for (size_t i = 0; i < sizeof(fb_usages) / sizeof(fb_usages[0]); ++i) {
    buffer_handle_t h_rgba = NULL;
    assert(dev->alloc(dev, 1080, 2400, HAL_PIXEL_FORMAT_RGBA_8888, fb_usages[i], &h_rgba, &stride) == 0);
    assert(stride == 1088);
    assert(sizeof(sd_handle_t) == 112U);
    assert(h_rgba->version == 12 && h_rgba->numFds == 2 && h_rgba->numInts == 23);
    assert(h_rgba->data[0] >= 0 && h_rgba->data[1] >= 0);
    assert((uint32_t)h_rgba->data[h_rgba->numFds] == SD_GMSM_MAGIC);
    assert(h_rgba->data[h_rgba->numFds + 1] == SD_LINEAR_HANDLE_FLAGS);
    assert((h_rgba->data[h_rgba->numFds + 1] & 0x48000000) == 0);
    assert(h_rgba->data[4] == 1088 && h_rgba->data[5] == 2400);
    assert(h_rgba->data[6] == 1080 && h_rgba->data[7] == 2400);
    assert((uint32_t)h_rgba->data[13] == 0x333U);
    assert(h_rgba->data[16] == 0);
    uint32_t tfds = 0, tints = 0;
    assert(HMI.getTransportSize(&HMI, h_rgba, &tfds, &tints) == 0);
    assert(tfds == 2U && tints == 23U);
    assert(HMI.validateBufferSize(&HMI, h_rgba, 1080, 2400, HAL_PIXEL_FORMAT_RGBA_8888, fb_usages[i], 1088) == 0);
    assert(dev->free(dev, h_rgba) == 0);
  }

  assert(raw_dev->close(raw_dev) == 0);
  printf("CONTAINER_GRALLOC_YCBCR=PASS|nv12_offsets=ok|yv12_1080p_exact=ok|nv21=ok|cpu_map=ok|wlegl_2fd=ok\n");
  return 0;
}
