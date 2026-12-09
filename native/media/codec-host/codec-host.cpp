#include "codec-backend.h"
#include "ndk-media-format.hpp"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>

#include <cerrno>
#include <dlfcn.h>
#include <sys/resource.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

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
static void (*g_window_acquire)(void *) = nullptr;
static void (*g_window_release)(void *) = nullptr;
static int (*g_window_geometry)(void *, int32_t, int32_t, int32_t) = nullptr;
static int (*g_window_lock)(void *, void *, void *) = nullptr;
static int (*g_window_post)(void *) = nullptr;

// Ensure ANativeWindow hooks are available even if NDK AMediaCodec is invoked
// before Java SdMediaPlayer.nativeInstall() runs.
static void ensure_window_hooks() {
  if (g_window_geometry && g_window_lock && g_window_post && g_window_release && g_window_acquire) {
    return;
  }
  static std::once_flag once;
  std::call_once(once, []() {
    void *linker = dlopen("libdl_bio.so.0", RTLD_NOW | RTLD_GLOBAL);
    auto bio_open = linker ? reinterpret_cast<void *(*)(const char *, int)>(dlsym(linker, "bionic_dlopen")) : nullptr;
    auto bio_sym = linker ? reinterpret_cast<void *(*)(void *, const char *)>(dlsym(linker, "bionic_dlsym")) : nullptr;
    const char *root = getenv("ANDROID_ROOT");
    if (bio_open && bio_sym && root && *root) {
      char path[1024];
      snprintf(path, sizeof(path), "%s/android-libs/libandroid.so", root);
      void *lib = bio_open(path, RTLD_NOW);
      if (lib) {
        if (!g_window_acquire) g_window_acquire = reinterpret_cast<void (*)(void *)>(bio_sym(lib, "ANativeWindow_acquire"));
        if (!g_window_release) g_window_release = reinterpret_cast<void (*)(void *)>(bio_sym(lib, "ANativeWindow_release"));
        if (!g_window_geometry) g_window_geometry = reinterpret_cast<int (*)(void *, int32_t, int32_t, int32_t)>(bio_sym(lib, "ANativeWindow_setBuffersGeometry"));
        if (!g_window_lock) g_window_lock = reinterpret_cast<int (*)(void *, void *, void *)>(bio_sym(lib, "ANativeWindow_lock"));
        if (!g_window_post) g_window_post = reinterpret_cast<int (*)(void *)>(bio_sym(lib, "ANativeWindow_unlockAndPost"));
      }
    }
  });
}

// SurfaceTexture's ANativeWindow_unlockAndPost invokes JNISurfaceTextureContext::onFrameAvailable
// which requires the calling native thread (e.g. Unity's AndroidVideoMedia worker) to be attached
// to ART's JavaVM. Attach once per native thread as daemon, identical to player-host.cpp.
struct CodecSurfaceEnv {
  JNIEnv *env = nullptr;
  bool attached = false;
  CodecSurfaceEnv() {
    if (g_vm && g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
      attached = (g_vm->AttachCurrentThreadAsDaemon(reinterpret_cast<void **>(&env), nullptr) == JNI_OK);
    }
  }
  ~CodecSurfaceEnv() {
    if (attached && g_vm) {
      g_vm->DetachCurrentThread();
    }
  }
};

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

static bool gst_factory_accepts_caps(const char *factory_name, const char *caps_str) {
  if (!factory_name || !*factory_name || !caps_str || !*caps_str || !gst_ready()) return false;
  GstElementFactory *f = gst_element_factory_find(factory_name);
  if (!f) return false;
  GstCaps *caps = gst_caps_from_string(caps_str);
  bool ok = false;
  if (caps) {
    ok = gst_element_factory_can_sink_any_caps(f, caps) != FALSE;
    gst_caps_unref(caps);
  }
  gst_object_unref(f);
  return ok;
}

static bool has_hybris_egl_host() {
  static int cached = -1;
  if (cached >= 0) return cached != 0;
  bool found = (dlsym(RTLD_DEFAULT, "hybris_egl_interface") != nullptr);
  if (!found) {
    // Check an already-loaded libEGL.so.1 (loaded RTLD_LOCAL by runtime-egl-host.c).
    void *egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
    if (egl) {
      found = (dlsym(egl, "hybris_egl_interface") != nullptr);
      dlclose(egl);
    }
  }
  if (!found) {
    // During framework startup (SdMediaPlayer.installBackend()), libEGL.so.1 is
    // not loaded yet. Detect libhybris Sailfish OS hosts without prematurely
    // dlopen()ing libEGL in headless services, and never misclassify Marble
    // (Mesa Zink with /marble-gpu or /run/marble-droidmedia/codec).
    bool is_marble_mesa = access("/marble-gpu/lib/libEGL.so.1", F_OK) == 0 ||
                          access("/run/marble-droidmedia/codec", F_OK) == 0;
    found = !is_marble_mesa &&
            (access("/usr/lib64/libhybris-eglplatformcommon.so.1", F_OK) == 0 ||
             access("/usr/lib/libhybris-eglplatformcommon.so.1", F_OK) == 0 ||
             access("/usr/lib64/libhybris-common.so.1", F_OK) == 0 ||
             access("/usr/lib/libhybris-common.so.1", F_OK) == 0);
  }
  cached = found ? 1 : 0;
  return found;
}

static bool has_marble_codec_broker() {
  return !has_hybris_egl_host() && access("/run/marble-droidmedia/codec", F_OK) == 0;
}

static bool has_marble_hw_vidc() {
  return has_marble_codec_broker() && access("/dev/video32", R_OK | W_OK) == 0;
}

static bool has_hybris_hw_vdec() {
  return has_hybris_egl_host() &&
         access("/dev/video32", F_OK) == 0 &&
         (access("/system/bin/minimediaservice", F_OK) == 0 ||
          access("/usr/libexec/droid-hybris/system/bin/minimediaservice", F_OK) == 0);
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
                                       bool is_adts,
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
    if (is_adts) {
      oss << "audio/mpeg,mpegversion=4,stream-format=adts";
      if (csd_embedded) *csd_embedded = true;
    } else {
      oss << "audio/mpeg,mpegversion=4,stream-format=raw";
      if (sample_rate > 0) oss << ",rate=" << sample_rate;
      if (channels > 0) oss << ",channels=" << channels;
      if (!csd.empty()) {
        oss << ",codec_data=(buffer)" << bytes_to_hex(csd);
        if (csd_embedded) *csd_embedded = true;
      }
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
  if (mime == "audio/flac") {
    return "audio/x-flac";
  }
  return "";
}

static std::string software_fallback_factory(const std::string &mime) {
  if (mime == "video/avc") {
    if (has_gst_factory("avdec_h264")) return "avdec_h264";
    if (has_gst_factory("openh264dec")) return "openh264dec";
  } else if (mime == "video/hevc") {
    if (has_gst_factory("avdec_h265")) return "avdec_h265";
    if (has_gst_factory("de265dec")) return "de265dec";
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
    if (has_gst_factory("mpg123audiodec")) return "mpg123audiodec";
  } else if (mime == "audio/opus") {
    if (has_gst_factory("opusdec")) return "opusdec";
    if (has_gst_factory("avdec_opus")) return "avdec_opus";
  } else if (mime == "audio/flac") {
    if (has_gst_factory("flacdec")) return "flacdec";
    if (has_gst_factory("avdec_flac")) return "avdec_flac";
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
  bool is_adts = false;
  void *window = nullptr;
  int last_geom_w = 0;
  int last_geom_h = 0;
  std::atomic<uint64_t> surface_frames{0};
  std::string active_factory;

  std::mutex lock;
  std::mutex surface_lock;
  std::condition_variable input_cv;
  std::condition_variable output_cv;
  std::condition_variable space_cv;
  bool started = false;
  bool stopping = false;
  bool flushing = false;
  size_t appsrc_queued = 0;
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
      if (GstBus *bus = gst_element_get_bus(pipeline)) {
        gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
        gst_object_unref(bus);
      }
      gst_element_set_state(pipeline, GST_STATE_NULL);
      gst_object_unref(pipeline);
      pipeline = nullptr;
      appsrc = nullptr;
      appsink = nullptr;
    }
    std::lock_guard<std::mutex> g(lock);
    stopping = false;
    flushing = false;
    appsrc_queued = 0;
    ready_frames.clear();
    for (auto &f : output_slot_frames) f = OutputFrame();
    std::fill(input_owned_by_client.begin(), input_owned_by_client.end(), false);
    std::fill(output_owned_by_client.begin(), output_owned_by_client.end(), false);
    std::fill(output_slot_sizes.begin(), output_slot_sizes.end(), 0);
  }
};

