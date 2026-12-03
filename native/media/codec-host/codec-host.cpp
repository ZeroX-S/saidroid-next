#include "codec-backend.h"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

struct WindowBuffer {
  int32_t width, height, stride, format;
  void *bits;
  uint32_t reserved[6];
};

static JavaVM *g_vm = nullptr;
static void *(*g_from_surface)(JNIEnv *, jobject) = nullptr;
static void (*g_window_release)(void *) = nullptr;
static int (*g_window_geometry)(void *, int32_t, int32_t, int32_t) = nullptr;
static int (*g_window_lock)(void *, void *, void *) = nullptr;
static int (*g_window_post)(void *) = nullptr;

static jclass g_mc_class = nullptr;
static jfieldID g_mc_context_field = nullptr;
static jmethodID g_mc_post_event = nullptr;
static jclass g_bufinfo_class = nullptr;
static jfieldID g_bi_offset = nullptr;
static jfieldID g_bi_size = nullptr;
static jfieldID g_bi_pts = nullptr;
static jfieldID g_bi_flags = nullptr;

static constexpr int kNumSlots = 4;
static constexpr size_t kVideoInputCap = 1024 * 1024;
static constexpr size_t kAudioInputCap = 256 * 1024;
static constexpr uint32_t kFlagCodecConfig = 2;
static constexpr uint32_t kFlagEndOfStream = 4;

static constexpr int kInfoTryAgainLater = -1;
static constexpr int kInfoOutputFormatChanged = -2;

static bool gst_ready() {
  static std::once_flag once;
  static bool ok = false;
  std::call_once(once, []() {
    GError *err = nullptr;
    ok = gst_init_check(nullptr, nullptr, &err) != FALSE;
    if (err) g_clear_error(&err);
  });
  return ok;
}

static bool has_gst_factory(const char *name) {
  if (!name || !*name || !gst_ready()) return false;
  GstElementFactory *f = gst_element_factory_find(name);
  if (!f) return false;
  gst_object_unref(f);
  return true;
}

static std::string json_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(c));
    } else if (c >= 0x20) {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

static const SdCodecInventory &cached_inventory() {
  static std::once_flag once;
  static SdCodecInventory inv;
  std::call_once(once, []() {
    inv = sd_probe_codec_inventory();
    fprintf(stderr,
            "SDCODEC=inventory|backend=%s|hw_dec=%d|hw_enc=%d|sw_dec=%d|audio=%d|total=%zu\n",
            inv.active_tier.c_str(), inv.hw_video_decoders, inv.hw_video_encoders,
            inv.sw_video_decoders, inv.audio_decoders, inv.codecs.size());
  });
  return inv;
}

static std::string bytes_to_hex(const std::vector<uint8_t> &bytes) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (uint8_t b : bytes) {
    out.push_back(kHex[(b >> 4) & 0xf]);
    out.push_back(kHex[b & 0xf]);
  }
  return out;
}

static std::string input_caps_for_mime(const std::string &mime, int width, int height,
                                       int sample_rate, int channels,
                                       const std::vector<uint8_t> &csd,
                                       bool *csd_embedded) {
  if (csd_embedded) *csd_embedded = false;
  if (mime == "video/avc") {
    return "video/x-h264,stream-format=byte-stream,alignment=au";
  }
  if (mime == "video/hevc") {
    return "video/x-h265,stream-format=byte-stream,alignment=au";
  }
  if (mime == "video/x-vnd.on2.vp8") {
    std::ostringstream oss;
    oss << "video/x-vp8";
    if (width > 0 && height > 0) oss << ",width=" << width << ",height=" << height;
    return oss.str();
  }
  if (mime == "video/x-vnd.on2.vp9") {
    std::ostringstream oss;
    oss << "video/x-vp9";
    if (width > 0 && height > 0) oss << ",width=" << width << ",height=" << height;
    return oss.str();
  }
  if (mime == "video/mp4v-es") {
    return "video/mpeg,mpegversion=4,systemstream=false";
  }
  if (mime == "audio/mp4a-latm") {
    std::ostringstream oss;
    oss << "audio/mpeg,mpegversion=4,stream-format=raw";
    if (sample_rate > 0) oss << ",rate=" << sample_rate;
    if (channels > 0) oss << ",channels=" << channels;
    if (!csd.empty()) {
      oss << ",codec_data=(buffer)" << bytes_to_hex(csd);
      if (csd_embedded) *csd_embedded = true;
    }
    return oss.str();
  }
  if (mime == "audio/mpeg") {
    return "audio/mpeg,mpegversion=1,layer=3";
  }
  if (mime == "audio/opus") {
    std::ostringstream oss;
    oss << "audio/x-opus";
    if (!csd.empty()) {
      oss << ",codec_data=(buffer)" << bytes_to_hex(csd);
      if (csd_embedded) *csd_embedded = true;
    }
    return oss.str();
  }
  return "";
}

static std::string software_fallback_factory(const std::string &mime) {
  if (mime == "video/avc") {
    if (has_gst_factory("avdec_h264")) return "avdec_h264";
    if (has_gst_factory("openh264dec")) return "openh264dec";
  } else if (mime == "video/hevc") {
    if (has_gst_factory("avdec_h265")) return "avdec_h265";
  } else if (mime == "video/x-vnd.on2.vp8") {
    if (has_gst_factory("vp8dec")) return "vp8dec";
    if (has_gst_factory("avdec_vp8")) return "avdec_vp8";
  } else if (mime == "video/x-vnd.on2.vp9") {
    if (has_gst_factory("vp9dec")) return "vp9dec";
    if (has_gst_factory("avdec_vp9")) return "avdec_vp9";
  } else if (mime == "video/mp4v-es") {
    if (has_gst_factory("avdec_mpeg4")) return "avdec_mpeg4";
  } else if (mime == "audio/mp4a-latm") {
    if (has_gst_factory("avdec_aac")) return "avdec_aac";
  } else if (mime == "audio/mpeg") {
    if (has_gst_factory("avdec_mp3")) return "avdec_mp3";
  } else if (mime == "audio/opus") {
    if (has_gst_factory("opusdec")) return "opusdec";
    if (has_gst_factory("avdec_opus")) return "avdec_opus";
  }
  return "";
}

struct OutputFrame {
  std::vector<uint8_t> data;
  GstSample *sample = nullptr; // Zero-copy Surface render sample (Perf #2)
  size_t logical_size = 0;
  int width = 0;
  int height = 0;
  int stride = 0;
  int64_t pts_us = 0;
  bool eos = false;

  OutputFrame() = default;
  OutputFrame(const OutputFrame &) = delete;
  OutputFrame &operator=(const OutputFrame &) = delete;
  OutputFrame(OutputFrame &&o) noexcept
      : data(std::move(o.data)),
        sample(o.sample),
        logical_size(o.logical_size),
        width(o.width),
        height(o.height),
        stride(o.stride),
        pts_us(o.pts_us),
        eos(o.eos) {
    o.sample = nullptr;
  }
  OutputFrame &operator=(OutputFrame &&o) noexcept {
    if (this != &o) {
      if (sample) gst_sample_unref(sample);
      data = std::move(o.data);
      sample = o.sample;
      logical_size = o.logical_size;
      width = o.width;
      height = o.height;
      stride = o.stride;
      pts_us = o.pts_us;
      eos = o.eos;
      o.sample = nullptr;
    }
    return *this;
  }
  ~OutputFrame() {
    if (sample) {
      gst_sample_unref(sample);
      sample = nullptr;
    }
  }
};

} // namespace

struct SdCodecSession {
  SdCodecDescriptor desc;
  std::string mime;
  int width = 0;
  int height = 0;
  int out_width = 0;
  int out_height = 0;
  int out_stride = 0;
  int out_color_format = 21; // COLOR_FormatYUV420SemiPlanar (or RGBA when surface)
  int sample_rate = 44100;
  int channels = 2;
  std::vector<uint8_t> csd;
  bool csd_sent = false;
  bool csd_in_caps = false;
  void *window = nullptr;
  int last_geom_w = 0;
  int last_geom_h = 0;
  std::string active_factory;

  std::mutex lock;
  std::mutex surface_lock;
  std::condition_variable input_cv;
  std::condition_variable output_cv;
  std::condition_variable space_cv;
  bool started = false;
  bool stopping = false;
  bool format_changed_pending = false;
  bool eos_pushed = false;
  bool eos_received = false;

  std::vector<std::vector<uint8_t>> input_slots;
  std::vector<bool> input_owned_by_client;
  std::vector<std::vector<uint8_t>> output_slots;
  std::vector<size_t> output_slot_sizes;
  std::vector<bool> output_owned_by_client;
  std::vector<OutputFrame> output_slot_frames;
  std::deque<OutputFrame> ready_frames;

  GstElement *pipeline = nullptr;
  GstElement *appsrc = nullptr;
  GstElement *appsink = nullptr;

  jobject java_self_weak = nullptr;
  bool async_callback = false;

  SdCodecSession(const SdCodecDescriptor &d) : desc(d), mime(d.mime) {
    size_t in_cap = d.is_video ? kVideoInputCap : kAudioInputCap;
    input_slots.resize(kNumSlots);
    input_owned_by_client.assign(kNumSlots, false);
    output_slots.resize(kNumSlots);
    output_slot_sizes.assign(kNumSlots, 0);
    output_owned_by_client.assign(kNumSlots, false);
    output_slot_frames.resize(kNumSlots);
    for (int i = 0; i < kNumSlots; ++i) {
      input_slots[i].resize(in_cap);
    }
  }

  ~SdCodecSession() {
    teardown_pipeline();
    std::lock_guard<std::mutex> sg(surface_lock);
    if (window && g_window_release) {
      g_window_release(window);
      window = nullptr;
    }
  }

  void teardown_pipeline() {
    {
      std::lock_guard<std::mutex> g(lock);
      stopping = true;
      started = false;
    }
    input_cv.notify_all();
    output_cv.notify_all();
    space_cv.notify_all();
    if (pipeline) {
      gst_element_set_state(pipeline, GST_STATE_NULL);
      gst_object_unref(pipeline);
      pipeline = nullptr;
      appsrc = nullptr;
      appsink = nullptr;
    }
    std::lock_guard<std::mutex> g(lock);
    stopping = false;
    ready_frames.clear();
    for (auto &f : output_slot_frames) f = OutputFrame();
    std::fill(input_owned_by_client.begin(), input_owned_by_client.end(), false);
    std::fill(output_owned_by_client.begin(), output_owned_by_client.end(), false);
    std::fill(output_slot_sizes.begin(), output_slot_sizes.end(), 0);
  }
};

