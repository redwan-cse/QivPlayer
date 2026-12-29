// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {
constexpr const char* kTag = "QivHalProbe";
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_qivplayer_halprobe_MainActivity_nativeProbeAaudioFast(JNIEnv* env, jclass /*cls*/) {
    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || builder == nullptr) {
        return env->NewStringUTF("ERROR:createStreamBuilder");
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setSampleRate(builder, 48000);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);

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

    rc = AAudioStream_requestStart(stream);
    int64_t written_total = 0;
    if (rc == AAUDIO_OK) {
        const int32_t chunk = (burst > 0 && burst <= 2048) ? burst : 480;
        std::vector<int16_t> pcm(static_cast<size_t>(chunk) * 2u, 0);
        double phase = 0.0;
        const double inc = 6.28318530717958647692 * 440.0 / static_cast<double>(sr > 0 ? sr : 48000);
        for (int i = 0; i < 20; ++i) {
            for (int32_t f = 0; f < chunk; ++f) {
                const auto s = static_cast<int16_t>(std::sin(phase) * 8000.0);
                pcm[static_cast<size_t>(f) * 2u] = s;
                pcm[static_cast<size_t>(f) * 2u + 1u] = s;
                phase += inc;
            }
            const aaudio_result_t w =
                    AAudioStream_write(stream, pcm.data(), chunk, 200000000LL /*200ms*/);
            if (w > 0) {
                written_total += w;
            }
        }
        (void)AAudioStream_requestStop(stream);
    }
    AAudioStream_close(stream);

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
