#include "sched-policy.hpp"
#include <pulse/pulseaudio.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using SLuint8 = uint8_t;
using SLint16 = int16_t;
using SLuint16 = uint16_t;
using SLint32 = int32_t;
using SLuint32 = uint32_t;
using SLboolean = SLuint32;
using SLresult = SLuint32;
using SLmillibel = SLint16;
using SLmillisecond = SLuint32;
using SLpermille = SLint16;
using SLchar = uint8_t;

struct SdSLInterfaceID {
  SLuint32 time_low;
  SLuint16 time_mid;
  SLuint16 time_hi_and_version;
  SLuint16 clock_seq;
  SLuint8 node[6];
};
using SLInterfaceID = const SdSLInterfaceID *;

constexpr SLboolean kSLBooleanFalse = 0;
constexpr SLboolean kSLBooleanTrue = 1;

constexpr SLresult kSLResultSuccess = 0;
constexpr SLresult kSLResultPreconditionsViolated = 1;
constexpr SLresult kSLResultParameterInvalid = 2;
constexpr SLresult kSLResultMemoryFailure = 3;
constexpr SLresult kSLResultBufferInsufficient = 7;
constexpr SLresult kSLResultFeatureUnsupported = 12;

constexpr SLuint32 kSLObjectStateUnrealized = 1;
constexpr SLuint32 kSLObjectStateRealized = 2;

constexpr SLuint32 kSLPlayStateStopped = 1;
constexpr SLuint32 kSLPlayStatePaused = 2;
constexpr SLuint32 kSLPlayStatePlaying = 3;

constexpr SLuint32 kSLRecordStateStopped = 1;
constexpr SLuint32 kSLRecordStatePaused = 2;
constexpr SLuint32 kSLRecordStateRecording = 3;

constexpr SLuint32 kSLDataFormatPCM = 2;
constexpr SLuint32 kSLAndroidDataFormatPCMEx = 4;
constexpr SLuint32 kSLAndroidPcmRepSignedInt = 1;
constexpr SLuint32 kSLAndroidPcmRepUnsignedInt = 2;
constexpr SLuint32 kSLAndroidPcmRepFloat = 3;

constexpr SLmillibel kSLMillibelMin = -32768;

// Exact bit-verified UUIDs extracted from API 28 libOpenSLES.so + libwilhelm.so.
static const SdSLInterfaceID kSL_IID_NULL = {
    0xec7178ecu, 0xe5e1u, 0x4432u, 0xa3f4u, {0x46, 0x57, 0xe6, 0x79, 0x52, 0x10}};