static void post_async_input_available(SdCodecSession *s);
static void post_async_output_available(SdCodecSession *s);

static GstFlowReturn on_codec_sample(GstAppSink *sink, gpointer user_data) {
  auto *s = static_cast<SdCodecSession *>(user_data);
  GstSample *sample = gst_app_sink_pull_sample(sink);
  if (!sample) return GST_FLOW_EOS;

  GstCaps *caps = gst_sample_get_caps(sample);
  GstBuffer *buf = gst_sample_get_buffer(sample);
  if (!caps || !buf) {
    gst_sample_unref(sample);
    return GST_FLOW_OK;
  }

  OutputFrame frame;
  frame.pts_us = GST_BUFFER_PTS_IS_VALID(buf)
                     ? static_cast<int64_t>(GST_BUFFER_PTS(buf) / GST_USECOND)
                     : 0;

  bool kept_sample = false;
  if (s->desc.is_encoder) {
    GstMapInfo map;
    if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
      frame.data.assign(map.data, map.data + map.size);
      frame.logical_size = map.size;
      gst_buffer_unmap(buf, &map);
    }
  } else if (s->desc.is_video) {
    GstVideoInfo vinfo;
    if (gst_video_info_from_caps(&vinfo, caps)) {
      frame.width = GST_VIDEO_INFO_WIDTH(&vinfo);
      frame.height = GST_VIDEO_INFO_HEIGHT(&vinfo);
      if (s->window) {
        // Perf #2: hold GstSample directly for Surface mode; map straight into
        // ANativeWindow_lock on releaseOutputBuffer(render=true) (saves 2x 8MB/frame).
        frame.stride = frame.width * 4;
        frame.logical_size = static_cast<size_t>(frame.stride) * static_cast<size_t>(frame.height);
        frame.sample = sample;
        kept_sample = true;
      } else {
        GstVideoFrame vframe;
        if (gst_video_frame_map(&vframe, &vinfo, buf, GST_MAP_READ)) {
          int y_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
          int uv_stride = GST_VIDEO_FRAME_N_PLANES(&vframe) > 1
                              ? GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 1)
                              : 0;
          frame.stride = frame.width;
          size_t y_bytes = static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height);
          size_t uv_bytes = y_bytes / 2;
          frame.data.resize(y_bytes + uv_bytes);
          frame.logical_size = frame.data.size();
          const uint8_t *y_src = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));
          for (int y = 0; y < frame.height; ++y) {
            memcpy(frame.data.data() + static_cast<size_t>(y) * frame.width,
                   y_src + static_cast<size_t>(y) * y_stride,
                   static_cast<size_t>(frame.width));
          }
          if (uv_stride > 0 && GST_VIDEO_FRAME_N_PLANES(&vframe) > 1) {
            const uint8_t *uv_src =
                static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 1));
            int uv_h = frame.height / 2;
            for (int y = 0; y < uv_h; ++y) {
              memcpy(frame.data.data() + y_bytes + static_cast<size_t>(y) * frame.width,
                     uv_src + static_cast<size_t>(y) * uv_stride,
                     static_cast<size_t>(frame.width));
            }
          }
          gst_video_frame_unmap(&vframe);
        }
      }
    }
  } else {
    GstMapInfo map;
    if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
      frame.data.assign(map.data, map.data + map.size);
      frame.logical_size = map.size;
      gst_buffer_unmap(buf, &map);
    }
  }
  if (!kept_sample) {
    gst_sample_unref(sample);
  }

  bool async_cb = false;
  {
    std::unique_lock<std::mutex> g(s->lock);
    // Backpressure instead of silently dropping decoded frames (P1-6).
    s->space_cv.wait(g, [&]() {
      return s->stopping || !s->started || s->ready_frames.size() < 16;
    });
    if (s->stopping || !s->started) return GST_FLOW_FLUSHING;
    if (s->desc.is_video && !s->desc.is_encoder && frame.width > 0 && frame.height > 0 &&
        (frame.width != s->out_width || frame.height != s->out_height)) {
      s->out_width = frame.width;
      s->out_height = frame.height;
      s->out_stride = frame.stride;
      s->format_changed_pending = true;
    }
    s->ready_frames.push_back(std::move(frame));
    async_cb = s->async_callback;
  }
  s->output_cv.notify_one();
  if (async_cb) post_async_output_available(s);
  return GST_FLOW_OK;
}

static void on_codec_eos(GstAppSink *, gpointer user_data) {
  auto *s = static_cast<SdCodecSession *>(user_data);
  bool async_cb = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    s->eos_received = true;
    OutputFrame eos_frame;
    eos_frame.eos = true;
    s->ready_frames.push_back(std::move(eos_frame));
    async_cb = s->async_callback;
  }
  s->output_cv.notify_all();
  if (async_cb) post_async_output_available(s);
}

SdCodecInventory sd_probe_codec_inventory() {
  SdCodecInventory inv;
  const char *force_sw = getenv("SAILDROID_CODEC_FORCE_SOFTWARE");
  bool allow_hw = !(force_sw && strcmp(force_sw, "1") == 0);

  struct Spec {
    const char *mime;
    const char *short_name;
    const char *parser;
    const char *v4l2_dec;
    const char *v4l2_sl_dec;
    const char *sw_dec_primary;
    const char *sw_dec_alt;
    bool is_video;
  };
  static const Spec kDecoders[] = {
      {"video/avc", "avc", "h264parse", "v4l2h264dec", "v4l2slh264dec", "avdec_h264", "openh264dec", true},
      {"video/hevc", "hevc", "h265parse", "v4l2h265dec", "v4l2slh265dec", "avdec_h265", "", true},
      {"video/x-vnd.on2.vp8", "vp8", "", "v4l2vp8dec", "v4l2slvp8dec", "vp8dec", "avdec_vp8", true},
      {"video/x-vnd.on2.vp9", "vp9", "", "v4l2vp9dec", "v4l2slvp9dec", "vp9dec", "avdec_vp9", true},
      {"video/mp4v-es", "mpeg4", "mpeg4videoparse", "v4l2mpeg4dec", "", "avdec_mpeg4", "", true},
      {"audio/mp4a-latm", "aac", "aacparse", "", "", "avdec_aac", "", false},
      {"audio/mpeg", "mp3", "mpegaudioparse", "", "", "avdec_mp3", "", false},
      {"audio/opus", "opus", "opusparse", "", "", "opusdec", "avdec_opus", false},
  };

  // In-process gst-droid conflicts with SailDroid's libhybris/EGL bridge unless
  // explicitly opted in via SAILDROID_CODEC_ENABLE_DROID=1 (P1-6).
  const char *enable_droid = getenv("SAILDROID_CODEC_ENABLE_DROID");
  bool allow_droid = allow_hw && enable_droid && strcmp(enable_droid, "1") == 0;
  bool has_droid_vdec = allow_droid && has_gst_factory("droidvdec");
  bool has_droid_venc = allow_droid && has_gst_factory("droidvenc");
  bool has_droid_adec = allow_droid && has_gst_factory("droidadec");
  bool any_v4l2 = false;

  for (const auto &sp : kDecoders) {
    std::string parser = has_gst_factory(sp.parser) ? sp.parser : "";
    if (sp.is_video) {
      if (has_droid_vdec) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("c2.saildroid.") + sp.short_name + ".decoder",
            sp.mime, "droidvdec", parser, "gst-droid", false, true, true});
        inv.hw_video_decoders++;
      } else if (allow_hw && has_gst_factory(sp.v4l2_dec)) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("c2.saildroid.") + sp.short_name + ".decoder",
            sp.mime, sp.v4l2_dec, parser, "v4l2", false, true, true});
        inv.hw_video_decoders++;
        any_v4l2 = true;
      } else if (allow_hw && has_gst_factory(sp.v4l2_sl_dec)) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("c2.saildroid.") + sp.short_name + ".decoder",
            sp.mime, sp.v4l2_sl_dec, parser, "v4l2", false, true, true});
        inv.hw_video_decoders++;
        any_v4l2 = true;
      }
      const char *sw = has_gst_factory(sp.sw_dec_primary)
                           ? sp.sw_dec_primary
                           : (has_gst_factory(sp.sw_dec_alt) ? sp.sw_dec_alt : nullptr);
      if (sw) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("OMX.google.") + sp.short_name + ".decoder",
            sp.mime, sw, parser, "software", false, false, true});
        inv.sw_video_decoders++;
      }
    } else {
      if (has_droid_adec && strcmp(sp.mime, "audio/mp4a-latm") == 0) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("c2.saildroid.") + sp.short_name + ".decoder",
            sp.mime, "droidadec", parser, "gst-droid", false, true, false});
        inv.audio_decoders++;
      }
      const char *sw = has_gst_factory(sp.sw_dec_primary)
                           ? sp.sw_dec_primary
                           : (has_gst_factory(sp.sw_dec_alt) ? sp.sw_dec_alt : nullptr);
      if (sw) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("OMX.google.") + sp.short_name + ".decoder",
            sp.mime, sw, parser, "software", false, false, false});
        inv.audio_decoders++;
      }
    }
  }

  // Video encoder discovery (H.264)
  if (has_droid_venc) {
    inv.codecs.push_back(SdCodecDescriptor{
        "c2.saildroid.avc.encoder", "video/avc", "droidvenc", "h264parse",
        "gst-droid", true, true, true});
    inv.hw_video_encoders++;
  } else if (allow_hw && has_gst_factory("v4l2h264enc")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "c2.saildroid.avc.encoder", "video/avc", "v4l2h264enc", "h264parse",
        "v4l2", true, true, true});
    inv.hw_video_encoders++;
    any_v4l2 = true;
  } else if (has_gst_factory("x264enc") || has_gst_factory("openh264enc")) {
    const char *sw_enc = has_gst_factory("x264enc") ? "x264enc" : "openh264enc";
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.h264.encoder", "video/avc", sw_enc, "h264parse",
        "software", true, false, true});
  }

  if (has_droid_vdec) inv.active_tier = "gst-droid";
  else if (any_v4l2) inv.active_tier = "v4l2";
  else if (!inv.codecs.empty()) inv.active_tier = "software";
  else inv.active_tier = "none";
  return inv;
}

