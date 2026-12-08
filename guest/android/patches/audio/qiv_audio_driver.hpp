// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Paravirtualized /dev/qiv_audio output sink for AOSP AIDL primary audio HAL.
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include <audio_utils/clock.h>
#include <tinyalsa/pcm.h>

namespace aidl::android::hardware::audio::core {

class QivAudioOutputDriver {
  public:
    static constexpr const char* kDevicePath = "/dev/qiv_audio";
    static constexpr unsigned int kIocStart = 0x51410001u;
    static constexpr unsigned int kIocStop = 0x51410002u;
    static constexpr unsigned int kIocDrain = 0x51410003u;

    QivAudioOutputDriver() = default;
    ~QivAudioOutputDriver() { stopAndClose(); }

    QivAudioOutputDriver(const QivAudioOutputDriver&) = delete;
    QivAudioOutputDriver& operator=(const QivAudioOutputDriver&) = delete;

    static bool isAvailable() { return ::access(kDevicePath, W_OK) == 0; }

    void configure(int sampleRate, unsigned int channels, enum pcm_format format) {
        mSampleRate = sampleRate > 0 ? sampleRate : 48000;
        mChannels = channels > 0u ? channels : 2u;
        mFormat = format;
    }

    bool start() {
        if (mFd < 0) {
            mFd = ::open(kDevicePath, O_WRONLY | O_CLOEXEC);
            if (mFd < 0) {
                return false;
            }
        }
        (void)::ioctl(mFd, kIocStart, 0);
        mStartTimeNs = ::android::uptimeNanos();
        mFramesSinceStart = 0;
        return true;
    }

    void drain() {
        if (mFd >= 0) {
            (void)::ioctl(mFd, kIocDrain, 0);
        }
    }

    void stopAndClose() {
        if (mFd >= 0) {
            (void)::ioctl(mFd, kIocStop, 0);
            ::close(mFd);
            mFd = -1;
        }
        mStartTimeNs = 0;
        mFramesSinceStart = 0;
    }

    bool transfer(const void* buffer, size_t frameCount, float gain, size_t* actualFrameCount,
                  int32_t* latencyMs) {
        if (buffer == nullptr || frameCount == 0u) {
            if (actualFrameCount != nullptr) *actualFrameCount = 0u;
            if (latencyMs != nullptr) *latencyMs = 20;
            return true;
        }
        if (mFd < 0 && !start()) {
            return false;
        }

        const float g = std::clamp(gain, 0.0f, 1.0f);
        const uint8_t* writePtr = nullptr;
        const size_t totalBytes = frameCount * 4u;  // 2ch * S16_LE

        if (mChannels == 2u && mFormat == PCM_FORMAT_S16_LE && std::fabs(g - 1.0f) < 1e-4f) {
            writePtr = static_cast<const uint8_t*>(buffer);
        } else {
            mScratch.resize(frameCount * 2u);
            auto clampS16 = [](float v) -> int16_t {
                const float scaled = std::clamp(v, -32768.0f, 32767.0f);
                return static_cast<int16_t>(scaled);
            };
            if (mFormat == PCM_FORMAT_FLOAT_LE) {
                const auto* src = static_cast<const float*>(buffer);
                for (size_t f = 0u; f < frameCount; ++f) {
                    const float l = src[f * mChannels] * g * 32767.0f;
                    const float r =
                            (mChannels >= 2u ? src[f * mChannels + 1u] : src[f * mChannels]) * g *
                            32767.0f;
                    mScratch[f * 2u] = clampS16(l);
                    mScratch[f * 2u + 1u] = clampS16(r);
                }
            } else if (mFormat == PCM_FORMAT_S32_LE) {
                const auto* src = static_cast<const int32_t*>(buffer);
                for (size_t f = 0u; f < frameCount; ++f) {
                    const float l = static_cast<float>(src[f * mChannels] >> 16) * g;
                    const float r = static_cast<float>((mChannels >= 2u ? src[f * mChannels + 1u]
                                                                        : src[f * mChannels]) >>
                                                       16) *
                                    g;
                    mScratch[f * 2u] = clampS16(l);
                    mScratch[f * 2u + 1u] = clampS16(r);
                }
            } else {
                const auto* src = static_cast<const int16_t*>(buffer);
                for (size_t f = 0u; f < frameCount; ++f) {
                    const float l = static_cast<float>(src[f * mChannels]) * g;
                    const float r =
                            static_cast<float>(mChannels >= 2u ? src[f * mChannels + 1u]
                                                               : src[f * mChannels]) *
                            g;
                    mScratch[f * 2u] = clampS16(l);
                    mScratch[f * 2u + 1u] = clampS16(r);
                }
            }
            writePtr = reinterpret_cast<const uint8_t*>(mScratch.data());
        }

        size_t off = 0u;
        while (off < totalBytes) {
            const ssize_t n = ::write(mFd, writePtr + off, totalBytes - off);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                stopAndClose();
                return false;
            }
            if (n == 0) {
                break;
            }
            off += static_cast<size_t>(n);
        }

        if (actualFrameCount != nullptr) {
            *actualFrameCount = frameCount;
        }
        if (latencyMs != nullptr) {
            *latencyMs = 20;
        }

        // Maintain a smooth ~20 ms pre-buffer cushion ahead of host WASAPI without busy-spinning.
        const int64_t sr = mSampleRate > 0 ? mSampleRate : 48000;
        mFramesSinceStart += static_cast<int64_t>(frameCount);
        const int64_t elapsedUs =
                (::android::uptimeNanos() - mStartTimeNs) / NANOS_PER_MICROSECOND;
        const int64_t targetUs = (mFramesSinceStart * MICROS_PER_SECOND) / sr;
        constexpr int64_t kLeadUs = 20000;
        const int64_t excessUs = targetUs - elapsedUs - kLeadUs;
        if (excessUs > 0) {
            const int64_t bufUs = (static_cast<int64_t>(frameCount) * MICROS_PER_SECOND) / sr;
            const int64_t sleepUs = std::min(excessUs, bufUs);
            if (sleepUs > 0) {
                ::usleep(static_cast<useconds_t>(sleepUs));
            }
        } else if (elapsedUs - targetUs > 100000) {
            // Re-anchor after prolonged pause/underrun so playback resumes cleanly without bursts.
            mStartTimeNs = ::android::uptimeNanos();
            mFramesSinceStart = 0;
        }
        return true;
    }

  private:
    int mFd = -1;
    int mSampleRate = 48000;
    unsigned int mChannels = 2u;
    enum pcm_format mFormat = PCM_FORMAT_S16_LE;
    int64_t mStartTimeNs = 0;
    int64_t mFramesSinceStart = 0;
    std::vector<int16_t> mScratch;
};

}  // namespace aidl::android::hardware::audio::core
