// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace qiv::gfx {

// Bounded guest-side shadow copy of server GL_ELEMENT_ARRAY_BUFFER contents.
// Enables libGLESv2_qiv to compute exact max_vertex bounds for server-IBO +
// client-per-vertex glDrawElements / glDrawElementsInstanced calls (e.g., Skia
// Ganesh AtlasTextOp on non-ANGLE GPU identities) without GPU readbacks.
class IboShadowCache {
public:
    static constexpr size_t kMaxBufferBytes = 4u * 1024u * 1024u;
    static constexpr size_t kMaxContextBytes = 16u * 1024u * 1024u;
    static constexpr uint32_t kMaxVertexIndexExclusive = 0x0FFFFFFFu;

    static constexpr uint32_t kGlUnsignedByte = 0x1401u;
    static constexpr uint32_t kGlUnsignedShort = 0x1403u;
    static constexpr uint32_t kGlUnsignedInt = 0x1405u;

    void on_buffer_data(uint32_t id, size_t size, const void* data) {
        if (id == 0u) {
            return;
        }
        on_delete_buffer(id);
        if (size == 0u || size > kMaxBufferBytes) {
            return;
        }
        while (total_bytes_ + size > kMaxContextBytes && !entries_.empty()) {
            evict_lru_one();
        }
        if (total_bytes_ + size > kMaxContextBytes) {
            return;
        }
        Entry entry{};
        entry.bytes.assign(size, 0u);
        if (data != nullptr) {
            std::memcpy(entry.bytes.data(), data, size);
        }
        entry.lru_tick = ++tick_;
        total_bytes_ += size;
        entries_.emplace(id, std::move(entry));
    }

    void on_buffer_sub_data(uint32_t id, size_t offset, size_t size, const void* data) {
        if (id == 0u || size == 0u || data == nullptr) {
            return;
        }
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            return;
        }
        auto& buf = it->second.bytes;
        if (offset > buf.size() || size > buf.size() - offset) {
            return;
        }
        std::memcpy(buf.data() + offset, data, size);
        it->second.lru_tick = ++tick_;
    }

    void on_copy_buffer_sub_data(
        uint32_t read_id,
        uint32_t write_id,
        size_t read_off,
        size_t write_off,
        size_t size) {
        if (write_id == 0u || size == 0u) {
            return;
        }
        auto dst_it = entries_.find(write_id);
        if (dst_it == entries_.end()) {
            return;
        }
        auto src_it = entries_.find(read_id);
        if (src_it == entries_.end()) {
            // Source buffer is unshadowed; invalidate destination so stale indices are never used.
            on_delete_buffer(write_id);
            return;
        }
        const auto& src = src_it->second.bytes;
        auto& dst = dst_it->second.bytes;
        if (read_off > src.size() || size > src.size() - read_off ||
            write_off > dst.size() || size > dst.size() - write_off) {
            return;
        }
        std::memmove(dst.data() + write_off, src.data() + read_off, size);
        src_it->second.lru_tick = ++tick_;
        dst_it->second.lru_tick = ++tick_;
    }

    void on_delete_buffer(uint32_t id) noexcept {
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            return;
        }
        const size_t sz = it->second.bytes.size();
        total_bytes_ = (sz <= total_bytes_) ? (total_bytes_ - sz) : 0u;
        entries_.erase(it);
    }

    [[nodiscard]] bool contains(uint32_t id) const noexcept {
        return entries_.find(id) != entries_.end();
    }

    [[nodiscard]] size_t total_bytes() const noexcept {
        return total_bytes_;
    }

    [[nodiscard]] bool find_max_vertex(
        uint32_t id,
        size_t byte_offset,
        uint32_t count,
        uint32_t index_type,
        uint32_t& out_max_vertex) const noexcept {
        if (id == 0u || count == 0u) {
            return false;
        }
        size_t elem_sz = 0u;
        if (index_type == kGlUnsignedByte) {
            elem_sz = 1u;
        } else if (index_type == kGlUnsignedShort) {
            elem_sz = 2u;
        } else if (index_type == kGlUnsignedInt) {
            elem_sz = 4u;
        } else {
            return false;
        }

        auto it = entries_.find(id);
        if (it == entries_.end()) {
            return false;
        }
        const auto& buf = it->second.bytes;
        if (byte_offset > buf.size()) {
            return false;
        }
        const size_t remaining = buf.size() - byte_offset;
        if (static_cast<size_t>(count) > remaining / elem_sz) {
            return false;
        }

        const uint8_t* ptr = buf.data() + byte_offset;
        uint32_t max_v = 0u;
        if (elem_sz == 1u) {
            for (uint32_t i = 0u; i < count; ++i) {
                const uint32_t v = ptr[i];
                if (v > max_v) {
                    max_v = v;
                }
            }
        } else if (elem_sz == 2u) {
            for (uint32_t i = 0u; i < count; ++i) {
                uint16_t raw = 0u;
                std::memcpy(&raw, ptr + static_cast<size_t>(i) * 2u, sizeof(raw));
                if (raw > max_v) {
                    max_v = raw;
                }
            }
        } else {
            for (uint32_t i = 0u; i < count; ++i) {
                uint32_t raw = 0u;
                std::memcpy(&raw, ptr + static_cast<size_t>(i) * 4u, sizeof(raw));
                if (raw >= kMaxVertexIndexExclusive) {
                    return false;
                }
                if (raw > max_v) {
                    max_v = raw;
                }
            }
        }

        it->second.lru_tick = ++tick_;
        out_max_vertex = max_v;
        return true;
    }

private:
    struct Entry {
        std::vector<uint8_t> bytes;
        mutable uint64_t lru_tick = 0ULL;
    };

    void evict_lru_one() noexcept {
        if (entries_.empty()) {
            return;
        }
        auto victim = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second.lru_tick < victim->second.lru_tick) {
                victim = it;
            }
        }
        const size_t sz = victim->second.bytes.size();
        total_bytes_ = (sz <= total_bytes_) ? (total_bytes_ - sz) : 0u;
        entries_.erase(victim);
    }

    std::unordered_map<uint32_t, Entry> entries_;
    size_t total_bytes_ = 0u;
    mutable uint64_t tick_ = 0ULL;
};

} // namespace qiv::gfx