std::string sd_codec_inventory_json() {
  const auto &inv = cached_inventory();
  std::ostringstream oss;
  oss << "{\"schema\":\"saildroid-codec-inventory-v1\""
      << ",\"backend\":\"" << json_escape(inv.active_tier) << "\""
      << ",\"hw_video_decoders\":" << inv.hw_video_decoders
      << ",\"hw_video_encoders\":" << inv.hw_video_encoders
      << ",\"sw_video_decoders\":" << inv.sw_video_decoders
      << ",\"audio_decoders\":" << inv.audio_decoders
      << ",\"codecs\":[";
  for (size_t i = 0; i < inv.codecs.size(); ++i) {
    const auto &c = inv.codecs[i];
    if (i > 0) oss << ',';
    oss << "{\"name\":\"" << json_escape(c.android_name) << "\""
        << ",\"mime\":\"" << json_escape(c.mime) << "\""
        << ",\"factory\":\"" << json_escape(c.gst_factory) << "\""
        << ",\"tier\":\"" << json_escape(c.backend_tier) << "\""
        << ",\"encoder\":" << (c.is_encoder ? "true" : "false")
        << ",\"hardware\":" << (c.is_hardware ? "true" : "false") << "}";
  }
  oss << "]}";
  return oss.str();
}

SdCodecSession *sd_codec_session_create(const char *name_or_mime, bool by_type, bool encoder) {
  if (!name_or_mime || !*name_or_mime) return nullptr;
  const auto &inv = cached_inventory();
  for (const auto &c : inv.codecs) {
    if (by_type) {
      if (c.is_encoder == encoder && strcasecmp(c.mime.c_str(), name_or_mime) == 0) {
        return new SdCodecSession(c);
      }
    } else {
      if (c.android_name == name_or_mime) {
        return new SdCodecSession(c);
      }
    }
  }
  // Friendly fallback if an app requests an OMX/c2 alias by name.
  if (!by_type) {
    std::string lower(name_or_mime);
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    const char *guess_mime = nullptr;
    if (lower.find("avc") != std::string::npos || lower.find("264") != std::string::npos)
      guess_mime = "video/avc";
    else if (lower.find("hevc") != std::string::npos || lower.find("265") != std::string::npos)
      guess_mime = "video/hevc";
    else if (lower.find("vp8") != std::string::npos)
      guess_mime = "video/x-vnd.on2.vp8";
    else if (lower.find("vp9") != std::string::npos)
      guess_mime = "video/x-vnd.on2.vp9";
    else if (lower.find("aac") != std::string::npos)
      guess_mime = "audio/mp4a-latm";
    bool enc_guess = lower.find("enc") != std::string::npos;
    if (guess_mime) return sd_codec_session_create(guess_mime, true, enc_guess);
  }
  return nullptr;
}

void sd_codec_session_destroy(SdCodecSession *s) {
  delete s;
}

int sd_codec_session_configure(SdCodecSession *s, const char *mime, int width, int height,
                               int sample_rate, int channels,
                               const uint8_t *csd0, size_t csd0_len,
                               const uint8_t *csd1, size_t csd1_len,
                               void *anative_window, uint32_t) {
  if (!s) return -22;
  std::lock_guard<std::mutex> g(s->lock);
  if (mime && *mime) s->mime = mime;
  if (width > 0) s->width = width;
  if (height > 0) s->height = height;
  if (sample_rate > 0) s->sample_rate = sample_rate;
  if (channels > 0) s->channels = channels;
  s->csd.clear();
  if (csd0 && csd0_len > 0) s->csd.insert(s->csd.end(), csd0, csd0 + csd0_len);
  if (csd1 && csd1_len > 0) s->csd.insert(s->csd.end(), csd1, csd1 + csd1_len);
  s->csd_sent = false;
  if (s->window && s->window != anative_window && g_window_release) {
    g_window_release(s->window);
  }
  s->window = anative_window;
  s->last_geom_w = 0;
  s->last_geom_h = 0;
  s->out_color_format = s->window ? 0x7F000789 /* COLOR_FormatSurface */ : 21 /* NV12 */;
  return 0;
}

static bool build_and_start_pipeline(SdCodecSession *s, const std::string &factory_name) {
  if (!gst_ready()) return false;
  std::ostringstream desc;
  s->csd_in_caps = false;
  if (s->desc.is_encoder) {
    // Incomplete #1: Video encoder pipeline branch (raw NV12 -> encoder -> bitstream).
    int enc_w = s->width > 0 ? s->width : 640;
    int enc_h = s->height > 0 ? s->height : 480;
    desc << "appsrc name=src is-live=false format=time block=true max-bytes=8388608"
         << " caps=\"video/x-raw,format=NV12,width=" << enc_w
         << ",height=" << enc_h << ",framerate=30/1\""
         << " ! videoconvert ! " << factory_name;
    if (factory_name == "x264enc") {
      desc << " tune=zerolatency byte-stream=true";
    }
    if (!s->desc.gst_parser.empty() && has_gst_factory(s->desc.gst_parser.c_str())) {
      desc << " ! " << s->desc.gst_parser;
    }
    desc << " ! appsink name=sink sync=false emit-signals=false drop=false max-buffers=8";
  } else {
    std::string in_caps_str =
        input_caps_for_mime(s->mime, s->width, s->height, s->sample_rate, s->channels,
                            s->csd, &s->csd_in_caps);
    desc << "appsrc name=src is-live=false format=time block=true max-bytes=8388608";
    if (!in_caps_str.empty()) desc << " caps=\"" << in_caps_str << "\"";
    if (!s->desc.gst_parser.empty() && has_gst_factory(s->desc.gst_parser.c_str())) {
      desc << " ! " << s->desc.gst_parser;
    }
    desc << " ! " << factory_name;
    if (s->desc.is_video) {
      desc << " ! videoconvert ! video/x-raw,format=" << (s->window ? "RGBA" : "NV12");
    } else {
      desc << " ! audioconvert ! audio/x-raw,format=S16LE";
    }
    desc << " ! appsink name=sink sync=false emit-signals=false drop=false max-buffers=8";
  }

  GError *err = nullptr;
  GstElement *pipe = gst_parse_launch(desc.str().c_str(), &err);
  if (!pipe) {
    if (err) {
      fprintf(stderr, "SDCODEC=pipeline_parse_failed|factory=%s|error=%s\n",
              factory_name.c_str(), err->message);
      g_clear_error(&err);
    }
    return false;
  }
  if (err) g_clear_error(&err);

  GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
  GstElement *sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
  if (!src || !sink) {
    if (src) gst_object_unref(src);
    if (sink) gst_object_unref(sink);
    gst_object_unref(pipe);
    return false;
  }

  GstAppSinkCallbacks cbs{};
  cbs.new_sample = on_codec_sample;
  cbs.eos = on_codec_eos;
  gst_app_sink_set_callbacks(GST_APP_SINK(sink), &cbs, s, nullptr);

  GstStateChangeReturn rc = gst_element_set_state(pipe, GST_STATE_PLAYING);
  if (rc == GST_STATE_CHANGE_FAILURE) {
    gst_element_set_state(pipe, GST_STATE_NULL);
    gst_object_unref(src);
    gst_object_unref(sink);
    gst_object_unref(pipe);
    return false;
  }

  s->pipeline = pipe;
  s->appsrc = src;
  s->appsink = sink;
  s->active_factory = factory_name;
  gst_object_unref(src);
  gst_object_unref(sink);
  return true;
}

int sd_codec_session_start(SdCodecSession *s) {
  if (!s) return -22;
  s->teardown_pipeline();
  if (!build_and_start_pipeline(s, s->desc.gst_factory)) {
    std::string sw = software_fallback_factory(s->mime);
    if (sw.empty() || sw == s->desc.gst_factory || !build_and_start_pipeline(s, sw)) {
      fprintf(stderr, "SDCODEC=start_failed|codec=%s|mime=%s\n",
              s->desc.android_name.c_str(), s->mime.c_str());
      return -38;
    }
    fprintf(stderr, "SDCODEC=hw_fallback_sw|codec=%s|from=%s|to=%s\n",
            s->desc.android_name.c_str(), s->desc.gst_factory.c_str(), sw.c_str());
  }
  bool async_cb = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    s->started = true;
    s->eos_pushed = false;
    s->eos_received = false;
    s->csd_sent = s->csd_in_caps;
    s->format_changed_pending = false;
    s->out_width = 0;
    s->out_height = 0;
    // Pre-allocate stable output slot buffers so legacy getOutputBuffers() after start()
    // returns valid ByteBuffers (P1-6).
    size_t pre_cap = s->desc.is_video
                         ? std::max<size_t>(256 * 1024, static_cast<size_t>(std::max(1, s->width)) *
                                                            static_cast<size_t>(std::max(1, s->height)) * 3 / 2)
                         : 64 * 1024;
    for (int i = 0; i < kNumSlots; ++i) {
      if (s->output_slots[i].size() < pre_cap) s->output_slots[i].resize(pre_cap);
      s->output_slot_sizes[i] = 0;
    }
    async_cb = s->async_callback;
  }
  if (async_cb) post_async_input_available(s);
  fprintf(stderr, "SDCODEC=started|codec=%s|mime=%s|factory=%s|surface=%s\n",
          s->desc.android_name.c_str(), s->mime.c_str(), s->active_factory.c_str(),
          s->window ? "yes" : "bytebuffer");
  return 0;
}

int sd_codec_session_stop(SdCodecSession *s) {
  if (!s) return -22;
  s->teardown_pipeline();
  return 0;
}

