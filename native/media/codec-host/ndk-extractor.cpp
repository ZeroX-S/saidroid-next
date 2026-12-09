#include "ndk-media-format.hpp"

#include <fcntl.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr int32_t kMediaOk = 0;
constexpr int32_t kMediaErrorUnknown = -10000;
constexpr int32_t kMediaErrorInvalidParam = -10002;
constexpr int32_t kMediaErrorUnsupported = -10004;
constexpr int32_t kMediaErrorIo = -10007;
constexpr uint32_t kSampleFlagSync = 1;

using ReadAtCb = ssize_t (*)(void *userdata, off64_t offset, void *buffer, size_t size);
using GetSizeCb = ssize_t (*)(void *userdata);
using CloseCb = void (*)(void *userdata);

struct SdNdkMediaDataSource {
  void *userdata = nullptr;
  ReadAtCb read_at = nullptr;
  GetSizeCb get_size = nullptr;
  CloseCb close_cb = nullptr;
  std::atomic<bool> closed{false};
  std::mutex lock;

  ssize_t call_read_at(int64_t off, void *buf, size_t sz) {
    std::lock_guard<std::mutex> g(lock);
    if (!read_at || closed.load()) return -1;
    return read_at(userdata, static_cast<off64_t>(off), buf, sz);
  }
  int64_t call_get_size() {
    std::lock_guard<std::mutex> g(lock);
    if (!get_size || closed.load()) return -1;
    return static_cast<int64_t>(get_size(userdata));
  }
  void call_close_once() {
    if (closed.exchange(true)) return;
    std::lock_guard<std::mutex> g(lock);
    if (close_cb) close_cb(userdata);
  }
};

static bool ensure_gst_init() {
  static std::once_flag once;
  static bool ok = false;
  std::call_once(once, []() {
    if (gst_is_initialized()) {
      ok = true;
      return;
    }
    GError *err = nullptr;
    ok = (gst_init_check(nullptr, nullptr, &err) != FALSE);
    if (err) g_clear_error(&err);
  });
  return ok;
}

static std::string gst_caps_to_android_mime(const GstStructure *st) {
  if (!st) return "";
  const char *name = gst_structure_get_name(st);
  if (!name) return "";
  if (strcmp(name, "video/x-h264") == 0) return "video/avc";
  if (strcmp(name, "video/x-h265") == 0) return "video/hevc";
  if (strcmp(name, "video/x-vp8") == 0) return "video/x-vnd.on2.vp8";
  if (strcmp(name, "video/x-vp9") == 0) return "video/x-vnd.on2.vp9";
  if (strcmp(name, "video/mpeg") == 0) {
    gint ver = 0;
    if (gst_structure_get_int(st, "mpegversion", &ver) && ver == 4) return "video/mp4v-es";
    return "video/mpeg2";
  }
  if (strcmp(name, "audio/mpeg") == 0) {
    gint ver = 0;
    if (gst_structure_get_int(st, "mpegversion", &ver) && (ver == 2 || ver == 4)) {
      return "audio/mp4a-latm";
    }
    return "audio/mpeg";
  }
  if (strcmp(name, "audio/x-opus") == 0) return "audio/opus";
  if (strcmp(name, "audio/x-vorbis") == 0) return "audio/vorbis";
  if (strcmp(name, "audio/x-flac") == 0) return "audio/flac";
  if (strcmp(name, "audio/x-raw") == 0) return "audio/raw";
  return name;
}

// Extract Annex-B SPS/PPS (H.264) or VPS/SPS/PPS (HEVC) from an AU buffer into csd-0/csd-1.
static void extract_annexb_csd(const uint8_t *data, size_t len, bool is_hevc,
                               SdNdkMediaFormat &fmt) {
  if (!data || len < 5) return;
  std::vector<size_t> starts;
  for (size_t i = 0; i + 3 < len; ++i) {
    if (data[i] == 0 && data[i + 1] == 0) {
      if (data[i + 2] == 1) {
        starts.push_back(i);
        i += 2;
      } else if (i + 4 < len && data[i + 2] == 0 && data[i + 3] == 1) {
        starts.push_back(i);
        i += 3;
      }
    }
  }
  if (starts.empty()) return;
  std::vector<uint8_t> csd0, csd1;
  for (size_t k = 0; k < starts.size(); ++k) {
    size_t s = starts[k];
    size_t e = (k + 1 < starts.size()) ? starts[k + 1] : len;
    size_t sc = (data[s + 2] == 1) ? 3 : 4;
    if (s + sc >= e) continue;
    uint8_t hdr = data[s + sc];
    if (!is_hevc) {
      uint8_t nal = hdr & 0x1Fu;
      if (nal == 7) {
        csd0.insert(csd0.end(), data + s, data + e);
      } else if (nal == 8) {
        csd1.insert(csd1.end(), data + s, data + e);
      }
    } else {
      uint8_t nal = (hdr >> 1) & 0x3Fu;
      if (nal == 32 || nal == 33 || nal == 34) {
        csd0.insert(csd0.end(), data + s, data + e);
      }
    }
  }
  if (!csd0.empty()) fmt.set_buffer("csd-0", csd0.data(), csd0.size());
  if (!csd1.empty()) fmt.set_buffer("csd-1", csd1.data(), csd1.size());
}

