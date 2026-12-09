#include "sched-policy.hpp"
#include <dlfcn.h>
#include <jni.h>
#include <pulse/pulseaudio.h>
#include <time.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

void notify_track_audio_active_delta(int delta) {
    static auto fn = reinterpret_cast<void (*)(int)>(
        dlsym(RTLD_DEFAULT, "sd_host_audio_active_delta"));
    if (fn) fn(delta);
}

constexpr jint kSuccess = 0;
constexpr jint kError = -1;
constexpr jint kBadValue = -2;
constexpr jint kInvalidOperation = -3;
constexpr jint kDeadObject = -6;

constexpr jint kModeStatic = 0;
constexpr jint kModeStream = 1;

constexpr int kStateStopped = 0;
constexpr int kStatePlaying = 1;
constexpr int kStatePaused = 2;

constexpr jint kEventMarker = 3;
constexpr jint kEventNewPos = 4;

constexpr size_t kMaxRetainedScratchBytes = 256 * 1024;
constexpr const char kSailfishMediaRole[] = "x-maemo";
constexpr pa_usec_t kMediaQueueTarget = 80 * PA_USEC_PER_MSEC;
constexpr pa_usec_t kMediaPrebufferTarget = 30 * PA_USEC_PER_MSEC;

JavaVM *g_vm = nullptr;
jclass g_audio_track_class = nullptr;
jfieldID g_track_field = nullptr;
jmethodID g_post_event = nullptr;
jfieldID g_attr_usage_field = nullptr;

jclass g_playback_params_class = nullptr;
jmethodID g_pp_ctor = nullptr;
jfieldID g_pp_set = nullptr;
jfieldID g_pp_speed = nullptr;
jfieldID g_pp_pitch = nullptr;
jfieldID g_pp_fallback = nullptr;
jfieldID g_pp_stretch = nullptr;

jclass g_persistable_bundle_class = nullptr;
jmethodID g_persistable_bundle_ctor = nullptr;

std::atomic<jint> g_fallback_session_id{10000};
thread_local std::vector<uint8_t> g_tls_write_scratch;

uint8_t *acquire_tls_scratch(size_t bytes) {
    if (g_tls_write_scratch.size() < bytes) {
        g_tls_write_scratch.resize(bytes);
    }
    return g_tls_write_scratch.data();
}

void trim_tls_scratch_if_huge() {
    if (g_tls_write_scratch.capacity() > kMaxRetainedScratchBytes) {
        std::vector<uint8_t> trimmed(kMaxRetainedScratchBytes);
        g_tls_write_scratch.swap(trimmed);
    }
}

pa_sample_format_t sample_format(jint encoding) {
    switch (encoding) {
    case 2: return PA_SAMPLE_S16LE;       // ENCODING_PCM_16BIT
    case 3: return PA_SAMPLE_U8;          // ENCODING_PCM_8BIT
    case 4: return PA_SAMPLE_FLOAT32LE;   // ENCODING_PCM_FLOAT
    default: return PA_SAMPLE_INVALID;
    }
}

unsigned channel_count_from_masks(jint channel_mask, jint channel_index_mask) {
    uint32_t mask = static_cast<uint32_t>(channel_index_mask ? channel_index_mask : channel_mask);
    if (!mask) return 0;
    unsigned count = static_cast<unsigned>(__builtin_popcount(mask));
    return (count >= 1 && count <= 8) ? count : 0;
}

int64_t monotonic_ns() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

const char *media_role_for_usage(jint usage) {
    switch (usage) {
    case 2:   // USAGE_VOICE_COMMUNICATION
    case 3:   // USAGE_VOICE_COMMUNICATION_SIGNALLING
        return "phone";
    case 4:   // USAGE_ALARM
        return "alarm";
    case 5:   // USAGE_NOTIFICATION
    case 6:   // USAGE_NOTIFICATION_RINGTONE
    case 7:
    case 8:
    case 9:
    case 10:
        return "event";
    case 14:  // USAGE_GAME — route on Sailfish's x-maemo mainvolume group
    default:
        return kSailfishMediaRole;
    }
}

struct Track {
    pa_threaded_mainloop *loop = nullptr;
    pa_context *context = nullptr;
    pa_stream *stream = nullptr;
    pa_sample_spec spec {};
    uint32_t base_rate = 48000;
    uint32_t playback_rate = 48000;
    jint encoding = 2;
    jint mode = kModeStream;
    jint buffer_bytes = 0;
    jint buffer_frames = 0;
    jint buffer_capacity_frames = 0;
    jint session_id = 0;
    jint flags = 0;
    std::string role = kSailfishMediaRole;

    jobject weak_this = nullptr;

    std::atomic<int> play_state{kStateStopped};
    std::atomic<bool> released{false};
    std::atomic<bool> flushing{false};
    std::atomic<jint> underrun_count{0};

    float left_gain = 1.0f;
    float right_gain = 1.0f;

    float speed = 1.0f;
    float pitch = 1.0f;
    jint fallback_mode = 0;
    jint stretch_mode = 0;
    jint params_set = 0;

    jint marker_pos = 0;
    bool marker_fired = false;
    jint pos_update_period = 0;
    uint64_t next_periodic_frame = 0;

    uint64_t frames_written = 0;
    uint64_t head_base_usec = 0;
    bool head_base_valid = false;
    uint64_t last_played_frames = 0;
    bool reset_head_on_start = false;
    bool stream_started_once = false;

    // Static mode & gain scratch buffers (protected by loop lock).
    std::vector<uint8_t> static_data;
    std::vector<uint8_t> gain_scratch_;
    size_t static_cursor = 0;
    jint static_loop_start = 0;
    jint static_loop_end = 0;
    jint static_loop_count = 0;

    bool active_reported = false;
    std::mutex state_mutex;

    Track(pa_sample_spec s, jint enc, jint m, jint bytes, jint sess, std::string media_role)
        : spec(s),
          base_rate(s.rate),
          playback_rate(s.rate),
          encoding(enc),
          mode(m),
          buffer_bytes(bytes),
          buffer_frames(bytes / static_cast<jint>(pa_frame_size(&s))),
          buffer_capacity_frames(bytes / static_cast<jint>(pa_frame_size(&s))),
          session_id(sess),
          role(std::move(media_role)) {}

    ~Track() {
        teardown();
    }

    void set_active_flag_locked(bool active) {
        if (active == active_reported) return;
        active_reported = active;
        notify_track_audio_active_delta(active ? 1 : -1);
    }

    static void ctx_state_cb(pa_context *, void *userdata) {
        auto *self = static_cast<Track *>(userdata);
        pa_threaded_mainloop_signal(self->loop, 0);
    }