static const SdSLInterfaceID kSL_IID_OBJECT = {
    0x79216360u, 0xddd7u, 0x11dbu, 0xac16u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_ENGINE = {
    0x8d97c260u, 0xddd4u, 0x11dbu, 0x958fu, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_OUTPUTMIX = {
    0x97750f60u, 0xddd7u, 0x11dbu, 0x92b1u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_PLAY = {
    0xef0bd9c0u, 0xddd7u, 0x11dbu, 0xbf49u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_RECORD = {
    0xc5657aa0u, 0xdddbu, 0x11dbu, 0x82f7u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_VOLUME = {
    0x09e8ede0u, 0xdddeu, 0x11dbu, 0xb4f6u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_MUTESOLO = {
    0x5a28ebe0u, 0xddd7u, 0x11dbu, 0x8220u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_BUFFERQUEUE = {
    0x2bc99cc0u, 0xddd4u, 0x11dbu, 0x8d99u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_ANDROIDSIMPLEBUFFERQUEUE = {
    0x198e4940u, 0xc5d7u, 0x11dfu, 0xa2a6u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_ANDROIDCONFIGURATION = {
    0x89f6a7e0u, 0xbeacu, 0x11dfu, 0x8b5cu, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_EFFECTSEND = {
    0x56e7d200u, 0xddd4u, 0x11dbu, 0xaefbu, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_ENVIRONMENTALREVERB = {
    0xc2e5d5f0u, 0x94bdu, 0x4763u, 0x9cacu, {0x4e, 0x23, 0x4d, 0x06, 0x83, 0x9e}};
static const SdSLInterfaceID kSL_IID_PLAYBACKRATE = {
    0x2e3b2a40u, 0xdddau, 0x11dbu, 0xa349u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_DYNAMICINTERFACEMANAGEMENT = {
    0x63936540u, 0xf775u, 0x11dbu, 0x9cc4u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_ANDROIDACOUSTICECHOCANCELLATION = {
    0x7b491460u, 0x8d4du, 0x11e0u, 0xbd61u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_ANDROIDAUTOMATICGAINCONTROL = {
    0x0a8abfe0u, 0x654cu, 0x11e0u, 0xba26u, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};
static const SdSLInterfaceID kSL_IID_ANDROIDNOISESUPPRESSION = {
    0x58b4b260u, 0x8e06u, 0x11e0u, 0xaa8eu, {0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b}};

static bool iid_eq(SLInterfaceID a, const SdSLInterfaceID &b) {
  return a != nullptr && memcmp(a, &b, sizeof(SdSLInterfaceID)) == 0;
}

struct SLDataSource {
  void *pLocator;
  void *pFormat;
};
struct SLDataSink {
  void *pLocator;
  void *pFormat;
};
struct SLDataFormat_PCM {
  SLuint32 formatType;
  SLuint32 numChannels;
  SLuint32 samplesPerSec;
  SLuint32 bitsPerSample;
  SLuint32 containerSize;
  SLuint32 channelMask;
  SLuint32 endianness;
};
struct SLAndroidDataFormat_PCM_EX {
  SLuint32 formatType;
  SLuint32 numChannels;
  SLuint32 sampleRate;
  SLuint32 bitsPerSample;
  SLuint32 containerSize;
  SLuint32 channelMask;
  SLuint32 endianness;
  SLuint32 representation;
};
struct SLBufferQueueState {
  SLuint32 count;
  SLuint32 playIndex;
};

struct SdSLObjectItf_;
struct SdSLEngineItf_;
struct SdSLPlayItf_;
struct SdSLRecordItf_;
struct SdSLBufferQueueItf_;
struct SdSLVolumeItf_;
struct SdSLMuteSoloItf_;
struct SdSLAndroidConfigurationItf_;
struct SdSLOutputMixItf_;
struct SdSLEffectSendItf_;
struct SdSLEnvReverbItf_;
struct SdSLPlaybackRateItf_;
struct SdSLAndroidEffectToggleItf_;

using SLObjectItf = const SdSLObjectItf_ *const *;
using SLEngineItf = const SdSLEngineItf_ *const *;
using SLPlayItf = const SdSLPlayItf_ *const *;
using SLRecordItf = const SdSLRecordItf_ *const *;
using SLBufferQueueItf = const SdSLBufferQueueItf_ *const *;
using SLVolumeItf = const SdSLVolumeItf_ *const *;
using SLMuteSoloItf = const SdSLMuteSoloItf_ *const *;
using SLAndroidConfigurationItf = const SdSLAndroidConfigurationItf_ *const *;
using SLOutputMixItf = const SdSLOutputMixItf_ *const *;
using SLEffectSendItf = const SdSLEffectSendItf_ *const *;
using SLEnvReverbItf = const SdSLEnvReverbItf_ *const *;
using SLPlaybackRateItf = const SdSLPlaybackRateItf_ *const *;
using SLAndroidEffectToggleItf = const SdSLAndroidEffectToggleItf_ *const *;

using slObjectCallback = void (*)(SLObjectItf, const void *, SLuint32, SLresult, SLuint32, void *);
using slPlayCallback = void (*)(SLPlayItf, void *, SLuint32);
using slRecordCallback = void (*)(SLRecordItf, void *, SLuint32);
using slBufferQueueCallback = void (*)(SLBufferQueueItf, void *);

struct SdSLObjectItf_ {
  SLresult (*Realize)(SLObjectItf, SLboolean);
  SLresult (*Resume)(SLObjectItf, SLboolean);
  SLresult (*GetState)(SLObjectItf, SLuint32 *);
  SLresult (*GetInterface)(SLObjectItf, SLInterfaceID, void *);
  SLresult (*RegisterCallback)(SLObjectItf, slObjectCallback, void *);
  void (*AbortAsyncOperation)(SLObjectItf);
  void (*Destroy)(SLObjectItf);
  SLresult (*SetPriority)(SLObjectItf, SLint32, SLboolean);
  SLresult (*GetPriority)(SLObjectItf, SLint32 *, SLboolean *);
  SLresult (*SetLossOfControlInterfaces)(SLObjectItf, SLint16, SLInterfaceID *, SLboolean);
};

struct SdSLEngineItf_ {
  SLresult (*CreateLEDDevice)(SLEngineItf, SLObjectItf *, SLuint32, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateVibraDevice)(SLEngineItf, SLObjectItf *, SLuint32, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateAudioPlayer)(SLEngineItf, SLObjectItf *, SLDataSource *, SLDataSink *, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateAudioRecorder)(SLEngineItf, SLObjectItf *, SLDataSource *, SLDataSink *, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateMidiPlayer)(SLEngineItf, SLObjectItf *, SLDataSource *, SLDataSource *, SLDataSink *, SLDataSink *, SLDataSink *, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateListener)(SLEngineItf, SLObjectItf *, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*Create3DGroup)(SLEngineItf, SLObjectItf *, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateOutputMix)(SLEngineItf, SLObjectItf *, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateMetadataExtractor)(SLEngineItf, SLObjectItf *, SLDataSource *, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateExtensionObject)(SLEngineItf, SLObjectItf *, void *, SLuint32, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*QueryNumSupportedInterfaces)(SLEngineItf, SLuint32, SLuint32 *);
  SLresult (*QuerySupportedInterfaces)(SLEngineItf, SLuint32, SLuint32, SLInterfaceID *);
  SLresult (*QueryNumSupportedExtensions)(SLEngineItf, SLuint32 *);
  SLresult (*QuerySupportedExtension)(SLEngineItf, SLuint32, SLchar *, SLint16 *);
  SLresult (*IsExtensionSupported)(SLEngineItf, const SLchar *, SLboolean *);
};

struct SdSLPlayItf_ {
  SLresult (*SetPlayState)(SLPlayItf, SLuint32);
  SLresult (*GetPlayState)(SLPlayItf, SLuint32 *);
  SLresult (*GetDuration)(SLPlayItf, SLmillisecond *);
  SLresult (*GetPosition)(SLPlayItf, SLmillisecond *);
  SLresult (*RegisterCallback)(SLPlayItf, slPlayCallback, void *);
  SLresult (*SetCallbackEventsMask)(SLPlayItf, SLuint32);
  SLresult (*GetCallbackEventsMask)(SLPlayItf, SLuint32 *);
  SLresult (*SetMarkerPosition)(SLPlayItf, SLmillisecond);
  SLresult (*ClearMarkerPosition)(SLPlayItf);
  SLresult (*GetMarkerPosition)(SLPlayItf, SLmillisecond *);
  SLresult (*SetPositionUpdatePeriod)(SLPlayItf, SLmillisecond);
  SLresult (*GetPositionUpdatePeriod)(SLPlayItf, SLmillisecond *);
};

struct SdSLRecordItf_ {
  SLresult (*SetRecordState)(SLRecordItf, SLuint32);
  SLresult (*GetRecordState)(SLRecordItf, SLuint32 *);
  SLresult (*SetDurationLimit)(SLRecordItf, SLmillisecond);
  SLresult (*GetPosition)(SLRecordItf, SLmillisecond *);
  SLresult (*RegisterCallback)(SLRecordItf, slRecordCallback, void *);
  SLresult (*SetCallbackEventsMask)(SLRecordItf, SLuint32);
  SLresult (*GetCallbackEventsMask)(SLRecordItf, SLuint32 *);
  SLresult (*SetMarkerPosition)(SLRecordItf, SLmillisecond);
  SLresult (*ClearMarkerPosition)(SLRecordItf);
  SLresult (*GetMarkerPosition)(SLRecordItf, SLmillisecond *);
  SLresult (*SetPositionUpdatePeriod)(SLRecordItf, SLmillisecond);
  SLresult (*GetPositionUpdatePeriod)(SLRecordItf, SLmillisecond *);
};

struct SdSLBufferQueueItf_ {
  SLresult (*Enqueue)(SLBufferQueueItf, const void *, SLuint32);
  SLresult (*Clear)(SLBufferQueueItf);
  SLresult (*GetState)(SLBufferQueueItf, SLBufferQueueState *);
  SLresult (*RegisterCallback)(SLBufferQueueItf, slBufferQueueCallback, void *);
};

struct SdSLVolumeItf_ {
  SLresult (*SetVolumeLevel)(SLVolumeItf, SLmillibel);
  SLresult (*GetVolumeLevel)(SLVolumeItf, SLmillibel *);
  SLresult (*GetMaxVolumeLevel)(SLVolumeItf, SLmillibel *);
  SLresult (*SetMute)(SLVolumeItf, SLboolean);
  SLresult (*GetMute)(SLVolumeItf, SLboolean *);
  SLresult (*EnableStereoPosition)(SLVolumeItf, SLboolean);
  SLresult (*IsEnabledStereoPosition)(SLVolumeItf, SLboolean *);
  SLresult (*SetStereoPosition)(SLVolumeItf, SLpermille);
  SLresult (*GetStereoPosition)(SLVolumeItf, SLpermille *);
};

struct SdSLMuteSoloItf_ {
  SLresult (*SetChannelMute)(SLMuteSoloItf, SLuint8, SLboolean);
  SLresult (*GetChannelMute)(SLMuteSoloItf, SLuint8, SLboolean *);
  SLresult (*SetChannelSolo)(SLMuteSoloItf, SLuint8, SLboolean);
  SLresult (*GetChannelSolo)(SLMuteSoloItf, SLuint8, SLboolean *);
  SLresult (*GetNumChannels)(SLMuteSoloItf, SLuint8 *);
};

struct SdSLAndroidConfigurationItf_ {
  SLresult (*SetConfiguration)(SLAndroidConfigurationItf, const SLchar *, const void *, SLuint32);
  SLresult (*GetConfiguration)(SLAndroidConfigurationItf, const SLchar *, SLuint32 *, void *);
  SLresult (*AcquireJavaProxy)(SLAndroidConfigurationItf, SLuint32, void *);
  SLresult (*ReleaseJavaProxy)(SLAndroidConfigurationItf, SLuint32);
};

struct SdSLOutputMixItf_ {
  SLresult (*GetDestinationOutputDeviceIDs)(SLOutputMixItf, SLint32 *, SLuint32 *);
  SLresult (*RegisterDeviceChangeCallback)(SLOutputMixItf, void *, void *);
  SLresult (*ReRoute)(SLOutputMixItf, SLint32, SLuint32 *);
};

struct SdSLEffectSendItf_ {
  SLresult (*EnableEffectSend)(SLEffectSendItf, const void *, SLboolean, SLmillibel);
  SLresult (*IsEnabledEffectSend)(SLEffectSendItf, const void *, SLboolean *);
  SLresult (*SetDirectLevel)(SLEffectSendItf, SLmillibel);
  SLresult (*GetDirectLevel)(SLEffectSendItf, SLmillibel *);
  SLresult (*SetSendLevel)(SLEffectSendItf, const void *, SLmillibel);
  SLresult (*GetSendLevel)(SLEffectSendItf, const void *, SLmillibel *);
};

struct SdSLPlaybackRateItf_ {
  SLresult (*SetRate)(SLPlaybackRateItf, SLpermille);
  SLresult (*GetRate)(SLPlaybackRateItf, SLpermille *);
  SLresult (*SetPropertyConstraints)(SLPlaybackRateItf, SLuint32);
  SLresult (*GetProperties)(SLPlaybackRateItf, SLuint32 *);
  SLresult (*GetCapabilitiesOfRate)(SLPlaybackRateItf, SLpermille, SLuint32 *);
  SLresult (*GetRateRange)(SLPlaybackRateItf, SLuint8, SLpermille *, SLpermille *, SLpermille *, SLuint32 *);
};

struct SdSLEnvReverbItf_ {
  SLresult (*SetRoomLevel)(SLEnvReverbItf, SLmillibel);
  SLresult (*GetRoomLevel)(SLEnvReverbItf, SLmillibel *);
  SLresult (*SetRoomHFLevel)(SLEnvReverbItf, SLmillibel);
  SLresult (*GetRoomHFLevel)(SLEnvReverbItf, SLmillibel *);
  SLresult (*SetDecayTime)(SLEnvReverbItf, SLmillisecond);
  SLresult (*GetDecayTime)(SLEnvReverbItf, SLmillisecond *);
  SLresult (*SetDecayHFRatio)(SLEnvReverbItf, SLpermille);
  SLresult (*GetDecayHFRatio)(SLEnvReverbItf, SLpermille *);
  SLresult (*SetReflectionsLevel)(SLEnvReverbItf, SLmillibel);
  SLresult (*GetReflectionsLevel)(SLEnvReverbItf, SLmillibel *);
  SLresult (*SetReflectionsDelay)(SLEnvReverbItf, SLmillisecond);
  SLresult (*GetReflectionsDelay)(SLEnvReverbItf, SLmillisecond *);
  SLresult (*SetReverbLevel)(SLEnvReverbItf, SLmillibel);
  SLresult (*GetReverbLevel)(SLEnvReverbItf, SLmillibel *);
  SLresult (*SetReverbDelay)(SLEnvReverbItf, SLmillisecond);
  SLresult (*GetReverbDelay)(SLEnvReverbItf, SLmillisecond *);
  SLresult (*SetDiffusion)(SLEnvReverbItf, SLpermille);
  SLresult (*GetDiffusion)(SLEnvReverbItf, SLpermille *);
  SLresult (*SetDensity)(SLEnvReverbItf, SLpermille);
  SLresult (*GetDensity)(SLEnvReverbItf, SLpermille *);
  SLresult (*SetEnvironmentalReverbProperties)(SLEnvReverbItf, const void *);
  SLresult (*GetEnvironmentalReverbProperties)(SLEnvReverbItf, void *);
};

struct SdSLAndroidEffectToggleItf_ {
  SLresult (*SetEnabled)(SLAndroidEffectToggleItf, SLboolean);
  SLresult (*IsEnabled)(SLAndroidEffectToggleItf, SLboolean *);
};

// ---------------------------------------------------------------------------
// Shared PulseAudio context (lazy, bounded timeout, non-blocking fallback)
// ---------------------------------------------------------------------------
static void notify_audio_active_delta(int delta) {
  static auto fn = reinterpret_cast<void (*)(int)>(
      dlsym(RTLD_DEFAULT, "sd_host_audio_active_delta"));
  if (fn) fn(delta);
}

struct SharedPulse {
  std::mutex lock;
  pa_threaded_mainloop *ml = nullptr;
  pa_context *ctx = nullptr;
  bool ready = false;
  bool failed = false;

  static void ctx_state_cb(pa_context *c, void *ud) {
    auto *self = static_cast<SharedPulse *>(ud);
    pa_context_state_t st = pa_context_get_state(c);
    if (st == PA_CONTEXT_READY) {
      self->ready = true;
      pa_threaded_mainloop_signal(self->ml, 0);
    } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
      self->failed = true;
      self->ready = false;
      pa_threaded_mainloop_signal(self->ml, 0);
    }
  }

  bool ensure_connected() {
    std::lock_guard<std::mutex> g(lock);
    if (ctx && ready && pa_context_get_state(ctx) == PA_CONTEXT_READY) {
      return true;
    }
    if (ctx) {
      pa_threaded_mainloop_lock(ml);
      pa_context_disconnect(ctx);
      pa_context_unref(ctx);
      ctx = nullptr;
      pa_threaded_mainloop_unlock(ml);
    }
    if (!ml) {
      ml = pa_threaded_mainloop_new();
      if (!ml) return false;
      if (pa_threaded_mainloop_start(ml) != 0) {
        pa_threaded_mainloop_free(ml);
        ml = nullptr;
        return false;
      }
    }
    ready = false;
    failed = false;
    pa_threaded_mainloop_lock(ml);
    ctx = pa_context_new(pa_threaded_mainloop_get_api(ml), "saildroid-opensles");
    if (!ctx) {
      pa_threaded_mainloop_unlock(ml);
      return false;
    }
    pa_context_set_state_callback(ctx, ctx_state_cb, this);
    if (pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFAIL, nullptr) < 0) {
      pa_context_unref(ctx);
      ctx = nullptr;
      pa_threaded_mainloop_unlock(ml);
      return false;
    }
    // Wait up to 1.5s without ever blocking indefinitely.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (!ready && !failed) {
      if (std::chrono::steady_clock::now() >= deadline) break;
      pa_threaded_mainloop_unlock(ml);
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      pa_threaded_mainloop_lock(ml);
    }
    bool ok = ready && !failed && pa_context_get_state(ctx) == PA_CONTEXT_READY;
    if (!ok) {
      pa_context_disconnect(ctx);
      pa_context_unref(ctx);
      ctx = nullptr;
    }
    pa_threaded_mainloop_unlock(ml);
    return ok;
  }
};

static SharedPulse &shared_pulse() {
  static SharedPulse *inst = new SharedPulse();
  return *inst;
}

static bool parse_pcm_format(const void *pFormat, uint32_t *rate_hz,
                             uint32_t *channels, uint32_t *bits,
                             pa_sample_format_t *pa_fmt) {
  *rate_hz = 48000;
  *channels = 2;
  *bits = 16;
  *pa_fmt = PA_SAMPLE_S16LE;
  if (!pFormat) return false;
  SLuint32 fmt_type = *static_cast<const SLuint32 *>(pFormat);
  uint32_t sr_raw = 48000000;
  uint32_t ch = 2;
  uint32_t bps = 16;
  uint32_t container = 16;
  uint32_t rep = kSLAndroidPcmRepSignedInt;
  if (fmt_type == kSLDataFormatPCM) {
    auto *p = static_cast<const SLDataFormat_PCM *>(pFormat);
    ch = p->numChannels;
    sr_raw = p->samplesPerSec;
    bps = p->bitsPerSample;
    container = p->containerSize ? p->containerSize : bps;
    if (bps == 8) rep = kSLAndroidPcmRepUnsignedInt;
  } else if (fmt_type == kSLAndroidDataFormatPCMEx) {
    auto *p = static_cast<const SLAndroidDataFormat_PCM_EX *>(pFormat);
    ch = p->numChannels;
    sr_raw = p->sampleRate;
    bps = p->bitsPerSample;
    container = p->containerSize ? p->containerSize : bps;
    rep = p->representation;
  } else {
    return false;
  }
  uint32_t hz = (sr_raw >= 1000000u) ? (sr_raw / 1000u) : sr_raw;
  if (hz < 8000u || hz > 192000u) hz = 48000u;
  if (ch < 1u || ch > 8u) ch = 2u;
  pa_sample_format_t pf = PA_SAMPLE_S16LE;
  if (rep == kSLAndroidPcmRepFloat && (bps == 32 || container == 32)) {
    pf = PA_SAMPLE_FLOAT32LE;
    bps = 32;
  } else if (bps == 8 && container == 8) {
    pf = PA_SAMPLE_U8;
    bps = 8;
  } else if (bps == 32 && container == 32) {
    pf = PA_SAMPLE_S32LE;
    bps = 32;
  } else {
    pf = PA_SAMPLE_S16LE;
    bps = 16;
  }
  *rate_hz = hz;
  *channels = ch;
  *bits = bps;
  *pa_fmt = pf;
  return true;
}

// ---------------------------------------------------------------------------
// Object base & interface handle wrappers
// ---------------------------------------------------------------------------
enum class SlKind { Engine, OutputMix, AudioPlayer, AudioRecorder };

struct SlBaseObject {
  struct ObjSlot { const SdSLObjectItf_ *vtbl; SlBaseObject *owner; } obj_slot;
  SlKind kind;
  std::atomic<SLuint32> state{kSLObjectStateUnrealized};
  SLint32 priority = 0;
  SLboolean preemptable = kSLBooleanFalse;
  virtual ~SlBaseObject() = default;
  virtual SLresult realize() { state = kSLObjectStateRealized; return kSLResultSuccess; }
  virtual SLresult get_interface(SLInterfaceID iid, void *out) = 0;
};

template <typename SlotT>
static SlotT *slot_from(const void *self) {
  return reinterpret_cast<SlotT *>(const_cast<void *>(self));
}

// Forward declarations for static vtables
extern const SdSLObjectItf_ kObjectVtbl;
extern const SdSLEngineItf_ kEngineVtbl;
extern const SdSLOutputMixItf_ kOutputMixVtbl;
extern const SdSLPlayItf_ kPlayVtbl;
extern const SdSLRecordItf_ kRecordVtbl;
extern const SdSLBufferQueueItf_ kPlayerBqVtbl;
extern const SdSLBufferQueueItf_ kRecorderBqVtbl;
extern const SdSLVolumeItf_ kVolumeVtbl;
extern const SdSLMuteSoloItf_ kMuteSoloVtbl;
extern const SdSLAndroidConfigurationItf_ kConfigVtbl;
extern const SdSLEffectSendItf_ kEffectSendVtbl;
extern const SdSLEnvReverbItf_ kEnvReverbVtbl;
extern const SdSLPlaybackRateItf_ kPlaybackRateVtbl;
extern const SdSLAndroidEffectToggleItf_ kEffectToggleVtbl;

struct SlQueuedBuffer {
  const void *data = nullptr;
  SLuint32 size = 0;
};

struct SlPlayerBuffer {
  std::vector<uint8_t> bytes;
  uint64_t seq = 0;
};

struct SlCfgSlot { const SdSLAndroidConfigurationItf_ *vtbl; SlBaseObject *owner; };

// ---------------------------------------------------------------------------
// AudioPlayer (PulseAudio playback + timed fallback)
// ---------------------------------------------------------------------------
struct SlAudioPlayer final : public SlBaseObject {
  struct PlaySlot { const SdSLPlayItf_ *vtbl; SlAudioPlayer *owner; } play_slot;
  struct BqSlot { const SdSLBufferQueueItf_ *vtbl; SlAudioPlayer *owner; } bq_slot;
  struct VolSlot { const SdSLVolumeItf_ *vtbl; SlAudioPlayer *owner; } vol_slot;
  struct MuteSlot { const SdSLMuteSoloItf_ *vtbl; SlAudioPlayer *owner; } mute_slot;
  SlCfgSlot cfg_slot;
  struct EffSlot { const SdSLEffectSendItf_ *vtbl; SlAudioPlayer *owner; } eff_slot;
  struct RateSlot { const SdSLPlaybackRateItf_ *vtbl; SlAudioPlayer *owner; } rate_slot;

  uint32_t rate_hz = 48000;
  uint32_t channels = 2;
  uint32_t bits = 16;
  pa_sample_format_t pa_fmt = PA_SAMPLE_S16LE;
  int stream_type = 3; // STREAM_MUSIC

  std::mutex lock;
  std::condition_variable cv;
  std::deque<SlPlayerBuffer> queue;
  uint64_t next_seq = 1;
  SLuint32 play_index = 0;
  SLuint32 play_state = kSLPlayStateStopped;
  slBufferQueueCallback bq_cb = nullptr;
  void *bq_ctx = nullptr;
  slPlayCallback play_cb = nullptr;
  void *play_ctx = nullptr;
  SLuint32 play_events_mask = 0;
  SLmillisecond update_period_ms = 1000;
  SLmillibel volume_mb = 0;
  SLboolean muted = kSLBooleanFalse;
  SLboolean stereo_pos_enabled = kSLBooleanFalse;
  SLpermille stereo_pos = 0;
  SLpermille playback_rate = 1000;
  std::atomic<uint64_t> frames_written{0};
  bool audio_active_notified = false;
  bool stopping = false;
  bool clear_pending = false;

  pa_stream *pa_st = nullptr;
  bool pa_ready = false;
  bool pa_failed = false;
  size_t pa_tlength = 0;
  std::atomic<bool> pa_write_ready{false};
  std::thread worker;

  SlAudioPlayer() {
    kind = SlKind::AudioPlayer;
    obj_slot = {&kObjectVtbl, this};
    play_slot = {&kPlayVtbl, this};
    bq_slot = {&kPlayerBqVtbl, this};
    vol_slot = {&kVolumeVtbl, this};
    mute_slot = {&kMuteSoloVtbl, this};
    cfg_slot = {&kConfigVtbl, this};
    eff_slot = {&kEffectSendVtbl, this};
    rate_slot = {&kPlaybackRateVtbl, this};
  }

  ~SlAudioPlayer() override { shutdown(); }

  static void stream_state_cb(pa_stream *s, void *ud) {
    auto *p = static_cast<SlAudioPlayer *>(ud);
    pa_stream_state_t st = pa_stream_get_state(s);
    if (st == PA_STREAM_READY) {
      p->pa_ready = true;
      pa_threaded_mainloop_signal(shared_pulse().ml, 0);
    } else if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) {
      p->pa_failed = true;
      p->pa_ready = false;
      pa_threaded_mainloop_signal(shared_pulse().ml, 0);
    }
  }

  static void stream_write_cb(pa_stream *, size_t, void *ud) {
    auto *p = static_cast<SlAudioPlayer *>(ud);
    p->pa_write_ready.store(true, std::memory_order_release);
    pa_threaded_mainloop_signal(shared_pulse().ml, 0);
    p->cv.notify_one();
  }

  bool open_pulse_stream() {
    auto &sp = shared_pulse();
    if (!sp.ensure_connected()) return false;
    pa_sample_spec ss{};
    ss.format = pa_fmt;
    ss.rate = rate_hz;
    ss.channels = static_cast<uint8_t>(channels);
    if (!pa_sample_spec_valid(&ss)) return false;

    pa_threaded_mainloop_lock(sp.ml);
    if (!sp.ctx || pa_context_get_state(sp.ctx) != PA_CONTEXT_READY) {
      pa_threaded_mainloop_unlock(sp.ml);
      return false;
    }
    pa_proplist *pl = pa_proplist_new();
    // Sailfish OS module-meego-mainvolume controls hardware volume buttons via
    // media.role="x-maemo" (leaving the ALSA sink fixed at 100%). Using "game"
    // or "phone" outside a cellular call bypasses Sailfish volume keys.
    pa_proplist_sets(pl, PA_PROP_MEDIA_ROLE, "x-maemo");
    pa_proplist_sets(pl, PA_PROP_APPLICATION_NAME, "SailDroid");
    pa_st = pa_stream_new_with_proplist(sp.ctx, "opensles-play", &ss, nullptr, pl);
    pa_proplist_free(pl);
    if (!pa_st) {
      pa_threaded_mainloop_unlock(sp.ml);
      return false;
    }
    pa_ready = false;
    pa_failed = false;
    pa_stream_set_state_callback(pa_st, stream_state_cb, this);
    pa_stream_set_write_callback(pa_st, stream_write_cb, this);
    uint32_t bytes_per_sec = rate_hz * channels * (bits / 8u);
    uint32_t target_bytes = std::max<uint32_t>(4096u, (bytes_per_sec * 60u) / 1000u);
    pa_buffer_attr attr{};
    attr.maxlength = target_bytes * 4u;
    attr.tlength = target_bytes;
    attr.prebuf = target_bytes / 2u;
    attr.minreq = target_bytes / 4u;
    attr.fragsize = static_cast<uint32_t>(-1);
    pa_stream_flags_t flags = static_cast<pa_stream_flags_t>(
        PA_STREAM_START_CORKED | PA_STREAM_ADJUST_LATENCY |
        PA_STREAM_INTERPOLATE_TIMING | PA_STREAM_AUTO_TIMING_UPDATE);
    if (pa_stream_connect_playback(pa_st, nullptr, &attr, flags, nullptr, nullptr) < 0) {
      pa_stream_unref(pa_st);
      pa_st = nullptr;
      pa_threaded_mainloop_unlock(sp.ml);
      return false;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
    while (!pa_ready && !pa_failed && std::chrono::steady_clock::now() < deadline) {
      pa_threaded_mainloop_unlock(sp.ml);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      pa_threaded_mainloop_lock(sp.ml);
    }
    bool ok = pa_ready && !pa_failed;
    if (ok) {
      const pa_buffer_attr *actual = pa_stream_get_buffer_attr(pa_st);
      pa_tlength = (actual && actual->tlength > 0) ? actual->tlength : target_bytes;
    } else {
      pa_stream_disconnect(pa_st);
      pa_stream_unref(pa_st);
      pa_st = nullptr;
      pa_tlength = 0;
    }
    pa_threaded_mainloop_unlock(sp.ml);
    return ok;
  }

  void close_pulse_stream() {
    auto &sp = shared_pulse();
    if (!pa_st || !sp.ml) return;
    pa_threaded_mainloop_lock(sp.ml);
    if (pa_st) {
      pa_stream_set_state_callback(pa_st, nullptr, nullptr);
      pa_stream_set_write_callback(pa_st, nullptr, nullptr);
      pa_stream_disconnect(pa_st);
      pa_stream_unref(pa_st);
      pa_st = nullptr;
      pa_ready = false;
    }
    pa_threaded_mainloop_unlock(sp.ml);
  }

  void set_cork(bool corked) {
    auto &sp = shared_pulse();
    if (!pa_st || !pa_ready || !sp.ml) return;
    pa_threaded_mainloop_lock(sp.ml);
    if (pa_st && pa_stream_get_state(pa_st) == PA_STREAM_READY) {
      pa_operation *op = pa_stream_cork(pa_st, corked ? 1 : 0, nullptr, nullptr);
      if (op) pa_operation_unref(op);
    }
    pa_threaded_mainloop_unlock(sp.ml);
  }

  void flush_pulse() {
    auto &sp = shared_pulse();
    if (!pa_st || !pa_ready || !sp.ml) return;
    pa_threaded_mainloop_lock(sp.ml);
    if (pa_st && pa_stream_get_state(pa_st) == PA_STREAM_READY) {
      pa_operation *op = pa_stream_flush(pa_st, nullptr, nullptr);
      if (op) pa_operation_unref(op);
    }
    pa_threaded_mainloop_unlock(sp.ml);
  }

  float linear_gain() const {
    if (muted == kSLBooleanTrue || volume_mb <= kSLMillibelMin) return 0.0f;
    if (volume_mb >= 0) return 1.0f;
    return std::pow(10.0f, static_cast<float>(volume_mb) / 2000.0f);
  }

  void apply_gain_and_copy(const void *src, uint32_t size, float gain,
                           std::vector<uint8_t> &scratch) {
    scratch.resize(size);
    if (gain <= 0.0001f) {
      memset(scratch.data(), (pa_fmt == PA_SAMPLE_U8) ? 0x80 : 0, size);
      return;
    }
    if (gain >= 0.999f) {
      memcpy(scratch.data(), src, size);
      return;
    }
    if (pa_fmt == PA_SAMPLE_S16LE) {
      const auto *in = static_cast<const int16_t *>(src);
      auto *out = reinterpret_cast<int16_t *>(scratch.data());
      size_t n = size / 2;
      for (size_t i = 0; i < n; ++i) {
        int32_t v = static_cast<int32_t>(in[i] * gain);
        out[i] = static_cast<int16_t>(std::clamp(v, -32768, 32767));
      }
    } else if (pa_fmt == PA_SAMPLE_FLOAT32LE) {
      const auto *in = static_cast<const float *>(src);
      auto *out = reinterpret_cast<float *>(scratch.data());
      size_t n = size / 4;
      for (size_t i = 0; i < n; ++i) out[i] = in[i] * gain;
    } else {
      memcpy(scratch.data(), src, size);
    }
  }

  void worker_loop() {
    sd_sched_apply_tier(0, TIER_AUDIO_RT, false);
    bool use_pa = open_pulse_stream();
    fprintf(stderr, "SDOPENSL=player_created|rate=%u|ch=%u|bits=%u|role=x-maemo|backend=%s\n",
            rate_hz, channels, bits, use_pa ? "pulseaudio" : "clock-fallback");
    if (use_pa) {
      bool should_uncork = false;
      {
        std::lock_guard<std::mutex> g(lock);
        should_uncork = (play_state == kSLPlayStatePlaying);
      }
      if (should_uncork) set_cork(false);
    }
    std::vector<uint8_t> scratch;
    uint32_t bytes_per_frame = std::max<uint32_t>(1u, channels * (bits / 8u));
    uint32_t bytes_per_sec = std::max<uint32_t>(1u, rate_hz * bytes_per_frame);
    bool pace_valid = false;
    uint32_t prefill_count = 0;
    auto pace_next = std::chrono::steady_clock::now();

    for (;;) {
      uint64_t buf_seq = 0;
      size_t buf_size = 0;
      {
        std::unique_lock<std::mutex> g(lock);
        bool was_idle = (play_state != kSLPlayStatePlaying || queue.empty());
        auto wait_start = std::chrono::steady_clock::now();
        cv.wait(g, [&]() {
          return stopping || (play_state == kSLPlayStatePlaying && !queue.empty());
        });
        if (stopping) break;
        if (clear_pending || (was_idle && std::chrono::steady_clock::now() - wait_start > std::chrono::milliseconds(40))) {
          pace_valid = false;
          prefill_count = 0;
        }
        clear_pending = false;
        const auto &front = queue.front();
        buf_seq = front.seq;
        buf_size = front.bytes.size();
        float gain = linear_gain();
        size_t aligned_size = (buf_size / bytes_per_frame) * bytes_per_frame;
        if (aligned_size > 0) {
          apply_gain_and_copy(front.bytes.data(), static_cast<uint32_t>(aligned_size), gain, scratch);
        } else {
          scratch.clear();
        }
      }

      uint64_t buf_us = (static_cast<uint64_t>(buf_size) * 1000000ULL) / bytes_per_sec;
      buf_us = std::clamp<uint64_t>(buf_us, 1000ULL, 100000ULL);
      size_t last_avail = static_cast<size_t>(-1);
      bool aborted = false;

      if (!scratch.empty()) {
        if (use_pa && pa_st && pa_ready && !pa_failed) {
          size_t off = 0;
          auto &sp = shared_pulse();
          while (off < scratch.size()) {
            {
              std::lock_guard<std::mutex> g(lock);
              if (stopping || clear_pending || play_state != kSLPlayStatePlaying) {
                aborted = true;
                break;
              }
            }
            pa_write_ready.store(false, std::memory_order_relaxed);
            pa_threaded_mainloop_lock(sp.ml);
            if (!pa_st || pa_stream_get_state(pa_st) != PA_STREAM_READY) {
              pa_threaded_mainloop_unlock(sp.ml);
              use_pa = false;
              break;
            }
            size_t avail = pa_stream_writable_size(pa_st);
            if (avail == static_cast<size_t>(-1)) {
              pa_threaded_mainloop_unlock(sp.ml);
              use_pa = false;
              break;
            }
            size_t rem = scratch.size() - off;
            size_t chunk = std::min(avail, rem);
            chunk = (chunk / bytes_per_frame) * bytes_per_frame;
            if (chunk > 0) {
              if (pa_stream_write(pa_st, scratch.data() + off, chunk, nullptr, 0, PA_SEEK_RELATIVE) < 0) {
                use_pa = false;
                pa_threaded_mainloop_unlock(sp.ml);
                break;
              }
              off += chunk;
              if (off >= scratch.size()) {
                last_avail = pa_stream_writable_size(pa_st);
              }
              pa_threaded_mainloop_unlock(sp.ml);
            } else {
              pa_threaded_mainloop_unlock(sp.ml);
              std::unique_lock<std::mutex> g(lock);
              cv.wait_for(g, std::chrono::milliseconds(4), [&]() {
                return stopping || clear_pending || play_state != kSLPlayStatePlaying ||
                       pa_write_ready.load(std::memory_order_acquire);
              });
            }
          }
          // Real-time callback pacing: deep-buffer HAL sinks (e.g. 80ms droid
          // deep_buffer) release several buffers of writable space in a single
          // burst. Draining an entire ring buffer in <0.1ms empties the queue
          // before Wwise/FMOD audio threads can refill, triggering starvation
          // re-enqueue loops (stuttered/garbled UI click SFX). Keep PulseAudio
          // fed smoothly while firing callbacks at steady real-time cadence.
          if (use_pa && !aborted) {
            uint64_t step_us = buf_us;
            if (prefill_count < 3u) {
              step_us = std::min<uint64_t>(std::max<uint64_t>(buf_us / 2ULL, 4000ULL), 10000ULL);
              prefill_count++;
            } else if (pa_tlength > 0 && last_avail != static_cast<size_t>(-1) &&
                       last_avail > (pa_tlength * 3u) / 4u) {
              step_us = (buf_us * 85ULL) / 100ULL;
            }
            auto now = std::chrono::steady_clock::now();
            if (!pace_valid) {
              pace_next = now + std::chrono::microseconds(step_us);
              pace_valid = true;
            } else if (now > pace_next + std::chrono::microseconds(buf_us * 2ULL)) {
              // Recovery after a long stall (e.g. deep-buffer pause or GC):
              // release this buffer's callback immediately and pace the next one.
              pace_next = now;
            } else {
              pace_next += std::chrono::microseconds(step_us);
            }
            if (pace_next > now) {
              std::unique_lock<std::mutex> g(lock);
              cv.wait_until(g, pace_next, [&]() {
                return stopping || clear_pending || play_state != kSLPlayStatePlaying;
              });
            }
          }
        } else {
          // Real-time clock-paced fallback when PulseAudio is unreachable.
          std::unique_lock<std::mutex> g(lock);
          cv.wait_for(g, std::chrono::microseconds(buf_us), [&]() {
            return stopping || clear_pending || play_state != kSLPlayStatePlaying;
          });
        }
      }

      slBufferQueueCallback cb = nullptr;
      void *ctx = nullptr;
      bool invoke_cb = false;
      {
        std::lock_guard<std::mutex> g(lock);
        if (stopping) break;
        if (!clear_pending && play_state == kSLPlayStatePlaying && !queue.empty() &&
            queue.front().seq == buf_seq) {
          queue.pop_front();
          play_index++;
          frames_written += buf_size / bytes_per_frame;
          cb = bq_cb;
          ctx = bq_ctx;
          invoke_cb = (cb != nullptr);
        } else {
          pace_valid = false;
          prefill_count = 0;
        }
      }
      if (invoke_cb) {
        cb(&bq_slot.vtbl, ctx);
      }
    }

    close_pulse_stream();
  }

  SLresult realize() override {
    if (state.exchange(kSLObjectStateRealized) == kSLObjectStateUnrealized) {
      worker = std::thread([this]() { worker_loop(); });
    }
    return kSLResultSuccess;
  }

  void shutdown() {
    {
      std::lock_guard<std::mutex> g(lock);
      if (stopping) return;
      stopping = true;
      if (audio_active_notified) {
        audio_active_notified = false;
        notify_audio_active_delta(-1);
      }
    }
    cv.notify_all();
    if (worker.joinable()) {
      if (worker.get_id() != std::this_thread::get_id()) {
        worker.join();
      } else {
        worker.detach();
      }
    }
    close_pulse_stream();
  }

  SLresult get_interface(SLInterfaceID iid, void *out) override {
    if (!out) return kSLResultParameterInvalid;
    if (iid_eq(iid, kSL_IID_OBJECT)) { *static_cast<SLObjectItf *>(out) = &obj_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_PLAY)) { *static_cast<SLPlayItf *>(out) = &play_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_BUFFERQUEUE) || iid_eq(iid, kSL_IID_ANDROIDSIMPLEBUFFERQUEUE)) {
      *static_cast<SLBufferQueueItf *>(out) = &bq_slot.vtbl;
      return kSLResultSuccess;
    }
    if (iid_eq(iid, kSL_IID_VOLUME)) { *static_cast<SLVolumeItf *>(out) = &vol_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_MUTESOLO)) { *static_cast<SLMuteSoloItf *>(out) = &mute_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_ANDROIDCONFIGURATION)) { *static_cast<SLAndroidConfigurationItf *>(out) = &cfg_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_EFFECTSEND)) { *static_cast<SLEffectSendItf *>(out) = &eff_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_PLAYBACKRATE)) { *static_cast<SLPlaybackRateItf *>(out) = &rate_slot.vtbl; return kSLResultSuccess; }
    return kSLResultFeatureUnsupported;
  }
};

// ---------------------------------------------------------------------------
// AudioRecorder (PulseAudio capture + real-time silent PCM fallback)
// ---------------------------------------------------------------------------
struct SlAudioRecorder final : public SlBaseObject {
  struct RecSlot { const SdSLRecordItf_ *vtbl; SlAudioRecorder *owner; } rec_slot;
  struct BqSlot { const SdSLBufferQueueItf_ *vtbl; SlAudioRecorder *owner; } bq_slot;
  SlCfgSlot cfg_slot;
  struct ToggleSlot { const SdSLAndroidEffectToggleItf_ *vtbl; SlAudioRecorder *owner; } aec_slot, agc_slot, ns_slot;

  uint32_t rate_hz = 16000;
  uint32_t channels = 1;
  uint32_t bits = 16;
  pa_sample_format_t pa_fmt = PA_SAMPLE_S16LE;

  std::mutex lock;
  std::condition_variable cv;
  std::deque<SlQueuedBuffer> queue;
  SLuint32 rec_index = 0;
  SLuint32 rec_state = kSLRecordStateStopped;
  slBufferQueueCallback bq_cb = nullptr;
  void *bq_ctx = nullptr;
  slRecordCallback rec_cb = nullptr;
  void *rec_ctx = nullptr;
  SLuint32 rec_events_mask = 0;
  SLmillisecond duration_limit_ms = 0;
  SLmillisecond update_period_ms = 1000;
  std::atomic<uint64_t> frames_captured{0};
  bool aec_enabled = false;
  bool agc_enabled = false;
  bool ns_enabled = false;
  bool stopping = false;
  bool clear_pending = false;

  pa_stream *pa_st = nullptr;
  bool pa_ready = false;
  bool pa_failed = false;
  std::vector<uint8_t> capture_ring;
  std::thread worker;

  SlAudioRecorder() {
    kind = SlKind::AudioRecorder;
    obj_slot = {&kObjectVtbl, this};
    rec_slot = {&kRecordVtbl, this};
    bq_slot = {&kRecorderBqVtbl, this};
    cfg_slot = {&kConfigVtbl, this};
    aec_slot = {&kEffectToggleVtbl, this};
    agc_slot = {&kEffectToggleVtbl, this};
    ns_slot = {&kEffectToggleVtbl, this};
  }

  ~SlAudioRecorder() override { shutdown(); }

  static void stream_state_cb(pa_stream *s, void *ud) {
    auto *r = static_cast<SlAudioRecorder *>(ud);
    pa_stream_state_t st = pa_stream_get_state(s);
    if (st == PA_STREAM_READY) {
      r->pa_ready = true;
      pa_threaded_mainloop_signal(shared_pulse().ml, 0);
    } else if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) {
      r->pa_failed = true;
      r->pa_ready = false;
      pa_threaded_mainloop_signal(shared_pulse().ml, 0);
    }
  }

  static void stream_read_cb(pa_stream *, size_t, void *ud) {
    auto *r = static_cast<SlAudioRecorder *>(ud);
    r->cv.notify_one();
  }

  bool open_pulse_record() {
    auto &sp = shared_pulse();
    if (!sp.ensure_connected()) return false;
    pa_sample_spec ss{};
    ss.format = pa_fmt;
    ss.rate = rate_hz;
    ss.channels = static_cast<uint8_t>(channels);
    if (!pa_sample_spec_valid(&ss)) return false;

    pa_threaded_mainloop_lock(sp.ml);
    if (!sp.ctx || pa_context_get_state(sp.ctx) != PA_CONTEXT_READY) {
      pa_threaded_mainloop_unlock(sp.ml);
      return false;
    }
    pa_proplist *pl = pa_proplist_new();
    pa_proplist_sets(pl, PA_PROP_MEDIA_ROLE, "phone");
    pa_proplist_sets(pl, PA_PROP_APPLICATION_NAME, "SailDroid OpenSLES");
    pa_st = pa_stream_new_with_proplist(sp.ctx, "opensles-record", &ss, nullptr, pl);
    pa_proplist_free(pl);
    if (!pa_st) {
      pa_threaded_mainloop_unlock(sp.ml);
      return false;
    }
    pa_ready = false;
    pa_failed = false;
    pa_stream_set_state_callback(pa_st, stream_state_cb, this);
    pa_stream_set_read_callback(pa_st, stream_read_cb, this);
    uint32_t bytes_per_sec = rate_hz * channels * (bits / 8u);
    pa_buffer_attr attr{};
    attr.maxlength = static_cast<uint32_t>(-1);
    attr.fragsize = std::max<uint32_t>(1024u, (bytes_per_sec * 20u) / 1000u);
    if (pa_stream_connect_record(pa_st, nullptr, &attr, PA_STREAM_ADJUST_LATENCY) < 0) {
      pa_stream_unref(pa_st);
      pa_st = nullptr;
      pa_threaded_mainloop_unlock(sp.ml);
      return false;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (!pa_ready && !pa_failed && std::chrono::steady_clock::now() < deadline) {
      pa_threaded_mainloop_unlock(sp.ml);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      pa_threaded_mainloop_lock(sp.ml);
    }
    bool ok = pa_ready && !pa_failed;
    if (!ok) {
      pa_stream_disconnect(pa_st);
      pa_stream_unref(pa_st);
      pa_st = nullptr;
    }
    pa_threaded_mainloop_unlock(sp.ml);
    return ok;
  }

  void close_pulse_record() {
    auto &sp = shared_pulse();
    if (!pa_st || !sp.ml) return;
    pa_threaded_mainloop_lock(sp.ml);
    if (pa_st) {
      pa_stream_set_state_callback(pa_st, nullptr, nullptr);
      pa_stream_set_read_callback(pa_st, nullptr, nullptr);
      pa_stream_disconnect(pa_st);
      pa_stream_unref(pa_st);
      pa_st = nullptr;
      pa_ready = false;
    }
    pa_threaded_mainloop_unlock(sp.ml);
  }

  void worker_loop() {
    bool pa_attempted = false;
    bool use_pa = false;
    uint32_t bytes_per_frame = std::max<uint32_t>(1u, channels * (bits / 8u));
    uint32_t bytes_per_sec = std::max<uint32_t>(1u, rate_hz * bytes_per_frame);

    for (;;) {
      SlQueuedBuffer buf{};
      {
        std::unique_lock<std::mutex> g(lock);
        cv.wait(g, [&]() {
          return stopping || (rec_state == kSLRecordStateRecording && !queue.empty());
        });
        if (stopping) break;
        clear_pending = false;
        buf = queue.front();
      }
      if (!pa_attempted) {
        pa_attempted = true;
        use_pa = open_pulse_record();
        fprintf(stderr, "SDOPENSL=recorder_created|rate=%u|ch=%u|bits=%u|backend=%s\n",
                rate_hz, channels, bits, use_pa ? "pulseaudio" : "silence-fallback");
      }

      if (buf.data && buf.size > 0) {
        auto *dst = const_cast<uint8_t *>(static_cast<const uint8_t *>(buf.data));
        size_t filled = 0;
        if (use_pa && pa_st && pa_ready && !pa_failed) {
          auto &sp = shared_pulse();
          auto deadline = std::chrono::steady_clock::now() +
              std::chrono::milliseconds(std::max<uint64_t>(40ULL, (static_cast<uint64_t>(buf.size) * 2000ULL) / bytes_per_sec));
          while (filled < buf.size && std::chrono::steady_clock::now() < deadline) {
            {
              std::lock_guard<std::mutex> g(lock);
              if (stopping || clear_pending || rec_state != kSLRecordStateRecording) break;
            }
            if (!capture_ring.empty()) {
              size_t take = std::min(capture_ring.size(), buf.size - filled);
              memcpy(dst + filled, capture_ring.data(), take);
              capture_ring.erase(capture_ring.begin(), capture_ring.begin() + static_cast<ptrdiff_t>(take));
              filled += take;
              continue;
            }
            pa_threaded_mainloop_lock(sp.ml);
            if (!pa_st || pa_stream_get_state(pa_st) != PA_STREAM_READY) {
              pa_threaded_mainloop_unlock(sp.ml);
              use_pa = false;
              break;
            }
            const void *peek_data = nullptr;
            size_t peek_len = 0;
            if (pa_stream_peek(pa_st, &peek_data, &peek_len) == 0 && peek_len > 0) {
              if (peek_data) {
                size_t take = std::min(peek_len, buf.size - filled);
                memcpy(dst + filled, peek_data, take);
                filled += take;
                if (peek_len > take) {
                  const auto *rem = static_cast<const uint8_t *>(peek_data) + take;
                  capture_ring.insert(capture_ring.end(), rem, rem + (peek_len - take));
                }
              } else {
                size_t take = std::min(peek_len, buf.size - filled);
                memset(dst + filled, 0, take);
                filled += take;
              }
              pa_stream_drop(pa_st);
              pa_threaded_mainloop_unlock(sp.ml);
            } else {
              pa_threaded_mainloop_unlock(sp.ml);
              std::unique_lock<std::mutex> g(lock);
              cv.wait_for(g, std::chrono::milliseconds(5), [&]() {
                return stopping || clear_pending || rec_state != kSLRecordStateRecording;
              });
            }
          }
          if (filled < buf.size) {
            memset(dst + filled, 0, buf.size - filled);
          }
        } else {
          memset(dst, (pa_fmt == PA_SAMPLE_U8) ? 0x80 : 0, buf.size);
          uint64_t us = (static_cast<uint64_t>(buf.size) * 1000000ULL) / bytes_per_sec;
          us = std::clamp<uint64_t>(us, 5000ULL, 100000ULL);
          std::unique_lock<std::mutex> g(lock);
          cv.wait_for(g, std::chrono::microseconds(us), [&]() {
            return stopping || clear_pending || rec_state != kSLRecordStateRecording;
          });
        }
      }

      slBufferQueueCallback cb = nullptr;
      void *ctx = nullptr;
      bool invoke_cb = false;
      {
        std::lock_guard<std::mutex> g(lock);
        if (stopping) break;
        if (!clear_pending && rec_state == kSLRecordStateRecording && !queue.empty() &&
            queue.front().data == buf.data && queue.front().size == buf.size) {
          queue.pop_front();
          rec_index++;
          frames_captured += buf.size / bytes_per_frame;
          cb = bq_cb;
          ctx = bq_ctx;
          invoke_cb = (cb != nullptr);
        }
      }
      if (invoke_cb) {
        cb(&bq_slot.vtbl, ctx);
      }
    }

    close_pulse_record();
  }

  SLresult realize() override {
    if (state.exchange(kSLObjectStateRealized) == kSLObjectStateUnrealized) {
      worker = std::thread([this]() { worker_loop(); });
    }
    return kSLResultSuccess;
  }

  void shutdown() {
    {
      std::lock_guard<std::mutex> g(lock);
      if (stopping) return;
      stopping = true;
    }
    cv.notify_all();
    if (worker.joinable()) {
      if (worker.get_id() != std::this_thread::get_id()) {
        worker.join();
      } else {
        worker.detach();
      }
    }
    close_pulse_record();
  }

  SLresult get_interface(SLInterfaceID iid, void *out) override {
    if (!out) return kSLResultParameterInvalid;
    if (iid_eq(iid, kSL_IID_OBJECT)) { *static_cast<SLObjectItf *>(out) = &obj_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_RECORD)) { *static_cast<SLRecordItf *>(out) = &rec_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_ANDROIDSIMPLEBUFFERQUEUE) || iid_eq(iid, kSL_IID_BUFFERQUEUE)) {
      *static_cast<SLBufferQueueItf *>(out) = &bq_slot.vtbl;
      return kSLResultSuccess;
    }
    if (iid_eq(iid, kSL_IID_ANDROIDCONFIGURATION)) { *static_cast<SLAndroidConfigurationItf *>(out) = &cfg_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_ANDROIDACOUSTICECHOCANCELLATION)) { *static_cast<SLAndroidEffectToggleItf *>(out) = &aec_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_ANDROIDAUTOMATICGAINCONTROL)) { *static_cast<SLAndroidEffectToggleItf *>(out) = &agc_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_ANDROIDNOISESUPPRESSION)) { *static_cast<SLAndroidEffectToggleItf *>(out) = &ns_slot.vtbl; return kSLResultSuccess; }
    return kSLResultFeatureUnsupported;
  }
};