struct ExtractorTrack {
  int index = 0;
  std::string mime;
  bool is_video = false;
  bool is_audio = false;
  bool selected = false;
  bool eos = false;
  GstElement *queue = nullptr;
  GstElement *parser = nullptr;
  GstElement *capsfilter = nullptr;
  GstElement *appsink = nullptr;
  SdNdkMediaFormat format;

  GstSample *pending = nullptr;
  int64_t pending_pts_us = -1;
  uint32_t pending_flags = 0;
  size_t pending_size = 0;

  void clear_pending() {
    if (pending) {
      gst_sample_unref(pending);
      pending = nullptr;
    }
    pending_pts_us = -1;
    pending_flags = 0;
    pending_size = 0;
  }

  ~ExtractorTrack() {
    clear_pending();
  }
};

struct SdNdkMediaExtractor {
  std::mutex lock;
  std::mutex source_lock;
  std::condition_variable pads_cv;

  int fd = -1;
  int64_t fd_offset = 0;
  int64_t total_size = -1;
  int64_t cursor = 0;
  SdNdkMediaDataSource *custom_source = nullptr;

  GstElement *pipeline = nullptr;
  GstElement *appsrc = nullptr;
  GstElement *parsebin = nullptr;
  bool pads_done = false;
  size_t seen_pads = 0;
  size_t expected_streams = 0;
  bool preroll_error = false;
  std::string preroll_error_msg;
  bool playing = false;
  bool shutting_down = false;
  int64_t duration_us = 0;

  std::vector<std::unique_ptr<ExtractorTrack>> tracks;
  int cur_track = -1;

  ~SdNdkMediaExtractor() { teardown(); }

  void teardown() {
    shutting_down = true;
    GstElement *pipe = nullptr;
    {
      std::lock_guard<std::mutex> g(lock);
      pipe = pipeline;
      pipeline = nullptr;
      appsrc = nullptr;
      parsebin = nullptr;
      cur_track = -1;
      playing = false;
    }
    if (pipe) {
      GstBus *b = gst_element_get_bus(pipe);
      if (b) {
        gst_bus_set_sync_handler(b, nullptr, nullptr, nullptr);
        gst_object_unref(b);
      }
      gst_element_set_state(pipe, GST_STATE_NULL);
      gst_object_unref(pipe);
    }
    {
      std::lock_guard<std::mutex> g(lock);
      tracks.clear();
    }
    {
      std::lock_guard<std::mutex> sg(source_lock);
      if (fd >= 0) {
        close(fd);
        fd = -1;
      }
      if (custom_source) {
        custom_source->call_close_once();
        custom_source = nullptr;
      }
      fd_offset = 0;
      total_size = -1;
      cursor = 0;
    }
    shutting_down = false;
  }

  static void on_need_data(GstAppSrc *src, guint requested, gpointer ud) {
    auto *ex = static_cast<SdNdkMediaExtractor *>(ud);
    std::lock_guard<std::mutex> sg(ex->source_lock);
    if (ex->shutting_down) {
      gst_app_src_end_of_stream(src);
      return;
    }
    size_t want = (requested == 0 || requested == G_MAXUINT)
                      ? 65536u
                      : std::min<size_t>(requested, 262144u);
    if (ex->total_size >= 0) {
      if (ex->cursor >= ex->total_size) {
        gst_app_src_end_of_stream(src);
        return;
      }
      want = std::min<size_t>(want, static_cast<size_t>(ex->total_size - ex->cursor));
    }
    if (want == 0) {
      gst_app_src_end_of_stream(src);
      return;
    }
    GstBuffer *buf = gst_buffer_new_allocate(nullptr, want, nullptr);
    if (!buf) {
      gst_app_src_end_of_stream(src);
      return;
    }
    GstMapInfo map;
    if (!gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
      gst_buffer_unref(buf);
      gst_app_src_end_of_stream(src);
      return;
    }
    ssize_t got = -1;
    if (ex->fd >= 0) {
      got = pread(ex->fd, map.data, want, ex->fd_offset + ex->cursor);
    } else if (ex->custom_source) {
      got = ex->custom_source->call_read_at(ex->cursor, map.data, want);
    }
    gst_buffer_unmap(buf, &map);
    if (got <= 0) {
      gst_buffer_unref(buf);
      gst_app_src_end_of_stream(src);
      return;
    }
    gst_buffer_resize(buf, 0, static_cast<gsize>(got));
    GST_BUFFER_OFFSET(buf) = static_cast<guint64>(ex->cursor);
    ex->cursor += got;
    gst_app_src_push_buffer(src, buf);
  }

  static gboolean on_seek_data(GstAppSrc *, guint64 pos, gpointer ud) {
    auto *ex = static_cast<SdNdkMediaExtractor *>(ud);
    std::lock_guard<std::mutex> sg(ex->source_lock);
    if (ex->total_size >= 0 && static_cast<int64_t>(pos) > ex->total_size) {
      return FALSE;
    }
    ex->cursor = static_cast<int64_t>(pos);
    return TRUE;
  }

