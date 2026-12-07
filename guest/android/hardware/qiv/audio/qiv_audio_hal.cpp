// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android vendor PCM sink bridging Android audio playback to /dev/qiv_audio
// (host WASAPI IAudioClient3 shared-memory SPSC ring).

#include "qiv_audio_hal.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdint>
#include <memory>
#include <mutex>

namespace qiv::audio {

namespace {

constexpr const char* kQivAudioDevPath = "/dev/qiv_audio";

class DeviceFdAudioSink {
public:
    DeviceFdAudioSink() = default;
    ~DeviceFdAudioSink() { close_dev(); }

    DeviceFdAudioSink(const DeviceFdAudioSink&) = delete;
    DeviceFdAudioSink& operator=(const DeviceFdAudioSink&) = delete;

    bool open_dev() {
        std::lock_guard lock(mu_);
        if (fd_ >= 0) {
            return true;
        }
        fd_ = ::open(kQivAudioDevPath, O_WRONLY | O_CLOEXEC);
        if (fd_ < 0) {
            return false;
        }
        sink_ = std::make_unique<QivAudioSink>(
            QivAudioConfig{},
            [this](const uint8_t* data, size_t len) -> int64_t {
                ssize_t n = -1;
                do {
                    n = ::write(fd_, data, len);
                } while (n < 0 && errno == EINTR);
                return static_cast<int64_t>(n);
            });
        return true;
    }

    size_t write(const void* data, size_t bytes) {
        std::lock_guard lock(mu_);
        if (fd_ < 0 && !open_dev_locked()) {
            return 0u;
        }
        return sink_->write_pcm(static_cast<const uint8_t*>(data), bytes);
    }

    void close_dev() {
        std::lock_guard lock(mu_);
        sink_.reset();
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    bool open_dev_locked() {
        fd_ = ::open(kQivAudioDevPath, O_WRONLY | O_CLOEXEC);
        if (fd_ < 0) {
            return false;
        }
        sink_ = std::make_unique<QivAudioSink>(
            QivAudioConfig{},
            [this](const uint8_t* data, size_t len) -> int64_t {
                ssize_t n = -1;
                do {
                    n = ::write(fd_, data, len);
                } while (n < 0 && errno == EINTR);
                return static_cast<int64_t>(n);
            });
        return true;
    }

    std::mutex mu_;
    int fd_ = -1;
    std::unique_ptr<QivAudioSink> sink_;
};

DeviceFdAudioSink& global_sink() {
    static DeviceFdAudioSink inst;
    return inst;
}

} // namespace

} // namespace qiv::audio

extern "C" {

__attribute__((visibility("default"))) int qiv_audio_hal_open(void) {
    return qiv::audio::global_sink().open_dev() ? 0 : -1;
}

__attribute__((visibility("default"))) size_t qiv_audio_hal_write_pcm(const void* data, size_t bytes) {
    return qiv::audio::global_sink().write(data, bytes);
}

__attribute__((visibility("default"))) void qiv_audio_hal_close(void) {
    qiv::audio::global_sink().close_dev();
}

} // extern "C"
