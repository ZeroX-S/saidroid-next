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
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>

extern "C" {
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

int main() {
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
    for (int iter = 0; iter < 20 && !(got_frame && eos_seen); ++iter) {
      SdCodecBufferInfo bi{};
      ssize_t out_idx = sd_AMediaCodec_dequeueOutputBuffer(codec, &bi, 250000);
      if (out_idx == -2) {
        got_fmt_change = true;
        int stride = 0, cf = 0;
        sd_codec_session_output_format(static_cast<SdCodecSession *>(codec),
                                       &decoded_w, &decoded_h, &stride, &cf, nullptr, nullptr);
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
    assert(decoded_pts == 33333);
    assert(eos_seen);
    decoded_mime = try_mime;
    assert(sd_AMediaCodec_stop(codec) == 0);
    assert(sd_AMediaCodec_delete(codec) == 0);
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
        print(lines[-1])


if __name__ == '__main__':
    main()