// ---------------------------------------------------------------------------
// OutputMix & Engine
// ---------------------------------------------------------------------------
struct SlOutputMix final : public SlBaseObject {
  struct MixSlot { const SdSLOutputMixItf_ *vtbl; SlOutputMix *owner; } mix_slot;
  struct RevSlot { const SdSLEnvReverbItf_ *vtbl; SlOutputMix *owner; } rev_slot;
  SlOutputMix() {
    kind = SlKind::OutputMix;
    obj_slot = {&kObjectVtbl, this};
    mix_slot = {&kOutputMixVtbl, this};
    rev_slot = {&kEnvReverbVtbl, this};
  }
  SLresult get_interface(SLInterfaceID iid, void *out) override {
    if (!out) return kSLResultParameterInvalid;
    if (iid_eq(iid, kSL_IID_OBJECT)) { *static_cast<SLObjectItf *>(out) = &obj_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_OUTPUTMIX)) { *static_cast<SLOutputMixItf *>(out) = &mix_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_ENVIRONMENTALREVERB)) { *static_cast<SLEnvReverbItf *>(out) = &rev_slot.vtbl; return kSLResultSuccess; }
    return kSLResultFeatureUnsupported;
  }
};

struct SlEngine final : public SlBaseObject {
  struct EngSlot { const SdSLEngineItf_ *vtbl; SlEngine *owner; } eng_slot;
  SlEngine() {
    kind = SlKind::Engine;
    obj_slot = {&kObjectVtbl, this};
    eng_slot = {&kEngineVtbl, this};
  }
  SLresult get_interface(SLInterfaceID iid, void *out) override {
    if (!out) return kSLResultParameterInvalid;
    if (iid_eq(iid, kSL_IID_OBJECT)) { *static_cast<SLObjectItf *>(out) = &obj_slot.vtbl; return kSLResultSuccess; }
    if (iid_eq(iid, kSL_IID_ENGINE)) { *static_cast<SLEngineItf *>(out) = &eng_slot.vtbl; return kSLResultSuccess; }
    return kSLResultFeatureUnsupported;
  }
};