    static void stream_state_cb(pa_stream *, void *userdata) {
        auto *self = static_cast<Track *>(userdata);
        pa_threaded_mainloop_signal(self->loop, 0);
    }

    static void stream_write_cb(pa_stream *, size_t, void *userdata) {
        auto *self = static_cast<Track *>(userdata);
        pa_threaded_mainloop_signal(self->loop, 0);
    }

    static void stream_underflow_cb(pa_stream *, void *userdata) {
        auto *self = static_cast<Track *>(userdata);
        if (self->play_state.load(std::memory_order_relaxed) == kStatePlaying) {
            const unsigned count = 1u + static_cast<unsigned>(
                self->underrun_count.fetch_add(1, std::memory_order_relaxed));
            if (count != 0 && (count & (count - 1)) == 0) {
                std::fprintf(stderr, "SDAUDIOTRACK=underrun|session=%d|count=%u|role=%s\n",
                             self->session_id, count, self->role.c_str());
            }
        }
        pa_threaded_mainloop_signal(self->loop, 0);
    }

    static void stream_success_cb(pa_stream *, int, void *userdata) {
        auto *self = static_cast<Track *>(userdata);
        pa_threaded_mainloop_signal(self->loop, 0);
    }

    void wait_operation_locked(pa_operation *op) {
        if (!op) return;
        for (int tries = 0; tries < 200 && pa_operation_get_state(op) == PA_OPERATION_RUNNING; ++tries) {
            if (!context || pa_context_get_state(context) != PA_CONTEXT_READY) break;
            if (!stream || !PA_STREAM_IS_GOOD(pa_stream_get_state(stream))) break;
            pa_threaded_mainloop_wait(loop);
        }
        pa_operation_unref(op);
    }

    bool connect() {
        loop = pa_threaded_mainloop_new();
        if (!loop) return false;
        context = pa_context_new(pa_threaded_mainloop_get_api(loop), "SailDroid AudioTrack");
        if (!context) {
            pa_threaded_mainloop_free(loop);
            loop = nullptr;
            return false;
        }
        pa_context_set_state_callback(context, ctx_state_cb, this);
        if (pa_threaded_mainloop_start(loop) < 0) {
            pa_context_unref(context);
            context = nullptr;
            pa_threaded_mainloop_free(loop);
            loop = nullptr;
            return false;
        }
        pa_threaded_mainloop_lock(loop);
        if (pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
            pa_threaded_mainloop_unlock(loop);
            teardown();
            return false;
        }
        while (true) {
            pa_context_state_t st = pa_context_get_state(context);
            if (st == PA_CONTEXT_READY) break;
            if (!PA_CONTEXT_IS_GOOD(st)) {
                pa_threaded_mainloop_unlock(loop);
                teardown();
                return false;
            }
            pa_threaded_mainloop_wait(loop);
        }

        pa_proplist *props = pa_proplist_new();
        if (props) {
            pa_proplist_sets(props, PA_PROP_MEDIA_ROLE, role.c_str());
            pa_proplist_sets(props, PA_PROP_APPLICATION_NAME, "SailDroid");
        }
        stream = pa_stream_new_with_proplist(context, "AudioTrack", &spec, nullptr, props);
        if (props) pa_proplist_free(props);
        if (!stream) {
            pa_threaded_mainloop_unlock(loop);
            teardown();
            return false;
        }
        pa_stream_set_state_callback(stream, stream_state_cb, this);
        pa_stream_set_write_callback(stream, stream_write_cb, this);
        pa_stream_set_underflow_callback(stream, stream_underflow_cb, this);

        const size_t frame_size = pa_frame_size(&spec);
        const auto requested_bytes = static_cast<uint32_t>(buffer_bytes);
        auto target_bytes = std::max(requested_bytes, static_cast<uint32_t>(frame_size * 256));
        uint32_t prebuffer_bytes = 0;
        if (mode == kModeStream && role == kSailfishMediaRole) {
            // Keep streaming media on Sailfish's hardware-controlled volume
            // group and rebuffer briefly after an underrun.
            target_bytes = std::max(target_bytes, static_cast<uint32_t>(pa_usec_to_bytes(kMediaQueueTarget, &spec)));
            prebuffer_bytes = std::min(requested_bytes,
                static_cast<uint32_t>(pa_usec_to_bytes(kMediaPrebufferTarget, &spec)));
            prebuffer_bytes -= prebuffer_bytes % frame_size;
        }
        pa_buffer_attr attr {};
        attr.maxlength = target_bytes * 2;
        attr.tlength = target_bytes;
        attr.prebuf = prebuffer_bytes;
        attr.minreq = static_cast<uint32_t>(-1);
        attr.fragsize = static_cast<uint32_t>(-1);

        auto sflags = static_cast<pa_stream_flags_t>(
            PA_STREAM_START_CORKED |
            PA_STREAM_INTERPOLATE_TIMING |
            PA_STREAM_AUTO_TIMING_UPDATE |
            PA_STREAM_ADJUST_LATENCY |
            PA_STREAM_VARIABLE_RATE);

        if (pa_stream_connect_playback(stream, nullptr, &attr, sflags, nullptr, nullptr) < 0) {
            pa_threaded_mainloop_unlock(loop);
            teardown();
            return false;
        }
        while (true) {
            pa_stream_state_t sst = pa_stream_get_state(stream);
            if (sst == PA_STREAM_READY) break;
            if (!PA_STREAM_IS_GOOD(sst)) {
                pa_threaded_mainloop_unlock(loop);
                teardown();
                return false;
            }
            pa_threaded_mainloop_wait(loop);
        }
        const pa_buffer_attr *actual = pa_stream_get_buffer_attr(stream);
        if (actual && actual->tlength > 0) {
            std::fprintf(stderr, "SDAUDIOTRACK=buffer_ready|session=%d|role=%s|rate=%u|frames=%zu|prebuffer_frames=%zu\n",
                         session_id, role.c_str(), spec.rate, actual->tlength / frame_size,
                         actual->prebuf / frame_size);
            jint cap = static_cast<jint>(actual->tlength / frame_size);
            if (cap > buffer_capacity_frames) {
                buffer_capacity_frames = cap;
                buffer_frames = cap;
            }
        }
        pa_threaded_mainloop_unlock(loop);
        return true;
    }

