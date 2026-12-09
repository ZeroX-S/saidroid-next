#!/usr/bin/env python3
"""Verify NDK libmediandk bridge (AMediaExtractor + AMediaDataSource + AMediaCodec + AMediaFormat)
via libsdcompat.so -> libsdmediaplayer-host.so, including non-zero FD offset (APK asset) & seek loop."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HARNESS = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
  int32_t offset;
  int32_t size;
  int64_t pts_us;
  uint32_t flags;
} BufInfo;

typedef struct {
  uint8_t *data;
  size_t size;
  int closed;
} MemSrc;

static ssize_t mem_read_at(void *ud, off64_t off, void *buf, size_t sz) {
  MemSrc *m = (MemSrc *)ud;
  if (off < 0 || (size_t)off >= m->size) return 0;
  size_t avail = m->size - (size_t)off;
  size_t n = sz < avail ? sz : avail;
  memcpy(buf, m->data + off, n);
  return (ssize_t)n;
}
static ssize_t mem_get_size(void *ud) { return (ssize_t)((MemSrc *)ud)->size; }
static void mem_close(void *ud) { ((MemSrc *)ud)->closed = 1; }

#define LOAD(compat, name, type) type name = (type)dlsym(compat, "bionic_" #name); assert(name != NULL)

static int run_decode_pass(void *compat, void *ex, int video_track) {
  LOAD(compat, AMediaExtractor_getTrackFormat, void *(*)(void *, size_t));
  LOAD(compat, AMediaExtractor_getSampleTrackIndex, int(*)(void *));
  LOAD(compat, AMediaExtractor_getSampleTime, int64_t(*)(void *));
  LOAD(compat, AMediaExtractor_getSampleFlags, uint32_t(*)(void *));
  LOAD(compat, AMediaExtractor_readSampleData, ssize_t(*)(void *, uint8_t *, size_t));
  LOAD(compat, AMediaExtractor_advance, bool(*)(void *));
  LOAD(compat, AMediaFormat_delete, int32_t(*)(void *));
  LOAD(compat, AMediaFormat_getString, bool(*)(void *, const char *, const char **));
  LOAD(compat, AMediaFormat_getInt32, bool(*)(void *, const char *, int32_t *));
  LOAD(compat, AMediaFormat_getInt64, bool(*)(void *, const char *, int64_t *));
  LOAD(compat, AMediaFormat_getFloat, bool(*)(void *, const char *, float *));
  LOAD(compat, AMediaCodec_createDecoderByType, void *(*)(const char *));
  LOAD(compat, AMediaCodec_configure, int32_t(*)(void *, const void *, void *, void *, uint32_t));
  LOAD(compat, AMediaCodec_start, int32_t(*)(void *));
  LOAD(compat, AMediaCodec_stop, int32_t(*)(void *));
  LOAD(compat, AMediaCodec_delete, int32_t(*)(void *));
  LOAD(compat, AMediaCodec_dequeueInputBuffer, ssize_t(*)(void *, int64_t));
  LOAD(compat, AMediaCodec_getInputBuffer, uint8_t *(*)(void *, size_t, size_t *));
  LOAD(compat, AMediaCodec_queueInputBuffer, int32_t(*)(void *, size_t, off_t, size_t, uint64_t, uint32_t));
  LOAD(compat, AMediaCodec_dequeueOutputBuffer, ssize_t(*)(void *, BufInfo *, int64_t));
  LOAD(compat, AMediaCodec_getOutputFormat, void *(*)(void *));
  LOAD(compat, AMediaCodec_releaseOutputBuffer, int32_t(*)(void *, size_t, bool));

  void *fmt = AMediaExtractor_getTrackFormat(ex, (size_t)video_track);
  assert(fmt != NULL);
  const char *mime = NULL;
  int32_t w = 0, h = 0;
  int64_t dur = 0;
  float fps = 0.0f;
  assert(AMediaFormat_getString(fmt, "mime", &mime) && strcmp(mime, "video/avc") == 0);
  assert(AMediaFormat_getInt32(fmt, "width", &w) && w == 320);
  assert(AMediaFormat_getInt32(fmt, "height", &h) && h == 240);
  assert(AMediaFormat_getInt64(fmt, "durationUs", &dur) && dur > 0);
  assert(AMediaFormat_getFloat(fmt, "frame-rate", &fps) && fps > 10.0f);

  void *codec = AMediaCodec_createDecoderByType(mime);
  assert(codec != NULL);
  assert(AMediaCodec_configure(codec, fmt, NULL, NULL, 0) == 0);
  assert(AMediaCodec_start(codec) == 0);
  AMediaFormat_delete(fmt);

  int packets_fed = 0, frames_out = 0, fmt_changed = 0;
  bool input_eos = false, output_eos = false;
  for (int iter = 0; iter < 400 && !output_eos; ++iter) {
    if (!input_eos) {
      ssize_t in_idx = AMediaCodec_dequeueInputBuffer(codec, 10000);
      if (in_idx >= 0) {
        size_t cap = 0;
        uint8_t *in_buf = AMediaCodec_getInputBuffer(codec, (size_t)in_idx, &cap);
        assert(in_buf != NULL && cap > 0);
        int tidx = AMediaExtractor_getSampleTrackIndex(ex);
        if (tidx < 0) {
          assert(AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, 0, 0, 4 /* EOS */) == 0);
          input_eos = true;
        } else {
          ssize_t n = AMediaExtractor_readSampleData(ex, in_buf, cap);
          int64_t pts = AMediaExtractor_getSampleTime(ex);
          uint32_t flags = AMediaExtractor_getSampleFlags(ex);
          assert(n > 0);
          assert(AMediaCodec_queueInputBuffer(codec, (size_t)in_idx, 0, (size_t)n, (uint64_t)(pts >= 0 ? pts : 0), flags) == 0);
          packets_fed++;
          AMediaExtractor_advance(ex);
        }
      }
    }
    BufInfo bi = {0};
    ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(codec, &bi, 20000);
    if (out_idx == -2 /* OUTPUT_FORMAT_CHANGED */) {
      fmt_changed++;
      void *ofmt = AMediaCodec_getOutputFormat(codec);
      assert(ofmt != NULL);
      int32_t ow = 0, oh = 0;
      assert(AMediaFormat_getInt32(ofmt, "width", &ow) && ow == 320);
      assert(AMediaFormat_getInt32(ofmt, "height", &oh) && oh == 240);
      AMediaFormat_delete(ofmt);
    } else if (out_idx >= 0) {
      if (bi.flags & 4) output_eos = true;
      else frames_out++;
      assert(AMediaCodec_releaseOutputBuffer(codec, (size_t)out_idx, false) == 0);
    }
  }
  assert(AMediaCodec_stop(codec) == 0);
  assert(AMediaCodec_delete(codec) == 0);
  assert(packets_fed >= 10);
  assert(frames_out >= 8);
  assert(fmt_changed >= 1);
  return frames_out;
}

int main(int argc, char **argv) {
  assert(argc >= 4);
  const char *compat_path = argv[1];
  const char *mp4_path = argv[2];
  const char *padded_path = argv[3];

  void *compat = dlopen(compat_path, RTLD_NOW | RTLD_GLOBAL);
  assert(compat != NULL);

  LOAD(compat, AMediaExtractor_new, void *(*)(void));
  LOAD(compat, AMediaExtractor_delete, int32_t(*)(void *));
  LOAD(compat, AMediaExtractor_setDataSource, int32_t(*)(void *, const char *));
  LOAD(compat, AMediaExtractor_setDataSourceFd, int32_t(*)(void *, int, off64_t, off64_t));
  LOAD(compat, AMediaExtractor_setDataSourceCustom, int32_t(*)(void *, void *));
  LOAD(compat, AMediaExtractor_getTrackCount, size_t(*)(void *));
  LOAD(compat, AMediaExtractor_getTrackFormat, void *(*)(void *, size_t));
  LOAD(compat, AMediaExtractor_selectTrack, int32_t(*)(void *, size_t));
  LOAD(compat, AMediaExtractor_seekTo, int32_t(*)(void *, int64_t, int));
  LOAD(compat, AMediaFormat_getString, bool(*)(void *, const char *, const char **));
  LOAD(compat, AMediaFormat_delete, int32_t(*)(void *));
  LOAD(compat, AMediaDataSource_new, void *(*)(void));
  LOAD(compat, AMediaDataSource_delete, void(*)(void *));
  LOAD(compat, AMediaDataSource_setUserdata, void(*)(void *, void *));
  LOAD(compat, AMediaDataSource_setReadAt, void(*)(void *, void *));
  LOAD(compat, AMediaDataSource_setGetSize, void(*)(void *, void *));
  LOAD(compat, AMediaDataSource_setClose, void(*)(void *, void *));

  // 1. Test setDataSourceFd at offset 4096 (simulates uncompressed APK asset like assets/Movie/cg.mp4)
  struct stat st = {0};
  assert(stat(mp4_path, &st) == 0);
  int fd = open(padded_path, O_RDONLY);
  assert(fd >= 0);
  void *ex1 = AMediaExtractor_new();
  assert(ex1 != NULL);
  assert(AMediaExtractor_setDataSourceFd(ex1, fd, 4096, st.st_size) == 0);
  close(fd);
  size_t ntracks = AMediaExtractor_getTrackCount(ex1);
  assert(ntracks == 2); // video + audio; we only select video to verify unselected track doesn't stall!
  int vid_idx = -1;
  for (size_t i = 0; i < ntracks; ++i) {
    void *tf = AMediaExtractor_getTrackFormat(ex1, i);
    const char *m = NULL;
    if (tf && AMediaFormat_getString(tf, "mime", &m) && strcmp(m, "video/avc") == 0) vid_idx = (int)i;
    AMediaFormat_delete(tf);
  }
  assert(vid_idx >= 0);
  assert(AMediaExtractor_selectTrack(ex1, (size_t)vid_idx) == 0);
  int f1 = run_decode_pass(compat, ex1, vid_idx);
  // Seek back to 0 (simulates looping background animation!) and decode a second pass
  assert(AMediaExtractor_seekTo(ex1, 0, 2) == 0);
  int f2 = run_decode_pass(compat, ex1, vid_idx);
  assert(AMediaExtractor_delete(ex1) == 0);

  // 2. Test setDataSourceCustom (AMediaDataSource callbacks)
  FILE *fp = fopen(mp4_path, "rb");
  assert(fp != NULL);
  uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
  assert(fread(buf, 1, (size_t)st.st_size, fp) == (size_t)st.st_size);
  fclose(fp);
  MemSrc msrc = {buf, (size_t)st.st_size, 0};
  void *ds = AMediaDataSource_new();
  AMediaDataSource_setUserdata(ds, &msrc);
  AMediaDataSource_setReadAt(ds, (void *)mem_read_at);
  AMediaDataSource_setGetSize(ds, (void *)mem_get_size);
  AMediaDataSource_setClose(ds, (void *)mem_close);
  void *ex2 = AMediaExtractor_new();
  assert(AMediaExtractor_setDataSourceCustom(ex2, ds) == 0);
  assert(AMediaExtractor_getTrackCount(ex2) == 2);
  assert(AMediaExtractor_selectTrack(ex2, (size_t)vid_idx) == 0);
  int f3 = run_decode_pass(compat, ex2, vid_idx);
  assert(AMediaExtractor_delete(ex2) == 0);
  assert(msrc.closed == 1);
  AMediaDataSource_delete(ds);
  free(buf);

  printf("MEDIANDK_EXTRACTOR=PASS|tracks=%zu|fd_offset_frames=%d|seek_loop_frames=%d|custom_ds_frames=%d\n",
         ntracks, f1, f2, f3);
  return 0;
}
'''

def main():
    product = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("/tmp/sd-marble-build/product")
    compat_so = product / "libsdcompat.so"
    media_so = product / "libsdmediaplayer-host.so"
    assert compat_so.is_file(), f"Missing {compat_so}"
    assert media_so.is_file(), f"Missing {media_so}"

    with tempfile.TemporaryDirectory(prefix="sd-mediandk-test-") as td:
        td_path = Path(td)
        (td_path / "lib").mkdir()
        os.symlink(media_so, td_path / "lib/libsdmediaplayer-host.so")
        mp4 = td_path / "sample.mp4"
        padded = td_path / "padded.apk"

        # Generate a real 2-track (H.264 + AAC) MP4 using GStreamer
        enc_cmds = [
            "gst-launch-1.0 -q "
            "videotestsrc num-buffers=24 ! video/x-raw,width=320,height=240,framerate=24/1 ! x264enc tune=zerolatency ! h264parse ! mux. "
            "audiotestsrc num-buffers=40 ! audio/x-raw,rate=44100,channels=2 ! avenc_aac ! aacparse ! mux. "
            f"mp4mux name=mux ! filesink location={mp4}",
            "gst-launch-1.0 -q "
            "videotestsrc num-buffers=24 ! video/x-raw,width=320,height=240,framerate=24/1 ! openh264enc ! h264parse ! mux. "
            "audiotestsrc num-buffers=40 ! audio/x-raw,rate=44100,channels=2 ! voaacenc ! aacparse ! mux. "
            f"mp4mux name=mux ! filesink location={mp4}",
        ]
        built = False
        for cmd in enc_cmds:
            r = subprocess.run(cmd, shell=True, capture_output=True, text=True)
            if r.returncode == 0 and mp4.is_file() and mp4.stat().st_size > 1000:
                built = True
                break
        if not built:
            # Fallback to ffmpeg if installed
            r = subprocess.run(
                ["ffmpeg", "-y", "-f", "lavfi", "-i", "testsrc=duration=1:size=320x240:rate=24",
                 "-f", "lavfi", "-i", "sine=frequency=440:duration=1",
                 "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", str(mp4)],
                capture_output=True, text=True)
            if r.returncode == 0 and mp4.is_file():
                built = True
        assert built, "Failed to generate test H.264+AAC MP4 sample"

        # Build padded file (4096 bytes prefix + mp4 + 1024 bytes suffix) simulating APK asset FD offset
        raw_mp4 = mp4.read_bytes()
        padded.write_bytes(b"PK\x03\x04" + b"\x00" * 4092 + raw_mp4 + b"\xFF" * 1024)

        src = td_path / "test_mediandk.c"
        exe = td_path / "test_mediandk"
        src.write_text(HARNESS)
        subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", str(src), "-ldl", "-pthread", "-o", str(exe)], check=True)
        env = dict(os.environ, ANDROID_ROOT=str(td_path))
        res = subprocess.run([str(exe), str(compat_so), str(mp4), str(padded)],
                             env=env, text=True, capture_output=True, timeout=30)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + "\n" + res.stderr + "\n")
            raise SystemExit(res.returncode)
        print(res.stdout.strip())
        assert "MEDIANDK_EXTRACTOR=PASS|" in res.stdout

if __name__ == "__main__":
    main()