static void post_async_input_available(SdCodecSession *s);
static void post_async_output_available(SdCodecSession *s);

static inline size_t max_ready_frames_for(const SdCodecSession *s) {
  // Cap Surface-mode video queue at 4 frames (~133ms at 30fps) so 1080p
  // software/hardware video streams don't pin 38MB+ RAM or burst CPU on start.
  return (s && s->desc.is_video && s->window) ? 4 : 16;
}

static GstBusSyncReply on_sw_video_bus_sync(GstBus *, GstMessage *msg, gpointer) {
  if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_STREAM_STATUS) {
    GstStreamStatusType type{};
    GstElement *owner = nullptr;
    gst_message_parse_stream_status(msg, &type, &owner);
    if (type == GST_STREAM_STATUS_TYPE_ENTER) {
      // Run software video decode streaming threads (and any libavcodec worker
      // threads they spawn) at nice +2 so they never preempt UI/render threads.
      (void)setpriority(PRIO_PROCESS, 0, 2);
    }
    return GST_BUS_DROP;
  }
  return GST_BUS_PASS;
}

static GstPadProbeReturn on_appsrc_pad_buffer(GstPad *, GstPadProbeInfo *, gpointer user_data) {
  auto *s = static_cast<SdCodecSession *>(user_data);
  bool notify_async = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->appsrc_queued > 0) --s->appsrc_queued;
    notify_async = s->async_callback && !s->eos_pushed && !s->flushing && !s->stopping &&
                   s->started && s->appsrc_queued < 16 && s->ready_frames.size() < max_ready_frames_for(s);
  }
  s->input_cv.notify_one();
  if (notify_async) post_async_input_available(s);
  return GST_PAD_PROBE_OK;
}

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
    const GstStructure *ast = gst_caps_get_structure(caps, 0);
    if (ast) {
      gint sr = 0, ch = 0;
      if (gst_structure_get_int(ast, "rate", &sr) && sr > 0) frame.width = sr;
      if (gst_structure_get_int(ast, "channels", &ch) && ch > 0) frame.height = ch;
    }
  }
  if (!kept_sample) {
    gst_sample_unref(sample);
  }

  bool async_cb = false;
  {
    std::unique_lock<std::mutex> g(s->lock);
    // Backpressure instead of silently dropping decoded frames (P1-6).
    // Wake immediately on stopping OR flushing so flush_start/flush_stop never
    // AB-BA deadlocks with GStreamer's pad STREAM_LOCK.
    // Cap Surface-mode video queue at 12 frames (~400ms at 30fps) so 1080p
    // streams don't pin excessive RAM on 3-4GB devices.
    const size_t max_ready = max_ready_frames_for(s);
    s->space_cv.wait(g, [&]() {
      return s->stopping || s->flushing || !s->started || s->ready_frames.size() < max_ready;
    });
    if (s->stopping || s->flushing || !s->started) return GST_FLOW_FLUSHING;
    if (s->desc.is_video && !s->desc.is_encoder && frame.width > 0 && frame.height > 0 &&
        (frame.width != s->out_width || frame.height != s->out_height)) {
      s->out_width = frame.width;
      s->out_height = frame.height;
      s->out_stride = frame.stride;
      s->format_changed_pending = true;
    } else if (!s->desc.is_video && !s->desc.is_encoder && frame.width > 0 && frame.height > 0 &&
               (frame.width != s->sample_rate || frame.height != s->channels || s->out_width == 0)) {
      s->sample_rate = frame.width;
      s->channels = frame.height;
      s->out_width = frame.width;
      s->out_height = frame.height;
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
    if (s->stopping || s->flushing || !s->started) return;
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
    const char *gst_caps_probe;
    const char *v4l2_dec;
    const char *v4l2_sl_dec;
    const char *sw_dec_primary;
    const char *sw_dec_alt;
    bool is_video;
  };
  static const Spec kDecoders[] = {
      {"video/avc", "avc", "h264parse", "video/x-h264", "v4l2h264dec", "v4l2slh264dec", "avdec_h264", "openh264dec", true},
      {"video/hevc", "hevc", "h265parse", "video/x-h265", "v4l2h265dec", "v4l2slh265dec", "avdec_h265", "de265dec", true},
      {"video/x-vnd.on2.vp8", "vp8", "", "video/x-vp8", "v4l2vp8dec", "v4l2slvp8dec", "vp8dec", "avdec_vp8", true},
      {"video/x-vnd.on2.vp9", "vp9", "", "video/x-vp9", "v4l2vp9dec", "v4l2slvp9dec", "vp9dec", "avdec_vp9", true},
      {"video/mp4v-es", "mpeg4", "mpeg4videoparse", "video/mpeg,mpegversion=4", "v4l2mpeg4dec", "", "avdec_mpeg4", "", true},
      {"audio/mp4a-latm", "aac", "aacparse", "audio/mpeg,mpegversion=4", "", "", "avdec_aac", "", false},
      {"audio/mpeg", "mp3", "mpegaudioparse", "audio/mpeg,mpegversion=1,layer=3", "", "", "avdec_mp3", "mpg123audiodec", false},
      {"audio/opus", "opus", "opusparse", "audio/x-opus", "", "", "opusdec", "avdec_opus", false},
      {"audio/flac", "flac", "flacparse", "audio/x-flac", "", "", "flacdec", "avdec_flac", false},
  };

  // On libhybris Sailfish OS hosts with minimediaservice + kernel VIDC
  // (/dev/video32), droidvdec is safe in-process because codec-host always
  // negotiates plain CPU video/x-raw (I420) caps and never touches EGL or
  // DroidMediaQueueBuffer. Keep audio on in-process avdec_aac (faster, no
  // Binder IPC or OMX instance cap) unless explicitly opted in or on Marble.
  // Set SAILDROID_CODEC_ENABLE_DROID=0 or SAILDROID_CODEC_FORCE_SOFTWARE=1 to disable.
  const char *enable_droid = getenv("SAILDROID_CODEC_ENABLE_DROID");
  bool explicit_droid = enable_droid && strcmp(enable_droid, "1") == 0;
  bool disable_droid = enable_droid && strcmp(enable_droid, "0") == 0;
  bool marble_broker = !disable_droid && has_marble_codec_broker();
  bool marble_hw_vidc = marble_broker && has_marble_hw_vidc();
  bool hybris_hw_vdec = !disable_droid && has_hybris_hw_vdec();
  bool allow_droid_vdec_hw = allow_hw && (explicit_droid || marble_hw_vidc || hybris_hw_vdec);
  bool allow_droid_venc_hw = allow_hw && (explicit_droid || marble_hw_vidc);
  bool allow_droid_adec = allow_hw && (explicit_droid || marble_broker);
  bool allow_droid_broker = allow_hw && marble_broker && !marble_hw_vidc;
  bool has_droid_vdec_hw = allow_droid_vdec_hw && has_gst_factory("droidvdec");
  bool has_droid_vdec_broker = allow_droid_broker && has_gst_factory("droidvdec");
  bool has_droid_venc_hw = allow_droid_venc_hw && has_gst_factory("droidvenc") &&
                           (explicit_droid || access("/dev/video33", R_OK | W_OK) == 0);
  bool has_droid_venc_broker = allow_droid_broker && has_gst_factory("droidvenc");
  bool has_droid_adec = allow_droid_adec && has_gst_factory("droidadec");
  bool has_droid_aenc = (allow_droid_venc_hw || allow_droid_broker) && has_gst_factory("droidaenc");
  bool any_v4l2 = false;

  for (const auto &sp : kDecoders) {
    std::string parser = has_gst_factory(sp.parser) ? sp.parser : "";
    if (sp.is_video) {
      bool droid_supports = (has_droid_vdec_hw || has_droid_vdec_broker) &&
                            gst_factory_accepts_caps("droidvdec", sp.gst_caps_probe);
      // Marble's software-only broker delegates to host libavcodec, which may lack
      // HEVC; only advertise droidvdec for HEVC when HW VIDC is active or explicit.
      if (has_droid_vdec_broker && !has_droid_vdec_hw && strcmp(sp.mime, "video/hevc") == 0) {
        droid_supports = false;
      }

      if (has_droid_vdec_hw && droid_supports) {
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
      // On Marble without HW VIDC, expose the isolated broker after in-process NEON
      // libav (avdec_h264 is ~2.5x faster without socket copy), using Android's
      // software C2 prefix (c2.android.*) so players never rank the software socket
      // broker as a hardware decoder ahead of in-process NEON decoders.
      if (has_droid_vdec_broker && droid_supports) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string("c2.android.marble.") + sp.short_name + ".decoder",
            sp.mime, "droidvdec", parser, "marble-droid", false, false, true});
        inv.sw_video_decoders++;
      }
    } else {
      if (has_droid_adec && strcmp(sp.mime, "audio/mp4a-latm") == 0) {
        inv.codecs.push_back(SdCodecDescriptor{
            std::string(has_droid_vdec_hw ? "c2.saildroid." : "c2.android.marble.") + sp.short_name + ".decoder",
            sp.mime, "droidadec", parser, has_droid_vdec_hw ? "gst-droid" : "marble-droid",
            false, has_droid_vdec_hw, false});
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

  // Video encoder discovery (H.264, VP9, MPEG4)
  if (has_droid_venc_hw) {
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
  }
  const char *sw_h264_enc = nullptr;
  if (has_gst_factory("x264enc")) sw_h264_enc = "x264enc";
  else if (has_gst_factory("openh264enc")) sw_h264_enc = "openh264enc";
  else if (has_gst_factory("marbleopenh264enc")) sw_h264_enc = "marbleopenh264enc";
  else if (has_gst_factory("marbleh264enc")) sw_h264_enc = "marbleh264enc";
  if (sw_h264_enc) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.h264.encoder", "video/avc", sw_h264_enc,
        has_gst_factory("h264parse") ? "h264parse" : "",
        "software", true, false, true});
  }
  if (has_gst_factory("vp9enc")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.vp9.encoder", "video/x-vnd.on2.vp9", "vp9enc", "",
        "software", true, false, true});
  } else if (has_droid_venc_broker) {
    inv.codecs.push_back(SdCodecDescriptor{
        "c2.saildroid.vp9.encoder", "video/x-vnd.on2.vp9", "droidvenc", "",
        "marble-droid", true, false, true});
  }
  if (has_gst_factory("avenc_mpeg4")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.mpeg4.encoder", "video/mp4v-es", "avenc_mpeg4",
        has_gst_factory("mpeg4videoparse") ? "mpeg4videoparse" : "",
        "software", true, false, true});
  }
  // Audio encoder discovery (AAC, Opus)
  if (has_gst_factory("avenc_aac")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.aac.encoder", "audio/mp4a-latm", "avenc_aac",
        has_gst_factory("aacparse") ? "aacparse" : "",
        "software", true, false, false});
  } else if (has_droid_aenc) {
    inv.codecs.push_back(SdCodecDescriptor{
        "c2.saildroid.aac.encoder", "audio/mp4a-latm", "droidaenc",
        has_gst_factory("aacparse") ? "aacparse" : "",
        "marble-droid", true, false, false});
  }
  if (has_gst_factory("opusenc") || has_gst_factory("avenc_opus")) {
    inv.codecs.push_back(SdCodecDescriptor{
        "OMX.google.opus.encoder", "audio/opus",
        has_gst_factory("opusenc") ? "opusenc" : "avenc_opus", "",
        "software", true, false, false});
  }

  if (has_droid_vdec_hw) inv.active_tier = "gst-droid";
  else if (any_v4l2) inv.active_tier = "v4l2";
  else if (has_droid_vdec_broker) inv.active_tier = "marble-hybrid";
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
    if (s->desc.is_video) {
      int enc_w = s->width > 0 ? s->width : 640;
      int enc_h = s->height > 0 ? s->height : 480;
      unsigned vc_threads = std::thread::hardware_concurrency() >= 6 ? 4 : 2;
      desc << "appsrc name=src is-live=false format=time block=false max-bytes=0"
           << " caps=\"video/x-raw,format=NV12,width=" << enc_w
           << ",height=" << enc_h << ",framerate=30/1\""
           << " ! videoconvert n-threads=" << vc_threads << " ! " << factory_name;
      if (factory_name == "x264enc") {
        desc << " tune=zerolatency byte-stream=true";
      } else if (factory_name == "marbleopenh264enc" || factory_name == "marbleh264enc") {
        desc << " ! video/x-h264,stream-format=byte-stream,alignment=au";
      } else if (factory_name == "droidvenc" && s->mime == "video/x-vnd.on2.vp9") {
        desc << " ! video/x-vp9";
      }
      if (!s->desc.gst_parser.empty() && has_gst_factory(s->desc.gst_parser.c_str())) {
        desc << " ! " << s->desc.gst_parser;
      }
      desc << " ! appsink name=sink sync=false emit-signals=false drop=false max-buffers=8";
    } else {
      int rate = s->sample_rate > 0 ? s->sample_rate : 44100;
      int ch = s->channels > 0 ? s->channels : 2;
      desc << "appsrc name=src is-live=false format=time block=false max-bytes=0"
           << " caps=\"audio/x-raw,format=S16LE,layout=interleaved,rate=" << rate
           << ",channels=" << ch << "\""
           << " ! audioconvert ! " << factory_name;
      if (!s->desc.gst_parser.empty() && has_gst_factory(s->desc.gst_parser.c_str())) {
        desc << " ! " << s->desc.gst_parser;
      }
      desc << " ! appsink name=sink sync=false emit-signals=false drop=false max-buffers=8";
    }
  } else {
    std::string in_caps_str =
        input_caps_for_mime(s->mime, s->width, s->height, s->sample_rate, s->channels,
                            s->csd, s->is_adts, &s->csd_in_caps);
    desc << "appsrc name=src is-live=false format=time block=false max-bytes=0";
    if (!in_caps_str.empty()) desc << " caps=\"" << in_caps_str << "\"";
    if (!s->desc.gst_parser.empty() && has_gst_factory(s->desc.gst_parser.c_str())) {
      desc << " ! " << s->desc.gst_parser;
    }
    desc << " ! " << factory_name;
    if (s->desc.is_video && factory_name.rfind("avdec_", 0) == 0) {
      unsigned dec_threads = std::thread::hardware_concurrency() >= 6 ? 3 : 2;
      desc << " max-threads=" << dec_threads;
    }
    if (s->desc.is_video) {
      if (s->window) {
        // Allow native 4:2:0 passthrough from avdec_*/vp8dec/vp9dec so
        // videoconvert enters zero-copy passthrough (eliminating 4 CPU threads
        // and 8.3MB/frame intermediate RGBA allocations on 1080p video). Direct
        // AArch64 NEON conversion into ANativeWindow_Buffer runs only when
        // releaseOutputBuffer(render=true), so dropped frames cost zero CPU.
        // Non-4:2:0 profiles (10-bit/4:2:2/4:4:4) still fall back cleanly.
        unsigned vc_threads = std::thread::hardware_concurrency() >= 6 ? 2 : 1;
        desc << " ! videoconvert n-threads=" << vc_threads
             << " ! video/x-raw,format={I420,NV12,YV12,NV21,RGBA}";
      } else {
        unsigned vc_threads = std::thread::hardware_concurrency() >= 6 ? 4 : 2;
        desc << " ! videoconvert n-threads=" << vc_threads
             << " ! video/x-raw,format=NV12";
      }
    } else {
      desc << " ! audioconvert ! audio/x-raw,format=S16LE,layout=interleaved";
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

  GstPad *srcpad = gst_element_get_static_pad(src, "src");
  if (srcpad) {
    gst_pad_add_probe(srcpad, GST_PAD_PROBE_TYPE_BUFFER, on_appsrc_pad_buffer, s, nullptr);
    gst_object_unref(srcpad);
  }

  const bool is_sw_video =
      s->desc.is_video && (!s->desc.is_hardware || factory_name.rfind("avdec_", 0) == 0);
  if (is_sw_video) {
    if (GstBus *bus = gst_element_get_bus(pipe)) {
      gst_bus_set_sync_handler(bus, on_sw_video_bus_sync, nullptr, nullptr);
      gst_object_unref(bus);
    }
  }

  int saved_nice = 0;
  bool lowered_nice = false;
  if (is_sw_video) {
    errno = 0;
    saved_nice = getpriority(PRIO_PROCESS, 0);
    if (errno == 0 && saved_nice < 2) {
      if (setpriority(PRIO_PROCESS, 0, 2) == 0) {
        lowered_nice = true;
      }
    }
  }
  GstStateChangeReturn rc = gst_element_set_state(pipe, GST_STATE_PLAYING);
  if (lowered_nice) {
    (void)setpriority(PRIO_PROCESS, 0, saved_nice);
  }
  if (rc == GST_STATE_CHANGE_FAILURE) {
    if (GstBus *bus = gst_element_get_bus(pipe)) {
      gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
      gst_object_unref(bus);
    }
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
    s->flushing = false;
    s->appsrc_queued = 0;
    s->eos_pushed = false;
    s->eos_received = false;
    s->csd_sent = s->csd_in_caps;
    s->format_changed_pending = false;
    s->out_width = 0;
    s->out_height = 0;
    // Pre-allocate stable output slot buffers so legacy getOutputBuffers() after start()
    // returns valid ByteBuffers in ByteBuffer mode (P1-6). In Surface mode (s->window != nullptr),
    // Android MediaCodec exposes null output ByteBuffers and renders directly to ANativeWindow.
    if (!s->window) {
      size_t pre_cap = s->desc.is_video
                           ? std::max<size_t>(256 * 1024, static_cast<size_t>(std::max(1, s->width)) *
                                                              static_cast<size_t>(std::max(1, s->height)) * 3 / 2)
                           : 64 * 1024;
      for (int i = 0; i < kNumSlots; ++i) {
        if (s->output_slots[i].size() < pre_cap) s->output_slots[i].resize(pre_cap);
        s->output_slot_sizes[i] = 0;
      }
    } else {
      for (int i = 0; i < kNumSlots; ++i) s->output_slot_sizes[i] = 0;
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
  // Set flushing=true and wake space_cv BEFORE sending flush_start/flush_stop so on_codec_sample
  // (which holds GStreamer's pad STREAM_LOCK) exits space_cv.wait instead of AB-BA deadlocking.
  if (src) {
    {
      std::lock_guard<std::mutex> g(s->lock);
      s->flushing = true;
      s->ready_frames.clear();
    }
    s->space_cv.notify_all();
    s->output_cv.notify_all();
    bool ok = gst_element_send_event(src, gst_event_new_flush_start()) != FALSE &&
              gst_element_send_event(src, gst_event_new_flush_stop(TRUE)) != FALSE;
    gst_object_unref(src);
    if (ok) {
      {
        std::lock_guard<std::mutex> g(s->lock);
        s->flushing = false;
        s->appsrc_queued = 0;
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
    {
      std::lock_guard<std::mutex> g(s->lock);
      s->flushing = false;
    }
  }
  return sd_codec_session_start(s);
}

int sd_codec_session_dequeue_input(SdCodecSession *s, int64_t timeout_us) {
  if (!s) return -22;
  std::unique_lock<std::mutex> g(s->lock);
  auto find_free = [&]() -> int {
    if (s->flushing || s->ready_frames.size() >= max_ready_frames_for(s) || s->appsrc_queued >= 16) return -1;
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

  std::string update_caps_str;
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
    const bool audio_caps_csd = (s->mime == "audio/mp4a-latm" || s->mime == "audio/opus");
    if (is_csd && size > 0) {
      if (!s->csd_in_caps) {
        if (audio_caps_csd) {
          s->csd.assign(slot.begin() + offset, slot.begin() + offset + size);
          bool embedded = false;
          update_caps_str = input_caps_for_mime(
              s->mime, s->width, s->height, s->sample_rate, s->channels,
              s->csd, s->is_adts, &embedded);
          if (!update_caps_str.empty() && embedded) {
            s->csd_in_caps = true;
            s->csd_sent = true;
          }
        } else {
          s->csd.insert(s->csd.end(), slot.begin() + offset, slot.begin() + offset + size);
          s->csd_sent = false;
        }
      }
    } else if (size > 0) {
      if (s->mime == "audio/mp4a-latm" && !s->is_adts && !s->csd_in_caps && s->csd.empty() &&
          size >= 7 && slot[offset] == 0xFF && (slot[offset + 1] & 0xF0) == 0xF0) {
        s->is_adts = true;
        bool embedded = false;
        update_caps_str = input_caps_for_mime(
            s->mime, s->width, s->height, s->sample_rate, s->channels,
            s->csd, true, &embedded);
        s->csd_in_caps = embedded;
        s->csd_sent = true;
      }
      if (!s->csd_in_caps && !s->csd_sent && !s->csd.empty() && !audio_caps_csd) {
        payload.insert(payload.end(), s->csd.begin(), s->csd.end());
        s->csd_sent = true;
      }
      payload.insert(payload.end(), slot.begin() + offset, slot.begin() + offset + size);
    }
    if (!payload.empty()) {
      ++s->appsrc_queued;
    }
    s->input_owned_by_client[idx] = false;
    async_cb = s->async_callback && !send_eos;
  }
  s->input_cv.notify_one();

  if (!update_caps_str.empty()) {
    GstCaps *new_caps = gst_caps_from_string(update_caps_str.c_str());
    if (new_caps) {
      gst_app_src_set_caps(GST_APP_SRC(src), new_caps);
      gst_caps_unref(new_caps);
    }
  }

  int rc = 0;
  if (!payload.empty()) {
    GstBuffer *buf = gst_buffer_new_allocate(nullptr, payload.size(), nullptr);
    if (!buf) {
      {
        std::lock_guard<std::mutex> g(s->lock);
        if (s->appsrc_queued > 0) --s->appsrc_queued;
      }
      s->input_cv.notify_one();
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
    if (fr != GST_FLOW_OK) {
      {
        std::lock_guard<std::mutex> g(s->lock);
        if (s->appsrc_queued > 0) --s->appsrc_queued;
      }
      s->input_cv.notify_one();
      if (fr != GST_FLOW_FLUSHING) {
        rc = -5;
      }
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
  s->input_cv.notify_one();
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

static inline uint8_t clamp_u8_int(int v) {
  return v < 0 ? 0 : (v > 255 ? 255 : static_cast<uint8_t>(v));
}

static void convert_yuv420_to_rgba_direct(const GstVideoFrame *vframe,
                                          GstVideoFormat fmt,
                                          bool bt709,
                                          uint8_t *dst_base,
                                          int dst_stride,
                                          int cols,
                                          int rows) {
  const bool semi_planar = (fmt == GST_VIDEO_FORMAT_NV12 || fmt == GST_VIDEO_FORMAT_NV21);
  const bool swap_uv = (fmt == GST_VIDEO_FORMAT_YV12 || fmt == GST_VIDEO_FORMAT_NV21);

  const uint8_t *y_plane = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(vframe, 0));
  const int y_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, 0);
  const uint8_t *u_plane = nullptr;
  const uint8_t *v_plane = nullptr;
  const uint8_t *uv_plane = nullptr;
  int uv_stride = 0;
  if (semi_planar) {
    uv_plane = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(vframe, 1));
    uv_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, 1);
  } else {
    int u_idx = swap_uv ? 2 : 1;
    int v_idx = swap_uv ? 1 : 2;
    u_plane = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(vframe, u_idx));
    v_plane = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(vframe, v_idx));
    uv_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, u_idx);
  }

  // Limited-range fixed-point (scale = 64):
  // BT.601: R=1.164Y'+1.596V', G=1.164Y'-0.391U'-0.813V', B=1.164Y'+2.018U'
  // BT.709: R=1.164Y'+1.793V', G=1.164Y'-0.213U'-0.533V', B=1.164Y'+2.112U'
  const int16_t cY = 75;
  const int16_t cRV = bt709 ? 115 : 102;
  const int16_t cGU = bt709 ? -14 : -25;
  const int16_t cGV = bt709 ? -34 : -52;
  const int16_t cBU = bt709 ? 135 : 129;

#if defined(__aarch64__)
  const uint8x16_t v16_u8 = vdupq_n_u8(16);
  const uint8x16_t v255_u8 = vdupq_n_u8(255);
  const int16x8_t v128_s16 = vdupq_n_s16(128);
  const int16x8_t vcY = vdupq_n_s16(cY);
  const int16x8_t vcRV = vdupq_n_s16(cRV);
  const int16x8_t vcGU = vdupq_n_s16(cGU);
  const int16x8_t vcGV = vdupq_n_s16(cGV);
  const int16x8_t vcBU = vdupq_n_s16(cBU);

  int y = 0;
  for (; y + 1 < rows; y += 2) {
    const uint8_t *yp0 = y_plane + static_cast<size_t>(y) * y_stride;
    const uint8_t *yp1 = y_plane + static_cast<size_t>(y + 1) * y_stride;
    uint8_t *dp0 = dst_base + static_cast<size_t>(y) * dst_stride;
    uint8_t *dp1 = dst_base + static_cast<size_t>(y + 1) * dst_stride;
    const size_t uv_off = static_cast<size_t>(y >> 1) * uv_stride;
    const uint8_t *up = semi_planar ? nullptr : (u_plane + uv_off);
    const uint8_t *vp = semi_planar ? nullptr : (v_plane + uv_off);
    const uint8_t *uvp = semi_planar ? (uv_plane + uv_off) : nullptr;

    int x = 0;
    for (; x + 15 < cols; x += 16) {
      uint8x8_t u8, v8;
      if (semi_planar) {
        uint8x8x2_t uv = vld2_u8(uvp + x);
        u8 = swap_uv ? uv.val[1] : uv.val[0];
        v8 = swap_uv ? uv.val[0] : uv.val[1];
      } else {
        u8 = vld1_u8(up + (x >> 1));
        v8 = vld1_u8(vp + (x >> 1));
      }
      int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), v128_s16);
      int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), v128_s16);

      int16x8_t r8 = vmulq_s16(v16, vcRV);
      int16x8_t g8 = vmlaq_s16(vmulq_s16(u16, vcGU), v16, vcGV);
      int16x8_t b8 = vmulq_s16(u16, vcBU);

      int16x8_t r_lo = vzip1q_s16(r8, r8);
      int16x8_t r_hi = vzip2q_s16(r8, r8);
      int16x8_t g_lo = vzip1q_s16(g8, g8);
      int16x8_t g_hi = vzip2q_s16(g8, g8);
      int16x8_t b_lo = vzip1q_s16(b8, b8);
      int16x8_t b_hi = vzip2q_s16(b8, b8);

      // Row y
      uint8x16_t yv0 = vqsubq_u8(vld1q_u8(yp0 + x), v16_u8);
      int16x8_t y0_lo = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(yv0))), vcY);
      int16x8_t y0_hi = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(yv0))), vcY);
      uint8x16x4_t out0;
      out0.val[0] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y0_lo, r_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y0_hi, r_hi), 6));
      out0.val[1] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y0_lo, g_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y0_hi, g_hi), 6));
      out0.val[2] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y0_lo, b_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y0_hi, b_hi), 6));
      out0.val[3] = v255_u8;
      vst4q_u8(dp0 + x * 4, out0);

      // Row y + 1 (shares chroma with row y)
      uint8x16_t yv1 = vqsubq_u8(vld1q_u8(yp1 + x), v16_u8);
      int16x8_t y1_lo = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(yv1))), vcY);
      int16x8_t y1_hi = vmulq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(yv1))), vcY);
      uint8x16x4_t out1;
      out1.val[0] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y1_lo, r_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y1_hi, r_hi), 6));
      out1.val[1] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y1_lo, g_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y1_hi, g_hi), 6));
      out1.val[2] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y1_lo, b_lo), 6),
                                vqrshrun_n_s16(vqaddq_s16(y1_hi, b_hi), 6));
      out1.val[3] = v255_u8;
      vst4q_u8(dp1 + x * 4, out1);
    }

    // Scalar tail for widths not a multiple of 16
    for (; x < cols; ++x) {
      int u, v;
      if (semi_planar) {
        int base = (x & ~1);
        u = static_cast<int>(uvp[base + (swap_uv ? 1 : 0)]) - 128;
        v = static_cast<int>(uvp[base + (swap_uv ? 0 : 1)]) - 128;
      } else {
        u = static_cast<int>(up[x >> 1]) - 128;
        v = static_cast<int>(vp[x >> 1]) - 128;
      }
      int rc = cRV * v + 32;
      int gc = cGU * u + cGV * v + 32;
      int bc = cBU * u + 32;
      int y0 = std::max(0, static_cast<int>(yp0[x]) - 16) * cY;
      dp0[x * 4 + 0] = clamp_u8_int((y0 + rc) >> 6);
      dp0[x * 4 + 1] = clamp_u8_int((y0 + gc) >> 6);
      dp0[x * 4 + 2] = clamp_u8_int((y0 + bc) >> 6);
      dp0[x * 4 + 3] = 255;
      int y1 = std::max(0, static_cast<int>(yp1[x]) - 16) * cY;
      dp1[x * 4 + 0] = clamp_u8_int((y1 + rc) >> 6);
      dp1[x * 4 + 1] = clamp_u8_int((y1 + gc) >> 6);
      dp1[x * 4 + 2] = clamp_u8_int((y1 + bc) >> 6);
      dp1[x * 4 + 3] = 255;
    }
  }
  // Odd final row
  for (; y < rows; ++y) {
    const uint8_t *yp = y_plane + static_cast<size_t>(y) * y_stride;
    uint8_t *dp = dst_base + static_cast<size_t>(y) * dst_stride;
    const size_t uv_off = static_cast<size_t>(y >> 1) * uv_stride;
    for (int x = 0; x < cols; ++x) {
      int u, v;
      if (semi_planar) {
        int base = (x & ~1);
        u = static_cast<int>(uv_plane[uv_off + base + (swap_uv ? 1 : 0)]) - 128;
        v = static_cast<int>(uv_plane[uv_off + base + (swap_uv ? 0 : 1)]) - 128;
      } else {
        u = static_cast<int>(u_plane[uv_off + (x >> 1)]) - 128;
        v = static_cast<int>(v_plane[uv_off + (x >> 1)]) - 128;
      }
      int yv = std::max(0, static_cast<int>(yp[x]) - 16) * cY;
      dp[x * 4 + 0] = clamp_u8_int((yv + cRV * v + 32) >> 6);
      dp[x * 4 + 1] = clamp_u8_int((yv + cGU * u + cGV * v + 32) >> 6);
      dp[x * 4 + 2] = clamp_u8_int((yv + cBU * u + 32) >> 6);
      dp[x * 4 + 3] = 255;
    }
  }