    void teardown() {
        released.store(true, std::memory_order_release);
        play_state.store(kStateStopped, std::memory_order_release);
        {
            std::lock_guard<std::mutex> g(state_mutex);
            set_active_flag_locked(false);
        }
        if (loop) {
            pa_threaded_mainloop_lock(loop);
            pa_threaded_mainloop_signal(loop, 0);
            if (stream) {
                pa_stream_set_state_callback(stream, nullptr, nullptr);
                pa_stream_set_write_callback(stream, nullptr, nullptr);
                pa_stream_set_underflow_callback(stream, nullptr, nullptr);
                pa_stream_disconnect(stream);
                pa_stream_unref(stream);
                stream = nullptr;
            }
            if (context) {
                pa_context_set_state_callback(context, nullptr, nullptr);
                pa_context_disconnect(context);
                pa_context_unref(context);
                context = nullptr;
            }
            pa_threaded_mainloop_unlock(loop);
            pa_threaded_mainloop_stop(loop);
            pa_threaded_mainloop_free(loop);
            loop = nullptr;
        }
        if (weak_this && g_vm) {
            JNIEnv *env = nullptr;
            if (g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_OK && env) {
                env->DeleteGlobalRef(weak_this);
                weak_this = nullptr;
            }
        }
    }

    void apply_gain(const uint8_t *src, uint8_t *dst, size_t bytes, float lg, float rg) const {
        if (lg >= 0.9999f && rg >= 0.9999f) {
            std::memcpy(dst, src, bytes);
            return;
        }
        if (lg <= 0.0001f && rg <= 0.0001f) {
            std::memset(dst, spec.format == PA_SAMPLE_U8 ? 128 : 0, bytes);
            return;
        }
        const unsigned ch = spec.channels;
        if (spec.format == PA_SAMPLE_S16LE) {
            const auto *in = reinterpret_cast<const int16_t *>(src);
            auto *out = reinterpret_cast<int16_t *>(dst);
            const size_t samples = bytes / 2;
            for (size_t i = 0; i < samples; ++i) {
                float gain = (ch == 2) ? ((i & 1) == 0 ? lg : rg) : (0.5f * (lg + rg));
                float v = static_cast<float>(in[i]) * gain;
                if (v > 32767.0f) v = 32767.0f;
                else if (v < -32768.0f) v = -32768.0f;
                out[i] = static_cast<int16_t>(v);
            }
        } else if (spec.format == PA_SAMPLE_FLOAT32LE) {
            const auto *in = reinterpret_cast<const float *>(src);
            auto *out = reinterpret_cast<float *>(dst);
            const size_t samples = bytes / 4;
            for (size_t i = 0; i < samples; ++i) {
                float gain = (ch == 2) ? ((i & 1) == 0 ? lg : rg) : (0.5f * (lg + rg));
                out[i] = in[i] * gain;
            }
        } else if (spec.format == PA_SAMPLE_U8) {
            for (size_t i = 0; i < bytes; ++i) {
                float gain = (ch == 2) ? ((i & 1) == 0 ? lg : rg) : (0.5f * (lg + rg));
                float v = (static_cast<float>(src[i]) - 128.0f) * gain + 128.0f;
                if (v > 255.0f) v = 255.0f;
                else if (v < 0.0f) v = 0.0f;
                dst[i] = static_cast<uint8_t>(v);
            }
        } else {
            std::memcpy(dst, src, bytes);
        }
    }

    void write_static_locked() {
        if (mode != kModeStatic || static_data.empty() || !stream) return;
        const size_t fsize = pa_frame_size(&spec);
        if (static_cursor >= static_data.size()) return;
        size_t writable = pa_stream_writable_size(stream);
        if (writable == static_cast<size_t>(-1)) return;
        size_t avail = static_data.size() - static_cursor;
        size_t n = std::min(writable, avail);
        n -= n % fsize;
        if (n == 0) return;
        float lg, rg;
        {
            std::lock_guard<std::mutex> g(state_mutex);
            lg = left_gain;
            rg = right_gain;
        }
        const uint8_t *payload = static_data.data() + static_cursor;
        if (lg < 0.9999f || rg < 0.9999f) {
            if (gain_scratch_.size() < n) gain_scratch_.resize(n);
            apply_gain(payload, gain_scratch_.data(), n, lg, rg);
            payload = gain_scratch_.data();
        }
        if (pa_stream_write(stream, payload, n, nullptr, 0, PA_SEEK_RELATIVE) == 0) {
            static_cursor += n;
            frames_written += n / fsize;
        }
    }

    void start() {
        if (released.load(std::memory_order_acquire) || !loop) return;
        pa_threaded_mainloop_lock(loop);
        if (released.load(std::memory_order_acquire) || !stream ||
            pa_stream_get_state(stream) != PA_STREAM_READY) {
            pa_threaded_mainloop_unlock(loop);
            return;
        }
        if (reset_head_on_start) {
            pa_usec_t cur_usec = 0;
            if (pa_stream_get_time(stream, &cur_usec) == 0) {
                head_base_usec = cur_usec;
                head_base_valid = true;
            }
            frames_written = 0;
            last_played_frames = 0;
            marker_fired = false;
            reset_head_on_start = false;
        } else if (!head_base_valid) {
            pa_usec_t cur_usec = 0;
            if (pa_stream_get_time(stream, &cur_usec) == 0) {
                head_base_usec = cur_usec;
                head_base_valid = true;
            }
        }
        if (mode == kModeStatic) {
            write_static_locked();
        }
        play_state.store(kStatePlaying, std::memory_order_release);
        stream_started_once = true;
        {
            std::lock_guard<std::mutex> g(state_mutex);
            set_active_flag_locked(true);
        }
        pa_operation *op = pa_stream_cork(stream, 0, stream_success_cb, this);
        wait_operation_locked(op);
        pa_threaded_mainloop_signal(loop, 0);
        pa_threaded_mainloop_unlock(loop);
        sd_sched_apply_tier(0, TIER_AUDIO_RT, false);
    }

    void pause() {
        if (released.load(std::memory_order_acquire) || !loop) return;
        play_state.store(kStatePaused, std::memory_order_release);
        {
            std::lock_guard<std::mutex> g(state_mutex);
            set_active_flag_locked(false);
        }
        pa_threaded_mainloop_lock(loop);
        if (stream && pa_stream_get_state(stream) == PA_STREAM_READY) {
            pa_operation *op = pa_stream_cork(stream, 1, stream_success_cb, this);
            wait_operation_locked(op);
        }
        pa_threaded_mainloop_signal(loop, 0);
        pa_threaded_mainloop_unlock(loop);
    }

    void stop() {
        if (released.load(std::memory_order_acquire) || !loop) return;
        play_state.store(kStateStopped, std::memory_order_release);
        {
            std::lock_guard<std::mutex> g(state_mutex);
            set_active_flag_locked(false);
        }
        pa_threaded_mainloop_lock(loop);
        reset_head_on_start = true;
        if (mode == kModeStatic) static_cursor = 0;
        if (stream && pa_stream_get_state(stream) == PA_STREAM_READY) {
            pa_operation *op = pa_stream_cork(stream, 1, stream_success_cb, this);
            wait_operation_locked(op);
        }
        pa_threaded_mainloop_signal(loop, 0);
        pa_threaded_mainloop_unlock(loop);
    }