// ---------------------------------------------------------------------------
// SLObjectItf methods
// ---------------------------------------------------------------------------
static SLresult obj_realize(SLObjectItf self, SLboolean) {
  auto *o = slot_from<SlBaseObject::ObjSlot>(self)->owner;
  return o ? o->realize() : kSLResultParameterInvalid;
}
static SLresult obj_resume(SLObjectItf self, SLboolean) {
  auto *o = slot_from<SlBaseObject::ObjSlot>(self)->owner;
  if (!o) return kSLResultParameterInvalid;
  o->state = kSLObjectStateRealized;
  return kSLResultSuccess;
}
static SLresult obj_get_state(SLObjectItf self, SLuint32 *pState) {
  if (!pState) return kSLResultParameterInvalid;
  auto *o = slot_from<SlBaseObject::ObjSlot>(self)->owner;
  *pState = o ? o->state.load() : kSLObjectStateUnrealized;
  return kSLResultSuccess;
}
static SLresult obj_get_interface(SLObjectItf self, SLInterfaceID iid, void *out) {
  auto *o = slot_from<SlBaseObject::ObjSlot>(self)->owner;
  return o ? o->get_interface(iid, out) : kSLResultParameterInvalid;
}
static SLresult obj_reg_cb(SLObjectItf, slObjectCallback, void *) { return kSLResultSuccess; }
static void obj_abort_async(SLObjectItf) {}
static void obj_destroy(SLObjectItf self) {
  if (!self) return;
  auto *o = slot_from<SlBaseObject::ObjSlot>(self)->owner;
  delete o;
}
static SLresult obj_set_prio(SLObjectItf self, SLint32 prio, SLboolean pre) {
  auto *o = slot_from<SlBaseObject::ObjSlot>(self)->owner;
  if (o) { o->priority = prio; o->preemptable = pre; }
  return kSLResultSuccess;
}
static SLresult obj_get_prio(SLObjectItf self, SLint32 *prio, SLboolean *pre) {
  auto *o = slot_from<SlBaseObject::ObjSlot>(self)->owner;
  if (prio) *prio = o ? o->priority : 0;
  if (pre) *pre = o ? o->preemptable : kSLBooleanFalse;
  return kSLResultSuccess;
}
static SLresult obj_set_loss(SLObjectItf, SLint16, SLInterfaceID *, SLboolean) { return kSLResultSuccess; }

