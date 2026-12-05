// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "egl_qiv_opcodes.h"
#undef OP_last
#include "gles2_qiv_opcodes.h"
#undef OP_last
#include "renderControl_qiv_opcodes.h"
#undef OP_last

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace qiv::gfx {

enum class PacketStatus {
    Incomplete,
    Valid,
    Invalid,
};

struct PacketValidation {
    PacketStatus status = PacketStatus::Invalid;
    uint32_t opcode = 0;
    uint32_t packet_len = 0;
};

// Strictly bounds-checks an emugen wire packet (header, opcode, exact fixed length,
// embedded input-buffer sizes, and output reply allocation caps) BEFORE dispatching to
// gfxstream_generic_apigen generated decoders, preventing infinite loops or OOB reads
// from untrusted/malformed guest streams (Review Focus #2).
[[nodiscard]] inline PacketValidation validate_emugen_packet(std::span<const uint8_t> buf) noexcept {
    constexpr uint32_t kMaxPacketBytes = 16u * 1024u * 1024u;           // 16 MiB cap
    constexpr uint32_t kMaxReplyBytes = 512u * 1024u;                   // 512 KiB max single reply (< 1 MiB from_host ring)
    constexpr uint64_t kMaxBufferAllocBytes = 256ULL * 1024ULL * 1024ULL; // 256 MiB max glBufferData(null) alloc

    if (buf.size() < 8u) {
        return {PacketStatus::Incomplete, 0u, 0u};
    }

    auto read_u32 = [&](size_t off) noexcept -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, buf.data() + off, sizeof(v));
        return v;
    };
    auto read_i32 = [&](size_t off) noexcept -> int32_t {
        int32_t v = 0;
        std::memcpy(&v, buf.data() + off, sizeof(v));
        return v;
    };
    auto read_i64 = [&](size_t off) noexcept -> int64_t {
        int64_t v = 0;
        std::memcpy(&v, buf.data() + off, sizeof(v));
        return v;
    };

    const uint32_t opcode = read_u32(0);
    const uint32_t pkt_len = read_u32(4);

    if (pkt_len < 8u || pkt_len > kMaxPacketBytes) {
        return {PacketStatus::Invalid, opcode, pkt_len};
    }

    auto check_fixed = [&](uint32_t exact_len) noexcept -> PacketValidation {
        if (pkt_len < exact_len) {
            return {PacketStatus::Invalid, opcode, pkt_len};
        }
        if (buf.size() < pkt_len) {
            return {PacketStatus::Incomplete, opcode, pkt_len};
        }
        return {PacketStatus::Valid, opcode, pkt_len};
    };

    // Validates packets with one variable-length 'in' buffer at [in_len_off .. in_len_off + 4 + in_len)
    // followed by `trailing_bytes` scalar bytes.
    auto check_single_in = [&](size_t in_len_off, uint32_t trailing_bytes) noexcept -> PacketValidation {
        const uint64_t min_len = static_cast<uint64_t>(in_len_off) + 4ULL + trailing_bytes;
        if (pkt_len < min_len) {
            return {PacketStatus::Invalid, opcode, pkt_len};
        }
        if (buf.size() < pkt_len) {
            return {PacketStatus::Incomplete, opcode, pkt_len};
        }
        const uint64_t in_len = read_u32(in_len_off);
        if (min_len + in_len > pkt_len) {
            return {PacketStatus::Invalid, opcode, pkt_len};
        }
        return {PacketStatus::Valid, opcode, pkt_len};
    };

    switch (opcode) {
        // ---- renderControl_qiv (10000..) ----
        case OP_rcGetRendererVersion:
            return check_fixed(8u);
        case OP_rcCreateContext:
            return check_fixed(20u);
        case OP_rcDestroyContext:
            return check_fixed(12u);
        case OP_rcCreateWindowSurface:
            return check_fixed(20u);
        case OP_rcDestroyWindowSurface:
            return check_fixed(12u);
        case OP_rcCreateColorBuffer:
            return check_fixed(20u);
        case OP_rcDestroyColorBuffer:
            return check_fixed(12u);
        case OP_rcSetWindowColorBuffer:
            return check_fixed(16u);
        case OP_rcMakeCurrent:
            return check_fixed(20u);
        case OP_rcFlushWindowColorBuffer:
            return check_fixed(12u);

        // ---- egl_qiv (11000..) ----
        case OP_eglQivInitialize: {
            const auto base = check_fixed(16u);
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const uint32_t size_major = read_u32(8u);
            const uint32_t size_minor = read_u32(12u);
            if ((size_major != 0u && size_major != 4u) || (size_minor != 0u && size_minor != 4u)) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_eglQivChooseConfig: {
            constexpr uint64_t kMinLen = 8u + 4u + 4u + 4u + 4u; // 24
            if (pkt_len < kMinLen) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            if (buf.size() < pkt_len) {
                return {PacketStatus::Incomplete, opcode, pkt_len};
            }
            const uint64_t size_attribs = read_u32(8u);
            if (kMinLen + size_attribs > pkt_len) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            const uint32_t var_attribs_size = read_u32(static_cast<size_t>(12u + size_attribs));
            const uint32_t size_configs = read_u32(static_cast<size_t>(16u + size_attribs));
            const uint32_t var_max_configs = read_u32(static_cast<size_t>(20u + size_attribs));
            if (size_attribs != 0u && size_attribs != var_attribs_size) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            if (size_configs > kMaxReplyBytes) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            if (size_configs != 0u &&
                static_cast<uint64_t>(var_max_configs) * sizeof(uint32_t) != size_configs) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return {PacketStatus::Valid, opcode, pkt_len};
        }
        case OP_eglQivGetConfigAttrib: {
            const auto base = check_fixed(20u);
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            if (read_u32(16u) != 4u) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_eglQivTerminate:
            return check_fixed(8u);

        // ---- gles2_qiv (20000..) ----
        case OP_glGetError:
        case OP_glFlush:
        case OP_glFinish:
        case OP_glCreateProgram:
            return check_fixed(8u);
        case OP_glClear:
        case OP_glEnable:
        case OP_glDisable:
        case OP_glCreateShader:
        case OP_glCompileShader:
        case OP_glDeleteShader:
        case OP_glLinkProgram:
        case OP_glUseProgram:
        case OP_glDeleteProgram:
        case OP_glBindVertexArray:
        case OP_glEnableVertexAttribArray:
        case OP_glDisableVertexAttribArray:
            return check_fixed(12u);
        case OP_glAttachShader:
        case OP_glUniform1f:
        case OP_glUniform1i:
        case OP_glBindBuffer:
            return check_fixed(16u);
        case OP_glUniform2f:
        case OP_glDrawArrays:
            return check_fixed(20u);
        case OP_glViewport:
        case OP_glClearColor:
        case OP_glUniform3f:
        case OP_glDrawElementsOffset:
            return check_fixed(24u);
        case OP_glUniform4f:
            return check_fixed(28u);
        case OP_glVertexAttribPointerOffset:
            return check_fixed(29u); // 8 + 4 + 4 + 4 + 1 + 4 + 4
        case OP_glShaderString: {
            const auto base = check_single_in(12u, 4u); // shader(4) + size_string(4) + data + len(4)
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const uint32_t size_string = read_u32(12u);
            const int32_t var_len = read_i32(static_cast<size_t>(16u) + size_string);
            if (var_len < 0 || static_cast<uint64_t>(var_len) > size_string) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_glGetShaderiv:
        case OP_glGetProgramiv: {
            const auto base = check_fixed(20u);
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            if (read_u32(16u) != 4u) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_glGetShaderInfoLog:
        case OP_glGetProgramInfoLog: {
            const auto base = check_fixed(24u);
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const int32_t var_buf_size = read_i32(12u);
            const uint32_t size_length = read_u32(16u);
            const uint32_t size_info_log = read_u32(20u);
            if (var_buf_size < 0) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            if (size_length != 0u && size_length != 4u) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            if (size_info_log != 0u && size_info_log != static_cast<uint64_t>(var_buf_size)) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            if (static_cast<uint64_t>(size_length) + size_info_log > kMaxReplyBytes) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_glGetUniformLocation:
        case OP_glGetAttribLocation: {
            const auto base = check_single_in(12u, 0u); // program(4) + size_name(4) + data
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const uint32_t size_name = read_u32(12u);
            if (size_name == 0u || std::memchr(buf.data() + 16u, '\0', size_name) == nullptr) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_glUniformMatrix4fv: {
            const auto base = check_single_in(17u, 0u); // loc(4) + count(4) + transpose(1) + size_value(4) + data
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const int32_t var_count = read_i32(12u);
            const uint32_t size_value = read_u32(17u);
            if (var_count < 0 ||
                static_cast<uint64_t>(var_count) * 16ULL * sizeof(float) != size_value) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_glGenBuffers:
        case OP_glGenVertexArrays: {
            const auto base = check_fixed(16u);
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const int32_t var_n = read_i32(8u);
            const uint32_t size_out = read_u32(12u);
            if (var_n < 0 ||
                static_cast<uint64_t>(var_n) * sizeof(uint32_t) != size_out ||
                size_out > kMaxReplyBytes) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_glDeleteBuffers:
        case OP_glDeleteVertexArrays: {
            const auto base = check_single_in(12u, 0u);
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const int32_t var_n = read_i32(8u);
            const uint32_t size_in = read_u32(12u);
            if (var_n < 0 || static_cast<uint64_t>(var_n) * sizeof(uint32_t) != size_in) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_glBufferData: {
            const auto base = check_single_in(20u, 4u); // target(4) + size(8) + size_data(4) + data + usage(4)
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const int64_t var_size = read_i64(12u);
            const uint32_t size_data = read_u32(20u);
            if (var_size < 0 || static_cast<uint64_t>(var_size) > kMaxBufferAllocBytes) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            if (size_data != 0u && size_data != static_cast<uint64_t>(var_size)) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        case OP_glBufferSubData: {
            const auto base = check_single_in(28u, 0u); // target(4) + offset(8) + size(8) + size_data(4) + data
            if (base.status != PacketStatus::Valid) {
                return base;
            }
            const int64_t var_offset = read_i64(12u);
            const int64_t var_size = read_i64(20u);
            const uint32_t size_data = read_u32(28u);
            if (var_offset < 0 || var_size < 0 || static_cast<uint64_t>(var_size) != size_data) {
                return {PacketStatus::Invalid, opcode, pkt_len};
            }
            return base;
        }
        default:
            return {PacketStatus::Invalid, opcode, pkt_len};
    }
}

} // namespace qiv::gfx
