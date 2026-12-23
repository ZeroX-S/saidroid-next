// Link the real codec implementation with one injectable GStreamer write map.
#include "../codec-host.cpp"
#include <cassert>

static bool fail_write, released;
static std::atomic<int> callbacks{0};
extern "C" gboolean __real_gst_buffer_map(GstBuffer *, GstMapInfo *, GstMapFlags);
extern "C" gboolean __wrap_gst_buffer_map(GstBuffer *buf, GstMapInfo *map, GstMapFlags flags) {
  if (fail_write && flags == GST_MAP_WRITE) {
    gst_mini_object_weak_ref(GST_MINI_OBJECT(buf),
        [](gpointer, GstMiniObject *) { released = true; }, nullptr);
    return FALSE;
  }
  return __real_gst_buffer_map(buf, map, flags);
}

using Bytes = std::vector<uint8_t>;
static Bytes header() {
  Bytes data(23);
  data[0] = 1;
  data[21] = 3;
  data[22] = 3;
  for (unsigned type : {32, 33, 34})
    data.insert(data.end(), {uint8_t(type), 0, 1, 0, 3, uint8_t(type << 1), 1, 0x80});
  return data;
}

static void framing() {
  bool embedded = false;
  auto caps = [&](const Bytes &b) {
    return input_caps_for_mime("video/hevc", 64, 64, 0, 0, b, false, &embedded);
  };
  Bytes hvcc = header();
  assert(caps(hvcc).find("hvc1,alignment=au,codec_data=") != std::string::npos && embedded);
  for (size_t n = 1; n < hvcc.size(); ++n) assert(caps(Bytes(hvcc.begin(), hvcc.begin()+n)).empty());
  for (auto index : {0, 22, 25, 27, 29}) {
    auto broken = hvcc;
    broken[index] = 0;
    assert(caps(broken).empty() && !embedded);
  }
  hvcc.push_back(0);
  assert(caps(hvcc).empty());
  for (Bytes b : {Bytes{0,0,1,64,1,0x80}, Bytes{0,0,0,1,66,1,0x80}})
    assert(caps(b) == "video/x-h265,stream-format=byte-stream,alignment=au" && !embedded);
  assert(caps({0,0,0,1}).empty() && caps({0,0,0,3,64,1,0x80}).empty());
  HevcUnits units;
  Bytes sync{0,0,1,38,1,0x80}, framed;
  assert(hevc_units(sync.data(), sync.size(), 0, units, &framed, 4) && units.sync && units.picture);
  assert(framed == Bytes({0,0,0,3,38,1,0x80}));
  assert(hevc_units(framed.data(), framed.size(), 4, units));
  assert(!hevc_units(framed.data(), framed.size()-1, 4, units));
}

static void injection() {
  SdCodecSession s({"fixture", "video/hevc", "identity", "", "fixture", false, true, true});
  s.csd = {0,0,1,64,1,0x80};
  s.reset_progress();
  s.appsrc = gst_element_factory_make("appsrc", nullptr);
  assert(s.appsrc);
  s.started = true;
  s.input_owned_by_client[0] = true;
  s.input_slots[0] = {0,0,1,38,1,0x80};
  fail_write = true;
  assert(sd_codec_session_queue_input(&s, 0, 0, 6, 0, 1) == -EIO);
  fail_write = false;
  assert(released && !s.input_owned_by_client[0] && !s.appsrc_queued && !s.in_frames && !s.csd_sent);
  assert(!gst_app_src_get_current_level_bytes(GST_APP_SRC(s.appsrc)));
  s.input_slots[0] = Bytes(23, 1);
  assert(sd_codec_session_queue_input(&s, 0, 0, 23, 0, kFlagCodecConfig) == -EINVAL);
  gst_object_unref(s.appsrc);
  s.appsrc = nullptr;
  s.started = false;
  s.mime = "video/x-vnd.on2.vp8";
  assert(!build_and_start_pipeline(&s, "identity ! unavailable_codec_fixture"));
  assert(!s.pipeline && !s.appsrc && !s.appsink);
  auto error = g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE, "decode failure");
  auto msg = gst_message_new_error(nullptr, error, "decode stage\nnot-negotiated codec_data=(buffer)DEADBEEF");
  on_video_bus_sync(nullptr, msg, &s);
  gst_message_unref(msg);
  g_error_free(error);
  assert(s.pipeline_error && s.bus_errors == 1);
  assert(codec_diagnostic(std::string(500, 'x').c_str()).size() == 240);
}