    void flush() {
        if (released.load(std::memory_order_acquire) || !loop) return;
        flushing.store(true, std::memory_order_release);
        pa_threaded_mainloop_lock(loop);
        if (stream && pa_stream_get_state(stream) == PA_STREAM_READY) {
            pa_operation *op = pa_stream_flush(stream, stream_success_cb, this);
            wait_operation_locked(op);
            pa_usec_t cur_usec = 0;
            if (pa_stream_get_time(stream, &cur_usec) == 0) {
                head_base_usec = cur_usec;
                head_base_valid = true;
            }
        }
        frames_written = 0;
        last_played_frames = 0;
        marker_fired = false;
        if (mode == kModeStatic) static_cursor = 0;
        flushing.store(false, std::memory_order_release);
        pa_threaded_mainloop_signal(loop, 0);
        pa_threaded_mainloop_unlock(loop);
    }

    uint64_t query_played_frames_locked() {
        if (!stream || pa_stream_get_state(stream) != PA_STREAM_READY) {
            return last_played_frames;
        }
        if (reset_head_on_start && play_state.load(std::memory_order_relaxed) == kStateStopped) {
            return 0;
        }
        pa_usec_t usec = 0;
        if (pa_stream_get_time(stream, &usec) == 0) {
            if (!head_base_valid) {
                head_base_usec = usec;
                head_base_valid = true;
            }
            uint64_t delta_usec = usec >= head_base_usec ? (usec - head_base_usec) : 0;
            uint64_t frames = (delta_usec * static_cast<uint64_t>(base_rate)) / 1000000ULL;
            if (frames > frames_written) frames = frames_written;
            if (frames > last_played_frames) last_played_frames = frames;
        }
        return last_played_frames;
    }

