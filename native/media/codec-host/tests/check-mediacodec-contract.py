#!/usr/bin/env python3
"""Verify M3 generic MediaCodec / NDK AMediaCodec GStreamer backend probe & decode contract."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

HARNESS = r'''
#include "codec-backend.h"
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern "C" {
bool sd_codec_reap_killed_bounded(pid_t child, int *status, int grace_ms);
void *sd_AMediaFormat_new(void);
void sd_AMediaFormat_delete(void *);
void sd_AMediaFormat_setString(void *, const char *, const char *);
void sd_AMediaFormat_setInt32(void *, const char *, int32_t);
void *sd_AMediaCodec_createDecoderByType(const char *);
int sd_AMediaCodec_delete(void *);
int sd_AMediaCodec_configure(void *, const void *, void *, void *, uint32_t);
int sd_AMediaCodec_start(void *);
int sd_AMediaCodec_stop(void *);
ssize_t sd_AMediaCodec_dequeueInputBuffer(void *, int64_t);
uint8_t *sd_AMediaCodec_getInputBuffer(void *, size_t, size_t *);
int sd_AMediaCodec_queueInputBuffer(void *, size_t, size_t, size_t, uint64_t, uint32_t);
ssize_t sd_AMediaCodec_dequeueOutputBuffer(void *, SdCodecBufferInfo *, int64_t);
uint8_t *sd_AMediaCodec_getOutputBuffer(void *, size_t, size_t *);
int sd_AMediaCodec_releaseOutputBuffer(void *, size_t, bool);
}

static bool has_factory(const char *name) {
  GstElementFactory *f = gst_element_factory_find(name);
  if (!f) return false;
  gst_object_unref(f);
  return true;
}

static std::vector<uint8_t> generate_encoded_packet(const char *pipeline_desc) {
  std::vector<uint8_t> out;
  GError *err = nullptr;
  GstElement *pipe = gst_parse_launch(pipeline_desc, &err);
  if (!pipe) {
    if (err) g_clear_error(&err);
    return out;
  }
  if (err) g_clear_error(&err);
  GstElement *sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
  if (!sink) {
    gst_object_unref(pipe);
    return out;
  }
  gst_element_set_state(pipe, GST_STATE_PLAYING);
  GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 3 * GST_SECOND);
  if (sample) {
    GstBuffer *buf = gst_sample_get_buffer(sample);
    GstMapInfo map;
    if (buf && gst_buffer_map(buf, &map, GST_MAP_READ)) {
      out.assign(map.data, map.data + map.size);
      gst_buffer_unmap(buf, &map);
    }
    gst_sample_unref(sample);
  }
  gst_element_set_state(pipe, GST_STATE_NULL);
  gst_object_unref(sink);
  gst_object_unref(pipe);
  return out;
}

int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "--codec-probe")) {
    if (getenv("SD_TEST_HANG_PROBE")) {
      sleep(30);
      _exit(0);
    }
    sd_codec_probe_child(argv[2], argv[3]);
  }
  if (argc == 2 && !strcmp(argv[1], "--test-bounded-reap")) {
    // Simulate a child wedged in uninterruptible D-state that does not exit
    // within the post-SIGKILL grace window: bounded reap MUST return false
    // promptly instead of hanging in blocking waitpid(0).
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      sleep(30);
      _exit(0);
    }
    int status = 0;
    auto t0 = std::chrono::steady_clock::now();
    bool reaped = sd_codec_reap_killed_bounded(pid, &status, 40);
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    assert(!reaped);
    assert(elapsed >= 30 && elapsed < 1000);
    kill(pid, SIGKILL);
    assert(sd_codec_reap_killed_bounded(pid, &status, 500));
    std::cout << "BOUNDED_REAP=PASS|elapsed_ms=" << elapsed << "\n";
    return 0;
  }
  std::string inv_json = sd_codec_inventory_json();
  std::cout << inv_json << "\n";
  assert(inv_json.find("\"schema\":\"saildroid-codec-inventory-v1\"") != std::string::npos);

  SdCodecInventory inv = sd_probe_codec_inventory();
  // Verify clean error handling for unsupported MIME.
  assert(sd_codec_session_create("video/x-nonexistent-codec", true, false) == nullptr);

  // If a real encoder+decoder pair exists in this environment, verify end-to-end decode.
  std::string decoded_mime = "none";
  int decoded_w = 0, decoded_h = 0;
  int64_t decoded_pts = -1;
  bool eos_seen = false;

  const char *try_mime = nullptr;
  const char *enc_pipe = nullptr;
  if (has_factory("vp8enc") && (has_factory("vp8dec") || has_factory("avdec_vp8"))) {
    try_mime = "video/x-vnd.on2.vp8";
    enc_pipe = "videotestsrc num-buffers=2 ! video/x-raw,width=160,height=120,framerate=30/1 ! vp8enc ! appsink name=sink";
  } else if (has_factory("x264enc") && has_factory("avdec_h264")) {
    try_mime = "video/avc";
    enc_pipe = "videotestsrc num-buffers=2 ! video/x-raw,width=160,height=120,framerate=30/1 ! x264enc byte-stream=true ! appsink name=sink";
  }

  if (try_mime && enc_pipe) {
    auto pkt = generate_encoded_packet(enc_pipe);
    assert(!pkt.empty());
    void *fmt = sd_AMediaFormat_new();
    sd_AMediaFormat_setString(fmt, "mime", try_mime);
    sd_AMediaFormat_setInt32(fmt, "width", 160);
    sd_AMediaFormat_setInt32(fmt, "height", 120);
    void *codec = sd_AMediaCodec_createDecoderByType(try_mime);
    assert(codec != nullptr);
    assert(sd_AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0) == 0);
    assert(sd_AMediaCodec_start(codec) == 0);

    ssize_t in_idx = sd_AMediaCodec_dequeueInputBuffer(codec, 500000);
    assert(in_idx >= 0);
    size_t cap = 0;
    uint8_t *in_ptr = sd_AMediaCodec_getInputBuffer(codec, static_cast<size_t>(in_idx), &cap);
    assert(in_ptr != nullptr && cap >= pkt.size());
    memcpy(in_ptr, pkt.data(), pkt.size());
    assert(sd_AMediaCodec_queueInputBuffer(codec, static_cast<size_t>(in_idx), 0, pkt.size(), 33333, 0) == 0);

    // Queue EOS packet
    ssize_t eos_idx = sd_AMediaCodec_dequeueInputBuffer(codec, 500000);
    assert(eos_idx >= 0);
    assert(sd_AMediaCodec_queueInputBuffer(codec, static_cast<size_t>(eos_idx), 0, 0, 66666, 4 /* EOS */) == 0);

    bool got_fmt_change = false;
    bool got_frame = false;
    int decoded_stride = 0, decoded_cf = 0;
    for (int iter = 0; iter < 20 && !(got_frame && eos_seen); ++iter) {
      SdCodecBufferInfo bi{};
      ssize_t out_idx = sd_AMediaCodec_dequeueOutputBuffer(codec, &bi, 250000);
      if (out_idx == -2) {
        got_fmt_change = true;
        sd_codec_session_output_format(static_cast<SdCodecSession *>(codec),
                                       &decoded_w, &decoded_h, &decoded_stride, &decoded_cf,
                                       nullptr, nullptr);
      } else if (out_idx >= 0) {
        if (bi.flags & 4) {
          eos_seen = true;
        } else if (bi.size > 0) {
          size_t out_cap = 0;
          uint8_t *out_ptr = sd_AMediaCodec_getOutputBuffer(codec, static_cast<size_t>(out_idx), &out_cap);
          assert(out_ptr != nullptr && out_cap == static_cast<size_t>(bi.size));
          got_frame = true;
          decoded_pts = bi.pts_us;
        }
        assert(sd_AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(out_idx), false) == 0);
      }
    }
    assert(got_fmt_change);
    assert(got_frame);
    assert(decoded_w == 160 && decoded_h == 120);
    assert(decoded_stride == 160 && decoded_cf == 21);
    assert(decoded_pts == 33333);
    assert(eos_seen);
    decoded_mime = try_mime;
    assert(sd_AMediaCodec_stop(codec) == 0);
    assert(sd_AMediaCodec_delete(codec) == 0);

    // Surface-mode output format must keep luma stride (width, not width * 4),
    // native YUV420SemiPlanar (21, not COLOR_FormatSurface 0x7F000789), and
    // YUV420 logical BufferInfo.size (width * height * 3 / 2).
    int dummy_win = 0;
    void *sc = sd_AMediaCodec_createDecoderByType(try_mime);
    assert(sc != nullptr);
    assert(sd_AMediaCodec_configure(sc, fmt, &dummy_win, nullptr, 0) == 0);
    int sc_w = 0, sc_h = 0, sc_stride = 0, sc_cf = 0;
    sd_codec_session_output_format(static_cast<SdCodecSession *>(sc),
                                   &sc_w, &sc_h, &sc_stride, &sc_cf, nullptr, nullptr);
    assert(sc_cf == 21 && sc_stride == 160);
    assert(sd_AMediaCodec_start(sc) == 0);
    ssize_t sc_in = sd_AMediaCodec_dequeueInputBuffer(sc, 500000);
    assert(sc_in >= 0);
    size_t sc_cap = 0;
    uint8_t *sc_ptr = sd_AMediaCodec_getInputBuffer(sc, static_cast<size_t>(sc_in), &sc_cap);
    assert(sc_ptr != nullptr && sc_cap >= pkt.size());
    memcpy(sc_ptr, pkt.data(), pkt.size());
    assert(sd_AMediaCodec_queueInputBuffer(sc, static_cast<size_t>(sc_in), 0, pkt.size(), 33333, 0) == 0);
    ssize_t sc_eos_in = sd_AMediaCodec_dequeueInputBuffer(sc, 500000);
    assert(sc_eos_in >= 0);
    assert(sd_AMediaCodec_queueInputBuffer(sc, static_cast<size_t>(sc_eos_in), 0, 0, 66666, 4) == 0);
    bool sc_fmt = false, sc_frame = false, sc_eos = false;
    for (int iter = 0; iter < 20 && !(sc_frame && sc_eos); ++iter) {
      SdCodecBufferInfo bi{};
      ssize_t out_idx = sd_AMediaCodec_dequeueOutputBuffer(sc, &bi, 250000);
      if (out_idx == -2) {
        sc_fmt = true;
        sd_codec_session_output_format(static_cast<SdCodecSession *>(sc),
                                       &sc_w, &sc_h, &sc_stride, &sc_cf, nullptr, nullptr);
      } else if (out_idx >= 0) {
        if (bi.flags & 4) {
          sc_eos = true;
        } else if (bi.size > 0) {
          assert(bi.size == 160 * 120 * 3 / 2);
          size_t out_cap = 99;
          assert(sd_AMediaCodec_getOutputBuffer(sc, static_cast<size_t>(out_idx), &out_cap) == nullptr);
          assert(out_cap == 0);
          sc_frame = true;
        }
        assert(sd_AMediaCodec_releaseOutputBuffer(sc, static_cast<size_t>(out_idx), false) == 0);
      }
    }
    assert(sc_fmt && sc_frame && sc_eos);
    assert(sc_w == 160 && sc_h == 120 && sc_stride == 160 && sc_cf == 21);
    assert(sd_AMediaCodec_stop(sc) == 0);
    assert(sd_AMediaCodec_delete(sc) == 0);
    sd_AMediaFormat_delete(fmt);
  }

  fprintf(stdout,
          "MEDIACODEC_CONTRACT=PASS|backend=%s|codecs=%zu|decoded=%s|size=%dx%d|pts=%lld|eos=%s\n",
          inv.active_tier.c_str(), inv.codecs.size(), decoded_mime.c_str(),
          decoded_w, decoded_h, (long long)decoded_pts, eos_seen ? "true" : "skipped");
  return 0;
}
'''


def main():
    repo = Path(__file__).resolve().parents[4]
    jni_inc = os.environ.get('JAVA_HOME', '/usr/lib/jvm/default-java') + '/include'
    if not Path(jni_inc, 'jni.h').is_file():
        for cand in sorted(Path('/usr/lib/jvm').glob('*/include')):
            if (cand / 'jni.h').is_file():
                jni_inc = str(cand)
                break
    pkg_cflags = subprocess.check_output(
        ['pkg-config', '--cflags', 'gstreamer-1.0', 'gstreamer-app-1.0', 'gstreamer-video-1.0'],
        text=True,
    ).split()
    pkg_libs = subprocess.check_output(
        ['pkg-config', '--libs', 'gstreamer-1.0', 'gstreamer-app-1.0', 'gstreamer-video-1.0'],
        text=True,
    ).split()
    with tempfile.TemporaryDirectory(prefix='sd-mediacodec-') as tmp:
        tmp_path = Path(tmp)
        harness = tmp_path / 'harness.cpp'
        harness.write_text(HARNESS, encoding='utf-8')
        exe = tmp_path / 'mediacodec_probe'
        subprocess.run([
            'g++', '-std=c++17', '-O2', '-Wall', '-Wextra',
            '-I', str(repo / 'native/media/codec-host'),
            '-I', jni_inc, '-I', jni_inc + '/linux',
            *pkg_cflags,
            str(repo / 'native/media/codec-host/codec-host.cpp'),
            str(harness),
            '-o', str(exe),
            *pkg_libs, '-lpthread',
        ], check=True)
        out = subprocess.check_output([str(exe)], text=True)
        lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
        inv = json.loads(lines[0])
        assert inv['schema'] == 'saildroid-codec-inventory-v1', inv
        assert any(ln.startswith('MEDIACODEC_CONTRACT=PASS|') for ln in lines), out

        # Verify bounded post-SIGKILL reap never hangs on an unkillable child.
        reap_out = subprocess.check_output([str(exe), '--test-bounded-reap'], text=True, timeout=5)
        assert 'BOUNDED_REAP=PASS|' in reap_out, reap_out

        # Verify a hung --codec-probe child times out cleanly instead of hanging startup.
        hang_env = dict(os.environ, SD_TEST_HANG_PROBE='1', SAILDROID_CODEC_PROBE_TIMEOUT_MS='150')
        hang_res = subprocess.run([str(exe)], env=hang_env, capture_output=True, text=True, timeout=5)
        assert hang_res.returncode == 0, hang_res.stderr
        hang_lines = [ln.strip() for ln in hang_res.stdout.splitlines() if ln.strip()]
        assert json.loads(hang_lines[0])['schema'] == 'saildroid-codec-inventory-v1', hang_res.stdout
        if os.environ.get('GST_PLUGIN_PATH_1_0'):
            assert 'SDCODEC=plugin_probe_failed|' in hang_res.stderr and 'reason=timeout' in hang_res.stderr, (
                hang_res.stderr
            )
        print(lines[-1])


if __name__ == '__main__':
    main()