  static void on_pad_added(GstElement *, GstPad *pad, gpointer ud) {
    auto *ex = static_cast<SdNdkMediaExtractor *>(ud);
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) caps = gst_pad_query_caps(pad, nullptr);
    if (!caps || gst_caps_is_empty(caps) || gst_caps_is_any(caps)) {
      if (caps) gst_caps_unref(caps);
      return;
    }
    const GstStructure *st = gst_caps_get_structure(caps, 0);
    std::string mime = gst_caps_to_android_mime(st);
    bool is_vid = (mime.rfind("video/", 0) == 0);
    bool is_aud = (mime.rfind("audio/", 0) == 0);
    if (!is_vid && !is_aud) {
      // Sink non-AV tracks into fakesink so demuxer never stalls on subtitles/metadata.
      GstElement *fake = gst_element_factory_make("fakesink", nullptr);
      if (fake) {
        g_object_set(fake, "sync", FALSE, "async", FALSE, nullptr);
        gst_bin_add(GST_BIN(ex->pipeline), fake);
        gst_element_sync_state_with_parent(fake);
        GstPad *sp = gst_element_get_static_pad(fake, "sink");
        if (sp) {
          gst_pad_link(pad, sp);
          gst_object_unref(sp);
        }
      }
      gst_caps_unref(caps);
      {
        std::lock_guard<std::mutex> g(ex->lock);
        ex->seen_pads++;
        if (ex->expected_streams > 0 && ex->seen_pads >= ex->expected_streams) {
          ex->pads_done = true;
          ex->pads_cv.notify_all();
        }
      }
      return;
    }

    auto tr = std::make_unique<ExtractorTrack>();
    tr->mime = mime;
    tr->is_video = is_vid;
    tr->is_audio = is_aud;
    tr->format.set_string("mime", mime.c_str());

    tr->queue = gst_element_factory_make("queue", nullptr);
    tr->appsink = gst_element_factory_make("appsink", nullptr);
    if (!tr->queue || !tr->appsink) {
      if (tr->queue) gst_object_unref(tr->queue);
      if (tr->appsink) gst_object_unref(tr->appsink);
      gst_caps_unref(caps);
      return;
    }
    g_object_set(tr->queue, "max-size-buffers", 256, "max-size-bytes", 0,
                 "max-size-time", static_cast<guint64>(0), nullptr);
    g_object_set(tr->appsink, "sync", FALSE, "emit-signals", FALSE,
                 "drop", FALSE, "max-buffers", 16, "async", TRUE, nullptr);

    GstElement *chain_head = tr->queue;
    GstElement *chain_tail = tr->queue;
    gst_bin_add(GST_BIN(ex->pipeline), tr->queue);

    // parsebin already inserts h264parse/h265parse/aacparse internally; force negotiated
    // Annex-B byte-stream AU (H.264/HEVC) or raw AAC via a single downstream capsfilter
    // so there is never a redundant second parser corrupting NAL framing.
    if (mime == "video/avc" || mime == "video/hevc") {
      GstElement *cf = gst_element_factory_make("capsfilter", nullptr);
      if (cf) {
        GstCaps *fc = gst_caps_from_string(
            (mime == "video/avc")
                ? "video/x-h264,stream-format=byte-stream,alignment=au"
                : "video/x-h265,stream-format=byte-stream,alignment=au");
        g_object_set(cf, "caps", fc, nullptr);
        gst_caps_unref(fc);
        gst_bin_add(GST_BIN(ex->pipeline), cf);
        gst_element_link(chain_tail, cf);
        tr->capsfilter = cf;
        chain_tail = cf;
      }
    } else if (mime == "audio/mp4a-latm") {
      GstElement *cf = gst_element_factory_make("capsfilter", nullptr);
      if (cf) {
        GstCaps *fc = gst_caps_from_string("audio/mpeg,mpegversion=4,stream-format=raw");
        g_object_set(cf, "caps", fc, nullptr);
        gst_caps_unref(fc);
        gst_bin_add(GST_BIN(ex->pipeline), cf);
        gst_element_link(chain_tail, cf);
        tr->capsfilter = cf;
        chain_tail = cf;
      }
    }

    gst_bin_add(GST_BIN(ex->pipeline), tr->appsink);
    gst_element_link(chain_tail, tr->appsink);

    gst_element_sync_state_with_parent(tr->queue);
    if (tr->parser) gst_element_sync_state_with_parent(tr->parser);
    if (tr->capsfilter) gst_element_sync_state_with_parent(tr->capsfilter);
    gst_element_sync_state_with_parent(tr->appsink);

    GstPad *sink_pad = gst_element_get_static_pad(chain_head, "sink");
    if (sink_pad) {
      GstPadLinkReturn lrc = gst_pad_link(pad, sink_pad);
      if (lrc != GST_PAD_LINK_OK) {
        fprintf(stderr, "SDMEDIANDK=pad_link_failed|mime=%s|rc=%d\n", mime.c_str(), static_cast<int>(lrc));
      }
      gst_object_unref(sink_pad);
    }

    // Populate initial format metadata from upstream pad caps (refined after preroll).
    populate_format_from_caps(caps, tr->format, is_vid, is_aud);
    gst_caps_unref(caps);