int sd_codec_session_flush(SdCodecSession *s) {
  if (!s) return -22;
  GstElement *src = nullptr;
  bool was_started = false;
  bool async_cb = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    was_started = s->started;
    async_cb = s->async_callback;
    if (was_started && s->appsrc) {
      src = static_cast<GstElement *>(gst_object_ref(s->appsrc));
    }
  }
  if (!was_started) return 0;
  // Perf #2: lightweight GStreamer flush events avoid full pipeline teardown/recreate on seek.
  if (src) {
    bool ok = gst_element_send_event(src, gst_event_new_flush_start()) != FALSE &&
              gst_element_send_event(src, gst_event_new_flush_stop(TRUE)) != FALSE;
    gst_object_unref(src);
    if (ok) {
      {
        std::lock_guard<std::mutex> g(s->lock);
        s->ready_frames.clear();
        for (auto &f : s->output_slot_frames) f = OutputFrame();
        std::fill(s->input_owned_by_client.begin(), s->input_owned_by_client.end(), false);
        std::fill(s->output_owned_by_client.begin(), s->output_owned_by_client.end(), false);
        std::fill(s->output_slot_sizes.begin(), s->output_slot_sizes.end(), 0);
        s->eos_pushed = false;
        s->eos_received = false;
        s->csd_sent = s->csd_in_caps;
      }
      s->input_cv.notify_all();
      s->output_cv.notify_all();
      s->space_cv.notify_all();
      if (async_cb) post_async_input_available(s);
      return 0;
    }
  }
  return sd_codec_session_start(s);
}

int sd_codec_session_dequeue_input(SdCodecSession *s, int64_t timeout_us) {
  if (!s) return -22;
  std::unique_lock<std::mutex> g(s->lock);
  auto find_free = [&]() -> int {
    for (int i = 0; i < kNumSlots; ++i) {
      if (!s->input_owned_by_client[i]) return i;
    }
    return -1;
  };
  int idx = find_free();
  if (idx < 0 && timeout_us != 0 && s->started && !s->stopping) {
    if (timeout_us < 0) {
      s->input_cv.wait(g, [&]() { return s->stopping || !s->started || find_free() >= 0; });
    } else {
      s->input_cv.wait_for(g, std::chrono::microseconds(timeout_us),
                           [&]() { return s->stopping || !s->started || find_free() >= 0; });
    }
    idx = find_free();
  }
  if (idx < 0 || !s->started) return kInfoTryAgainLater;
  s->input_owned_by_client[idx] = true;
  return idx;
}

uint8_t *sd_codec_session_input_buffer(SdCodecSession *s, int idx, size_t *out_cap) {
  if (!s || idx < 0 || idx >= kNumSlots) return nullptr;
  if (out_cap) *out_cap = s->input_slots[idx].size();
  return s->input_slots[idx].data();
}

int sd_codec_session_queue_input(SdCodecSession *s, int idx, size_t offset, size_t size,
                                 int64_t pts_us, uint32_t flags) {
  if (!s || idx < 0 || idx >= kNumSlots) return -22;
  GstElement *src = nullptr;
  std::vector<uint8_t> payload;
  bool send_eos = (flags & kFlagEndOfStream) != 0;
  bool is_csd = (flags & kFlagCodecConfig) != 0;

  bool async_cb = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->started || !s->appsrc) {
      s->input_owned_by_client[idx] = false;
      s->input_cv.notify_one();
      return -38;
    }
    src = static_cast<GstElement *>(gst_object_ref(s->appsrc));
    auto &slot = s->input_slots[idx];
    if (offset + size > slot.size()) {
      s->input_owned_by_client[idx] = false;
      s->input_cv.notify_one();
      gst_object_unref(src);
      return -22;
    }
    if (is_csd && size > 0) {
      if (!s->csd_in_caps) {
        s->csd.insert(s->csd.end(), slot.begin() + offset, slot.begin() + offset + size);
        s->csd_sent = false;
      }
    } else if (size > 0) {
      if (!s->csd_in_caps && !s->csd_sent && !s->csd.empty()) {
        payload.insert(payload.end(), s->csd.begin(), s->csd.end());
        s->csd_sent = true;
      }
      payload.insert(payload.end(), slot.begin() + offset, slot.begin() + offset + size);
    }
    s->input_owned_by_client[idx] = false;
    async_cb = s->async_callback && !send_eos;
  }
  s->input_cv.notify_one();

  int rc = 0;
  if (!payload.empty()) {
    GstBuffer *buf = gst_buffer_new_allocate(nullptr, payload.size(), nullptr);
    if (!buf) {
      gst_object_unref(src);
      return -12;
    }
    GstMapInfo map;
    if (gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
      memcpy(map.data, payload.data(), payload.size());
      gst_buffer_unmap(buf, &map);
    }
    GST_BUFFER_PTS(buf) = pts_us >= 0 ? static_cast<GstClockTime>(pts_us) * GST_USECOND
                                      : GST_CLOCK_TIME_NONE;
    GstFlowReturn fr = gst_app_src_push_buffer(GST_APP_SRC(src), buf);
    if (fr != GST_FLOW_OK && fr != GST_FLOW_FLUSHING) {
      rc = -5;
    }
  }
  if (rc == 0 && send_eos) {
    {
      std::lock_guard<std::mutex> g(s->lock);
      s->eos_pushed = true;
    }
    gst_app_src_end_of_stream(GST_APP_SRC(src));
  }
  gst_object_unref(src);
  if (rc == 0 && async_cb) post_async_input_available(s);
  return rc;
}

int sd_codec_session_dequeue_output(SdCodecSession *s, SdCodecBufferInfo *info, int64_t timeout_us) {
  if (!s || !info) return -22;
  std::unique_lock<std::mutex> g(s->lock);
  if (!s->started) return kInfoTryAgainLater;
  if (s->format_changed_pending) {
    s->format_changed_pending = false;
    return kInfoOutputFormatChanged;
  }
  auto find_free_out = [&]() -> int {
    for (int i = 0; i < kNumSlots; ++i) {
      if (!s->output_owned_by_client[i]) return i;
    }
    return -1;
  };
  if (s->ready_frames.empty() && timeout_us != 0 && !s->stopping) {
    if (timeout_us < 0) {
      s->output_cv.wait(g, [&]() {
        return s->stopping || !s->started || s->format_changed_pending || !s->ready_frames.empty();
      });
    } else {
      s->output_cv.wait_for(g, std::chrono::microseconds(timeout_us), [&]() {
        return s->stopping || !s->started || s->format_changed_pending || !s->ready_frames.empty();
      });
    }
  }
  if (s->format_changed_pending) {
    s->format_changed_pending = false;
    return kInfoOutputFormatChanged;
  }
  if (s->ready_frames.empty()) return kInfoTryAgainLater;
  int idx = find_free_out();
  if (idx < 0) return kInfoTryAgainLater;

  OutputFrame f = std::move(s->ready_frames.front());
  s->ready_frames.pop_front();
  s->space_cv.notify_one();
  s->output_owned_by_client[idx] = true;
  info->offset = 0;
  info->size = static_cast<int32_t>(f.logical_size > 0 ? f.logical_size : f.data.size());
  info->pts_us = f.pts_us;
  info->flags = f.eos ? kFlagEndOfStream : 0;
  if (!f.data.empty()) {
    if (s->output_slots[idx].size() < f.data.size()) {
      s->output_slots[idx].resize(f.data.size());
    }
    memcpy(s->output_slots[idx].data(), f.data.data(), f.data.size());
    s->output_slot_sizes[idx] = f.data.size();
  } else {
    s->output_slot_sizes[idx] = 0;
  }
  s->output_slot_frames[idx] = std::move(f);
  return idx;
}

uint8_t *sd_codec_session_output_buffer(SdCodecSession *s, int idx, size_t *out_cap) {
  if (!s || idx < 0 || idx >= kNumSlots) return nullptr;
  std::lock_guard<std::mutex> g(s->lock);
  size_t sz = s->output_owned_by_client[idx] ? s->output_slot_sizes[idx] : s->output_slots[idx].size();
  if (out_cap) *out_cap = sz;
  return (sz == 0 || s->output_slots[idx].empty()) ? nullptr : s->output_slots[idx].data();
}

int sd_codec_session_release_output(SdCodecSession *s, int idx, bool render) {
  if (!s || idx < 0 || idx >= kNumSlots) return -22;
  OutputFrame frame;
  void *win = nullptr;
  bool async_more = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->output_owned_by_client[idx]) return 0;
    frame = std::move(s->output_slot_frames[idx]);
    win = s->window;
    s->output_owned_by_client[idx] = false;
    s->output_slot_sizes[idx] = 0;
    async_more = s->async_callback && (!s->ready_frames.empty() || s->format_changed_pending);
  }
  if (render && !frame.eos && frame.width > 0 && frame.height > 0 &&
      (frame.sample != nullptr || !frame.data.empty()) &&
      g_window_geometry && g_window_lock && g_window_post) {
    std::lock_guard<std::mutex> sg(s->surface_lock);
    win = s->window;
    if (win) {
      bool geom_ok = (s->last_geom_w == frame.width && s->last_geom_h == frame.height);
      if (!geom_ok && g_window_geometry(win, frame.width, frame.height, 1 /* RGBA_8888 */) == 0) {
        s->last_geom_w = frame.width;
        s->last_geom_h = frame.height;
        geom_ok = true;
      }
      if (geom_ok) {
        WindowBuffer out{};
        if (g_window_lock(win, &out, nullptr) == 0) {
          int rows = std::min(frame.height, out.height);
          int cols = std::min(frame.width, out.width);
          int dst_stride = out.stride * 4;
          if (frame.sample) {
            GstCaps *caps = gst_sample_get_caps(frame.sample);
            GstBuffer *buf = gst_sample_get_buffer(frame.sample);
            GstVideoInfo vinfo;
            GstVideoFrame vframe;
            if (caps && buf && gst_video_info_from_caps(&vinfo, caps) &&
                gst_video_frame_map(&vframe, &vinfo, buf, GST_MAP_READ)) {
              int src_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
              const uint8_t *src = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));
              for (int y = 0; y < rows; ++y) {
                memcpy(static_cast<uint8_t *>(out.bits) + static_cast<size_t>(y) * dst_stride,
                       src + static_cast<size_t>(y) * src_stride,
                       static_cast<size_t>(cols) * 4);
              }
              gst_video_frame_unmap(&vframe);
            }
          } else {
            for (int y = 0; y < rows; ++y) {
              memcpy(static_cast<uint8_t *>(out.bits) + static_cast<size_t>(y) * dst_stride,
                     frame.data.data() + static_cast<size_t>(y) * frame.stride,
                     static_cast<size_t>(cols) * 4);
            }
          }
          g_window_post(win);
        }
      }
    }
  }
  if (async_more) post_async_output_available(s);
  return 0;
}

