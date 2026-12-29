// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Bidirectional /dev/qiv_audio playback (FAST + primary) & capture driver for AOSP AIDL primary audio HAL.
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include <audio_utils/clock.h>
#include <tinyalsa/pcm.h>

namespace aidl::android::hardware::audio::core {

class QivAudioDriver {
  public:
    static constexpr const char* kDevicePath = "/dev/qiv_audio";
    static constexpr unsigned int kIocStart = 0x51410001u;
    static constexpr unsigned int kIocStop = 0x51410002u;
    static constexpr unsigned int kIocDrain = 0x51410003u;
    static constexpr unsigned int kIocCaptureStart = 0x51410004u;
    static constexpr unsigned int kIocCaptureStop = 0x51410005u;
    static constexpr unsigned int kIocGetPeriod = 0x51410006u;
    static constexpr int kWireSampleRate = 48000;
    static constexpr unsigned int kWireChannels = 2u;

    QivAudioDriver() = default;
    ~QivAudioDriver() { stopAndClose(); }

    QivAudioDriver(const QivAudioDriver&) = delete;
    QivAudioDriver& operator=(const QivAudioDriver&) = delete;

    static bool isAvailable(bool isInput = false) {
        return ::access(kDevicePath, isInput ? R_OK : W_OK) == 0;
    }

    void configure(bool isInput, bool isFast, int sampleRate, unsigned int channels,
                   enum pcm_format format) {
        mIsInput = isInput;
        mIsFast = isFast;
        mSampleRate = sampleRate > 0 ? sampleRate : kWireSampleRate;
        mChannels = channels > 0u ? channels : 2u;
        mFormat = format;
    }

    bool start() {
        if (mFd < 0) {
            const int flags = (mIsInput ? O_RDONLY : O_WRONLY) | O_CLOEXEC;
            mFd = ::open(kDevicePath, flags);
            if (mFd < 0) {
                return false;
            }
        }
        if (mIsInput) {
            if (::ioctl(mFd, kIocCaptureStart, 0) < 0) {
                ::close(mFd);
                mFd = -1;
                return false;
            }
        } else {
            (void)::ioctl(mFd, kIocStart, 0);
        }
        mStartTimeNs = ::android::uptimeNanos();
        mFramesSinceStart = 0;
        return true;
    }

    void drain() {
        if (mFd >= 0 && !mIsInput) {
            (void)::ioctl(mFd, kIocDrain, 0);
        }
    }

    void stopAndClose() {
        if (mFd >= 0) {
            (void)::ioctl(mFd, mIsInput ? kIocCaptureStop : kIocStop, 0);
            ::close(mFd);
            mFd = -1;
        }
        mStartTimeNs = 0;
        mFramesSinceStart = 0;
    }

    bool transfer(void* buffer, size_t frameCount, float gain, size_t* actualFrameCount,
                  int32_t* latencyMs) {
        if (mIsInput) {
            return transferInput(buffer, frameCount, actualFrameCount, latencyMs);
        }
        return transferOutput(buffer, frameCount, gain, actualFrameCount, latencyMs);
    }

  private:
    bool transferOutput(const void* buffer, size_t frameCount, float gain,
                        size_t* actualFrameCount, int32_t* latencyMs) {
        const int32_t targetLatencyMs = mIsFast ? 10 : 20;
        if (buffer == nullptr || frameCount == 0u) {
            if (actualFrameCount != nullptr) *actualFrameCount = 0u;
            if (latencyMs != nullptr) *latencyMs = targetLatencyMs;
            return true;
        }
        if (mFd < 0 && !start()) {
            return false;
        }

        if (frameCount > (std::numeric_limits<size_t>::max() / 4u) || frameCount > (1u << 20)) {
            return false;
        }
        if (mFormat != PCM_FORMAT_S16_LE && mFormat != PCM_FORMAT_S32_LE &&
            mFormat != PCM_FORMAT_FLOAT_LE) {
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
            } else if (mFormat == PCM_FORMAT_S16_LE) {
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
            } else {
                return false;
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
            *latencyMs = targetLatencyMs;
        }

        const int64_t sr = mSampleRate > 0 ? mSampleRate : kWireSampleRate;
        mFramesSinceStart += static_cast<int64_t>(frameCount);
        const int64_t elapsedUs =
                (::android::uptimeNanos() - mStartTimeNs) / NANOS_PER_MICROSECOND;
        const int64_t targetUs = (mFramesSinceStart * MICROS_PER_SECOND) / sr;
        const int64_t leadUs = mIsFast ? 10000 : 20000;
        const int64_t excessUs = targetUs - elapsedUs - leadUs;
        if (excessUs > 0) {
            const int64_t bufUs = (static_cast<int64_t>(frameCount) * MICROS_PER_SECOND) / sr;
            const int64_t sleepUs = std::min(excessUs, bufUs);
            if (sleepUs > 0) {
                ::usleep(static_cast<useconds_t>(sleepUs));
            }
        } else if (elapsedUs - targetUs > 100000) {
            mStartTimeNs = ::android::uptimeNanos();
            mFramesSinceStart = 0;
        }
        return true;
    }