    void maybe_post_position_events(JNIEnv *env, uint64_t head) {
        if (!env || !weak_this || !g_post_event) return;
        bool fire_marker = false;
        bool fire_periodic = false;
        {
            std::lock_guard<std::mutex> g(state_mutex);
            if (marker_pos > 0 && !marker_fired && head >= static_cast<uint64_t>(marker_pos)) {
                marker_fired = true;
                fire_marker = true;
            }
            if (pos_update_period > 0 && head >= next_periodic_frame) {
                next_periodic_frame = head + static_cast<uint64_t>(pos_update_period);
                fire_periodic = true;
            }
        }
        if (fire_marker) {
            env->CallStaticVoidMethod(g_audio_track_class, g_post_event, weak_this, kEventMarker, 0, 0, nullptr);
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
        if (fire_periodic) {
            env->CallStaticVoidMethod(g_audio_track_class, g_post_event, weak_this, kEventNewPos, 0, 0, nullptr);
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
    }

    jint write_bytes(JNIEnv *env, const uint8_t *data, size_t total_bytes, bool blocking) {
        if (released.load(std::memory_order_acquire) || !loop) return kDeadObject;
        if (total_bytes == 0) return 0;

        const size_t fsize = pa_frame_size(&spec);
        total_bytes -= total_bytes % fsize;
        if (total_bytes == 0) return 0;

        if (mode == kModeStatic) {
            pa_threaded_mainloop_lock(loop);
            size_t max_bytes = static_cast<size_t>(std::max<jint>(buffer_bytes, 0));
            size_t remaining_cap = static_data.size() < max_bytes ? (max_bytes - static_data.size()) : 0;
            size_t to_copy = std::min(total_bytes, remaining_cap);
            to_copy -= to_copy % fsize;
            if (to_copy > 0) {
                static_data.insert(static_data.end(), data, data + to_copy);
            }
            if (play_state.load(std::memory_order_relaxed) == kStatePlaying) {
                write_static_locked();
            }
            pa_threaded_mainloop_unlock(loop);
            return static_cast<jint>(to_copy);
        }

        size_t written = 0;

        pa_threaded_mainloop_lock(loop);
        while (written < total_bytes) {
            if (released.load(std::memory_order_acquire)) {
                pa_threaded_mainloop_unlock(loop);
                return written > 0 ? static_cast<jint>(written) : kDeadObject;
            }
            if (flushing.load(std::memory_order_acquire)) {
                break;
            }
            if (!context || pa_context_get_state(context) != PA_CONTEXT_READY ||
                !stream || pa_stream_get_state(stream) != PA_STREAM_READY) {
                pa_threaded_mainloop_unlock(loop);
                return written > 0 ? static_cast<jint>(written) : kDeadObject;
            }

            size_t writable = pa_stream_writable_size(stream);
            if (writable == static_cast<size_t>(-1)) {
                pa_threaded_mainloop_unlock(loop);
                return written > 0 ? static_cast<jint>(written) : kDeadObject;
            }

            size_t chunk = std::min(writable, total_bytes - written);
            chunk -= chunk % fsize;

            if (chunk > 0) {
                float lg, rg;
                {
                    std::lock_guard<std::mutex> g(state_mutex);
                    lg = left_gain;
                    rg = right_gain;
                }
                const uint8_t *payload = data + written;
                if (lg < 0.9999f || rg < 0.9999f) {
                    if (gain_scratch_.size() < chunk) gain_scratch_.resize(chunk);
                    apply_gain(payload, gain_scratch_.data(), chunk, lg, rg);
                    payload = gain_scratch_.data();
                }
                if (pa_stream_write(stream, payload, chunk, nullptr, 0, PA_SEEK_RELATIVE) < 0) {
                    pa_threaded_mainloop_unlock(loop);
                    return written > 0 ? static_cast<jint>(written) : kDeadObject;
                }
                written += chunk;
                frames_written += chunk / fsize;
                continue;
            }

            if (!blocking) break;
            if (play_state.load(std::memory_order_acquire) != kStatePlaying) {
                // Buffer is full while stopped/paused: do not deadlock forever.
                break;
            }
            pa_threaded_mainloop_wait(loop);
        }
        uint64_t head = query_played_frames_locked();
        pa_threaded_mainloop_unlock(loop);

        maybe_post_position_events(env, head);
        return static_cast<jint>(written);
    }

    jint get_position(JNIEnv *env) {
        if (released.load(std::memory_order_acquire) || !loop) return 0;
        pa_threaded_mainloop_lock(loop);
        uint64_t head = query_played_frames_locked();
        pa_threaded_mainloop_unlock(loop);
        maybe_post_position_events(env, head);
        return static_cast<jint>(head & 0xFFFFFFFFULL);
    }

    jint get_timestamp(jlong *out_frame_pos, jlong *out_time_ns) {
        if (released.load(std::memory_order_acquire) || !loop) return kError;
        pa_threaded_mainloop_lock(loop);
        if (!stream || pa_stream_get_state(stream) != PA_STREAM_READY || !stream_started_once) {
            pa_threaded_mainloop_unlock(loop);
            return kError;
        }
        uint64_t head = query_played_frames_locked();
        pa_threaded_mainloop_unlock(loop);
        *out_frame_pos = static_cast<jlong>(head);
        *out_time_ns = monotonic_ns();
        return kSuccess;
    }

    jint get_latency_ms() {
        if (released.load(std::memory_order_acquire) || !loop) return 0;
        pa_threaded_mainloop_lock(loop);
        pa_usec_t usec = 0;
        int negative = 0;
        jint latency_ms = 0;
        if (stream && pa_stream_get_state(stream) == PA_STREAM_READY &&
            pa_stream_get_latency(stream, &usec, &negative) == 0 && !negative) {
            latency_ms = static_cast<jint>(usec / 1000ULL);
        } else if (base_rate > 0) {
            latency_ms = static_cast<jint>((static_cast<uint64_t>(buffer_frames) * 1000ULL) / base_rate);
        }
        pa_threaded_mainloop_unlock(loop);
        return std::max<jint>(latency_ms, 10);
    }

    jint set_playback_rate(jint new_rate) {
        if (new_rate <= 0 || static_cast<uint32_t>(new_rate) > PA_RATE_MAX) return kBadValue;
        if (released.load(std::memory_order_acquire) || !loop) return kInvalidOperation;
        pa_threaded_mainloop_lock(loop);
        playback_rate = static_cast<uint32_t>(new_rate);
        if (stream && pa_stream_get_state(stream) == PA_STREAM_READY) {
            pa_operation *op = pa_stream_update_sample_rate(stream, playback_rate, stream_success_cb, this);
            wait_operation_locked(op);
        }
        pa_threaded_mainloop_unlock(loop);
        return kSuccess;
    }

    jint get_routed_device_id() {
        if (released.load(std::memory_order_acquire) || !loop) return 0;
        pa_threaded_mainloop_lock(loop);
        jint id = 0;
        if (stream && pa_stream_get_state(stream) == PA_STREAM_READY) {
            uint32_t idx = pa_stream_get_device_index(stream);
            if (idx != PA_INVALID_INDEX) id = static_cast<jint>(idx + 1);
        }
        pa_threaded_mainloop_unlock(loop);
        return id;
    }
};

std::mutex g_registry_mutex;
std::map<jlong, std::shared_ptr<Track>> g_tracks;
std::atomic<jlong> g_next_handle{1};

std::shared_ptr<Track> find_track(JNIEnv *env, jobject owner) {
    if (!owner || !g_track_field) return nullptr;
    jlong handle = env->GetLongField(owner, g_track_field);
    if (!handle) return nullptr;
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    auto it = g_tracks.find(handle);
    return it == g_tracks.end() ? nullptr : it->second;
}

jint native_setup(JNIEnv *env, jobject thiz, jobject weak_this, jobject attributes,
                  jintArray sample_rate_arr, jint channel_mask, jint channel_index_mask,
                  jint audio_format, jint buff_size_bytes, jint mode,
                  jintArray session_id_arr, jlong native_audio_track, jboolean offload) {
    if (native_audio_track != 0 || offload == JNI_TRUE) return kBadValue;
    if (!sample_rate_arr || !session_id_arr ||
        env->GetArrayLength(sample_rate_arr) < 1 || env->GetArrayLength(session_id_arr) < 1) {
        return kBadValue;
    }
    if (mode != kModeStatic && mode != kModeStream) return kBadValue;

    pa_sample_format_t fmt = sample_format(audio_format);
    unsigned channels = channel_count_from_masks(channel_mask, channel_index_mask);
    jint rate = 0;
    jint session = 0;
    env->GetIntArrayRegion(sample_rate_arr, 0, 1, &rate);
    env->GetIntArrayRegion(session_id_arr, 0, 1, &session);
    if (rate <= 0) rate = 48000;
    if (fmt == PA_SAMPLE_INVALID || channels == 0 ||
        static_cast<uint32_t>(rate) > PA_RATE_MAX || buff_size_bytes <= 0) {
        return kBadValue;
    }

    pa_sample_spec spec {fmt, static_cast<uint32_t>(rate), static_cast<uint8_t>(channels)};
    if (!pa_sample_spec_valid(&spec)) return kBadValue;
    size_t fsize = pa_frame_size(&spec);
    if (buff_size_bytes < static_cast<jint>(fsize)) return kBadValue;
    jint aligned_bytes = buff_size_bytes - (buff_size_bytes % static_cast<jint>(fsize));

    std::string role = kSailfishMediaRole;
    if (attributes && g_attr_usage_field) {
        role = media_role_for_usage(env->GetIntField(attributes, g_attr_usage_field));
    }

    if (session <= 0) {
        session = g_fallback_session_id.fetch_add(1, std::memory_order_relaxed);
    }

    auto track = std::make_shared<Track>(spec, audio_format, mode, aligned_bytes, session, std::move(role));
    if (weak_this) {
        track->weak_this = env->NewGlobalRef(weak_this);
    }
    if (!track->connect()) {
        std::fprintf(stderr, "SDAUDIOTRACK=setup_failed|rate=%d|channels=%u|format=%d|bytes=%d\n",
                     rate, channels, audio_format, aligned_bytes);
        return kError;
    }

    jlong handle = g_next_handle.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_registry_mutex);
        if (env->GetLongField(thiz, g_track_field) != 0) return kInvalidOperation;
        g_tracks.emplace(handle, track);
        env->SetLongField(thiz, g_track_field, handle);
    }
    env->SetIntArrayRegion(sample_rate_arr, 0, 1, &rate);
    env->SetIntArrayRegion(session_id_arr, 0, 1, &session);
    return kSuccess;
}

void native_release(JNIEnv *env, jobject thiz) {
    if (!thiz || !g_track_field) return;
    std::shared_ptr<Track> track;
    {
        std::lock_guard<std::mutex> lock(g_registry_mutex);
        jlong handle = env->GetLongField(thiz, g_track_field);
        env->SetLongField(thiz, g_track_field, 0);
        if (!handle) return;
        auto it = g_tracks.find(handle);
        if (it == g_tracks.end()) return;
        track = std::move(it->second);
        g_tracks.erase(it);
    }
    if (track) track->teardown();
}

void native_start(JNIEnv *env, jobject thiz) {
    if (auto track = find_track(env, thiz)) track->start();
}

void native_stop(JNIEnv *env, jobject thiz) {
    if (auto track = find_track(env, thiz)) track->stop();
}

void native_pause(JNIEnv *env, jobject thiz) {
    if (auto track = find_track(env, thiz)) track->pause();
}