const SdSLObjectItf_ kObjectVtbl = {
    obj_realize, obj_resume, obj_get_state, obj_get_interface, obj_reg_cb,
    obj_abort_async, obj_destroy, obj_set_prio, obj_get_prio, obj_set_loss,
};

// ---------------------------------------------------------------------------
// SLEngineItf methods
// ---------------------------------------------------------------------------
static SLresult check_requested_interfaces(SlBaseObject *obj, SLuint32 n,
                                           const SLInterfaceID *ids,
                                           const SLboolean *req) {
  if (n > 0 && (!ids || !req)) return kSLResultParameterInvalid;
  for (SLuint32 i = 0; i < n; ++i) {
    void *dummy = nullptr;
    if (obj->get_interface(ids[i], &dummy) != kSLResultSuccess && req[i] == kSLBooleanTrue) {
      return kSLResultFeatureUnsupported;
    }
  }
  return kSLResultSuccess;
}

static SLresult eng_unimpl_led(SLEngineItf, SLObjectItf *, SLuint32, SLuint32, const SLInterfaceID *, const SLboolean *) { return kSLResultFeatureUnsupported; }
static SLresult eng_unimpl_midi(SLEngineItf, SLObjectItf *, SLDataSource *, SLDataSource *, SLDataSink *, SLDataSink *, SLDataSink *, SLuint32, const SLInterfaceID *, const SLboolean *) { return kSLResultFeatureUnsupported; }
static SLresult eng_unimpl_simple(SLEngineItf, SLObjectItf *, SLuint32, const SLInterfaceID *, const SLboolean *) { return kSLResultFeatureUnsupported; }
static SLresult eng_unimpl_meta(SLEngineItf, SLObjectItf *, SLDataSource *, SLuint32, const SLInterfaceID *, const SLboolean *) { return kSLResultFeatureUnsupported; }
static SLresult eng_unimpl_ext(SLEngineItf, SLObjectItf *, void *, SLuint32, SLuint32, const SLInterfaceID *, const SLboolean *) { return kSLResultFeatureUnsupported; }

