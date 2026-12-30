// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "qiv/abi/qiv_asg_abi.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace {
constexpr const char* kTag = "QivHalProbe";

struct FastProbeState {
    std::atomic<int64_t> frames_written{0};
    double phase{0.0};
    double phase_inc{6.28318530717958647692 * 440.0 / 48000.0};
    int32_t channel_count{2};
};

aaudio_data_callback_result_t fastDataCallback(
        AAudioStream* /*stream*/, void* userData, void* audioData, int32_t numFrames) {
    auto* st = static_cast<FastProbeState*>(userData);
    auto* pcm = static_cast<int16_t*>(audioData);
    if (st == nullptr || pcm == nullptr || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    const int32_t ch = (st->channel_count > 0) ? st->channel_count : 2;
    for (int32_t f = 0; f < numFrames; ++f) {
        const auto s = static_cast<int16_t>(std::sin(st->phase) * 8000.0);
        for (int32_t c = 0; c < ch; ++c) {
            pcm[static_cast<size_t>(f) * static_cast<size_t>(ch) + static_cast<size_t>(c)] = s;
        }
        st->phase += st->phase_inc;
    }
    const int64_t total =
            st->frames_written.fetch_add(numFrames, std::memory_order_relaxed) + numFrames;
    return (total >= 9600) ? AAUDIO_CALLBACK_RESULT_STOP : AAUDIO_CALLBACK_RESULT_CONTINUE;
}
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_qivplayer_halprobe_MainActivity_nativeProbeAaudioFast(JNIEnv* env, jclass /*cls*/) {
    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || builder == nullptr) {
        return env->NewStringUTF("ERROR:createStreamBuilder");
    }

    FastProbeState state{};
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setSampleRate(builder, 48000);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    // Android libaaudio requires TRANSFER_CALLBACK (a data callback) to grant AUDIO_OUTPUT_FLAG_FAST.
    AAudioStreamBuilder_setDataCallback(builder, fastDataCallback, &state);

    AAudioStream* stream = nullptr;
    rc = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || stream == nullptr) {
        char err[96]{};
        std::snprintf(err, sizeof(err), "ERROR:openStream=%d", static_cast<int>(rc));
        return env->NewStringUTF(err);
    }

    const int32_t perf = static_cast<int32_t>(AAudioStream_getPerformanceMode(stream));
    const int32_t burst = AAudioStream_getFramesPerBurst(stream);
    const int32_t sr = AAudioStream_getSampleRate(stream);
    state.channel_count = AAudioStream_getChannelCount(stream);
    state.phase_inc = 6.28318530717958647692 * 440.0 / static_cast<double>(sr > 0 ? sr : 48000);

    rc = AAudioStream_requestStart(stream);
    if (rc == AAUDIO_OK) {
        for (int i = 0; i < 75; ++i) {
            if (state.frames_written.load(std::memory_order_relaxed) >= 9600) {
                break;
            }
            ::usleep(20000);
        }
        (void)AAudioStream_requestStop(stream);
    }
    // AAudioStream_close joins the callback thread before FastProbeState leaves scope.
    AAudioStream_close(stream);
    const int64_t written_total = state.frames_written.load(std::memory_order_relaxed);

    char out[192]{};
    std::snprintf(out, sizeof(out),
                  "QIV_HAL_PROBE_AUDIO_FAST perf=%d burst=%d sr=%d frames_written=%lld",
                  perf, burst, sr, static_cast<long long>(written_total));
    __android_log_print(ANDROID_LOG_INFO, kTag, "%s", out);
    return env->NewStringUTF(out);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_qivplayer_halprobe_MainActivity_nativeProbeRawAudioDenied(JNIEnv* env, jclass /*cls*/) {
    errno = 0;
    const int fd = ::open("/dev/qiv_audio", O_RDONLY | O_CLOEXEC);
    const int err = (fd < 0) ? errno : 0;
    if (fd >= 0) {
        ::close(fd);
    }
    char out[96]{};
    std::snprintf(out, sizeof(out), "QIV_HAL_PROBE_RAW_AUDIO fd=%d errno=%d", fd, err);
    __android_log_print(ANDROID_LOG_INFO, kTag, "%s", out);
    return env->NewStringUTF(out);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_qivplayer_halprobe_MainActivity_nativeProbeAsgVblank(JNIEnv* env, jclass /*cls*/) {
    errno = 0;
    const int fd = ::open("/dev/qiv_asg", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        const int err = errno;
        char out[128]{};
        std::snprintf(out, sizeof(out), "QIV_HAL_PROBE_VBLANK rc=%d errno=%d", -err, err);
        __android_log_print(ANDROID_LOG_INFO, kTag, "%s", out);
        return env->NewStringUTF(out);
    }
    QivAsgVblankTelemetry vb{};
    errno = 0;
    const int rc = ::ioctl(fd, QIV_ASG_IOCTL_GET_VBLANK, &vb);
    const int err = (rc < 0) ? errno : 0;
    ::close(fd);

    char out[256]{};
    std::snprintf(
        out, sizeof(out),
        "QIV_HAL_PROBE_VBLANK rc=%d errno=%d seq=%u flags=%u count=%llu period_ns=%llu target_hz=%u qpc_ns=%llu",
        rc, err, vb.seq, vb.flags,
        static_cast<unsigned long long>(vb.host_vblank_count),
        static_cast<unsigned long long>(vb.host_period_ns),
        vb.target_refresh_hz,
        static_cast<unsigned long long>(vb.host_qpc_now_ns));
    __android_log_print(ANDROID_LOG_INFO, kTag, "%s", out);
    return env->NewStringUTF(out);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_qivplayer_halprobe_MainActivity_nativeProbeMemtrackDenied(JNIEnv* env, jclass /*cls*/) {
    errno = 0;
    const int fd = ::open("/dev/qiv_asg", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        const int err = errno;
        char out[128]{};
        std::snprintf(out, sizeof(out), "QIV_HAL_PROBE_MEMTRACK_DENIED open_errno=%d ioctl_rc=-1 ioctl_errno=%d", err, err);
        __android_log_print(ANDROID_LOG_INFO, kTag, "%s", out);
        return env->NewStringUTF(out);
    }
    QivAsgMemtrackIoctl req{};
    req.target_uid = 0u;
    req.target_pid = 1;
    errno = 0;
    const int rc = ::ioctl(fd, QIV_ASG_IOCTL_QUERY_MEMTRACK, &req);
    const int err = (rc < 0) ? errno : 0;
    ::close(fd);
    char out[128]{};
    std::snprintf(out, sizeof(out), "QIV_HAL_PROBE_MEMTRACK_DENIED open_errno=0 ioctl_rc=%d ioctl_errno=%d", rc, err);
    __android_log_print(ANDROID_LOG_INFO, kTag, "%s", out);
    return env->NewStringUTF(out);
}