#else
  for (int y = 0; y < rows; ++y) {
    const uint8_t *yp = y_plane + static_cast<size_t>(y) * y_stride;
    uint8_t *dp = dst_base + static_cast<size_t>(y) * dst_stride;
    const size_t uv_off = static_cast<size_t>(y >> 1) * uv_stride;
    for (int x = 0; x < cols; ++x) {
      int u, v;
      if (semi_planar) {
        int base = (x & ~1);
        u = static_cast<int>(uv_plane[uv_off + base + (swap_uv ? 1 : 0)]) - 128;
        v = static_cast<int>(uv_plane[uv_off + base + (swap_uv ? 0 : 1)]) - 128;
      } else {
        u = static_cast<int>(u_plane[uv_off + (x >> 1)]) - 128;
        v = static_cast<int>(v_plane[uv_off + (x >> 1)]) - 128;
      }
      int yv = std::max(0, static_cast<int>(yp[x]) - 16) * cY;
      dp[x * 4 + 0] = clamp_u8_int((yv + cRV * v + 32) >> 6);
      dp[x * 4 + 1] = clamp_u8_int((yv + cGU * u + cGV * v + 32) >> 6);
      dp[x * 4 + 2] = clamp_u8_int((yv + cBU * u + 32) >> 6);
      dp[x * 4 + 3] = 255;
    }
  }