    {
      std::lock_guard<std::mutex> g(ex->lock);
      tr->index = static_cast<int>(ex->tracks.size());
      ex->tracks.push_back(std::move(tr));
      ex->seen_pads++;
      if (ex->expected_streams > 0 && ex->seen_pads >= ex->expected_streams) {
        ex->pads_done = true;
        ex->pads_cv.notify_all();
      }
    }
  }

  static void on_no_more_pads(GstElement *, gpointer ud) {
    auto *ex = static_cast<SdNdkMediaExtractor *>(ud);
    {
      std::lock_guard<std::mutex> g(ex->lock);
      ex->pads_done = true;
    }
    ex->pads_cv.notify_all();
  }

  static void populate_format_from_caps(GstCaps *caps, SdNdkMediaFormat &fmt,
                                        bool is_vid, bool is_aud) {
    if (!caps || gst_caps_is_empty(caps)) return;
    const GstStructure *st = gst_caps_get_structure(caps, 0);
    if (!st) return;
    if (is_vid) {
      gint w = 0, h = 0;
      if (gst_structure_get_int(st, "width", &w) && w > 0) fmt.set_int32("width", w);
      if (gst_structure_get_int(st, "height", &h) && h > 0) fmt.set_int32("height", h);
      gint fn = 0, fd_v = 1;
      if (gst_structure_get_fraction(st, "framerate", &fn, &fd_v) && fn > 0 && fd_v > 0) {
        float fps = static_cast<float>(fn) / static_cast<float>(fd_v);
        fmt.set_float("frame-rate", fps);
        fmt.set_int32("frame-rate", static_cast<int32_t>(std::lround(fps)));
      }
      int32_t max_in = std::max<int32_t>(262144, (w > 0 && h > 0) ? (w * h) : 1048576);
      fmt.set_int32("max-input-size", max_in);
      if (fmt.ints32.find("rotation-degrees") == fmt.ints32.end()) {
        fmt.set_int32("rotation-degrees", 0);
      }
      // Parse ISO/IEC 14496-15 avcC codec_data into Annex-B csd-0 (SPS) / csd-1 (PPS).
      const char *sname = gst_structure_get_name(st);
      const GValue *vcd = gst_structure_get_value(st, "codec_data");
      if (sname && strcmp(sname, "video/x-h264") == 0 && vcd && GST_VALUE_HOLDS_BUFFER(vcd)) {
        GstBuffer *cb = gst_value_get_buffer(vcd);
        if (cb) {
          GstMapInfo map;
          if (gst_buffer_map(cb, &map, GST_MAP_READ)) {
            if (map.size >= 7 && map.data[0] == 1) {
              static const uint8_t kSc[4] = {0, 0, 0, 1};
              std::vector<uint8_t> csd0, csd1;
              size_t pos = 6;
              uint8_t num_sps = map.data[5] & 0x1Fu;
              for (uint8_t i = 0; i < num_sps && pos + 2 <= map.size; ++i) {
                uint16_t nlen = static_cast<uint16_t>((map.data[pos] << 8) | map.data[pos + 1]);
                pos += 2;
                if (pos + nlen > map.size) break;
                csd0.insert(csd0.end(), kSc, kSc + 4);
                csd0.insert(csd0.end(), map.data + pos, map.data + pos + nlen);
                pos += nlen;
              }
              if (pos < map.size) {
                uint8_t num_pps = map.data[pos++];
                for (uint8_t i = 0; i < num_pps && pos + 2 <= map.size; ++i) {
                  uint16_t nlen = static_cast<uint16_t>((map.data[pos] << 8) | map.data[pos + 1]);
                  pos += 2;
                  if (pos + nlen > map.size) break;
                  csd1.insert(csd1.end(), kSc, kSc + 4);
                  csd1.insert(csd1.end(), map.data + pos, map.data + pos + nlen);
                  pos += nlen;
                }
              }
              if (!csd0.empty()) fmt.set_buffer("csd-0", csd0.data(), csd0.size());
              if (!csd1.empty()) fmt.set_buffer("csd-1", csd1.data(), csd1.size());
            }
            gst_buffer_unmap(cb, &map);
          }
        }
      }
    }
    if (is_aud) {
      gint sr = 0, ch = 0;
      if (gst_structure_get_int(st, "rate", &sr) && sr > 0) fmt.set_int32("sample-rate", sr);
      if (gst_structure_get_int(st, "channels", &ch) && ch > 0) fmt.set_int32("channel-count", ch);
      fmt.set_int32("max-input-size", 65536);
      const GValue *cd = gst_structure_get_value(st, "codec_data");
      if (cd && GST_VALUE_HOLDS_BUFFER(cd)) {
        GstBuffer *cb = gst_value_get_buffer(cd);
        if (cb) {
          GstMapInfo map;
          if (gst_buffer_map(cb, &map, GST_MAP_READ)) {
            fmt.set_buffer("csd-0", map.data, map.size);
            gst_buffer_unmap(cb, &map);
          }
        }
      }
    }
  }

  static void extract_upstream_codec_data(GstElement *parsebin_elem, SdNdkMediaFormat &fmt,
                                          bool is_vid, bool is_aud) {
    if (!parsebin_elem || !GST_IS_BIN(parsebin_elem)) return;
    GstIterator *it = gst_bin_iterate_recurse(GST_BIN(parsebin_elem));
    if (!it) return;
    GValue item = G_VALUE_INIT;
    while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
      GstElement *elem = GST_ELEMENT(g_value_get_object(&item));
      if (elem) {
        GstPad *p_sink = gst_element_get_static_pad(elem, "sink");
        if (p_sink) {
          GstCaps *icaps = gst_pad_get_current_caps(p_sink);
          if (icaps && !gst_caps_is_empty(icaps)) {
            const GstStructure *st = gst_caps_get_structure(icaps, 0);
            if (st && gst_structure_has_field(st, "codec_data")) {
              std::string m = gst_caps_to_android_mime(st);
              const char *want = nullptr;
              if (fmt.get_string("mime", &want) && want && m == want) {
                populate_format_from_caps(icaps, fmt, is_vid, is_aud);
              }
            }
          }
          if (icaps) gst_caps_unref(icaps);
          gst_object_unref(p_sink);
        }
      }
      g_value_reset(&item);
    }
    g_value_unset(&item);
    gst_iterator_free(it);
  }

  static GstBusSyncReply on_bus_sync(GstBus *, GstMessage *msg, gpointer ud) {
    auto *ex = static_cast<SdNdkMediaExtractor *>(ud);
    switch (GST_MESSAGE_TYPE(msg)) {
      case GST_MESSAGE_ERROR: {
        GError *err = nullptr;
        gchar *dbg = nullptr;
        gst_message_parse_error(msg, &err, &dbg);
        {
          std::lock_guard<std::mutex> g(ex->lock);
          ex->preroll_error = true;
          ex->preroll_error_msg = err && err->message ? err->message : "gst error";
        }
        fprintf(stderr, "SDMEDIANDK=gst_error|msg=%s|dbg=%s\n",
                err && err->message ? err->message : "", dbg ? dbg : "");
        if (err) g_error_free(err);
        if (dbg) g_free(dbg);
        ex->pads_cv.notify_all();
        break;
      }
      case GST_MESSAGE_STREAM_COLLECTION: {
        GstStreamCollection *col = nullptr;
        gst_message_parse_stream_collection(msg, &col);
        if (col) {
          guint n = gst_stream_collection_get_size(col);
          gst_object_unref(col);
          std::lock_guard<std::mutex> g(ex->lock);
          if (n > 0) {
            ex->expected_streams = static_cast<size_t>(n);
            if (ex->seen_pads >= ex->expected_streams) {
              ex->pads_done = true;
              ex->pads_cv.notify_all();
            }
          }
        }
        break;
      }
      case GST_MESSAGE_ASYNC_DONE: {
        std::lock_guard<std::mutex> g(ex->lock);
        if (ex->seen_pads > 0 && (ex->expected_streams == 0 || ex->seen_pads >= ex->expected_streams)) {
          ex->pads_done = true;
          ex->pads_cv.notify_all();
        }
        break;
      }
      case GST_MESSAGE_EOS: {
        {
          std::lock_guard<std::mutex> g(ex->lock);
          ex->pads_done = true;
        }
        ex->pads_cv.notify_all();
        break;
      }
      default:
        break;
    }
    return GST_BUS_PASS;
  }

  int32_t start_preroll() {
    if (!ensure_gst_init()) return kMediaErrorUnsupported;
    {
      std::lock_guard<std::mutex> g(lock);
      pads_done = false;
      seen_pads = 0;
      expected_streams = 0;
      preroll_error = false;
      preroll_error_msg.clear();
    }
    pipeline = gst_pipeline_new("sd-ndk-extractor");
    appsrc = gst_element_factory_make("appsrc", "src");
    parsebin = gst_element_factory_make("parsebin", "parse");
    if (!pipeline || !appsrc || !parsebin) {
      teardown();
      return kMediaErrorUnsupported;
    }

    GstBus *bus = gst_element_get_bus(pipeline);
    if (bus) {
      gst_bus_set_sync_handler(bus, on_bus_sync, this, nullptr);
      gst_object_unref(bus);
    }

    GstAppSrcCallbacks cb{};
    cb.need_data = on_need_data;
    cb.seek_data = on_seek_data;
    gst_app_src_set_callbacks(GST_APP_SRC(appsrc), &cb, this, nullptr);
    gst_app_src_set_size(GST_APP_SRC(appsrc), total_size);
    // Match player-host.cpp: SEEKABLE push mode handles both fast-start and moov-at-end MP4s
    // via upstream byte seeks without pull-mode short-read issues.
    gst_app_src_set_stream_type(
        GST_APP_SRC(appsrc),
        total_size >= 0 ? GST_APP_STREAM_TYPE_SEEKABLE : GST_APP_STREAM_TYPE_STREAM);
    g_object_set(appsrc, "format", GST_FORMAT_BYTES, "block", FALSE, nullptr);

    gst_bin_add_many(GST_BIN(pipeline), appsrc, parsebin, nullptr);
    if (!gst_element_link(appsrc, parsebin)) {
      teardown();
      return kMediaErrorIo;
    }
    g_signal_connect(parsebin, "pad-added", G_CALLBACK(on_pad_added), this);
    g_signal_connect(parsebin, "no-more-pads", G_CALLBACK(on_no_more_pads), this);

    GstStateChangeReturn rc = gst_element_set_state(pipeline, GST_STATE_PAUSED);
    if (rc == GST_STATE_CHANGE_FAILURE) {
      teardown();
      return kMediaErrorIo;
    }
    // Wait for parsebin's streaming thread to discover all pads (no-more-pads or error).
    // Because pipeline initially has no sinks, set_state(PAUSED) completes immediately
    // before typefind/demuxer runs.
    bool failed_preroll = false;
    size_t discovered_tracks = 0;
    std::string err_msg;
    {
      std::unique_lock<std::mutex> g(lock);
      pads_cv.wait_for(g, std::chrono::seconds(5), [&]() {
        return pads_done || preroll_error;
      });
      discovered_tracks = tracks.size();
      failed_preroll = preroll_error || tracks.empty();
      err_msg = preroll_error_msg;
    }
    if (failed_preroll) {
      fprintf(stderr, "SDMEDIANDK=preroll_failed|tracks=%zu|error=%s\n",
              discovered_tracks, err_msg.c_str());
      teardown();
      return kMediaErrorIo;
    }
    // Wait for each dynamically added appsink (async=TRUE) to finish prerolling.
    for (auto &tr : tracks) {
      if (tr->appsink) {
        gst_element_get_state(tr->appsink, nullptr, nullptr, 3 * GST_SECOND);
      }
    }

    // Query duration & refine per-track formats from final negotiated appsink caps
    // and preroll keyframe (for Annex-B SPS/PPS csd-0/csd-1).
    gint64 dur_ns = 0;
    if (gst_element_query_duration(pipeline, GST_FORMAT_TIME, &dur_ns) && dur_ns > 0) {
      duration_us = dur_ns / 1000LL;
    }
    for (auto &tr : tracks) {
      if (duration_us > 0) tr->format.set_int64("durationUs", duration_us);
      // Extract avcC codec_data (SPS/PPS -> csd-0/csd-1) from parsebin's internal parser sink pad.
      extract_upstream_codec_data(parsebin, tr->format, tr->is_video, tr->is_audio);
      GstPad *sp = gst_element_get_static_pad(tr->appsink, "sink");
      if (sp) {
        GstCaps *caps = gst_pad_get_current_caps(sp);
        if (caps) {
          populate_format_from_caps(caps, tr->format, tr->is_video, tr->is_audio);
          gst_caps_unref(caps);
        }
        gst_object_unref(sp);
      }
      // Inspect preroll sample for negotiated caps and Annex-B SPS/PPS (csd-0/csd-1).
      // Do NOT keep it in tr->pending: when the pipeline transitions PAUSED->PLAYING,
      // GstBaseSink delivers the preroll buffer again into appsink's regular sample queue.
      GstSample *pre = gst_app_sink_try_pull_preroll(GST_APP_SINK(tr->appsink), 1 * GST_SECOND);
      if (pre) {
        GstCaps *pcaps = gst_sample_get_caps(pre);
        if (pcaps) populate_format_from_caps(pcaps, tr->format, tr->is_video, tr->is_audio);
        GstBuffer *pbuf = gst_sample_get_buffer(pre);
        if (pbuf && tr->is_video && (tr->mime == "video/avc" || tr->mime == "video/hevc")) {
          GstMapInfo map;
          if (gst_buffer_map(pbuf, &map, GST_MAP_READ)) {
            extract_annexb_csd(map.data, map.size, tr->mime == "video/hevc", tr->format);
            gst_buffer_unmap(pbuf, &map);
          }
        }
        gst_sample_unref(pre);
      }
    }

    fprintf(stderr, "SDMEDIANDK=extractor_ready|tracks=%zu|duration_ms=%lld\n",
            tracks.size(), static_cast<long long>(duration_us / 1000LL));
    return kMediaOk;
  }

  void ensure_playing_locked() {
    if (playing || !pipeline) return;
    // Drop unselected tracks so qtdemux never stalls waiting on unconsumed audio/video pads.
    for (auto &tr : tracks) {
      if (!tr->selected) {
        tr->clear_pending();
        g_object_set(tr->appsink, "drop", TRUE, "max-buffers", 1, nullptr);
      } else {
        g_object_set(tr->appsink, "drop", FALSE, "max-buffers", 16, nullptr);
      }
    }
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    playing = true;
  }

  void pull_track_sample_locked(ExtractorTrack &tr, GstClockTime timeout) {
    if (tr.pending || tr.eos || !tr.appsink) return;
    GstSample *s = gst_app_sink_try_pull_sample(GST_APP_SINK(tr.appsink), timeout);
    if (s) {
      GstBuffer *b = gst_sample_get_buffer(s);
      if (b) {
        tr.pending = s;
        tr.pending_pts_us = GST_BUFFER_PTS_IS_VALID(b)
                                ? static_cast<int64_t>(GST_BUFFER_PTS(b) / GST_USECOND)
                                : 0;
        tr.pending_flags = (GST_BUFFER_FLAGS(b) & GST_BUFFER_FLAG_DELTA_UNIT) ? 0u : kSampleFlagSync;
        tr.pending_size = gst_buffer_get_size(b);
      } else {
        gst_sample_unref(s);
      }
    } else if (gst_app_sink_is_eos(GST_APP_SINK(tr.appsink))) {
      tr.eos = true;
    }
  }

  void ensure_current_sample_locked() {
    if (cur_track >= 0 && cur_track < static_cast<int>(tracks.size()) &&
        tracks[cur_track]->selected && tracks[cur_track]->pending) {
      return;
    }
    cur_track = -1;
    if (!pipeline || tracks.empty()) return;
    ensure_playing_locked();

    // First pass: non-blocking pull on every selected track without a pending sample.
    for (auto &tr : tracks) {
      if (tr->selected && !tr->pending && !tr->eos) {
        pull_track_sample_locked(*tr, 0);
      }
    }
    // Second pass: if any selected track still needs a sample and isn't EOS, wait briefly.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < deadline) {
      bool any_pending = false;
      bool any_waiting = false;
      for (auto &tr : tracks) {
        if (!tr->selected) continue;
        if (tr->pending) any_pending = true;
        else if (!tr->eos) any_waiting = true;
      }
      if (!any_waiting) break;
      // If we already have a pending sample on another track, only do a quick 5ms check on the other.
      GstClockTime slice = any_pending ? (5 * GST_MSECOND) : (25 * GST_MSECOND);
      for (auto &tr : tracks) {
        if (tr->selected && !tr->pending && !tr->eos) {
          pull_track_sample_locked(*tr, slice);
        }
      }
      if (any_pending) break;
    }

    int best = -1;
    int64_t best_pts = INT64_MAX;
    for (auto &tr : tracks) {
      if (tr->selected && tr->pending) {
        if (tr->pending_pts_us < best_pts) {
          best_pts = tr->pending_pts_us;
          best = tr->index;
        }
      }
    }
    cur_track = best;
  }
};

} // namespace