void native_flush(JNIEnv *env, jobject thiz) {
    if (auto track = find_track(env, thiz)) track->flush();
}

bool check_bounds(JNIEnv *env, jarray array, jint offset, jint count) {
    if (!array || offset < 0 || count < 0) return false;
    jint len = env->GetArrayLength(array);
    return offset <= len && count <= len - offset;
}

jint native_write_byte(JNIEnv *env, jobject thiz, jbyteArray data, jint offset,
                       jint size_in_bytes, jint /*format*/, jboolean is_blocking) {
    if (!check_bounds(env, data, offset, size_in_bytes)) return kBadValue;
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (size_in_bytes == 0) return 0;
    const size_t n = static_cast<size_t>(size_in_bytes);
    uint8_t *buf = acquire_tls_scratch(n);
    env->GetByteArrayRegion(data, offset, size_in_bytes, reinterpret_cast<jbyte *>(buf));
    if (env->ExceptionCheck()) return kBadValue;
    jint rc = track->write_bytes(env, buf, n, is_blocking == JNI_TRUE);
    trim_tls_scratch_if_huge();
    return rc;
}

jint native_write_short(JNIEnv *env, jobject thiz, jshortArray data, jint offset,
                        jint size_in_shorts, jint /*format*/, jboolean is_blocking) {
    if (!check_bounds(env, data, offset, size_in_shorts)) return kBadValue;
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (size_in_shorts == 0) return 0;
    const size_t n_bytes = static_cast<size_t>(size_in_shorts) * sizeof(jshort);
    uint8_t *buf = acquire_tls_scratch(n_bytes);
    env->GetShortArrayRegion(data, offset, size_in_shorts, reinterpret_cast<jshort *>(buf));
    if (env->ExceptionCheck()) return kBadValue;
    jint written_bytes = track->write_bytes(env, buf, n_bytes, is_blocking == JNI_TRUE);
    trim_tls_scratch_if_huge();
    return written_bytes < 0 ? written_bytes : static_cast<jint>(written_bytes / sizeof(jshort));
}

jint native_write_float(JNIEnv *env, jobject thiz, jfloatArray data, jint offset,
                        jint size_in_floats, jint /*format*/, jboolean is_blocking) {
    if (!check_bounds(env, data, offset, size_in_floats)) return kBadValue;
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (size_in_floats == 0) return 0;
    const size_t n_bytes = static_cast<size_t>(size_in_floats) * sizeof(jfloat);
    uint8_t *buf = acquire_tls_scratch(n_bytes);
    env->GetFloatArrayRegion(data, offset, size_in_floats, reinterpret_cast<jfloat *>(buf));
    if (env->ExceptionCheck()) return kBadValue;
    jint written_bytes = track->write_bytes(env, buf, n_bytes, is_blocking == JNI_TRUE);
    trim_tls_scratch_if_huge();
    return written_bytes < 0 ? written_bytes : static_cast<jint>(written_bytes / sizeof(jfloat));
}

jint native_write_native_bytes(JNIEnv *env, jobject thiz, jobject buffer, jint position,
                               jint size_in_bytes, jint /*format*/, jboolean is_blocking) {
    if (!buffer || position < 0 || size_in_bytes < 0) return kBadValue;
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (size_in_bytes == 0) return 0;
    void *addr = env->GetDirectBufferAddress(buffer);
    jlong cap = env->GetDirectBufferCapacity(buffer);
    if (!addr || cap < 0 || position > cap || size_in_bytes > cap - position) return kBadValue;
    const auto *ptr = static_cast<const uint8_t *>(addr) + position;
    return track->write_bytes(env, ptr, static_cast<size_t>(size_in_bytes), is_blocking == JNI_TRUE);
}

jint native_reload_static(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (track->mode != kModeStatic) return kInvalidOperation;
    if (track->loop) {
        pa_threaded_mainloop_lock(track->loop);
        track->static_cursor = 0;
        pa_threaded_mainloop_unlock(track->loop);
    }
    return kSuccess;
}

jint native_get_buffer_size_frames(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    return track ? track->buffer_frames : kInvalidOperation;
}

jint native_set_buffer_size_frames(JNIEnv *env, jobject thiz, jint num_frames) {
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (num_frames <= 0) return kBadValue;
    track->buffer_frames = std::min(num_frames, track->buffer_capacity_frames);
    return track->buffer_frames;
}

jint native_get_buffer_capacity_frames(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    return track ? track->buffer_capacity_frames : kInvalidOperation;
}

void native_set_volume(JNIEnv *env, jobject thiz, jfloat left, jfloat right) {
    auto track = find_track(env, thiz);
    if (!track) return;
    std::lock_guard<std::mutex> g(track->state_mutex);
    track->left_gain = std::clamp(left, 0.0f, 1.0f);
    track->right_gain = std::clamp(right, 0.0f, 1.0f);
}

jint native_set_playback_rate(JNIEnv *env, jobject thiz, jint rate) {
    auto track = find_track(env, thiz);
    return track ? track->set_playback_rate(rate) : kInvalidOperation;
}

jint native_get_playback_rate(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    return track ? static_cast<jint>(track->playback_rate) : 0;
}

void native_set_playback_params(JNIEnv *env, jobject thiz, jobject params) {
    auto track = find_track(env, thiz);
    if (!track || !params || !g_pp_set) return;
    jint set_mask = env->GetIntField(params, g_pp_set);
    float speed = track->speed;
    float pitch = track->pitch;
    jint fallback = track->fallback_mode;
    jint stretch = track->stretch_mode;
    if (set_mask & 1) speed = env->GetFloatField(params, g_pp_speed);
    if (set_mask & 2) pitch = env->GetFloatField(params, g_pp_pitch);
    if (set_mask & 4) fallback = env->GetIntField(params, g_pp_fallback);
    if (set_mask & 8) stretch = env->GetIntField(params, g_pp_stretch);
    if (speed <= 0.0f || !std::isfinite(speed) || pitch <= 0.0f || !std::isfinite(pitch)) {
        jclass iae = env->FindClass("java/lang/IllegalArgumentException");
        if (iae) {
            env->ThrowNew(iae, "Invalid PlaybackParams speed or pitch");
            env->DeleteLocalRef(iae);
        }
        return;
    }
    {
        std::lock_guard<std::mutex> g(track->state_mutex);
        track->speed = speed;
        track->pitch = pitch;
        track->fallback_mode = fallback;
        track->stretch_mode = stretch;
        track->params_set |= set_mask;
    }
    if (set_mask & 1) {
        double scaled = std::round(static_cast<double>(track->base_rate) * static_cast<double>(speed));
        uint32_t target = static_cast<uint32_t>(std::clamp(scaled, 4000.0, static_cast<double>(PA_RATE_MAX)));
        track->set_playback_rate(static_cast<jint>(target));
    }
}

