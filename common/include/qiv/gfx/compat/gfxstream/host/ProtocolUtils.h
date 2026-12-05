// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace gfxstream {

namespace base {
inline void beginTrace(const char*) noexcept {}
inline void endTrace() noexcept {}
} // namespace base

template <typename T, typename S>
struct UnpackerT {
    static T unpack(const void* ptr) noexcept {
        static_assert(sizeof(T) == sizeof(S), "UnpackerT size mismatch");
        T ret{};
        std::memcpy(&ret, ptr, sizeof(T));
        return ret;
    }
};

template <typename T, typename S>
struct UnpackerT<T*, S> {
    static T* unpack(const void* ptr) noexcept {
        S raw{};
        std::memcpy(&raw, ptr, sizeof(S));
        return reinterpret_cast<T*>(static_cast<uintptr_t>(raw));
    }
};

template <typename T, typename S>
inline T Unpack(const void* ptr) noexcept {
    return UnpackerT<T, S>::unpack(ptr);
}

template <size_t StackSize = 1024, size_t Align = 8>
class GenericInputBuffer {
public:
    GenericInputBuffer(const void* input, size_t size) : mOrigBuff(input) {
        if (size == 0 || (reinterpret_cast<uintptr_t>(input) & (Align - 1U)) == 0) {
            mPtr = const_cast<void*>(input);
        } else {
            if (size <= StackSize) {
                mPtr = &mArray[0];
            } else {
                mPtr = std::malloc(size);
            }
            if (mPtr != nullptr) {
                std::memcpy(mPtr, input, size);
            }
        }
    }

    ~GenericInputBuffer() {
        if (mPtr != mOrigBuff && mPtr != &mArray[0]) {
            std::free(mPtr);
        }
    }

    GenericInputBuffer(const GenericInputBuffer&) = delete;
    GenericInputBuffer& operator=(const GenericInputBuffer&) = delete;

    [[nodiscard]] const void* get() const noexcept { return mPtr; }

private:
    void* mPtr = nullptr;
    const void* mOrigBuff = nullptr;
    alignas(Align) char mArray[StackSize]{};
};

template <size_t StackSize = 1024, size_t Align = 8>
class GenericOutputBuffer {
public:
    GenericOutputBuffer(unsigned char* ptr, size_t size) : mOrigBuff(ptr), mSize(size) {
        if (size == 0 || (reinterpret_cast<uintptr_t>(ptr) & (Align - 1U)) == 0) {
            mPtr = ptr;
        } else {
            if (size <= StackSize) {
                mPtr = &mArray[0];
            } else {
                mPtr = std::calloc(1, size);
            }
        }
    }

    ~GenericOutputBuffer() {
        if (mPtr != mOrigBuff && mPtr != &mArray[0]) {
            std::free(mPtr);
        }
    }

    GenericOutputBuffer(const GenericOutputBuffer&) = delete;
    GenericOutputBuffer& operator=(const GenericOutputBuffer&) = delete;

    [[nodiscard]] void* get() const noexcept { return mPtr; }

    void flush() noexcept {
        if (mPtr != nullptr && mPtr != mOrigBuff && mSize > 0) {
            std::memcpy(mOrigBuff, mPtr, mSize);
        }
    }

private:
    void* mPtr = nullptr;
    unsigned char* mOrigBuff = nullptr;
    size_t mSize = 0;
    alignas(Align) unsigned char mArray[StackSize]{};
};

using InputBuffer = GenericInputBuffer<>;
using OutputBuffer = GenericOutputBuffer<>;

} // namespace gfxstream
