// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/gfx/vk_wire_codec.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace qiv::gfx {

// Test-only Vulkan wire packet recorder for fuzz oracle seed capture (Phase 7A.5 S2.9).
// Writes one binary stream per session formatted as repeated [uint32_t length][packet bytes]
// up to kMaxRecordedBytes (64 MiB), replacing ColorBuffer capability token bytes in
// QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER packets with zeros before hitting disk.
class VulkanWireRecorder {
public:
    static constexpr size_t kMaxRecordedBytes = 64u * 1024u * 1024u;
    // QivVkPacketHeader (16B) + angle_cb_id(4B) + guest_vk_format(4B) + guest_usage(4B) + reserved(4B)
    static constexpr size_t kBindTokenOffset = sizeof(QivVkPacketHeader) + 4u * sizeof(uint32_t);
    static constexpr size_t kBindTokenBytes = 16u;

    VulkanWireRecorder() = default;

    [[nodiscard]] static std::vector<uint8_t> sanitize_packet_for_recording(
        std::span<const uint8_t> packet) {
        std::vector<uint8_t> out(packet.begin(), packet.end());
        if (out.size() >= sizeof(QivVkPacketHeader)) {
            QivVkPacketHeader hdr{};
            std::memcpy(&hdr, out.data(), sizeof(hdr));
            if (hdr.opcode == QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER &&
                out.size() > kBindTokenOffset) {
                const size_t zero_len = std::min(kBindTokenBytes, out.size() - kBindTokenOffset);
                std::memset(out.data() + kBindTokenOffset, 0, zero_len);
            }
        }
        return out;
    }

    [[nodiscard]] static VulkanWireRecorder open_file(
        const std::filesystem::path& file_path,
        size_t max_bytes = kMaxRecordedBytes) {
        VulkanWireRecorder rec;
        rec.max_bytes_ = max_bytes;
        std::error_code ec;
        if (file_path.has_parent_path()) {
            std::filesystem::create_directories(file_path.parent_path(), ec);
        }
        rec.stream_.open(file_path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (rec.stream_.is_open()) {
            rec.path_ = file_path;
        }
        return rec;
    }

    [[nodiscard]] static VulkanWireRecorder open_from_env(
        uint32_t ctx_id,
        size_t max_bytes = kMaxRecordedBytes) {
        std::string dir_str;
#ifdef _WIN32
        char* raw_env = nullptr;
        size_t raw_len = 0u;
        if (_dupenv_s(&raw_env, &raw_len, "QIV_VK_WIRE_RECORD_DIR") == 0 && raw_env != nullptr) {
            dir_str.assign(raw_env);
            std::free(raw_env);
        }
#else
        if (const char* env_val = std::getenv("QIV_VK_WIRE_RECORD_DIR"); env_val != nullptr) {
            dir_str.assign(env_val);
        }
#endif
        if (dir_str.empty()) {
            return {};
        }
        static std::atomic<uint64_t> s_session_seq{1ULL};
        const uint64_t seq = s_session_seq.fetch_add(1ULL, std::memory_order_relaxed);
        const std::filesystem::path out_path =
            std::filesystem::path(dir_str) /
            ("vk_session_ctx" + std::to_string(ctx_id) + "_" + std::to_string(seq) + ".bin");
        return open_file(out_path, max_bytes);
    }

    [[nodiscard]] bool is_open() const noexcept { return stream_.is_open(); }
    [[nodiscard]] size_t bytes_written() const noexcept { return bytes_written_; }
    [[nodiscard]] bool capped() const noexcept { return capped_; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    bool record(std::span<const uint8_t> packet) {
        if (!stream_.is_open() || capped_ || packet.empty()) {
            return false;
        }
        if (packet.size() > static_cast<size_t>(kMaxVkPacketBytes)) {
            return false;
        }
        const size_t record_bytes = sizeof(uint32_t) + packet.size();
        if (record_bytes > max_bytes_ || bytes_written_ > max_bytes_ - record_bytes) {
            capped_ = true;
            return false;
        }
        const std::vector<uint8_t> sanitized = sanitize_packet_for_recording(packet);
        const auto len32 = static_cast<uint32_t>(sanitized.size());
        stream_.write(reinterpret_cast<const char*>(&len32), sizeof(len32));
        stream_.write(
            reinterpret_cast<const char*>(sanitized.data()),
            static_cast<std::streamsize>(sanitized.size()));
        if (!stream_.good()) {
            capped_ = true;
            return false;
        }
        bytes_written_ += record_bytes;
        return true;
    }

    void flush() {
        if (stream_.is_open()) {
            stream_.flush();
        }
    }

private:
    std::ofstream stream_;
    std::filesystem::path path_;
    size_t max_bytes_ = kMaxRecordedBytes;
    size_t bytes_written_ = 0u;
    bool capped_ = false;
};

} // namespace qiv::gfx