jobject native_get_playback_params(JNIEnv *env, jobject thiz) {
    if (!g_playback_params_class || !g_pp_ctor) return nullptr;
    jobject obj = env->NewObject(g_playback_params_class, g_pp_ctor);
    if (!obj) return nullptr;
    auto track = find_track(env, thiz);
    if (track) {
        std::lock_guard<std::mutex> g(track->state_mutex);
        env->SetIntField(obj, g_pp_set, track->params_set | 3);
        env->SetFloatField(obj, g_pp_speed, track->speed);
        env->SetFloatField(obj, g_pp_pitch, track->pitch);
        env->SetIntField(obj, g_pp_fallback, track->fallback_mode);
        env->SetIntField(obj, g_pp_stretch, track->stretch_mode);
    }
    return obj;
}

jint native_set_marker_pos(JNIEnv *env, jobject thiz, jint marker) {
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    std::lock_guard<std::mutex> g(track->state_mutex);
    track->marker_pos = marker;
    track->marker_fired = false;
    return kSuccess;
}

jint native_get_marker_pos(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    std::lock_guard<std::mutex> g(track->state_mutex);
    return track->marker_pos;
}

jint native_set_pos_update_period(JNIEnv *env, jobject thiz, jint period) {
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (period < 0) return kBadValue;
    std::lock_guard<std::mutex> g(track->state_mutex);
    track->pos_update_period = period;
    track->next_periodic_frame = period > 0 ? track->last_played_frames + static_cast<uint64_t>(period) : 0;
    return kSuccess;
}

jint native_get_pos_update_period(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    std::lock_guard<std::mutex> g(track->state_mutex);
    return track->pos_update_period;
}

jint native_set_position(JNIEnv *env, jobject thiz, jint position_in_frames) {
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (track->mode != kModeStatic) return kInvalidOperation;
    if (position_in_frames < 0) return kBadValue;
    size_t byte_pos = static_cast<size_t>(position_in_frames) * pa_frame_size(&track->spec);
    if (track->loop) {
        pa_threaded_mainloop_lock(track->loop);
        if (byte_pos > track->static_data.size()) {
            pa_threaded_mainloop_unlock(track->loop);
            return kBadValue;
        }
        track->static_cursor = byte_pos;
        pa_threaded_mainloop_unlock(track->loop);
    }
    return kSuccess;
}

jint native_get_position(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    return track ? track->get_position(env) : 0;
}

jint native_get_latency(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    return track ? track->get_latency_ms() : 0;
}

jint native_get_underrun_count(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    return track ? track->underrun_count.load(std::memory_order_relaxed) : 0;
}

jint native_get_flags(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    return track ? track->flags : 0;
}

jint native_get_timestamp(JNIEnv *env, jobject thiz, jlongArray timestamps) {
    if (!timestamps || env->GetArrayLength(timestamps) < 2) return kBadValue;
    auto track = find_track(env, thiz);
    if (!track) return kError;
    jlong out[2] = {0, 0};
    jint rc = track->get_timestamp(&out[0], &out[1]);
    if (rc == kSuccess) {
        env->SetLongArrayRegion(timestamps, 0, 2, out);
    }
    return rc;
}

jint native_set_loop(JNIEnv *env, jobject thiz, jint start, jint end, jint count) {
    auto track = find_track(env, thiz);
    if (!track) return kInvalidOperation;
    if (track->mode != kModeStatic) return kInvalidOperation;
    if (start < 0 || end < start || count < -1) return kBadValue;
    std::lock_guard<std::mutex> g(track->state_mutex);
    track->static_loop_start = start;
    track->static_loop_end = end;
    track->static_loop_count = count;
    return kSuccess;
}

jint native_attach_aux_effect(JNIEnv *, jobject, jint) { return kSuccess; }
jint native_set_aux_effect_send_level(JNIEnv *, jobject, jfloat) { return kSuccess; }
jboolean native_set_output_device(JNIEnv *, jobject, jint device_id) {
    return device_id == 0 ? JNI_TRUE : JNI_FALSE;
}
jint native_get_routed_device_id(JNIEnv *env, jobject thiz) {
    auto track = find_track(env, thiz);
    return track ? track->get_routed_device_id() : 0;
}
void native_enable_device_callback(JNIEnv *, jobject) {}
void native_disable_device_callback(JNIEnv *, jobject) {}
jobject native_get_metrics(JNIEnv *env, jobject) {
    if (!g_persistable_bundle_class || !g_persistable_bundle_ctor) return nullptr;
    return env->NewObject(g_persistable_bundle_class, g_persistable_bundle_ctor);
}
jint native_apply_volume_shaper(JNIEnv *, jobject, jobject, jobject) { return kSuccess; }
jobject native_get_volume_shaper_state(JNIEnv *, jobject, jint) { return nullptr; }
jint native_set_presentation(JNIEnv *, jobject, jint, jint) { return kInvalidOperation; }

}  // namespace