static SLresult eng_create_audio_player(SLEngineItf, SLObjectItf *pPlayer,
                                        SLDataSource *pAudioSrc, SLDataSink *,
                                        SLuint32 numItf, const SLInterfaceID *pIds,
                                        const SLboolean *pReq) {
  if (!pPlayer || !pAudioSrc) return kSLResultParameterInvalid;
  auto *player = new SlAudioPlayer();
  parse_pcm_format(pAudioSrc->pFormat, &player->rate_hz, &player->channels,
                   &player->bits, &player->pa_fmt);
  SLresult rc = check_requested_interfaces(player, numItf, pIds, pReq);
  if (rc != kSLResultSuccess) {
    delete player;
    return rc;
  }
  *pPlayer = &player->obj_slot.vtbl;
  return kSLResultSuccess;
}

static SLresult eng_create_audio_recorder(SLEngineItf, SLObjectItf *pRecorder,
                                          SLDataSource *, SLDataSink *pAudioSnk,
                                          SLuint32 numItf, const SLInterfaceID *pIds,
                                          const SLboolean *pReq) {
  if (!pRecorder || !pAudioSnk) return kSLResultParameterInvalid;
  auto *rec = new SlAudioRecorder();
  parse_pcm_format(pAudioSnk->pFormat, &rec->rate_hz, &rec->channels,
                   &rec->bits, &rec->pa_fmt);
  SLresult rc = check_requested_interfaces(rec, numItf, pIds, pReq);
  if (rc != kSLResultSuccess) {
    delete rec;
    return rc;
  }
  *pRecorder = &rec->obj_slot.vtbl;
  return kSLResultSuccess;
}

static SLresult eng_create_output_mix(SLEngineItf, SLObjectItf *pMix,
                                      SLuint32 numItf, const SLInterfaceID *pIds,
                                      const SLboolean *pReq) {
  if (!pMix) return kSLResultParameterInvalid;
  auto *mix = new SlOutputMix();
  SLresult rc = check_requested_interfaces(mix, numItf, pIds, pReq);
  if (rc != kSLResultSuccess) {
    delete mix;
    return rc;
  }
  *pMix = &mix->obj_slot.vtbl;
  return kSLResultSuccess;
}

static SLresult eng_query_num_itf(SLEngineItf, SLuint32, SLuint32 *pNum) {
  if (!pNum) return kSLResultParameterInvalid;
  *pNum = 0;
  return kSLResultSuccess;
}
static SLresult eng_query_itf(SLEngineItf, SLuint32, SLuint32, SLInterfaceID *) {
  return kSLResultParameterInvalid;
}
static SLresult eng_query_num_ext(SLEngineItf, SLuint32 *pNum) {
  if (!pNum) return kSLResultParameterInvalid;
  *pNum = 0;
  return kSLResultSuccess;
}
static SLresult eng_query_ext(SLEngineItf, SLuint32, SLchar *, SLint16 *) {
  return kSLResultParameterInvalid;
}
static SLresult eng_is_ext_supported(SLEngineItf, const SLchar *, SLboolean *pSup) {
  if (!pSup) return kSLResultParameterInvalid;
  *pSup = kSLBooleanFalse;
  return kSLResultSuccess;
}

const SdSLEngineItf_ kEngineVtbl = {
    eng_unimpl_led, eng_unimpl_led, eng_create_audio_player, eng_create_audio_recorder,
    eng_unimpl_midi, eng_unimpl_simple, eng_unimpl_simple, eng_create_output_mix,
    eng_unimpl_meta, eng_unimpl_ext, eng_query_num_itf, eng_query_itf,
    eng_query_num_ext, eng_query_ext, eng_is_ext_supported,
};