    bool transferInput(void* buffer, size_t frameCount, size_t* actualFrameCount,
                       int32_t* latencyMs) {
        if (buffer == nullptr || frameCount == 0u) {
            if (actualFrameCount != nullptr) *actualFrameCount = 0u;
            if (latencyMs != nullptr) *latencyMs = 15;
            return true;
        }
        if (mFd < 0 && !start()) {
            return false;
        }

        if (frameCount > (1u << 20)) {
            return false;
        }
        if (mFormat != PCM_FORMAT_S16_LE && mFormat != PCM_FORMAT_S32_LE &&
            mFormat != PCM_FORMAT_FLOAT_LE) {
            return false;
        }
        const int sr = std::clamp(mSampleRate, 8000, 96000);
        const uint64_t wireFramesU64 =
                (static_cast<uint64_t>(frameCount) * kWireSampleRate +
                 static_cast<uint64_t>(sr / 2)) /
                static_cast<uint64_t>(sr);
        if (wireFramesU64 > (std::numeric_limits<size_t>::max() / 4u) ||
            wireFramesU64 > (1u << 21)) {
            return false;
        }
        const size_t wireFrames = std::max<size_t>(1u, static_cast<size_t>(wireFramesU64));
        const size_t wireBytes = wireFrames * 4u;  // 48 kHz stereo S16_LE
        mScratch.resize(wireFrames * 2u, 0);

        size_t off = 0u;
        auto* rawDst = reinterpret_cast<uint8_t*>(mScratch.data());
        while (off < wireBytes) {
            const ssize_t n = ::read(mFd, rawDst + off, wireBytes - off);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == ETIMEDOUT) {
                    std::memset(rawDst + off, 0, wireBytes - off);
                    break;
                }
                stopAndClose();
                return false;
            }
            if (n == 0) {
                std::memset(rawDst + off, 0, wireBytes - off);
                break;
            }
            off += static_cast<size_t>(n);
        }

        // Resample / channel-map 48 kHz stereo S16_LE wire PCM into guest requested format.
        auto sampleAt = [&](size_t dstIdx, int ch) -> int16_t {
            const double pos = (static_cast<double>(dstIdx) * static_cast<double>(kWireSampleRate)) /
                               static_cast<double>(sr);
            const size_t i0 = std::min<size_t>(static_cast<size_t>(pos), wireFrames - 1u);
            const size_t i1 = std::min<size_t>(i0 + 1u, wireFrames - 1u);
            const double frac = pos - static_cast<double>(i0);
            auto readWire = [&](size_t idx) -> double {
                if (mChannels == 1u) {
                    return 0.5 * (static_cast<double>(mScratch[idx * 2u]) +
                                  static_cast<double>(mScratch[idx * 2u + 1u]));
                }
                return static_cast<double>(mScratch[idx * 2u + (ch == 0 ? 0u : 1u)]);
            };
            const double v = readWire(i0) * (1.0 - frac) + readWire(i1) * frac;
            return static_cast<int16_t>(std::clamp(v, -32768.0, 32767.0));
        };

        if (mFormat == PCM_FORMAT_FLOAT_LE) {
            auto* dst = static_cast<float*>(buffer);
            for (size_t f = 0u; f < frameCount; ++f) {
                for (unsigned int c = 0u; c < mChannels; ++c) {
                    dst[f * mChannels + c] = static_cast<float>(sampleAt(f, static_cast<int>(c))) / 32768.0f;
                }
            }
        } else if (mFormat == PCM_FORMAT_S32_LE) {
            auto* dst = static_cast<int32_t*>(buffer);
            for (size_t f = 0u; f < frameCount; ++f) {
                for (unsigned int c = 0u; c < mChannels; ++c) {
                    dst[f * mChannels + c] = static_cast<int32_t>(sampleAt(f, static_cast<int>(c))) << 16;
                }
            }
        } else if (mFormat == PCM_FORMAT_S16_LE) {
            auto* dst = static_cast<int16_t*>(buffer);
            for (size_t f = 0u; f < frameCount; ++f) {
                for (unsigned int c = 0u; c < mChannels; ++c) {
                    dst[f * mChannels + c] = sampleAt(f, static_cast<int>(c));
                }
            }
        } else {
            return false;
        }

        if (actualFrameCount != nullptr) {
            *actualFrameCount = frameCount;
        }
        if (latencyMs != nullptr) {
            *latencyMs = 15;
        }
        return true;
    }

    int mFd = -1;
    bool mIsInput = false;
    bool mIsFast = false;
    int mSampleRate = kWireSampleRate;
    unsigned int mChannels = 2u;
    enum pcm_format mFormat = PCM_FORMAT_S16_LE;
    int64_t mStartTimeNs = 0;
    int64_t mFramesSinceStart = 0;
    std::vector<int16_t> mScratch;
};

using QivAudioOutputDriver = QivAudioDriver;

}  // namespace aidl::android::hardware::audio::core