extern "C" {

// ---------------------------------------------------------------------------
// AMediaDataSource
// ---------------------------------------------------------------------------
__attribute__((visibility("default")))
void *sd_AMediaDataSource_new(void) {
  return new SdNdkMediaDataSource();
}
__attribute__((visibility("default")))
void sd_AMediaDataSource_delete(void *src) {
  auto *ds = static_cast<SdNdkMediaDataSource *>(src);
  if (!ds) return;
  delete ds;
}
__attribute__((visibility("default")))
void sd_AMediaDataSource_setUserdata(void *src, void *userdata) {
  auto *ds = static_cast<SdNdkMediaDataSource *>(src);
  if (ds) ds->userdata = userdata;
}
__attribute__((visibility("default")))
void sd_AMediaDataSource_setReadAt(void *src, ReadAtCb cb) {
  auto *ds = static_cast<SdNdkMediaDataSource *>(src);
  if (ds) ds->read_at = cb;
}
__attribute__((visibility("default")))
void sd_AMediaDataSource_setGetSize(void *src, GetSizeCb cb) {
  auto *ds = static_cast<SdNdkMediaDataSource *>(src);
  if (ds) ds->get_size = cb;
}
__attribute__((visibility("default")))
void sd_AMediaDataSource_setClose(void *src, CloseCb cb) {
  auto *ds = static_cast<SdNdkMediaDataSource *>(src);
  if (ds) ds->close_cb = cb;
}

// ---------------------------------------------------------------------------
// AMediaExtractor
// ---------------------------------------------------------------------------
__attribute__((visibility("default")))
void *sd_AMediaExtractor_new(void) {
  return new SdNdkMediaExtractor();
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_delete(void *e) {
  delete static_cast<SdNdkMediaExtractor *>(e);
  return kMediaOk;
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_setDataSourceFd(void *e, int fd, off64_t offset, off64_t length) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex || fd < 0 || offset < 0) return kMediaErrorInvalidParam;
  ex->teardown();
  struct stat st{};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || offset > st.st_size) {
    return kMediaErrorIo;
  }
  int dup_fd = dup(fd);
  if (dup_fd < 0) return kMediaErrorIo;
  {
    std::lock_guard<std::mutex> sg(ex->source_lock);
    ex->fd = dup_fd;
    ex->fd_offset = static_cast<int64_t>(offset);
    int64_t avail = static_cast<int64_t>(st.st_size) - ex->fd_offset;
    ex->total_size = (length < 0) ? avail : std::min<int64_t>(static_cast<int64_t>(length), avail);
    ex->cursor = 0;
  }
  return ex->start_preroll();
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_setDataSource(void *e, const char *location) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex || !location || !*location) return kMediaErrorInvalidParam;
  const char *path = location;
  if (strncmp(location, "file://", 7) == 0) path = location + 7;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return kMediaErrorIo;
  struct stat st{};
  int64_t sz = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) ? static_cast<int64_t>(st.st_size) : -1;
  int32_t rc = sd_AMediaExtractor_setDataSourceFd(e, fd, 0, sz);
  close(fd);
  return rc;
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_setDataSourceWithHeaders(void *e, const char *location,
                                                    size_t, const char **, const char **) {
  return sd_AMediaExtractor_setDataSource(e, location);
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_setDataSourceCustom(void *e, void *src) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  auto *ds = static_cast<SdNdkMediaDataSource *>(src);
  if (!ex || !ds) return kMediaErrorInvalidParam;
  ex->teardown();
  int64_t sz = ds->call_get_size();
  {
    std::lock_guard<std::mutex> sg(ex->source_lock);
    ex->custom_source = ds;
    ex->total_size = sz;
    ex->cursor = 0;
  }
  return ex->start_preroll();
}
__attribute__((visibility("default")))
size_t sd_AMediaExtractor_getTrackCount(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return 0;
  std::lock_guard<std::mutex> g(ex->lock);
  return ex->tracks.size();
}
__attribute__((visibility("default")))
void *sd_AMediaExtractor_getTrackFormat(void *e, size_t idx) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return nullptr;
  std::lock_guard<std::mutex> g(ex->lock);
  if (idx >= ex->tracks.size()) return nullptr;
  return new SdNdkMediaFormat(ex->tracks[idx]->format);
}
__attribute__((visibility("default")))
void *sd_AMediaExtractor_getFileFormat(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return nullptr;
  auto *fmt = new SdNdkMediaFormat();
  fmt->set_string("mime", "video/mp4");
  return fmt;
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_selectTrack(void *e, size_t idx) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return kMediaErrorInvalidParam;
  std::lock_guard<std::mutex> g(ex->lock);
  if (idx >= ex->tracks.size()) return kMediaErrorInvalidParam;
  ex->tracks[idx]->selected = true;
  if (ex->playing) {
    g_object_set(ex->tracks[idx]->appsink, "drop", FALSE, "max-buffers", 16, nullptr);
  }
  return kMediaOk;
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_unselectTrack(void *e, size_t idx) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return kMediaErrorInvalidParam;
  std::lock_guard<std::mutex> g(ex->lock);
  if (idx >= ex->tracks.size()) return kMediaErrorInvalidParam;
  ex->tracks[idx]->selected = false;
  ex->tracks[idx]->clear_pending();
  if (ex->cur_track == static_cast<int>(idx)) ex->cur_track = -1;
  if (ex->playing) {
    g_object_set(ex->tracks[idx]->appsink, "drop", TRUE, "max-buffers", 1, nullptr);
  }
  return kMediaOk;
}
__attribute__((visibility("default")))
int sd_AMediaExtractor_getSampleTrackIndex(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return -1;
  std::lock_guard<std::mutex> g(ex->lock);
  ex->ensure_current_sample_locked();
  return ex->cur_track;
}
__attribute__((visibility("default")))
int64_t sd_AMediaExtractor_getSampleTime(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return -1;
  std::lock_guard<std::mutex> g(ex->lock);
  ex->ensure_current_sample_locked();
  if (ex->cur_track < 0) return -1;
  return ex->tracks[ex->cur_track]->pending_pts_us;
}
__attribute__((visibility("default")))
uint32_t sd_AMediaExtractor_getSampleFlags(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return 0;
  std::lock_guard<std::mutex> g(ex->lock);
  ex->ensure_current_sample_locked();
  if (ex->cur_track < 0) return 0;
  return ex->tracks[ex->cur_track]->pending_flags;
}
__attribute__((visibility("default")))
ssize_t sd_AMediaExtractor_getSampleSize(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return -1;
  std::lock_guard<std::mutex> g(ex->lock);
  ex->ensure_current_sample_locked();
  if (ex->cur_track < 0) return -1;
  return static_cast<ssize_t>(ex->tracks[ex->cur_track]->pending_size);
}
__attribute__((visibility("default")))
ssize_t sd_AMediaExtractor_readSampleData(void *e, uint8_t *buffer, size_t capacity) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex || !buffer) return -1;
  std::lock_guard<std::mutex> g(ex->lock);
  ex->ensure_current_sample_locked();
  if (ex->cur_track < 0) return -1;
  auto &tr = *ex->tracks[ex->cur_track];
  if (!tr.pending) return -1;
  GstBuffer *b = gst_sample_get_buffer(tr.pending);
  if (!b) return -1;
  GstMapInfo map;
  if (!gst_buffer_map(b, &map, GST_MAP_READ)) return -1;
  size_t copy_n = std::min<size_t>(capacity, map.size);
  memcpy(buffer, map.data, copy_n);
  gst_buffer_unmap(b, &map);
  return static_cast<ssize_t>(copy_n);
}
__attribute__((visibility("default")))
bool sd_AMediaExtractor_advance(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return false;
  std::lock_guard<std::mutex> g(ex->lock);
  ex->ensure_current_sample_locked();
  if (ex->cur_track < 0) return false;
  ex->tracks[ex->cur_track]->clear_pending();
  ex->cur_track = -1;
  ex->ensure_current_sample_locked();
  return ex->cur_track >= 0;
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_seekTo(void *e, int64_t seekPosUs, int mode) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return kMediaErrorInvalidParam;
  std::lock_guard<std::mutex> g(ex->lock);
  if (!ex->pipeline) return kMediaErrorUnknown;
  ex->ensure_playing_locked();
  for (auto &tr : ex->tracks) {
    tr->clear_pending();
    tr->eos = false;
  }
  ex->cur_track = -1;
  gint64 target_ns = std::max<int64_t>(0, seekPosUs) * 1000LL;
  GstSeekFlags flags = static_cast<GstSeekFlags>(
      GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT |
      ((mode == 0 /* PREVIOUS_SYNC */) ? GST_SEEK_FLAG_SNAP_BEFORE :
       (mode == 1 /* NEXT_SYNC */) ? GST_SEEK_FLAG_SNAP_AFTER : GST_SEEK_FLAG_SNAP_NEAREST));
  if (!gst_element_seek_simple(ex->pipeline, GST_FORMAT_TIME, flags, target_ns)) {
    gst_element_seek_simple(ex->pipeline, GST_FORMAT_TIME,
                            static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
                            target_ns);
  }
  gst_element_get_state(ex->pipeline, nullptr, nullptr, 500 * GST_MSECOND);
  return kMediaOk;
}
__attribute__((visibility("default")))
int64_t sd_AMediaExtractor_getCachedDuration(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (!ex) return -1;
  std::lock_guard<std::mutex> g(ex->lock);
  return ex->duration_us > 0 ? ex->duration_us : 0;
}
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_getSampleFormat(void *e, void *fmt_out) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  auto *dst = static_cast<SdNdkMediaFormat *>(fmt_out);
  if (!ex || !dst) return kMediaErrorInvalidParam;
  std::lock_guard<std::mutex> g(ex->lock);
  ex->ensure_current_sample_locked();
  if (ex->cur_track < 0) return kMediaErrorUnknown;
  *dst = ex->tracks[ex->cur_track]->format;
  return kMediaOk;
}
__attribute__((visibility("default")))
void *sd_AMediaExtractor_getPsshInfo(void *) { return nullptr; }
__attribute__((visibility("default")))
int32_t sd_AMediaExtractor_getSampleCryptoInfo(void *, void *) { return kMediaErrorUnsupported; }
__attribute__((visibility("default")))
void sd_AMediaExtractor_disconnect(void *e) {
  auto *ex = static_cast<SdNdkMediaExtractor *>(e);
  if (ex) ex->teardown();
}

} // extern "C"