// ---------------------------------------------------------------------------
// SLPlayItf methods
// ---------------------------------------------------------------------------
static SLresult play_set_state(SLPlayItf self, SLuint32 st) {
  auto *p = slot_from<SlAudioPlayer::PlaySlot>(self)->owner;
  if (!p) return kSLResultParameterInvalid;
  if (st != kSLPlayStateStopped && st != kSLPlayStatePaused && st != kSLPlayStatePlaying) {
    return kSLResultParameterInvalid;
  }
  {
    std::lock_guard<std::mutex> g(p->lock);
    p->play_state = st;
    if (st == kSLPlayStatePlaying && !p->audio_active_notified) {
      p->audio_active_notified = true;
      notify_audio_active_delta(+1);
    } else if (st != kSLPlayStatePlaying && p->audio_active_notified) {
      p->audio_active_notified = false;
      notify_audio_active_delta(-1);
    }
  }
  if (st == kSLPlayStatePlaying) {
    p->set_cork(false);
    p->cv.notify_all();
  } else if (st == kSLPlayStatePaused) {
    p->set_cork(true);
    p->cv.notify_all();
  } else {
    p->set_cork(true);
    p->flush_pulse();
    p->cv.notify_all();
  }
  return kSLResultSuccess;
}
static SLresult play_get_state(SLPlayItf self, SLuint32 *pState) {
  if (!pState) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::PlaySlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  *pState = p->play_state;
  return kSLResultSuccess;
}
static SLresult play_get_duration(SLPlayItf, SLmillisecond *pMsec) {
  if (!pMsec) return kSLResultParameterInvalid;
  *pMsec = 0xFFFFFFFFu; // SL_TIME_UNKNOWN
  return kSLResultSuccess;
}
static SLresult play_get_pos(SLPlayItf self, SLmillisecond *pMsec) {
  if (!pMsec) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::PlaySlot>(self)->owner;
  uint64_t ms = (p->frames_written.load() * 1000ULL) / std::max<uint32_t>(1u, p->rate_hz);
  *pMsec = static_cast<SLmillisecond>(ms);
  return kSLResultSuccess;
}
static SLresult play_reg_cb(SLPlayItf self, slPlayCallback cb, void *ctx) {
  auto *p = slot_from<SlAudioPlayer::PlaySlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->play_cb = cb;
  p->play_ctx = ctx;
  return kSLResultSuccess;
}
static SLresult play_set_mask(SLPlayItf self, SLuint32 mask) {
  auto *p = slot_from<SlAudioPlayer::PlaySlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->play_events_mask = mask;
  return kSLResultSuccess;
}
static SLresult play_get_mask(SLPlayItf self, SLuint32 *mask) {
  if (!mask) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::PlaySlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  *mask = p->play_events_mask;
  return kSLResultSuccess;
}
static SLresult play_set_marker(SLPlayItf, SLmillisecond) { return kSLResultSuccess; }
static SLresult play_clear_marker(SLPlayItf) { return kSLResultSuccess; }
static SLresult play_get_marker(SLPlayItf, SLmillisecond *m) { if (m) *m = 0xFFFFFFFFu; return kSLResultSuccess; }
static SLresult play_set_period(SLPlayItf self, SLmillisecond ms) {
  auto *p = slot_from<SlAudioPlayer::PlaySlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->update_period_ms = ms;
  return kSLResultSuccess;
}
static SLresult play_get_period(SLPlayItf self, SLmillisecond *ms) {
  if (!ms) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::PlaySlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  *ms = p->update_period_ms;
  return kSLResultSuccess;
}

const SdSLPlayItf_ kPlayVtbl = {
    play_set_state, play_get_state, play_get_duration, play_get_pos,
    play_reg_cb, play_set_mask, play_get_mask, play_set_marker,
    play_clear_marker, play_get_marker, play_set_period, play_get_period,
};

// ---------------------------------------------------------------------------
// Player BufferQueue / AndroidSimpleBufferQueue methods
// ---------------------------------------------------------------------------
static SLresult pbq_enqueue(SLBufferQueueItf self, const void *pBuf, SLuint32 size) {
  if (!pBuf || size == 0) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::BqSlot>(self)->owner;
  const auto *raw = static_cast<const uint8_t *>(pBuf);
  SlPlayerBuffer copy;
  copy.bytes.assign(raw, raw + size);
  {
    std::lock_guard<std::mutex> g(p->lock);
    if (p->queue.size() >= 64) return kSLResultBufferInsufficient;
    copy.seq = p->next_seq++;
    p->queue.push_back(std::move(copy));
  }
  p->cv.notify_one();
  return kSLResultSuccess;
}
static SLresult pbq_clear(SLBufferQueueItf self) {
  auto *p = slot_from<SlAudioPlayer::BqSlot>(self)->owner;
  {
    std::lock_guard<std::mutex> g(p->lock);
    p->queue.clear();
    p->clear_pending = true;
  }
  p->flush_pulse();
  p->cv.notify_all();
  return kSLResultSuccess;
}
static SLresult pbq_get_state(SLBufferQueueItf self, SLBufferQueueState *st) {
  if (!st) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::BqSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  st->count = static_cast<SLuint32>(p->queue.size());
  st->playIndex = p->play_index;
  return kSLResultSuccess;
}
static SLresult pbq_reg_cb(SLBufferQueueItf self, slBufferQueueCallback cb, void *ctx) {
  auto *p = slot_from<SlAudioPlayer::BqSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->bq_cb = cb;
  p->bq_ctx = ctx;
  return kSLResultSuccess;
}

const SdSLBufferQueueItf_ kPlayerBqVtbl = {pbq_enqueue, pbq_clear, pbq_get_state, pbq_reg_cb};

// ---------------------------------------------------------------------------
// SLRecordItf & Recorder BufferQueue methods
// ---------------------------------------------------------------------------
static SLresult rec_set_state(SLRecordItf self, SLuint32 st) {
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  if (!r) return kSLResultParameterInvalid;
  if (st != kSLRecordStateStopped && st != kSLRecordStatePaused && st != kSLRecordStateRecording) {
    return kSLResultParameterInvalid;
  }
  {
    std::lock_guard<std::mutex> g(r->lock);
    r->rec_state = st;
  }
  r->cv.notify_all();
  return kSLResultSuccess;
}
static SLresult rec_get_state(SLRecordItf self, SLuint32 *pState) {
  if (!pState) return kSLResultParameterInvalid;
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  *pState = r->rec_state;
  return kSLResultSuccess;
}
static SLresult rec_set_dur_limit(SLRecordItf self, SLmillisecond ms) {
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  r->duration_limit_ms = ms;
  return kSLResultSuccess;
}
static SLresult rec_get_pos(SLRecordItf self, SLmillisecond *pMsec) {
  if (!pMsec) return kSLResultParameterInvalid;
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  uint64_t ms = (r->frames_captured.load() * 1000ULL) / std::max<uint32_t>(1u, r->rate_hz);
  *pMsec = static_cast<SLmillisecond>(ms);
  return kSLResultSuccess;
}
static SLresult rec_reg_cb(SLRecordItf self, slRecordCallback cb, void *ctx) {
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  r->rec_cb = cb;
  r->rec_ctx = ctx;
  return kSLResultSuccess;
}
static SLresult rec_set_mask(SLRecordItf self, SLuint32 mask) {
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  r->rec_events_mask = mask;
  return kSLResultSuccess;
}
static SLresult rec_get_mask(SLRecordItf self, SLuint32 *mask) {
  if (!mask) return kSLResultParameterInvalid;
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  *mask = r->rec_events_mask;
  return kSLResultSuccess;
}
static SLresult rec_set_marker(SLRecordItf, SLmillisecond) { return kSLResultSuccess; }
static SLresult rec_clear_marker(SLRecordItf) { return kSLResultSuccess; }
static SLresult rec_get_marker(SLRecordItf, SLmillisecond *m) { if (m) *m = 0xFFFFFFFFu; return kSLResultSuccess; }
static SLresult rec_set_period(SLRecordItf self, SLmillisecond ms) {
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  r->update_period_ms = ms;
  return kSLResultSuccess;
}
static SLresult rec_get_period(SLRecordItf self, SLmillisecond *ms) {
  if (!ms) return kSLResultParameterInvalid;
  auto *r = slot_from<SlAudioRecorder::RecSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  *ms = r->update_period_ms;
  return kSLResultSuccess;
}

const SdSLRecordItf_ kRecordVtbl = {
    rec_set_state, rec_get_state, rec_set_dur_limit, rec_get_pos,
    rec_reg_cb, rec_set_mask, rec_get_mask, rec_set_marker,
    rec_clear_marker, rec_get_marker, rec_set_period, rec_get_period,
};

static SLresult rbq_enqueue(SLBufferQueueItf self, const void *pBuf, SLuint32 size) {
  if (!pBuf || size == 0) return kSLResultParameterInvalid;
  auto *r = slot_from<SlAudioRecorder::BqSlot>(self)->owner;
  {
    std::lock_guard<std::mutex> g(r->lock);
    if (r->queue.size() >= 64) return kSLResultBufferInsufficient;
    r->queue.push_back({pBuf, size});
  }
  r->cv.notify_one();
  return kSLResultSuccess;
}
static SLresult rbq_clear(SLBufferQueueItf self) {
  auto *r = slot_from<SlAudioRecorder::BqSlot>(self)->owner;
  {
    std::lock_guard<std::mutex> g(r->lock);
    r->queue.clear();
    r->clear_pending = true;
  }
  r->cv.notify_all();
  return kSLResultSuccess;
}
static SLresult rbq_get_state(SLBufferQueueItf self, SLBufferQueueState *st) {
  if (!st) return kSLResultParameterInvalid;
  auto *r = slot_from<SlAudioRecorder::BqSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  st->count = static_cast<SLuint32>(r->queue.size());
  st->playIndex = r->rec_index;
  return kSLResultSuccess;
}
static SLresult rbq_reg_cb(SLBufferQueueItf self, slBufferQueueCallback cb, void *ctx) {
  auto *r = slot_from<SlAudioRecorder::BqSlot>(self)->owner;
  std::lock_guard<std::mutex> g(r->lock);
  r->bq_cb = cb;
  r->bq_ctx = ctx;
  return kSLResultSuccess;
}

const SdSLBufferQueueItf_ kRecorderBqVtbl = {rbq_enqueue, rbq_clear, rbq_get_state, rbq_reg_cb};