#endif
}

int sd_codec_session_release_output(SdCodecSession *s, int idx, bool render) {
  if (!s || idx < 0 || idx >= kNumSlots) return -22;
  OutputFrame frame;
  void *win = nullptr;
  bool async_more = false;
  bool async_in = false;
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (!s->output_owned_by_client[idx]) return 0;
    frame = std::move(s->output_slot_frames[idx]);
    win = s->window;
    s->output_owned_by_client[idx] = false;
    s->output_slot_sizes[idx] = 0;
    async_more = s->async_callback && (!s->ready_frames.empty() || s->format_changed_pending);
    async_in = s->async_callback && !s->eos_pushed && !s->flushing && !s->stopping &&
               s->started && s->appsrc_queued < 16 && s->ready_frames.size() < max_ready_frames_for(s);
  }
  if (render && !frame.eos && frame.width > 0 && frame.height > 0 &&
      (frame.sample != nullptr || !frame.data.empty())) {
    ensure_window_hooks();
    if (g_window_geometry && g_window_lock && g_window_post) {
      std::lock_guard<std::mutex> sg(s->surface_lock);
      win = s->window;
      if (win) {
        thread_local CodecSurfaceEnv surface_env;
        (void)surface_env;
        bool geom_ok = (s->last_geom_w == frame.width && s->last_geom_h == frame.height);
        if (!geom_ok && g_window_geometry(win, frame.width, frame.height, 1 /* RGBA_8888 */) == 0) {
          s->last_geom_w = frame.width;
          s->last_geom_h = frame.height;
          geom_ok = true;
        }
        if (geom_ok) {
          WindowBuffer out{};
          int lock_rc = g_window_lock(win, &out, nullptr);
          if (lock_rc == 0) {
            int rows = std::min(frame.height, out.height);
            int cols = std::min(frame.width, out.width);
            int dst_stride = out.stride * 4;
            const char *fmt_label = "RGBA";
            if (frame.sample) {
              GstCaps *caps = gst_sample_get_caps(frame.sample);
              GstBuffer *buf = gst_sample_get_buffer(frame.sample);
              GstVideoInfo vinfo;
              GstVideoFrame vframe;
              if (caps && buf && gst_video_info_from_caps(&vinfo, caps) &&
                  gst_video_frame_map(&vframe, &vinfo, buf, GST_MAP_READ)) {
                GstVideoFormat vfmt = GST_VIDEO_FRAME_FORMAT(&vframe);
                fmt_label = gst_video_format_to_string(vfmt);
                if (vfmt == GST_VIDEO_FORMAT_I420 || vfmt == GST_VIDEO_FORMAT_YV12 ||
                    vfmt == GST_VIDEO_FORMAT_NV12 || vfmt == GST_VIDEO_FORMAT_NV21) {
                  bool bt709 = (vinfo.colorimetry.matrix == GST_VIDEO_COLOR_MATRIX_BT709);
                  convert_yuv420_to_rgba_direct(&vframe, vfmt, bt709,
                                                static_cast<uint8_t *>(out.bits),
                                                dst_stride, cols, rows);
                } else {
                  int src_stride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
                  const uint8_t *src = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));
                  if (src_stride == dst_stride && cols == out.stride) {
                    memcpy(out.bits, src, static_cast<size_t>(rows) * static_cast<size_t>(src_stride));
                  } else {
                    for (int y = 0; y < rows; ++y) {
                      memcpy(static_cast<uint8_t *>(out.bits) + static_cast<size_t>(y) * dst_stride,
                             src + static_cast<size_t>(y) * src_stride,
                             static_cast<size_t>(cols) * 4);
                    }
                  }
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
            int post_rc = g_window_post(win);
            if (post_rc == 0) {
              uint64_t n = ++s->surface_frames;
              if (n == 1) {
                fprintf(stderr, "SDCODEC=first_surface_frame|codec=%s|size=%dx%d|pts_us=%lld|fmt=%s\n",
                        s->desc.android_name.c_str(), frame.width, frame.height,
                        static_cast<long long>(frame.pts_us), fmt_label ? fmt_label : "unknown");
              }
            } else if (s->surface_frames.load(std::memory_order_relaxed) == 0) {
              fprintf(stderr, "SDCODEC=surface_post_error|codec=%s|rc=%d\n",
                      s->desc.android_name.c_str(), post_rc);
            }
          } else if (s->surface_frames.load(std::memory_order_relaxed) == 0) {
            fprintf(stderr, "SDCODEC=surface_lock_error|codec=%s|rc=%d\n",
                    s->desc.android_name.c_str(), lock_rc);
          }
        }
      }
    }
  }
  if (async_more) post_async_output_available(s);
  if (async_in) post_async_input_available(s);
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

  std::string mime = jmime ? jstr_to_utf8(e, jmime) : c.mime;
  struct ProfileLevelPair { jint profile; jint level; };
  static const ProfileLevelPair kAvcPL[] = {{1, 65536}, {2, 65536}, {8, 65536}};
  static const ProfileLevelPair kHevcPL[] = {{1, 16384}, {2, 16384}};
  static const ProfileLevelPair kVp9PL[] = {{1, 2048}, {4, 2048}};
  static const ProfileLevelPair kVp8PL[] = {{1, 8}};
  static const ProfileLevelPair kMp4PL[] = {{1, 128}, {32768, 128}};
  static const ProfileLevelPair kAacPL[] = {{2, 0}, {5, 0}, {29, 0}};
  const ProfileLevelPair *pl_ptr = nullptr;
  size_t pl_cnt = 0;
  if (mime == "video/avc") { pl_ptr = kAvcPL; pl_cnt = 3; }
  else if (mime == "video/hevc") { pl_ptr = kHevcPL; pl_cnt = 2; }
  else if (mime == "video/x-vnd.on2.vp9") { pl_ptr = kVp9PL; pl_cnt = 2; }
  else if (mime == "video/x-vnd.on2.vp8") { pl_ptr = kVp8PL; pl_cnt = 1; }
  else if (mime == "video/mp4v-es") { pl_ptr = kMp4PL; pl_cnt = 2; }
  else if (mime == "audio/mp4a-latm") { pl_ptr = kAacPL; pl_cnt = 3; }
  jmethodID pl_ctor = e->GetMethodID(pl_cls, "<init>", "()V");
  jfieldID pl_profile = e->GetFieldID(pl_cls, "profile", "I");
  jfieldID pl_level = e->GetFieldID(pl_cls, "level", "I");
  jobjectArray pls = e->NewObjectArray(
      (pl_ctor && pl_profile && pl_level) ? static_cast<jsize>(pl_cnt) : 0,
      pl_cls, nullptr);
  if (pl_ctor && pl_profile && pl_level) {
    for (size_t i = 0; i < pl_cnt; ++i) {
      jobject pl = e->NewObject(pl_cls, pl_ctor);
      if (pl) {
        e->SetIntField(pl, pl_profile, pl_ptr[i].profile);
        e->SetIntField(pl, pl_level, pl_ptr[i].level);
        e->SetObjectArrayElement(pls, static_cast<jsize>(i), pl);
        e->DeleteLocalRef(pl);
      }
    }
  }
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
  jclass int_cls = e->FindClass("java/lang/Integer");
  jmethodID int_value_of = int_cls ? e->GetStaticMethodID(int_cls, "valueOf", "(I)Ljava/lang/Integer;") : nullptr;
  auto put_int = [&](jobject m, const char *k, jint v) {
    if (!int_cls || !int_value_of) return;
    jstring jk = e->NewStringUTF(k);
    jobject jv = e->CallStaticObjectMethod(int_cls, int_value_of, v);
    if (jk && jv) e->CallObjectMethod(m, map_put, jk, jv);
    if (jk) e->DeleteLocalRef(jk);
    if (jv) e->DeleteLocalRef(jv);
  };
  put_str(def_map, "mime", mime.c_str());
  put_str(cap_map, "mime", mime.c_str());
  if (c.is_video) {
    put_str(cap_map, "size-range", "64x64-3840x2160");
    put_str(cap_map, "alignment", "2x2");
    put_str(cap_map, "bitrate-range", "1-50000000");
    put_str(cap_map, "frame-rate-range", "1-60");
    if (!c.is_encoder) {
      // CodecCapabilities.<init> casts feature-* values to java.lang.Integer:
      // 0 = supported (not required), >0 = required (which hides the codec from regular lists).
      put_int(cap_map, "feature-adaptive-playback", 0);
    }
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
  int width = 0, height = 0, rate = 44100, channels = 2, is_adts = 0;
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
        } else if (k == "is-adts" && e->IsInstanceOf(jv, int_cls)) {
          is_adts = e->CallIntMethod(jv, int_val);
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
  {
    std::lock_guard<std::mutex> g(s->lock);
    s->is_adts = (is_adts != 0);
  }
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
  put_s("mime", (input || s->desc.is_encoder) ? s->mime.c_str() : (s->desc.is_video ? "video/raw" : "audio/raw"));
  if (s->desc.is_video) {
    put_i("width", w);
    put_i("height", h);
    put_i("stride", stride > 0 ? stride : w);
    put_i("slice-height", h);
    put_i("color-format", cf);
    put_i("crop-left", 0);
    put_i("crop-top", 0);
    put_i("crop-right", w > 0 ? w - 1 : 0);
    put_i("crop-bottom", h > 0 ? h - 1 : 0);
    put_i("display-width", w);
    put_i("display-height", h);
    put_i("sar-width", 1);
    put_i("sar-height", 1);
    put_i("rotation-degrees", 0);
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
  // In Surface output mode, Android MediaCodec output buffers are opaque (null ByteBuffer).
  if (input != JNI_TRUE && s->window != nullptr) return nullptr;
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
  // Preload core GStreamer demuxer/parser/decoder plugins once during framework startup,
  // before any app native libraries (such as APM/anti-cheat /proc/self/maps GOT hookers)
  // can race with late dlopen() inside GStreamer's streaming threads (~10ms total).
  if (gst_ready()) {
    static const char *kPreloadPlugins[] = {
        "coreelements", "app", "typefindfunctions", "playback", "isomp4",
        "videoparsersbad", "audioparsers", "videoconvertscale", "audioconvert", "libav",
    };
    int loaded = 0;
    for (const char *pname : kPreloadPlugins) {
      GstPlugin *pl = gst_plugin_load_by_name(pname);
      if (pl) {
        gst_object_unref(pl);
        loaded++;
      }
    }
    if (cached_inventory().active_tier == "gst-droid") {
      GstPlugin *pl = gst_plugin_load_by_name("droid");
      if (pl) {
        gst_object_unref(pl);
        loaded++;
      }
    }
    fprintf(stderr, "SDCODEC=plugins_preloaded|count=%d\n", loaded);
  }
  return true;
}

extern "C" JNIEXPORT jstring JNICALL Java_SdMediaCodec_nativeProbeSummary(JNIEnv *e, jclass) {
  std::string json = sd_codec_inventory_json();
  return e->NewStringUTF(json.c_str());
}

// ---------------------------------------------------------------------------
// Exported C NDK AMediaFormat & AMediaCodec bridge symbols (for libsdcompat.so
// bionic_AMedia* forwarders and direct C contract tests)
// ---------------------------------------------------------------------------
extern "C" {

__attribute__((visibility("default")))
void sd_codec_set_window_acquire(void (*fn)(void *)) {
  g_window_acquire = fn;
}

__attribute__((visibility("default")))
void *sd_AMediaFormat_new(void) { return new SdNdkMediaFormat(); }
__attribute__((visibility("default")))
void sd_AMediaFormat_delete(void *f) { delete static_cast<SdNdkMediaFormat *>(f); }
__attribute__((visibility("default")))
int32_t sd_AMediaFormat_delete_rc(void *f) { delete static_cast<SdNdkMediaFormat *>(f); return 0; }
__attribute__((visibility("default")))
const char *sd_AMediaFormat_toString(void *f) {
  auto *mf = static_cast<SdNdkMediaFormat *>(f);
  return mf ? mf->to_string() : "";
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setString(void *f, const char *k, const char *v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_string(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setInt32(void *f, const char *k, int32_t v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_int32(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setInt64(void *f, const char *k, int64_t v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_int64(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setFloat(void *f, const char *k, float v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_float(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setDouble(void *f, const char *k, double v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_double(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setSize(void *f, const char *k, size_t v) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_size(k, v);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setRect(void *f, const char *k, int32_t l, int32_t t, int32_t r, int32_t b) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_rect(k, l, t, r, b);
}
__attribute__((visibility("default")))
void sd_AMediaFormat_setBuffer(void *f, const char *k, const void *data, size_t size) {
  if (f) static_cast<SdNdkMediaFormat *>(f)->set_buffer(k, data, size);
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getInt32(void *f, const char *k, int32_t *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_int32(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getInt64(void *f, const char *k, int64_t *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_int64(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getFloat(void *f, const char *k, float *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_float(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getDouble(void *f, const char *k, double *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_double(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getSize(void *f, const char *k, size_t *out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_size(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getRect(void *f, const char *k, int32_t *l, int32_t *t, int32_t *r, int32_t *b) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_rect(k, l, t, r, b) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getString(void *f, const char *k, const char **out) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_string(k, out) : false;
}
__attribute__((visibility("default")))
bool sd_AMediaFormat_getBuffer(void *f, const char *k, void **data, size_t *size) {
  return f ? static_cast<const SdNdkMediaFormat *>(f)->get_buffer(k, data, size) : false;
}

__attribute__((visibility("default")))
void *sd_AMediaCodec_createDecoderByType(const char *mime) {
  return sd_codec_session_create(mime, true, false);
}
__attribute__((visibility("default")))
void *sd_AMediaCodec_createEncoderByType(const char *mime) {
  return sd_codec_session_create(mime, true, true);
}
__attribute__((visibility("default")))
void *sd_AMediaCodec_createCodecByName(const char *name) {
  return sd_codec_session_create(name, false, false);
}
__attribute__((visibility("default")))
int sd_AMediaCodec_delete(void *c) {
  sd_codec_session_destroy(static_cast<SdCodecSession *>(c));
  return 0;
}
__attribute__((visibility("default")))
int sd_AMediaCodec_configure(void *c, const void *fmt, void *surface, void *, uint32_t flags) {
  const auto *mf = static_cast<const SdNdkMediaFormat *>(fmt);
  const char *mime = nullptr;
  int32_t width = 0, height = 0, sr = 44100, ch = 2, is_adts = 0;
  void *csd0 = nullptr; size_t csd0_sz = 0;
  void *csd1 = nullptr; size_t csd1_sz = 0;
  if (mf) {
    mf->get_string("mime", &mime);
    mf->get_int32("width", &width);
    mf->get_int32("height", &height);
    mf->get_int32("sample-rate", &sr);
    mf->get_int32("channel-count", &ch);
    mf->get_int32("is-adts", &is_adts);
    mf->get_buffer("csd-0", &csd0, &csd0_sz);
    mf->get_buffer("csd-1", &csd1, &csd1_sz);
  }
  if (surface) {
    ensure_window_hooks();
    if (g_window_acquire) g_window_acquire(surface);
  }
  auto *s = static_cast<SdCodecSession *>(c);
  if (s) {
    std::lock_guard<std::mutex> g(s->lock);
    s->is_adts = (is_adts != 0);
  }
  if (s && s->window && s->window == surface && g_window_release) {
    g_window_release(s->window);
  }
  return sd_codec_session_configure(
      s, mime, width, height, sr, ch,
      static_cast<const uint8_t *>(csd0), csd0_sz,
      static_cast<const uint8_t *>(csd1), csd1_sz, surface, flags);
}
__attribute__((visibility("default")))
int sd_AMediaCodec_setOutputSurface(void *c, void *surface) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s) return -22;
  if (surface) {
    ensure_window_hooks();
    if (g_window_acquire) g_window_acquire(surface);
  }
  std::lock_guard<std::mutex> sg(s->surface_lock);
  if (s->window && g_window_release) {
    g_window_release(s->window);
  }
  s->window = surface;
  s->last_geom_w = 0;
  s->last_geom_h = 0;
  return 0;
}
__attribute__((visibility("default")))
int sd_AMediaCodec_start(void *c) { return sd_codec_session_start(static_cast<SdCodecSession *>(c)); }
__attribute__((visibility("default")))
int sd_AMediaCodec_stop(void *c) { return sd_codec_session_stop(static_cast<SdCodecSession *>(c)); }
__attribute__((visibility("default")))
int sd_AMediaCodec_flush(void *c) { return sd_codec_session_flush(static_cast<SdCodecSession *>(c)); }
__attribute__((visibility("default")))
ssize_t sd_AMediaCodec_dequeueInputBuffer(void *c, int64_t timeout_us) {
  return sd_codec_session_dequeue_input(static_cast<SdCodecSession *>(c), timeout_us);
}
__attribute__((visibility("default")))
uint8_t *sd_AMediaCodec_getInputBuffer(void *c, size_t idx, size_t *out_size) {
  return sd_codec_session_input_buffer(static_cast<SdCodecSession *>(c), static_cast<int>(idx), out_size);
}
__attribute__((visibility("default")))
int sd_AMediaCodec_queueInputBuffer(void *c, size_t idx, size_t offset, size_t size,
                                    uint64_t pts_us, uint32_t flags) {
  return sd_codec_session_queue_input(static_cast<SdCodecSession *>(c), static_cast<int>(idx),
                                      offset, size, static_cast<int64_t>(pts_us), flags);
}
__attribute__((visibility("default")))
ssize_t sd_AMediaCodec_dequeueOutputBuffer(void *c, SdCodecBufferInfo *info, int64_t timeout_us) {
  return sd_codec_session_dequeue_output(static_cast<SdCodecSession *>(c), info, timeout_us);
}
__attribute__((visibility("default")))
uint8_t *sd_AMediaCodec_getOutputBuffer(void *c, size_t idx, size_t *out_size) {
  return sd_codec_session_output_buffer(static_cast<SdCodecSession *>(c), static_cast<int>(idx), out_size);
}
__attribute__((visibility("default")))
int sd_AMediaCodec_releaseOutputBuffer(void *c, size_t idx, bool render) {
  return sd_codec_session_release_output(static_cast<SdCodecSession *>(c), static_cast<int>(idx), render);
}
__attribute__((visibility("default")))
void *sd_AMediaCodec_getOutputFormat(void *c) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s) return nullptr;
  auto *mf = new SdNdkMediaFormat();
  int w = 0, h = 0, st = 0, cf = 21, sr = 44100, ch = 2;
  sd_codec_session_output_format(s, &w, &h, &st, &cf, &sr, &ch);
  mf->set_string("mime", s->desc.is_video ? "video/raw" : "audio/raw");
  if (s->desc.is_video) {
    mf->set_int32("width", w);
    mf->set_int32("height", h);
    mf->set_int32("stride", st > 0 ? st : w);
    mf->set_int32("slice-height", h);
    mf->set_int32("color-format", cf);
    mf->set_int32("crop-left", 0);
    mf->set_int32("crop-top", 0);
    mf->set_int32("crop-right", w > 0 ? (w - 1) : 0);
    mf->set_int32("crop-bottom", h > 0 ? (h - 1) : 0);
  } else {
    mf->set_int32("sample-rate", sr);
    mf->set_int32("channel-count", ch);
    mf->set_int32("pcm-encoding", 2 /* ENCODING_PCM_16BIT */);
  }
  return mf;
}
__attribute__((visibility("default")))
void *sd_AMediaCodec_getInputFormat(void *c) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s) return nullptr;
  auto *mf = new SdNdkMediaFormat();
  std::lock_guard<std::mutex> g(s->lock);
  mf->set_string("mime", s->mime.c_str());
  if (s->width > 0) mf->set_int32("width", s->width);
  if (s->height > 0) mf->set_int32("height", s->height);
  if (s->sample_rate > 0) mf->set_int32("sample-rate", s->sample_rate);
  if (s->channels > 0) mf->set_int32("channel-count", s->channels);
  return mf;
}
__attribute__((visibility("default")))
int32_t sd_AMediaCodec_getName(void *c, char **out_name) {
  auto *s = static_cast<SdCodecSession *>(c);
  if (!s || !out_name) return -10002;
  *out_name = strdup(sd_codec_session_name(s));
  return *out_name ? 0 : -10000;
}
__attribute__((visibility("default")))
void sd_AMediaCodec_releaseName(void *, char *name) {
  free(name);
}
}
