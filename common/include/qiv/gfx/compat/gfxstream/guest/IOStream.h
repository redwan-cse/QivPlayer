// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>

namespace gfxstream::guest {

class IOStream {
public:
    explicit IOStream(size_t buf_size) noexcept : m_bufsize(buf_size) {}
    virtual ~IOStream() = default;

    virtual void* allocBuffer(size_t minSize) = 0;
    virtual int commitBuffer(size_t size) = 0;
    virtual int writeFully(const void* buf, size_t len) = 0;
    virtual const unsigned char* readFully(void* buf, size_t len) = 0;

    unsigned char* alloc(size_t len) {
        if (len == 0) {
            return m_buf ? (m_buf + (m_bufsize - m_free)) : &m_zero_sentinel;
        }
        if (m_buf && len > m_free) {
            if (flush() < 0) {
                return nullptr;
            }
        }
        if (!m_buf || len > m_bufsize) {
            const size_t alloc_len = (m_bufsize < len) ? len : m_bufsize;
            m_buf = static_cast<unsigned char*>(allocBuffer(alloc_len));
            if (!m_buf) {
                return nullptr;
            }
            m_bufsize = alloc_len;
            m_free = alloc_len;
        }
        unsigned char* ptr = m_buf + (m_bufsize - m_free);
        m_free -= len;
        return ptr;
    }

    int flush() {
        if (!m_buf || m_free == m_bufsize) {
            return 0;
        }
        const int stat = commitBuffer(m_bufsize - m_free);
        m_buf = nullptr;
        m_free = 0;
        return stat;
    }

    const unsigned char* readback(void* buf, size_t len) {
        flush();
        return readFully(buf, len);
    }

protected:
    unsigned char* m_buf = nullptr;
    size_t m_bufsize = 0;
    size_t m_free = 0;
    unsigned char m_zero_sentinel = 0;
};

} // namespace gfxstream::guest