// ---------------------------------------------------------------------------
// Volume, MuteSolo, AndroidConfiguration, OutputMix, EffectSend, PlaybackRate
// ---------------------------------------------------------------------------
static SLresult vol_set_level(SLVolumeItf self, SLmillibel mb) {
  auto *p = slot_from<SlAudioPlayer::VolSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->volume_mb = mb;
  return kSLResultSuccess;
}
static SLresult vol_get_level(SLVolumeItf self, SLmillibel *mb) {
  if (!mb) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::VolSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  *mb = p->volume_mb;
  return kSLResultSuccess;
}
static SLresult vol_get_max(SLVolumeItf, SLmillibel *mb) { if (mb) *mb = 0; return kSLResultSuccess; }
static SLresult vol_set_mute(SLVolumeItf self, SLboolean m) {
  auto *p = slot_from<SlAudioPlayer::VolSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->muted = m ? kSLBooleanTrue : kSLBooleanFalse;
  return kSLResultSuccess;
}
static SLresult vol_get_mute(SLVolumeItf self, SLboolean *m) {
  if (!m) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::VolSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  *m = p->muted;
  return kSLResultSuccess;
}
static SLresult vol_en_stereo(SLVolumeItf self, SLboolean en) {
  auto *p = slot_from<SlAudioPlayer::VolSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->stereo_pos_enabled = en ? kSLBooleanTrue : kSLBooleanFalse;
  return kSLResultSuccess;
}
static SLresult vol_is_stereo(SLVolumeItf self, SLboolean *en) {
  if (!en) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::VolSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  *en = p->stereo_pos_enabled;
  return kSLResultSuccess;
}
static SLresult vol_set_stereo(SLVolumeItf self, SLpermille pos) {
  auto *p = slot_from<SlAudioPlayer::VolSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->stereo_pos = pos;
  return kSLResultSuccess;
}
static SLresult vol_get_stereo(SLVolumeItf self, SLpermille *pos) {
  if (!pos) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::VolSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  *pos = p->stereo_pos;
  return kSLResultSuccess;
}
const SdSLVolumeItf_ kVolumeVtbl = {
    vol_set_level, vol_get_level, vol_get_max, vol_set_mute, vol_get_mute,
    vol_en_stereo, vol_is_stereo, vol_set_stereo, vol_get_stereo,
};

static SLresult ms_set_mute(SLMuteSoloItf, SLuint8, SLboolean) { return kSLResultSuccess; }
static SLresult ms_get_mute(SLMuteSoloItf, SLuint8, SLboolean *m) { if (m) *m = kSLBooleanFalse; return kSLResultSuccess; }
static SLresult ms_set_solo(SLMuteSoloItf, SLuint8, SLboolean) { return kSLResultSuccess; }
static SLresult ms_get_solo(SLMuteSoloItf, SLuint8, SLboolean *s) { if (s) *s = kSLBooleanFalse; return kSLResultSuccess; }
static SLresult ms_get_ch(SLMuteSoloItf self, SLuint8 *ch) {
  if (!ch) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::MuteSlot>(self)->owner;
  *ch = static_cast<SLuint8>(p ? p->channels : 2);
  return kSLResultSuccess;
}
const SdSLMuteSoloItf_ kMuteSoloVtbl = {ms_set_mute, ms_get_mute, ms_set_solo, ms_get_solo, ms_get_ch};

static SLresult cfg_set(SLAndroidConfigurationItf self, const SLchar *key, const void *val, SLuint32 sz) {
  if (!key || !val) return kSLResultParameterInvalid;
  auto *slot = slot_from<SlCfgSlot>(self);
  if (slot->owner && slot->owner->kind == SlKind::AudioPlayer &&
      strcmp(reinterpret_cast<const char *>(key), "androidPlaybackStreamType") == 0 && sz >= 4) {
    static_cast<SlAudioPlayer *>(slot->owner)->stream_type = *static_cast<const int32_t *>(val);
  }
  return kSLResultSuccess;
}
static SLresult cfg_get(SLAndroidConfigurationItf, const SLchar *, SLuint32 *sz, void *val) {
  if (sz && val && *sz >= 4) memset(val, 0, 4);
  return kSLResultSuccess;
}
static SLresult cfg_acq_proxy(SLAndroidConfigurationItf, SLuint32, void *) { return kSLResultFeatureUnsupported; }
static SLresult cfg_rel_proxy(SLAndroidConfigurationItf, SLuint32) { return kSLResultSuccess; }
const SdSLAndroidConfigurationItf_ kConfigVtbl = {cfg_set, cfg_get, cfg_acq_proxy, cfg_rel_proxy};

static SLresult om_get_devs(SLOutputMixItf, SLint32 *n, SLuint32 *) { if (n) *n = 0; return kSLResultSuccess; }
static SLresult om_reg_cb(SLOutputMixItf, void *, void *) { return kSLResultSuccess; }
static SLresult om_reroute(SLOutputMixItf, SLint32, SLuint32 *) { return kSLResultSuccess; }
const SdSLOutputMixItf_ kOutputMixVtbl = {om_get_devs, om_reg_cb, om_reroute};

static SLresult eff_en(SLEffectSendItf, const void *, SLboolean, SLmillibel) { return kSLResultSuccess; }
static SLresult eff_is(SLEffectSendItf, const void *, SLboolean *e) { if (e) *e = kSLBooleanFalse; return kSLResultSuccess; }
static SLresult eff_set_d(SLEffectSendItf, SLmillibel) { return kSLResultSuccess; }
static SLresult eff_get_d(SLEffectSendItf, SLmillibel *v) { if (v) *v = 0; return kSLResultSuccess; }
static SLresult eff_set_s(SLEffectSendItf, const void *, SLmillibel) { return kSLResultSuccess; }
static SLresult eff_get_s(SLEffectSendItf, const void *, SLmillibel *v) { if (v) *v = kSLMillibelMin; return kSLResultSuccess; }
const SdSLEffectSendItf_ kEffectSendVtbl = {eff_en, eff_is, eff_set_d, eff_get_d, eff_set_s, eff_get_s};

static SLresult pr_set(SLPlaybackRateItf self, SLpermille r) {
  auto *p = slot_from<SlAudioPlayer::RateSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  p->playback_rate = r;
  return kSLResultSuccess;
}
static SLresult pr_get(SLPlaybackRateItf self, SLpermille *r) {
  if (!r) return kSLResultParameterInvalid;
  auto *p = slot_from<SlAudioPlayer::RateSlot>(self)->owner;
  std::lock_guard<std::mutex> g(p->lock);
  *r = p->playback_rate;
  return kSLResultSuccess;
}
static SLresult pr_set_c(SLPlaybackRateItf, SLuint32) { return kSLResultSuccess; }
static SLresult pr_get_p(SLPlaybackRateItf, SLuint32 *p) { if (p) *p = 0; return kSLResultSuccess; }
static SLresult pr_get_cap(SLPlaybackRateItf, SLpermille, SLuint32 *c) { if (c) *c = 0; return kSLResultSuccess; }
static SLresult pr_get_rng(SLPlaybackRateItf, SLuint8, SLpermille *lo, SLpermille *hi, SLpermille *step, SLuint32 *cap) {
  if (lo) *lo = 500;
  if (hi) *hi = 2000;
  if (step) *step = 1;
  if (cap) *cap = 0;
  return kSLResultSuccess;
}
const SdSLPlaybackRateItf_ kPlaybackRateVtbl = {pr_set, pr_get, pr_set_c, pr_get_p, pr_get_cap, pr_get_rng};

static SLresult rev_set_mb(SLEnvReverbItf, SLmillibel) { return kSLResultSuccess; }
static SLresult rev_get_mb(SLEnvReverbItf, SLmillibel *v) { if (v) *v = kSLMillibelMin; return kSLResultSuccess; }
static SLresult rev_set_ms(SLEnvReverbItf, SLmillisecond) { return kSLResultSuccess; }
static SLresult rev_get_ms(SLEnvReverbItf, SLmillisecond *v) { if (v) *v = 0; return kSLResultSuccess; }
static SLresult rev_set_pm(SLEnvReverbItf, SLpermille) { return kSLResultSuccess; }
static SLresult rev_get_pm(SLEnvReverbItf, SLpermille *v) { if (v) *v = 0; return kSLResultSuccess; }
static SLresult rev_set_props(SLEnvReverbItf, const void *) { return kSLResultSuccess; }
static SLresult rev_get_props(SLEnvReverbItf, void *) { return kSLResultSuccess; }
const SdSLEnvReverbItf_ kEnvReverbVtbl = {
    rev_set_mb, rev_get_mb, rev_set_mb, rev_get_mb, rev_set_ms, rev_get_ms,
    rev_set_pm, rev_get_pm, rev_set_mb, rev_get_mb, rev_set_ms, rev_get_ms,
    rev_set_mb, rev_get_mb, rev_set_ms, rev_get_ms, rev_set_pm, rev_get_pm,
    rev_set_pm, rev_get_pm, rev_set_props, rev_get_props,
};

static SLresult tog_set(SLAndroidEffectToggleItf self, SLboolean en) {
  auto *s = slot_from<SlAudioRecorder::ToggleSlot>(self);
  if (!s || !s->owner) return kSLResultParameterInvalid;
  bool v = (en != kSLBooleanFalse);
  if (s == &s->owner->aec_slot) s->owner->aec_enabled = v;
  else if (s == &s->owner->agc_slot) s->owner->agc_enabled = v;
  else if (s == &s->owner->ns_slot) s->owner->ns_enabled = v;
  return kSLResultSuccess;
}
static SLresult tog_is(SLAndroidEffectToggleItf self, SLboolean *en) {
  if (!en) return kSLResultParameterInvalid;
  auto *s = slot_from<SlAudioRecorder::ToggleSlot>(self);
  if (!s || !s->owner) return kSLResultParameterInvalid;
  bool v = false;
  if (s == &s->owner->aec_slot) v = s->owner->aec_enabled;
  else if (s == &s->owner->agc_slot) v = s->owner->agc_enabled;
  else if (s == &s->owner->ns_slot) v = s->owner->ns_enabled;
  *en = v ? kSLBooleanTrue : kSLBooleanFalse;
  return kSLResultSuccess;
}
const SdSLAndroidEffectToggleItf_ kEffectToggleVtbl = {tog_set, tog_is};

} // namespace

extern "C" {

__attribute__((visibility("default")))
uint32_t sd_opensles_create_engine(void *pEngine, uint32_t, const void *,
                                   uint32_t numItf, const void *pIds,
                                   const uint32_t *pReq) {
  if (!pEngine) return kSLResultParameterInvalid;
  auto *eng = new SlEngine();
  SLresult rc = check_requested_interfaces(
      eng, numItf, static_cast<const SLInterfaceID *>(pIds), pReq);
  if (rc != kSLResultSuccess) {
    delete eng;
    return rc;
  }
  *static_cast<SLObjectItf *>(pEngine) = &eng->obj_slot.vtbl;
  static std::atomic<bool> logged{false};
  if (!logged.exchange(true)) {
    fprintf(stderr, "SDOPENSL=engine_created|backend=pulseaudio|android_audio_flinger=bypassed\n");
  }
  return kSLResultSuccess;
}

__attribute__((visibility("default")))
uint32_t sd_opensles_query_num_interfaces(uint32_t *pNum) {
  if (!pNum) return kSLResultParameterInvalid;
  *pNum = 2;
  return kSLResultSuccess;
}

__attribute__((visibility("default")))
uint32_t sd_opensles_query_supported_interfaces(uint32_t index, const void **pIid) {
  if (!pIid) return kSLResultParameterInvalid;
  if (index == 0) { *pIid = &kSL_IID_OBJECT; return kSLResultSuccess; }
  if (index == 1) { *pIid = &kSL_IID_ENGINE; return kSLResultSuccess; }
  return kSLResultParameterInvalid;
}

} // extern "C"