extern "C" JNIEXPORT void JNICALL Java_SdAudioTrack_nativeInstall(JNIEnv *env, jclass) {
    env->GetJavaVM(&g_vm);
    jclass local_track = env->FindClass("android/media/AudioTrack");
    if (!local_track) return;
    g_audio_track_class = static_cast<jclass>(env->NewGlobalRef(local_track));
    g_track_field = env->GetFieldID(local_track, "mNativeTrackInJavaObj", "J");
    g_post_event = env->GetStaticMethodID(
        local_track, "postEventFromNative", "(Ljava/lang/Object;IIILjava/lang/Object;)V");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        g_post_event = nullptr;
    }

    jclass local_attr = env->FindClass("android/media/AudioAttributes");
    if (local_attr && !env->ExceptionCheck()) {
        g_attr_usage_field = env->GetFieldID(local_attr, "mUsage", "I");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            g_attr_usage_field = nullptr;
        }
        env->DeleteLocalRef(local_attr);
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }

    jclass local_pp = env->FindClass("android/media/PlaybackParams");
    if (local_pp && !env->ExceptionCheck()) {
        g_playback_params_class = static_cast<jclass>(env->NewGlobalRef(local_pp));
        g_pp_ctor = env->GetMethodID(local_pp, "<init>", "()V");
        g_pp_set = env->GetFieldID(local_pp, "mSet", "I");
        g_pp_speed = env->GetFieldID(local_pp, "mSpeed", "F");
        g_pp_pitch = env->GetFieldID(local_pp, "mPitch", "F");
        g_pp_fallback = env->GetFieldID(local_pp, "mAudioFallbackMode", "I");
        g_pp_stretch = env->GetFieldID(local_pp, "mAudioStretchMode", "I");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            g_pp_set = nullptr;
        }
        env->DeleteLocalRef(local_pp);
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }

    jclass local_pb = env->FindClass("android/os/PersistableBundle");
    if (local_pb && !env->ExceptionCheck()) {
        g_persistable_bundle_class = static_cast<jclass>(env->NewGlobalRef(local_pb));
        g_persistable_bundle_ctor = env->GetMethodID(local_pb, "<init>", "()V");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            g_persistable_bundle_ctor = nullptr;
        }
        env->DeleteLocalRef(local_pb);
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }

    if (!g_track_field) {
        env->DeleteLocalRef(local_track);
        return;
    }

    JNINativeMethod methods[] = {
        {const_cast<char *>("native_setup"), const_cast<char *>("(Ljava/lang/Object;Ljava/lang/Object;[IIIIII[IJZ)I"), reinterpret_cast<void *>(native_setup)},
        {const_cast<char *>("native_release"), const_cast<char *>("()V"), reinterpret_cast<void *>(native_release)},
        {const_cast<char *>("native_finalize"), const_cast<char *>("()V"), reinterpret_cast<void *>(native_release)},
        {const_cast<char *>("native_start"), const_cast<char *>("()V"), reinterpret_cast<void *>(native_start)},
        {const_cast<char *>("native_stop"), const_cast<char *>("()V"), reinterpret_cast<void *>(native_stop)},
        {const_cast<char *>("native_pause"), const_cast<char *>("()V"), reinterpret_cast<void *>(native_pause)},
        {const_cast<char *>("native_flush"), const_cast<char *>("()V"), reinterpret_cast<void *>(native_flush)},
        {const_cast<char *>("native_write_byte"), const_cast<char *>("([BIIIZ)I"), reinterpret_cast<void *>(native_write_byte)},
        {const_cast<char *>("native_write_short"), const_cast<char *>("([SIIIZ)I"), reinterpret_cast<void *>(native_write_short)},
        {const_cast<char *>("native_write_float"), const_cast<char *>("([FIIIZ)I"), reinterpret_cast<void *>(native_write_float)},
        {const_cast<char *>("native_write_native_bytes"), const_cast<char *>("(Ljava/lang/Object;IIIZ)I"), reinterpret_cast<void *>(native_write_native_bytes)},
        {const_cast<char *>("native_reload_static"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_reload_static)},
        {const_cast<char *>("native_get_buffer_size_frames"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_buffer_size_frames)},
        {const_cast<char *>("native_set_buffer_size_frames"), const_cast<char *>("(I)I"), reinterpret_cast<void *>(native_set_buffer_size_frames)},
        {const_cast<char *>("native_get_buffer_capacity_frames"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_buffer_capacity_frames)},
        {const_cast<char *>("native_setVolume"), const_cast<char *>("(FF)V"), reinterpret_cast<void *>(native_set_volume)},
        {const_cast<char *>("native_set_playback_rate"), const_cast<char *>("(I)I"), reinterpret_cast<void *>(native_set_playback_rate)},
        {const_cast<char *>("native_get_playback_rate"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_playback_rate)},
        {const_cast<char *>("native_set_playback_params"), const_cast<char *>("(Landroid/media/PlaybackParams;)V"), reinterpret_cast<void *>(native_set_playback_params)},
        {const_cast<char *>("native_get_playback_params"), const_cast<char *>("()Landroid/media/PlaybackParams;"), reinterpret_cast<void *>(native_get_playback_params)},
        {const_cast<char *>("native_set_marker_pos"), const_cast<char *>("(I)I"), reinterpret_cast<void *>(native_set_marker_pos)},
        {const_cast<char *>("native_get_marker_pos"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_marker_pos)},
        {const_cast<char *>("native_set_pos_update_period"), const_cast<char *>("(I)I"), reinterpret_cast<void *>(native_set_pos_update_period)},
        {const_cast<char *>("native_get_pos_update_period"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_pos_update_period)},
        {const_cast<char *>("native_set_position"), const_cast<char *>("(I)I"), reinterpret_cast<void *>(native_set_position)},
        {const_cast<char *>("native_get_position"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_position)},
        {const_cast<char *>("native_get_latency"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_latency)},
        {const_cast<char *>("native_get_underrun_count"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_underrun_count)},
        {const_cast<char *>("native_get_flags"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_flags)},
        {const_cast<char *>("native_get_timestamp"), const_cast<char *>("([J)I"), reinterpret_cast<void *>(native_get_timestamp)},
        {const_cast<char *>("native_set_loop"), const_cast<char *>("(III)I"), reinterpret_cast<void *>(native_set_loop)},
        {const_cast<char *>("native_attachAuxEffect"), const_cast<char *>("(I)I"), reinterpret_cast<void *>(native_attach_aux_effect)},
        {const_cast<char *>("native_setAuxEffectSendLevel"), const_cast<char *>("(F)I"), reinterpret_cast<void *>(native_set_aux_effect_send_level)},
        {const_cast<char *>("native_setOutputDevice"), const_cast<char *>("(I)Z"), reinterpret_cast<void *>(native_set_output_device)},
        {const_cast<char *>("native_getRoutedDeviceId"), const_cast<char *>("()I"), reinterpret_cast<void *>(native_get_routed_device_id)},
        {const_cast<char *>("native_enableDeviceCallback"), const_cast<char *>("()V"), reinterpret_cast<void *>(native_enable_device_callback)},
        {const_cast<char *>("native_disableDeviceCallback"), const_cast<char *>("()V"), reinterpret_cast<void *>(native_disable_device_callback)},
        {const_cast<char *>("native_getMetrics"), const_cast<char *>("()Landroid/os/PersistableBundle;"), reinterpret_cast<void *>(native_get_metrics)},
        {const_cast<char *>("native_applyVolumeShaper"), const_cast<char *>("(Landroid/media/VolumeShaper$Configuration;Landroid/media/VolumeShaper$Operation;)I"), reinterpret_cast<void *>(native_apply_volume_shaper)},
        {const_cast<char *>("native_getVolumeShaperState"), const_cast<char *>("(I)Landroid/media/VolumeShaper$State;"), reinterpret_cast<void *>(native_get_volume_shaper_state)},
        {const_cast<char *>("native_setPresentation"), const_cast<char *>("(II)I"), reinterpret_cast<void *>(native_set_presentation)},
    };
    jint rc = env->RegisterNatives(local_track, methods, static_cast<jint>(sizeof(methods) / sizeof(methods[0])));
    env->DeleteLocalRef(local_track);
    if (rc == 0) {
        std::fprintf(stderr, "SDAUDIOTRACK=installed|backend=pulseaudio|methods=%zu\n",
                     sizeof(methods) / sizeof(methods[0]));
    }
}
