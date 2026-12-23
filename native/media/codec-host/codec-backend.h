#pragma once

#include <cstddef>
#include <cstdint>
#include <jni.h>
#include <string>
#include <vector>

// All host media entry points share the same initialization and plugin checks.
extern "C" bool sd_host_gst_ready();
extern "C" void sd_codec_probe_child(const char *factory, const char *filename);

struct SdCodecDescriptor {
  std::string android_name;
  std::string mime;
  std::string gst_factory;
  std::string gst_parser;
  std::string backend_tier; // "gst-droid", "v4l2", "software"
  bool is_encoder = false;
  bool is_hardware = false;
  bool is_video = true;
};

struct SdCodecInventory {
  std::string active_tier; // "gst-droid", "v4l2", "software", "none"
  int hw_video_decoders = 0;
  int hw_video_encoders = 0;
  int sw_video_decoders = 0;
  int audio_decoders = 0;
  std::vector<SdCodecDescriptor> codecs;
};

// Probes live GStreamer 1.0 codec factories in strict priority order:
// gst-droid (libhybris Android 9-14 HAL) -> v4l2codecs (mainline) -> software.
SdCodecInventory sd_probe_codec_inventory();
std::string sd_codec_inventory_json();

// Installs android.media.MediaCodec and android.media.MediaCodecList JNI hooks.
bool sd_install_mediacodec_jni(JNIEnv *env, JavaVM *vm,
                               void *(*anative_from_surface)(JNIEnv *, jobject),
                               void (*anative_release)(void *),
                               int (*anative_geometry)(void *, int32_t, int32_t, int32_t),
                               int (*anative_lock)(void *, void *, void *),
                               int (*anative_post)(void *));

// Pure C/C++ session API shared by both Java MediaCodec JNI and NDK AMediaCodec bridge.
struct SdCodecBufferInfo {
  int32_t offset = 0;
  int32_t size = 0;
  int64_t pts_us = 0;
  uint32_t flags = 0;
};

struct SdCodecSession;

SdCodecSession *sd_codec_session_create(const char *name_or_mime, bool by_type, bool encoder);
void sd_codec_session_destroy(SdCodecSession *s);
int sd_codec_session_configure(SdCodecSession *s, const char *mime, int width, int height,
                               int sample_rate, int channels,
                               const uint8_t *csd0, size_t csd0_len,
                               const uint8_t *csd1, size_t csd1_len,
                               void *anative_window, uint32_t flags);
int sd_codec_session_start(SdCodecSession *s);
int sd_codec_session_stop(SdCodecSession *s);
int sd_codec_session_flush(SdCodecSession *s);
int sd_codec_session_dequeue_input(SdCodecSession *s, int64_t timeout_us);
uint8_t *sd_codec_session_input_buffer(SdCodecSession *s, int idx, size_t *out_cap);
int sd_codec_session_queue_input(SdCodecSession *s, int idx, size_t offset, size_t size,
                                 int64_t pts_us, uint32_t flags);
int sd_codec_session_dequeue_output(SdCodecSession *s, SdCodecBufferInfo *info, int64_t timeout_us);
uint8_t *sd_codec_session_output_buffer(SdCodecSession *s, int idx, size_t *out_cap);
int sd_codec_session_release_output(SdCodecSession *s, int idx, bool render);
void sd_codec_session_output_format(SdCodecSession *s, int *width, int *height,
                                    int *stride, int *color_format,
                                    int *sample_rate, int *channels);
const char *sd_codec_session_name(SdCodecSession *s);
const char *sd_codec_session_mime(SdCodecSession *s);
const char *sd_codec_session_backend(SdCodecSession *s);

// Optional encoder parameters (<= 0 leaves default / auto).
struct SdCodecEncoderParams {
  int32_t bitrate = 0;
  int32_t frame_rate = 0;
  int32_t color_format = 0;
  int32_t i_frame_interval = 0;
  int32_t bitrate_mode = 0;
  int32_t profile = 0;
  int32_t level = 0;
  int32_t stride = 0;
  int32_t slice_height = 0;
};
void sd_codec_session_set_encoder_params(SdCodecSession *s, const SdCodecEncoderParams &params);
int sd_codec_session_signal_eos(SdCodecSession *s);
int sd_codec_session_set_parameters(SdCodecSession *s, int32_t video_bitrate, bool request_sync);

// Internal helpers shared inside libsdmediaplayer-host.so (used by player-host.cpp)
// for zero-copy DroidMediaQueueBuffer -> EGLImage rendering and NEON 4:2:0 fallback.
struct SdDroidEglBlitter;
bool sd_droid_egl_available();
bool sd_droid_egl_has_buffer(void *gst_buffer);
bool sd_droid_egl_get_size(void *gst_buffer, int *out_w, int *out_h);
SdDroidEglBlitter *sd_droid_egl_create();
bool sd_droid_egl_render_buffer(SdDroidEglBlitter *blitter, void *anative_window,
                                void *gst_buffer, int vis_w, int vis_h, int64_t pts_us);
void sd_droid_egl_detach(SdDroidEglBlitter *blitter);
void sd_droid_egl_destroy(SdDroidEglBlitter *blitter);
void sd_convert_yuv420_to_rgba_direct(const void *gst_video_frame, int gst_video_format,
                                      bool bt709, uint8_t *dst_base, int dst_stride,
                                      int cols, int rows);
