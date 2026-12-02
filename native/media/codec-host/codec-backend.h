#pragma once

#include <cstddef>
#include <cstdint>
#include <jni.h>
#include <string>
#include <vector>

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