void sd_codec_session_output_format(SdCodecSession *s, int *width, int *height,
                                    int *stride, int *color_format,
                                    int *sample_rate, int *channels) {
  if (!s) return;
  std::lock_guard<std::mutex> g(s->lock);
  if (width) *width = s->out_width > 0 ? s->out_width : s->width;
  if (height) *height = s->out_height > 0 ? s->out_height : s->height;
  if (stride) *stride = s->out_stride > 0 ? s->out_stride : s->width;
  if (color_format) *color_format = s->out_color_format;
  if (sample_rate) *sample_rate = s->sample_rate;
  if (channels) *channels = s->channels;
}

const char *sd_codec_session_name(SdCodecSession *s) {
  return s ? s->desc.android_name.c_str() : "";
}
const char *sd_codec_session_mime(SdCodecSession *s) {
  return s ? s->mime.c_str() : "";
}
const char *sd_codec_session_backend(SdCodecSession *s) {
  return s ? s->desc.backend_tier.c_str() : "none";
}

// ---------------------------------------------------------------------------
// Android API 28 MediaCodecList & MediaCodec JNI implementation
// ---------------------------------------------------------------------------
namespace {

static std::mutex g_codec_registry_lock;
static std::atomic<jlong> g_next_codec_handle{1};
static std::map<jlong, std::shared_ptr<SdCodecSession>> g_codec_registry;

static std::shared_ptr<SdCodecSession> session_of(JNIEnv *e, jobject self) {
  if (!self || !g_mc_context_field) return nullptr;
  jlong id = e->GetLongField(self, g_mc_context_field);
  if (id <= 0) return nullptr;
  std::lock_guard<std::mutex> g(g_codec_registry_lock);
  auto it = g_codec_registry.find(id);
  return it != g_codec_registry.end() ? it->second : nullptr;
}

static std::string jstr_to_utf8(JNIEnv *e, jstring s) {
  if (!s) return "";
  const char *p = e->GetStringUTFChars(s, nullptr);
  if (!p) return "";
  std::string out(p);
  e->ReleaseStringUTFChars(s, p);
  return out;
}

static void throw_ise(JNIEnv *e, const char *msg) {
  jclass cls = e->FindClass("java/lang/IllegalStateException");
  if (cls) e->ThrowNew(cls, msg);
}

static void jni_mcl_init(JNIEnv *, jclass) { (void)cached_inventory(); }

static jint jni_mcl_count(JNIEnv *, jclass) {
  return static_cast<jint>(cached_inventory().codecs.size());
}

static jstring jni_mcl_name(JNIEnv *e, jclass, jint idx) {
  const auto &inv = cached_inventory();
  if (idx < 0 || static_cast<size_t>(idx) >= inv.codecs.size()) return nullptr;
  return e->NewStringUTF(inv.codecs[idx].android_name.c_str());
}

static jboolean jni_mcl_is_encoder(JNIEnv *, jclass, jint idx) {
  const auto &inv = cached_inventory();
  if (idx < 0 || static_cast<size_t>(idx) >= inv.codecs.size()) return JNI_FALSE;
  return inv.codecs[idx].is_encoder ? JNI_TRUE : JNI_FALSE;
}

static jobjectArray jni_mcl_types(JNIEnv *e, jclass, jint idx) {
  const auto &inv = cached_inventory();
  jclass str_cls = e->FindClass("java/lang/String");
  if (!str_cls || idx < 0 || static_cast<size_t>(idx) >= inv.codecs.size()) {
    return e->NewObjectArray(0, str_cls, nullptr);
  }
  jobjectArray arr = e->NewObjectArray(1, str_cls, nullptr);
  jstring mime = e->NewStringUTF(inv.codecs[idx].mime.c_str());
  e->SetObjectArrayElement(arr, 0, mime);
  e->DeleteLocalRef(mime);
  return arr;
}

static jobject jni_mcl_caps(JNIEnv *e, jclass, jint idx, jstring jmime) {
  const auto &inv = cached_inventory();
  if (idx < 0 || static_cast<size_t>(idx) >= inv.codecs.size()) return nullptr;
  const auto &c = inv.codecs[idx];
  jclass caps_cls = e->FindClass("android/media/MediaCodecInfo$CodecCapabilities");
  jclass pl_cls = e->FindClass("android/media/MediaCodecInfo$CodecProfileLevel");
  jclass map_cls = e->FindClass("java/util/HashMap");
  if (!caps_cls || !pl_cls || !map_cls) return nullptr;
  jmethodID ctor = e->GetMethodID(
      caps_cls, "<init>",
      "([Landroid/media/MediaCodecInfo$CodecProfileLevel;[IZILjava/util/Map;Ljava/util/Map;)V");
  if (!ctor) return nullptr;

  jobjectArray pls = e->NewObjectArray(0, pl_cls, nullptr);
  jintArray colors = nullptr;
  if (c.is_video) {
    static const jint kColors[] = {0x7F000789 /* Surface */, 0x7F420888 /* Flexible */, 21 /* NV12 */, 19 /* I420 */};
    colors = e->NewIntArray(4);
    e->SetIntArrayRegion(colors, 0, 4, kColors);
  } else {
    colors = e->NewIntArray(0);
  }
  jmethodID map_ctor = e->GetMethodID(map_cls, "<init>", "()V");
  jmethodID map_put =
      e->GetMethodID(map_cls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
  jobject def_map = e->NewObject(map_cls, map_ctor);
  jobject cap_map = e->NewObject(map_cls, map_ctor);
  auto put_str = [&](jobject m, const char *k, const char *v) {
    jstring jk = e->NewStringUTF(k);
    jstring jv = e->NewStringUTF(v);
    e->CallObjectMethod(m, map_put, jk, jv);
    e->DeleteLocalRef(jk);
    e->DeleteLocalRef(jv);
  };
  std::string mime = jmime ? jstr_to_utf8(e, jmime) : c.mime;
  put_str(def_map, "mime", mime.c_str());
  put_str(cap_map, "mime", mime.c_str());
  if (c.is_video) {
    put_str(cap_map, "size-range", "64x64-3840x2160");
    put_str(cap_map, "alignment", "2x2");
    put_str(cap_map, "bitrate-range", "1-50000000");
    put_str(cap_map, "frame-rate-range", "1-60");
    put_str(cap_map, "feature-adaptive-playback", "1");
  } else {
    put_str(cap_map, "sample-rate-ranges", "8000-48000");
    put_str(cap_map, "max-channel-count", "8");
    put_str(cap_map, "bitrate-range", "8000-512000");
  }
  jobject result = e->NewObject(caps_cls, ctor, pls, colors,
                                c.is_encoder ? JNI_TRUE : JNI_FALSE, 0, def_map, cap_map);
  e->DeleteLocalRef(pls);
  e->DeleteLocalRef(colors);
  e->DeleteLocalRef(def_map);
  e->DeleteLocalRef(cap_map);
  return result;
}

static jobject jni_mcl_global_settings(JNIEnv *e, jclass) {
  jclass map_cls = e->FindClass("java/util/HashMap");
  if (!map_cls) return nullptr;
  return e->NewObject(map_cls, e->GetMethodID(map_cls, "<init>", "()V"));
}

static jint jni_mcl_find_by_name(JNIEnv *e, jclass, jstring jname) {
  std::string target = jstr_to_utf8(e, jname);
  const auto &inv = cached_inventory();
  for (size_t i = 0; i < inv.codecs.size(); ++i) {
    if (inv.codecs[i].android_name == target) return static_cast<jint>(i);
  }
  return -1;
}

static void jni_mc_init(JNIEnv *, jclass) { (void)cached_inventory(); }

static void jni_mc_setup(JNIEnv *e, jobject self, jstring jname, jboolean by_type,
                         jboolean encoder) {
  std::string name = jstr_to_utf8(e, jname);
  SdCodecSession *raw = sd_codec_session_create(name.c_str(), by_type == JNI_TRUE, encoder == JNI_TRUE);
  if (!raw) {
    jclass cls = e->FindClass("java/io/IOException");
    if (cls) e->ThrowNew(cls, ("Failed to initialize codec: " + name).c_str());
    return;
  }
  std::shared_ptr<SdCodecSession> s(raw, sd_codec_session_destroy);
  s->java_self_weak = e->NewWeakGlobalRef(self);
  jlong id = g_next_codec_handle.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> g(g_codec_registry_lock);
    g_codec_registry.emplace(id, std::move(s));
  }
  e->SetLongField(self, g_mc_context_field, id);
}

static void jni_mc_release(JNIEnv *e, jobject self) {
  if (!self || !g_mc_context_field) return;
  jlong id = e->GetLongField(self, g_mc_context_field);
  e->SetLongField(self, g_mc_context_field, 0);
  if (id <= 0) return;
  std::shared_ptr<SdCodecSession> s;
  {
    std::lock_guard<std::mutex> g(g_codec_registry_lock);
    auto it = g_codec_registry.find(id);
    if (it != g_codec_registry.end()) {
      s = std::move(it->second);
      g_codec_registry.erase(it);
    }
  }
  if (!s) return;
  if (s->java_self_weak) {
    e->DeleteWeakGlobalRef(s->java_self_weak);
    s->java_self_weak = nullptr;
  }
  // Wake any blocked dequeue/queue callers safely; destructor runs only when last ref drops (P0-10).
  s->teardown_pipeline();
}

static void jni_mc_reset(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (s) sd_codec_session_stop(s.get());
}

static void jni_mc_set_surface(JNIEnv *e, jobject self, jobject surface) {
  auto s = session_of(e, self);
  if (!s) return;
  void *win = (surface && g_from_surface) ? g_from_surface(e, surface) : nullptr;
  std::lock_guard<std::mutex> sg(s->surface_lock);
  if (s->window && s->window != win && g_window_release) g_window_release(s->window);
  s->window = win;
  s->last_geom_w = 0;
  s->last_geom_h = 0;
}

static void jni_mc_set_callback(JNIEnv *e, jobject self, jobject cb) {
  auto s = session_of(e, self);
  if (s) s->async_callback = (cb != nullptr);
}

static void jni_mc_configure(JNIEnv *e, jobject self, jobjectArray keys, jobjectArray values,
                             jobject surface, jobject, jobject, jint flags) {
  auto s = session_of(e, self);
  if (!s) {
    throw_ise(e, "MediaCodec released");
    return;
  }
  std::string mime = s->mime;
  int width = 0, height = 0, rate = 44100, channels = 2;
  std::vector<uint8_t> csd0, csd1;
  if (keys && values) {
    jsize n = std::min(e->GetArrayLength(keys), e->GetArrayLength(values));
    jclass int_cls = e->FindClass("java/lang/Integer");
    jmethodID int_val = int_cls ? e->GetMethodID(int_cls, "intValue", "()I") : nullptr;
    jclass str_cls = e->FindClass("java/lang/String");
    jclass bb_cls = e->FindClass("java/nio/ByteBuffer");
    jmethodID bb_pos = bb_cls ? e->GetMethodID(bb_cls, "position", "()I") : nullptr;
    jmethodID bb_lim = bb_cls ? e->GetMethodID(bb_cls, "limit", "()I") : nullptr;
    jmethodID bb_get = bb_cls ? e->GetMethodID(bb_cls, "get", "(I)B") : nullptr;
    for (jsize i = 0; i < n; ++i) {
      auto jk = static_cast<jstring>(e->GetObjectArrayElement(keys, i));
      jobject jv = e->GetObjectArrayElement(values, i);
      if (jk && jv) {
        std::string k = jstr_to_utf8(e, jk);
        if (k == "mime" && e->IsInstanceOf(jv, str_cls)) {
          mime = jstr_to_utf8(e, static_cast<jstring>(jv));
        } else if (k == "width" && e->IsInstanceOf(jv, int_cls)) {
          width = e->CallIntMethod(jv, int_val);
        } else if (k == "height" && e->IsInstanceOf(jv, int_cls)) {
          height = e->CallIntMethod(jv, int_val);
        } else if (k == "sample-rate" && e->IsInstanceOf(jv, int_cls)) {
          rate = e->CallIntMethod(jv, int_val);
        } else if (k == "channel-count" && e->IsInstanceOf(jv, int_cls)) {
          channels = e->CallIntMethod(jv, int_val);
        } else if ((k == "csd-0" || k == "csd-1") && e->IsInstanceOf(jv, bb_cls)) {
          int pos = e->CallIntMethod(jv, bb_pos);
          int lim = e->CallIntMethod(jv, bb_lim);
          auto &dst = (k == "csd-0") ? csd0 : csd1;
          if (lim > pos && (lim - pos) < 65536) {
            dst.resize(static_cast<size_t>(lim - pos));
            for (int b = pos; b < lim; ++b) {
              dst[static_cast<size_t>(b - pos)] = static_cast<uint8_t>(e->CallByteMethod(jv, bb_get, b));
            }
          }
        }
      }
      if (jk) e->DeleteLocalRef(jk);
      if (jv) e->DeleteLocalRef(jv);
    }
  }
  void *win = (surface && g_from_surface) ? g_from_surface(e, surface) : nullptr;
  sd_codec_session_configure(s.get(), mime.c_str(), width, height, rate, channels,
                             csd0.data(), csd0.size(), csd1.data(), csd1.size(),
                             win, static_cast<uint32_t>(flags));
}

static void jni_mc_start(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (!s || sd_codec_session_start(s.get()) != 0) throw_ise(e, "MediaCodec start failed");
}
static void jni_mc_stop(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (s) sd_codec_session_stop(s.get());
}
static void jni_mc_flush(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (s) sd_codec_session_flush(s.get());
}

static jint jni_mc_dequeue_input(JNIEnv *e, jobject self, jlong timeout_us) {
  auto s = session_of(e, self);
  return s ? sd_codec_session_dequeue_input(s.get(), timeout_us) : kInfoTryAgainLater;
}

static void jni_mc_queue_input(JNIEnv *e, jobject self, jint idx, jint offset, jint size,
                               jlong pts_us, jint flags) {
  auto s = session_of(e, self);
  if (!s) {
    throw_ise(e, "MediaCodec released");
    return;
  }
  int rc = sd_codec_session_queue_input(s.get(), idx, static_cast<size_t>(std::max(0, offset)),
                                        static_cast<size_t>(std::max(0, size)), pts_us,
                                        static_cast<uint32_t>(flags));
  if (rc != 0) throw_ise(e, "MediaCodec queueInputBuffer failed");
}

static jint jni_mc_dequeue_output(JNIEnv *e, jobject self, jobject jinfo, jlong timeout_us) {
  auto s = session_of(e, self);
  if (!s) return kInfoTryAgainLater;
  SdCodecBufferInfo info{};
  int idx = sd_codec_session_dequeue_output(s.get(), &info, timeout_us);
  if (idx >= 0 && jinfo && g_bi_offset) {
    e->SetIntField(jinfo, g_bi_offset, info.offset);
    e->SetIntField(jinfo, g_bi_size, info.size);
    e->SetLongField(jinfo, g_bi_pts, info.pts_us);
    e->SetIntField(jinfo, g_bi_flags, static_cast<jint>(info.flags));
  }
  return idx;
}

static void jni_mc_release_output(JNIEnv *e, jobject self, jint idx, jboolean render, jboolean,
                                  jlong) {
  auto s = session_of(e, self);
  if (s) sd_codec_session_release_output(s.get(), idx, render == JNI_TRUE);
}

static void jni_mc_signal_eos(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (!s) return;
  GstElement *src = nullptr;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->appsrc) src = static_cast<GstElement *>(gst_object_ref(s->appsrc));
  }
  if (src) {
    gst_app_src_end_of_stream(GST_APP_SRC(src));
    gst_object_unref(src);
  }
}