// An actual appsrc feeding a sink that consumes buffers without output.
// No fabricated decoder output or access to hardware.
static void stall() {
  SdCodecSession s({"fixture", "video/hevc", "fakesink", "", "fixture", false, true, true});
  s.pipeline = gst_parse_launch("appsrc name=src format=time ! fakesink sync=false async=false", nullptr);
  assert(s.pipeline);
  s.appsrc = gst_bin_get_by_name(GST_BIN(s.pipeline), "src");
  assert(s.appsrc);
  gst_object_unref(s.appsrc);
  GstPad *pad = gst_element_get_static_pad(s.appsrc, "src");
  gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, on_appsrc_pad_buffer, &s, nullptr);
  gst_object_unref(pad);
  s.active_factory = s.desc.gst_factory;
  s.started = true;
  s.csd = header();
  s.reset_progress();
  assert(s.first.parameters == 7);
  assert(gst_element_set_state(s.pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
  auto push = [&](uint8_t type) {
    int idx = sd_codec_session_dequeue_input(&s, 1000000);
    assert(idx >= 0);
    s.input_slots[idx] = {0,0,0,3, uint8_t(type << 1),1,0x80};
    assert(!sd_codec_session_queue_input(&s, idx, 0, 7, s.in_frames * 40000, 0));
  };
  for (int i=0; i<20; ++i) push(1);
  assert(!s.first.armed() && !s.first.pictures);
  push(19);
  for (int i=1; i<16; ++i) push(1);
  assert(s.first.armed());
  s.reset_progress();
  assert(!s.first.armed());
  for (int i=0; i<64; ++i) push(i ? 1 : 19);
  assert(s.first.full() && sd_codec_session_dequeue_input(&s, 0) == kInfoTryAgainLater);
  s.ndk_async_enabled = s.async_callback = true;
  s.ndk_async_cb.onAsyncError = [](void *, void *, int32_t code, int32_t action, const char *detail) {
    assert(code == -ETIMEDOUT && action == 2 && strstr(detail, "first frame"));
    ++callbacks;
  };
  s.watchdog = std::thread(first_output_watchdog, &s);
  SdCodecBufferInfo info;
  assert(sd_codec_session_dequeue_output(&s, &info, 7000000) == -ETIMEDOUT);
  assert(sd_codec_session_dequeue_input(&s, 0) == -ETIMEDOUT && s.pipeline_error);
  for (int i=0; i<100 && !callbacks; ++i) usleep(10000);
  assert(callbacks == 1);
  sd_codec_session_stop(&s);
}

int main(int argc, char **argv) {
  assert(!atexit([] { int fd = creat(getenv("EXIT_MARKER"), 0600); if (fd >= 0) close(fd); }));
  if (argc == 4 && !strcmp(argv[1], "--codec-probe")) sd_codec_probe_child(argv[2], argv[3]);
  struct sigaction before{}, after{};
  assert(!sigaction(SIGSEGV, nullptr, &before));
  assert(sd_host_gst_ready() && !gst_segtrap_is_enabled());
  assert(!sigaction(SIGSEGV, nullptr, &after) && before.sa_handler == after.sa_handler);
  assert(!has_gst_factory("sdfaultdec") && !has_gst_factory("sdhangdec"));
  assert(has_gst_factory("fakesink") && access(getenv("EXIT_MARKER"), F_OK));
  framing();
  injection();
  stall();
  _exit(0);
}