static jobject build_format_map(JNIEnv *e, SdCodecSession *s, bool input);

} // namespace

// Incomplete #2: Async MediaCodec.Callback delivery via MediaCodec.postEventFromNative.
static void post_async_input_available(SdCodecSession *s) {
  if (!s || !g_vm || !g_mc_post_event || !s->java_self_weak) return;
  JNIEnv *env = nullptr;
  bool detach = false;
  jint st = g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (st == JNI_EDETACHED) {
    void *raw_env = nullptr;
    if (g_vm->AttachCurrentThread(&raw_env, nullptr) != JNI_OK || !raw_env) return;
    env = static_cast<JNIEnv *>(raw_env);
    detach = true;
  } else if (st != JNI_OK || !env) {
    return;
  }
  jobject self = env->NewLocalRef(s->java_self_weak);
  if (self) {
    for (;;) {
      int idx = sd_codec_session_dequeue_input(s, 0);
      if (idx < 0) break;
      env->CallVoidMethod(self, g_mc_post_event, 1 /* EVENT_CALLBACK */,
                          1 /* CB_INPUT_AVAILABLE */, idx, nullptr);
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
    env->DeleteLocalRef(self);
  }
  if (detach) g_vm->DetachCurrentThread();
}

static void post_async_output_available(SdCodecSession *s) {
  if (!s || !g_vm || !g_mc_post_event || !s->java_self_weak || !g_bufinfo_class) return;
  JNIEnv *env = nullptr;
  bool detach = false;
  jint st = g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
  if (st == JNI_EDETACHED) {
    void *raw_env = nullptr;
    if (g_vm->AttachCurrentThread(&raw_env, nullptr) != JNI_OK || !raw_env) return;
    env = static_cast<JNIEnv *>(raw_env);
    detach = true;
  } else if (st != JNI_OK || !env) {
    return;
  }
  jobject self = env->NewLocalRef(s->java_self_weak);
  if (self) {
    jmethodID bi_ctor = env->GetMethodID(g_bufinfo_class, "<init>", "()V");
    for (;;) {
      SdCodecBufferInfo info{};
      int idx = sd_codec_session_dequeue_output(s, &info, 0);
      if (idx == kInfoOutputFormatChanged) {
        jobject fmt = build_format_map(env, s, false);
        env->CallVoidMethod(self, g_mc_post_event, 1 /* EVENT_CALLBACK */,
                            4 /* CB_OUTPUT_FORMAT_CHANGED */, 0, fmt);
        if (fmt) env->DeleteLocalRef(fmt);
        if (env->ExceptionCheck()) env->ExceptionClear();
        continue;
      }
      if (idx < 0) break;
      jobject jinfo = bi_ctor ? env->NewObject(g_bufinfo_class, bi_ctor) : nullptr;
      if (jinfo && g_bi_offset) {
        env->SetIntField(jinfo, g_bi_offset, info.offset);
        env->SetIntField(jinfo, g_bi_size, info.size);
        env->SetLongField(jinfo, g_bi_pts, info.pts_us);
        env->SetIntField(jinfo, g_bi_flags, static_cast<jint>(info.flags));
      }
      env->CallVoidMethod(self, g_mc_post_event, 1 /* EVENT_CALLBACK */,
                          2 /* CB_OUTPUT_AVAILABLE */, idx, jinfo);
      if (jinfo) env->DeleteLocalRef(jinfo);
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
    env->DeleteLocalRef(self);
  }
  if (detach) g_vm->DetachCurrentThread();
}

namespace {

static jobject build_format_map(JNIEnv *e, SdCodecSession *s, bool input) {
  jclass map_cls = e->FindClass("java/util/HashMap");
  jclass int_cls = e->FindClass("java/lang/Integer");
  if (!map_cls || !int_cls) return nullptr;
  jobject map = e->NewObject(map_cls, e->GetMethodID(map_cls, "<init>", "()V"));
  jmethodID put = e->GetMethodID(map_cls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
  jmethodID int_of = e->GetStaticMethodID(int_cls, "valueOf", "(I)Ljava/lang/Integer;");
  auto put_s = [&](const char *k, const char *v) {
    jstring jk = e->NewStringUTF(k), jv = e->NewStringUTF(v);
    e->CallObjectMethod(map, put, jk, jv);
    e->DeleteLocalRef(jk); e->DeleteLocalRef(jv);
  };
  auto put_i = [&](const char *k, int v) {
    jstring jk = e->NewStringUTF(k);
    jobject jv = e->CallStaticObjectMethod(int_cls, int_of, v);
    e->CallObjectMethod(map, put, jk, jv);
    e->DeleteLocalRef(jk); e->DeleteLocalRef(jv);
  };
  int w = 0, h = 0, stride = 0, cf = 21, sr = 44100, ch = 2;
  sd_codec_session_output_format(s, &w, &h, &stride, &cf, &sr, &ch);
  put_s("mime", input ? s->mime.c_str() : (s->desc.is_video ? "video/raw" : "audio/raw"));
  if (s->desc.is_video) {
    put_i("width", w);
    put_i("height", h);
    put_i("stride", stride > 0 ? stride : w);
    put_i("slice-height", h);
    put_i("color-format", cf);
  } else {
    put_i("sample-rate", sr);
    put_i("channel-count", ch);
    put_i("pcm-encoding", 2 /* ENCODING_PCM_16BIT */);
  }
  return map;
}

static jobject jni_mc_get_format(JNIEnv *e, jobject self, jboolean input) {
  auto s = session_of(e, self);
  return s ? build_format_map(e, s.get(), input == JNI_TRUE) : nullptr;
}
static jobject jni_mc_get_out_format(JNIEnv *e, jobject self, jint) {
  auto s = session_of(e, self);
  return s ? build_format_map(e, s.get(), false) : nullptr;
}

static jobject jni_mc_get_buffer(JNIEnv *e, jobject self, jboolean input, jint idx) {
  auto s = session_of(e, self);
  if (!s) return nullptr;
  size_t cap = 0;
  uint8_t *ptr = input == JNI_TRUE ? sd_codec_session_input_buffer(s.get(), idx, &cap)
                                   : sd_codec_session_output_buffer(s.get(), idx, &cap);
  if (!ptr || cap == 0) return nullptr;
  return e->NewDirectByteBuffer(ptr, static_cast<jlong>(cap));
}

static jobjectArray jni_mc_get_buffers(JNIEnv *e, jobject self, jboolean input) {
  jclass bb_cls = e->FindClass("java/nio/ByteBuffer");
  jobjectArray arr = e->NewObjectArray(kNumSlots, bb_cls, nullptr);
  for (int i = 0; i < kNumSlots; ++i) {
    jobject bb = jni_mc_get_buffer(e, self, input, i);
    if (bb) {
      e->SetObjectArrayElement(arr, i, bb);
      e->DeleteLocalRef(bb);
    }
  }
  return arr;
}

static jstring jni_mc_get_name(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  return e->NewStringUTF(s ? s->desc.android_name.c_str() : "");
}

static jobject jni_mc_get_own_info(JNIEnv *e, jobject self) {
  auto s = session_of(e, self);
  if (!s) return nullptr;
  jclass mcl = e->FindClass("android/media/MediaCodecList");
  if (!mcl) return nullptr;
  jmethodID get_info =
      e->GetStaticMethodID(mcl, "getInfoFor", "(Ljava/lang/String;)Landroid/media/MediaCodecInfo;");
  if (!get_info) return nullptr;
  jstring jn = e->NewStringUTF(s->desc.android_name.c_str());
  jobject res = e->CallStaticObjectMethod(mcl, get_info, jn);
  e->DeleteLocalRef(jn);
  return res;
}

static void jni_mc_noop_int(JNIEnv *, jobject, jint) {}
static void jni_mc_noop_bool(JNIEnv *, jobject, jboolean) {}
static void jni_mc_set_params(JNIEnv *, jobject, jobjectArray, jobjectArray) {}
static jobject jni_mc_null_obj(JNIEnv *, jobject) { return nullptr; }
static jobject jni_mc_null_img(JNIEnv *, jobject, jboolean, jint) { return nullptr; }
static jobject jni_mc_null_static(JNIEnv *, jclass) { return nullptr; }
static void jni_mc_noop_static_surf(JNIEnv *, jclass, jobject) {}
static void jni_mc_noop_surf(JNIEnv *, jobject, jobject) {}
static void jni_mc_queue_secure(JNIEnv *e, jobject, jint, jint, jobject, jlong, jint) {
  throw_ise(e, "Secure DRM crypto buffers unavailable");
}

} // namespace

bool sd_install_mediacodec_jni(JNIEnv *e, JavaVM *vm,
                               void *(*anative_from_surface)(JNIEnv *, jobject),
                               void (*anative_release)(void *),
                               int (*anative_geometry)(void *, int32_t, int32_t, int32_t),
                               int (*anative_lock)(void *, void *, void *),
                               int (*anative_post)(void *)) {
  g_vm = vm;
  g_from_surface = anative_from_surface;
  g_window_release = anative_release;
  g_window_geometry = anative_geometry;
  g_window_lock = anative_lock;
  g_window_post = anative_post;

  jclass mcl = e->FindClass("android/media/MediaCodecList");
  jclass mc = e->FindClass("android/media/MediaCodec");
  jclass bi = e->FindClass("android/media/MediaCodec$BufferInfo");
  if (!mcl || !mc || !bi) {
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }
  g_mc_class = static_cast<jclass>(e->NewGlobalRef(mc));
  g_bufinfo_class = static_cast<jclass>(e->NewGlobalRef(bi));
  g_mc_context_field = e->GetFieldID(mc, "mNativeContext", "J");
  g_mc_post_event = e->GetMethodID(mc, "postEventFromNative", "(IIILjava/lang/Object;)V");
  g_bi_offset = e->GetFieldID(bi, "offset", "I");
  g_bi_size = e->GetFieldID(bi, "size", "I");
  g_bi_pts = e->GetFieldID(bi, "presentationTimeUs", "J");
  g_bi_flags = e->GetFieldID(bi, "flags", "I");
  if (!g_mc_context_field || !g_bi_offset) {
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }

  static const JNINativeMethod mcl_methods[] = {
      {(char *)"native_init", (char *)"()V", (void *)jni_mcl_init},
      {(char *)"native_getCodecCount", (char *)"()I", (void *)jni_mcl_count},
      {(char *)"getCodecName", (char *)"(I)Ljava/lang/String;", (void *)jni_mcl_name},
      {(char *)"isEncoder", (char *)"(I)Z", (void *)jni_mcl_is_encoder},
      {(char *)"getSupportedTypes", (char *)"(I)[Ljava/lang/String;", (void *)jni_mcl_types},
      {(char *)"getCodecCapabilities",
       (char *)"(ILjava/lang/String;)Landroid/media/MediaCodecInfo$CodecCapabilities;",
       (void *)jni_mcl_caps},
      {(char *)"native_getGlobalSettings", (char *)"()Ljava/util/Map;",
       (void *)jni_mcl_global_settings},
      {(char *)"findCodecByName", (char *)"(Ljava/lang/String;)I", (void *)jni_mcl_find_by_name},
  };
  if (e->RegisterNatives(mcl, mcl_methods, sizeof(mcl_methods) / sizeof(mcl_methods[0])) < 0) {
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }

  static const JNINativeMethod mc_methods[] = {
      {(char *)"native_init", (char *)"()V", (void *)jni_mc_init},
      {(char *)"native_setup", (char *)"(Ljava/lang/String;ZZ)V", (void *)jni_mc_setup},
      {(char *)"native_reset", (char *)"()V", (void *)jni_mc_reset},
      {(char *)"native_release", (char *)"()V", (void *)jni_mc_release},
      {(char *)"native_finalize", (char *)"()V", (void *)jni_mc_release},
      {(char *)"native_setSurface", (char *)"(Landroid/view/Surface;)V", (void *)jni_mc_set_surface},
      {(char *)"native_setInputSurface", (char *)"(Landroid/view/Surface;)V", (void *)jni_mc_noop_surf},
      {(char *)"native_createPersistentInputSurface",
       (char *)"()Landroid/media/MediaCodec$PersistentSurface;", (void *)jni_mc_null_static},
      {(char *)"native_releasePersistentInputSurface", (char *)"(Landroid/view/Surface;)V",
       (void *)jni_mc_noop_static_surf},
      {(char *)"createInputSurface", (char *)"()Landroid/view/Surface;", (void *)jni_mc_null_obj},
      {(char *)"native_setCallback", (char *)"(Landroid/media/MediaCodec$Callback;)V",
       (void *)jni_mc_set_callback},
      {(char *)"native_configure",
       (char *)"([Ljava/lang/String;[Ljava/lang/Object;Landroid/view/Surface;Landroid/media/MediaCrypto;Landroid/os/IHwBinder;I)V",
       (void *)jni_mc_configure},
      {(char *)"native_start", (char *)"()V", (void *)jni_mc_start},
      {(char *)"native_stop", (char *)"()V", (void *)jni_mc_stop},
      {(char *)"native_flush", (char *)"()V", (void *)jni_mc_flush},
      {(char *)"native_queueInputBuffer", (char *)"(IIIJI)V", (void *)jni_mc_queue_input},
      {(char *)"native_queueSecureInputBuffer",
       (char *)"(IILandroid/media/MediaCodec$CryptoInfo;JI)V", (void *)jni_mc_queue_secure},
      {(char *)"native_dequeueInputBuffer", (char *)"(J)I", (void *)jni_mc_dequeue_input},
      {(char *)"native_dequeueOutputBuffer", (char *)"(Landroid/media/MediaCodec$BufferInfo;J)I",
       (void *)jni_mc_dequeue_output},
      {(char *)"releaseOutputBuffer", (char *)"(IZZJ)V", (void *)jni_mc_release_output},
      {(char *)"signalEndOfInputStream", (char *)"()V", (void *)jni_mc_signal_eos},
      {(char *)"getFormatNative", (char *)"(Z)Ljava/util/Map;", (void *)jni_mc_get_format},
      {(char *)"getOutputFormatNative", (char *)"(I)Ljava/util/Map;", (void *)jni_mc_get_out_format},
      {(char *)"setVideoScalingMode", (char *)"(I)V", (void *)jni_mc_noop_int},
      {(char *)"getName", (char *)"()Ljava/lang/String;", (void *)jni_mc_get_name},
      {(char *)"native_getMetrics", (char *)"()Landroid/os/PersistableBundle;",
       (void *)jni_mc_null_obj},
      {(char *)"native_enableOnFrameRenderedListener", (char *)"(Z)V", (void *)jni_mc_noop_bool},
      {(char *)"setParameters", (char *)"([Ljava/lang/String;[Ljava/lang/Object;)V",
       (void *)jni_mc_set_params},
      {(char *)"getOwnCodecInfo", (char *)"()Landroid/media/MediaCodecInfo;",
       (void *)jni_mc_get_own_info},
      {(char *)"getBuffers", (char *)"(Z)[Ljava/nio/ByteBuffer;", (void *)jni_mc_get_buffers},
      {(char *)"getBuffer", (char *)"(ZI)Ljava/nio/ByteBuffer;", (void *)jni_mc_get_buffer},
      {(char *)"getImage", (char *)"(ZI)Landroid/media/Image;", (void *)jni_mc_null_img},
  };
  if (e->RegisterNatives(mc, mc_methods, sizeof(mc_methods) / sizeof(mc_methods[0])) < 0) {
    if (e->ExceptionCheck()) e->ExceptionClear();
    return false;
  }

  (void)cached_inventory();
  return true;
}

extern "C" JNIEXPORT jstring JNICALL Java_SdMediaCodec_nativeProbeSummary(JNIEnv *e, jclass) {
  std::string json = sd_codec_inventory_json();
  return e->NewStringUTF(json.c_str());
}

// ---------------------------------------------------------------------------
// Exported C NDK AMediaCodec bridge symbols (for Bionic libmediandk callers)
// ---------------------------------------------------------------------------
extern "C" {
struct SdNdkMediaFormat {
  std::string mime;
  int width = 0;
  int height = 0;
  int sample_rate = 44100;
  int channels = 2;
  std::vector<uint8_t> csd0;
  std::vector<uint8_t> csd1;
};

void *sd_AMediaFormat_new(void) { return new SdNdkMediaFormat(); }
void sd_AMediaFormat_delete(void *f) { delete static_cast<SdNdkMediaFormat *>(f); }
void sd_AMediaFormat_setString(void *f, const char *k, const char *v) {
  if (f && k && v && strcmp(k, "mime") == 0) static_cast<SdNdkMediaFormat *>(f)->mime = v;
}
void sd_AMediaFormat_setInt32(void *f, const char *k, int32_t v) {
  auto *mf = static_cast<SdNdkMediaFormat *>(f);
  if (!mf || !k) return;
  if (strcmp(k, "width") == 0) mf->width = v;
  else if (strcmp(k, "height") == 0) mf->height = v;
  else if (strcmp(k, "sample-rate") == 0) mf->sample_rate = v;
  else if (strcmp(k, "channel-count") == 0) mf->channels = v;
}
void sd_AMediaFormat_setBuffer(void *f, const char *k, const void *data, size_t size) {
  auto *mf = static_cast<SdNdkMediaFormat *>(f);
  if (!mf || !k || !data || !size) return;
  const auto *p = static_cast<const uint8_t *>(data);
  if (strcmp(k, "csd-0") == 0) mf->csd0.assign(p, p + size);
  else if (strcmp(k, "csd-1") == 0) mf->csd1.assign(p, p + size);
}
void *sd_AMediaCodec_createDecoderByType(const char *mime) {
  return sd_codec_session_create(mime, true, false);
}
void *sd_AMediaCodec_createEncoderByType(const char *mime) {
  return sd_codec_session_create(mime, true, true);
}
void *sd_AMediaCodec_createCodecByName(const char *name) {
  return sd_codec_session_create(name, false, false);
}
int sd_AMediaCodec_delete(void *c) {
  sd_codec_session_destroy(static_cast<SdCodecSession *>(c));
  return 0;
}
int sd_AMediaCodec_configure(void *c, const void *fmt, void *surface, void *, uint32_t flags) {
  const auto *mf = static_cast<const SdNdkMediaFormat *>(fmt);
  return sd_codec_session_configure(
      static_cast<SdCodecSession *>(c), mf ? mf->mime.c_str() : nullptr,
      mf ? mf->width : 0, mf ? mf->height : 0,
      mf ? mf->sample_rate : 44100, mf ? mf->channels : 2,
      mf ? mf->csd0.data() : nullptr, mf ? mf->csd0.size() : 0,
      mf ? mf->csd1.data() : nullptr, mf ? mf->csd1.size() : 0, surface, flags);
}
int sd_AMediaCodec_start(void *c) { return sd_codec_session_start(static_cast<SdCodecSession *>(c)); }
int sd_AMediaCodec_stop(void *c) { return sd_codec_session_stop(static_cast<SdCodecSession *>(c)); }
int sd_AMediaCodec_flush(void *c) { return sd_codec_session_flush(static_cast<SdCodecSession *>(c)); }
ssize_t sd_AMediaCodec_dequeueInputBuffer(void *c, int64_t timeout_us) {
  return sd_codec_session_dequeue_input(static_cast<SdCodecSession *>(c), timeout_us);
}
uint8_t *sd_AMediaCodec_getInputBuffer(void *c, size_t idx, size_t *out_size) {
  return sd_codec_session_input_buffer(static_cast<SdCodecSession *>(c), static_cast<int>(idx), out_size);
}
int sd_AMediaCodec_queueInputBuffer(void *c, size_t idx, size_t offset, size_t size,
                                    uint64_t pts_us, uint32_t flags) {
  return sd_codec_session_queue_input(static_cast<SdCodecSession *>(c), static_cast<int>(idx),
                                      offset, size, static_cast<int64_t>(pts_us), flags);
}
ssize_t sd_AMediaCodec_dequeueOutputBuffer(void *c, SdCodecBufferInfo *info, int64_t timeout_us) {
  return sd_codec_session_dequeue_output(static_cast<SdCodecSession *>(c), info, timeout_us);
}
uint8_t *sd_AMediaCodec_getOutputBuffer(void *c, size_t idx, size_t *out_size) {
  return sd_codec_session_output_buffer(static_cast<SdCodecSession *>(c), static_cast<int>(idx), out_size);
}
int sd_AMediaCodec_releaseOutputBuffer(void *c, size_t idx, bool render) {
  return sd_codec_session_release_output(static_cast<SdCodecSession *>(c), static_cast<int>(idx), render);
}

// Incomplete #3: Bionic NDK libmediandk.so symbol aliases for third-party native video SDKs.
void *bionic_AMediaFormat_new(void) { return sd_AMediaFormat_new(); }
int bionic_AMediaFormat_delete(void *f) { sd_AMediaFormat_delete(f); return 0; }
void bionic_AMediaFormat_setString(void *f, const char *k, const char *v) { sd_AMediaFormat_setString(f, k, v); }
void bionic_AMediaFormat_setInt32(void *f, const char *k, int32_t v) { sd_AMediaFormat_setInt32(f, k, v); }
void bionic_AMediaFormat_setBuffer(void *f, const char *k, const void *d, size_t sz) { sd_AMediaFormat_setBuffer(f, k, d, sz); }
bool bionic_AMediaFormat_getInt32(void *f, const char *k, int32_t *out) {
  const auto *mf = static_cast<const SdNdkMediaFormat *>(f);
  if (!mf || !k || !out) return false;
  if (strcmp(k, "width") == 0) { *out = mf->width; return true; }
  if (strcmp(k, "height") == 0) { *out = mf->height; return true; }
  if (strcmp(k, "sample-rate") == 0) { *out = mf->sample_rate; return true; }
  if (strcmp(k, "channel-count") == 0) { *out = mf->channels; return true; }
  return false;
}
bool bionic_AMediaFormat_getString(void *f, const char *k, const char **out) {
  const auto *mf = static_cast<const SdNdkMediaFormat *>(f);
  if (!mf || !k || !out) return false;
  if (strcmp(k, "mime") == 0) { *out = mf->mime.c_str(); return true; }
  return false;
}
void *bionic_AMediaCodec_createDecoderByType(const char *mime) { return sd_AMediaCodec_createDecoderByType(mime); }
void *bionic_AMediaCodec_createEncoderByType(const char *mime) { return sd_AMediaCodec_createEncoderByType(mime); }
void *bionic_AMediaCodec_createCodecByName(const char *name) { return sd_AMediaCodec_createCodecByName(name); }
int bionic_AMediaCodec_delete(void *c) { return sd_AMediaCodec_delete(c); }
int bionic_AMediaCodec_configure(void *c, const void *fmt, void *surface, void *crypto, uint32_t flags) {
  return sd_AMediaCodec_configure(c, fmt, surface, crypto, flags);
}
int bionic_AMediaCodec_start(void *c) { return sd_AMediaCodec_start(c); }
int bionic_AMediaCodec_stop(void *c) { return sd_AMediaCodec_stop(c); }
int bionic_AMediaCodec_flush(void *c) { return sd_AMediaCodec_flush(c); }
ssize_t bionic_AMediaCodec_dequeueInputBuffer(void *c, int64_t t) { return sd_AMediaCodec_dequeueInputBuffer(c, t); }
uint8_t *bionic_AMediaCodec_getInputBuffer(void *c, size_t idx, size_t *sz) { return sd_AMediaCodec_getInputBuffer(c, idx, sz); }
int bionic_AMediaCodec_queueInputBuffer(void *c, size_t idx, size_t off, size_t sz, uint64_t pts, uint32_t flags) {
  return sd_AMediaCodec_queueInputBuffer(c, idx, off, sz, pts, flags);
}
ssize_t bionic_AMediaCodec_dequeueOutputBuffer(void *c, SdCodecBufferInfo *info, int64_t t) {
  return sd_AMediaCodec_dequeueOutputBuffer(c, info, t);
}
uint8_t *bionic_AMediaCodec_getOutputBuffer(void *c, size_t idx, size_t *sz) { return sd_AMediaCodec_getOutputBuffer(c, idx, sz); }
int bionic_AMediaCodec_releaseOutputBuffer(void *c, size_t idx, bool render) { return sd_AMediaCodec_releaseOutputBuffer(c, idx, render); }
void *bionic_AMediaCodec_getOutputFormat(void *c) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s) return nullptr;
  auto *mf = new SdNdkMediaFormat();
  int w = 0, h = 0, st = 0, cf = 21, sr = 44100, ch = 2;
  sd_codec_session_output_format(s, &w, &h, &st, &cf, &sr, &ch);
  mf->mime = s->desc.is_video ? "video/raw" : "audio/raw";
  mf->width = w;
  mf->height = h;
  mf->sample_rate = sr;
  mf->channels = ch;
  return mf;
}
}
