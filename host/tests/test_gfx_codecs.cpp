#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_ring.h>
#include <qiv/gfx/packet_validator.hpp>
#include <qiv/gfx/ring_io_stream.hpp>

#include "egl_qiv_dec.h"
#include "egl_qiv_enc.h"
#include "gles2_qiv_dec.h"
#include "gles2_qiv_enc.h"
#include "renderControl_qiv_dec.h"
#include "renderControl_qiv_enc.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

struct MockServerState {
    uint32_t next_cb = 100;
    uint32_t last_cb_w = 0;
    uint32_t last_cb_h = 0;
    uint32_t last_cb_fmt = 0;
    uint32_t flushed_surf = 0;
    uint32_t draw_calls = 0;
    uint64_t buffer_bytes_received = 0;
    std::string last_shader_src;
    float last_matrix[16]{};
};

thread_local MockServerState* g_mock_server = nullptr;

GLint mock_rcGetRendererVersion() { return 0x00030000; }
uint32_t mock_rcCreateColorBuffer(uint32_t w, uint32_t h, uint32_t fmt) {
    g_mock_server->last_cb_w = w;
    g_mock_server->last_cb_h = h;
    g_mock_server->last_cb_fmt = fmt;
    return g_mock_server->next_cb++;
}
int32_t mock_rcFlushWindowColorBuffer(uint32_t surf) {
    g_mock_server->flushed_surf = surf;
    return 0;
}
int32_t mock_eglQivInitialize(int32_t* major, int32_t* minor) {
    if (major) {
        *major = 1;
    }
    if (minor) {
        *minor = 5;
    }
    return 1;
}
GLuint mock_glCreateShader(GLenum type) { return type == 0x8B31u ? 7u : 8u; }
void mock_glShaderString(GLuint, const GLchar* str, GLsizei len) {
    if (str != nullptr && len > 0) {
        g_mock_server->last_shader_src.assign(str, static_cast<size_t>(len));
    }
}
void mock_glUniformMatrix4fv(GLint, GLsizei count, GLboolean, const GLfloat* val) {
    if (count == 1 && val != nullptr) {
        std::memcpy(g_mock_server->last_matrix, val, sizeof(g_mock_server->last_matrix));
    }
}
void mock_glBufferData(GLenum, GLsizeiptr size, const GLvoid*, GLenum) {
    if (size > 0) {
        g_mock_server->buffer_bytes_received += static_cast<uint64_t>(size);
    }
}
void mock_glDrawArrays(GLenum, GLint, GLsizei) {
    ++g_mock_server->draw_calls;
}
GLenum mock_glGetError() { return 0; }

void dispatch_validated_stream(
    qiv::abi::SpscRingView& to_host,
    qiv::gfx::QivHostRingIOStream& host_stream,
    gfxstream::renderControl_qiv_decoder_context_t& rc_dec,
    gfxstream::egl_qiv_decoder_context_t& egl_dec,
    gfxstream::gles2_qiv_decoder_context_t& gl_dec,
    ChecksumCalculator& host_cs,
    std::vector<uint8_t>& staging,
    std::atomic<bool>& stop) {
    while (!stop.load(std::memory_order_acquire) || to_host.readable_bytes() > 0) {
        if (to_host.readable_bytes() > 0) {
            const size_t old_sz = staging.size();
            const uint32_t avail = to_host.readable_bytes();
            staging.resize(old_sz + avail);
            const size_t got = to_host.pop(
                std::as_writable_bytes(std::span<uint8_t>(staging.data() + old_sz, avail)));
            staging.resize(old_sz + got);
        }

        size_t consumed = 0;
        while (staging.size() - consumed >= 8u) {
            const auto v = qiv::gfx::validate_emugen_packet(
                std::span<const uint8_t>(staging.data() + consumed, staging.size() - consumed));
            if (v.status == qiv::gfx::PacketStatus::Incomplete) {
                break;
            }
            REQUIRE(v.status == qiv::gfx::PacketStatus::Valid);

            uint8_t* pkt = staging.data() + consumed;
            size_t dec_bytes = 0;
            if (v.opcode >= 10000u && v.opcode < 11000u) {
                dec_bytes = rc_dec.decode(pkt, v.packet_len, &host_stream, &host_cs);
            } else if (v.opcode >= 11000u && v.opcode < 20000u) {
                dec_bytes = egl_dec.decode(pkt, v.packet_len, &host_stream, &host_cs);
            } else {
                dec_bytes = gl_dec.decode(pkt, v.packet_len, &host_stream, &host_cs);
            }
            REQUIRE(dec_bytes == v.packet_len);
            consumed += dec_bytes;
        }
        if (consumed > 0) {
            staging.erase(staging.begin(), staging.begin() + static_cast<std::ptrdiff_t>(consumed));
        } else {
            std::this_thread::yield();
        }
    }
}

} // namespace

TEST_CASE("emugen-generated renderControl, EGL, and GLESv2 codecs round-trip across SPSC ring", "[gfx][codecs]") {
    constexpr uint32_t kRingCap = 65536u;
    struct alignas(64) AlignedRingBuf {
        std::byte bytes[sizeof(QivRingHeader) + kRingCap];
    };
    auto to_host_mem = std::make_unique<AlignedRingBuf>();
    auto from_host_mem = std::make_unique<AlignedRingBuf>();
    REQUIRE(qiv::abi::SpscRingView::init(to_host_mem->bytes, sizeof(to_host_mem->bytes)));
    REQUIRE(qiv::abi::SpscRingView::init(from_host_mem->bytes, sizeof(from_host_mem->bytes)));

    auto to_host = *qiv::abi::SpscRingView::attach(to_host_mem->bytes, sizeof(to_host_mem->bytes));
    auto from_host = *qiv::abi::SpscRingView::attach(from_host_mem->bytes, sizeof(from_host_mem->bytes));

    MockServerState server_state{};
    gfxstream::renderControl_qiv_decoder_context_t rc_dec{};
    rc_dec.rcGetRendererVersion = mock_rcGetRendererVersion;
    rc_dec.rcCreateColorBuffer = mock_rcCreateColorBuffer;
    rc_dec.rcFlushWindowColorBuffer = mock_rcFlushWindowColorBuffer;

    gfxstream::egl_qiv_decoder_context_t egl_dec{};
    egl_dec.eglQivInitialize = mock_eglQivInitialize;

    gfxstream::gles2_qiv_decoder_context_t gl_dec{};
    gl_dec.glCreateShader = mock_glCreateShader;
    gl_dec.glShaderString = mock_glShaderString;
    gl_dec.glUniformMatrix4fv = mock_glUniformMatrix4fv;
    gl_dec.glBufferData = mock_glBufferData;
    gl_dec.glDrawArrays = mock_glDrawArrays;
    gl_dec.glGetError = mock_glGetError;

    std::atomic<bool> stop{false};
    std::thread server_thread([&]() {
        g_mock_server = &server_state;
        qiv::gfx::QivHostRingIOStream host_stream(from_host, nullptr);
        ChecksumCalculator host_cs{};
        std::vector<uint8_t> staging;
        dispatch_validated_stream(to_host, host_stream, rc_dec, egl_dec, gl_dec, host_cs, staging, stop);
    });

    qiv::gfx::QivGuestRingIOStream guest_stream(to_host, from_host, nullptr, nullptr);
    gfxstream::guest::ChecksumCalculator guest_cs{};
    renderControl_qiv_encoder_context_t rc_enc(&guest_stream, &guest_cs);
    egl_qiv_encoder_context_t egl_enc(&guest_stream, &guest_cs);
    gles2_qiv_encoder_context_t gl_enc(&guest_stream, &guest_cs);

    REQUIRE(rc_enc.rcGetRendererVersion(&rc_enc) == 0x00030000);
    int32_t maj = 0;
    int32_t min = 0;
    REQUIRE(egl_enc.eglQivInitialize(&egl_enc, &maj, &min) == 1);
    REQUIRE(maj == 1);
    REQUIRE(min == 5);

    const uint32_t cb = rc_enc.rcCreateColorBuffer(&rc_enc, 1280u, 720u, 0x1908u);
    REQUIRE(cb == 100u);

    const GLuint vs = gl_enc.glCreateShader(&gl_enc, 0x8B31u);
    REQUIRE(vs == 7u);
    const std::string shader = "#version 300 es\nvoid main() { gl_Position = vec4(0.0); }\n";
    gl_enc.glShaderString(&gl_enc, vs, shader.c_str(), static_cast<GLsizei>(shader.size()));

    float mat[16]{};
    for (int i = 0; i < 16; ++i) {
        mat[i] = static_cast<float>(i) * 0.5f;
    }
    gl_enc.glUniformMatrix4fv(&gl_enc, 3, 1, 0, mat);

    // Review Focus #5: Stream >4 MiB of glBufferData + glDrawArrays across a 64 KiB ring (64+ wraps).
    std::vector<uint8_t> vbo(16384u, 0xABu);
    constexpr uint32_t kIters = 260u; // 260 * 16 KiB > 4.16 MiB
    for (uint32_t i = 0; i < kIters; ++i) {
        gl_enc.glBufferData(&gl_enc, 0x8892u, static_cast<GLsizeiptr>(vbo.size()), vbo.data(), 0x88E4u);
        gl_enc.glDrawArrays(&gl_enc, 0x0004u, 0, 3);
    }
    REQUIRE(gl_enc.glGetError(&gl_enc) == 0u);
    REQUIRE(rc_enc.rcFlushWindowColorBuffer(&rc_enc, 55u) == 0);

    stop.store(true, std::memory_order_release);
    server_thread.join();

    REQUIRE(server_state.last_cb_w == 1280u);
    REQUIRE(server_state.last_cb_h == 720u);
    REQUIRE(server_state.last_cb_fmt == 0x1908u);
    REQUIRE(server_state.last_shader_src == shader);
    REQUIRE(std::memcmp(server_state.last_matrix, mat, sizeof(mat)) == 0);
    REQUIRE(server_state.buffer_bytes_received == static_cast<uint64_t>(kIters) * vbo.size());
    REQUIRE(server_state.draw_calls == kIters);
    REQUIRE(server_state.flushed_surf == 55u);
}

TEST_CASE("Packet validator rejects malformed, truncated, oversized, and unknown-opcode packets safely", "[gfx][codecs]") {
    using qiv::gfx::PacketStatus;
    using qiv::gfx::validate_emugen_packet;

    // 1. Shorter than 8-byte header -> Incomplete.
    const uint8_t tiny[4] = {1, 2, 3, 4};
    REQUIRE(validate_emugen_packet(tiny).status == PacketStatus::Incomplete);

    // 2. packetLen == 0 (would infinite-loop raw emugen decoder) -> Invalid.
    uint32_t bad_zero[2] = {10000u, 0u};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_zero), sizeof(bad_zero))).status ==
            PacketStatus::Invalid);

    // 3. packetLen < 8 -> Invalid.
    uint32_t bad_short[2] = {10000u, 7u};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_short), sizeof(bad_short))).status ==
            PacketStatus::Invalid);

    // 4. Oversized packetLen (0xFFFFFFFF) -> Invalid.
    uint32_t bad_huge[2] = {10000u, 0xFFFFFFFFu};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_huge), sizeof(bad_huge))).status ==
            PacketStatus::Invalid);

    // 5. Unknown opcode -> Invalid.
    uint32_t bad_op[2] = {0xDEADBEEFu, 8u};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_op), sizeof(bad_op))).status ==
            PacketStatus::Invalid);

    // 6. Truncated fixed payload: OP_rcCreateContext needs 20 bytes, claims 8 bytes -> Invalid.
    uint32_t trunc_fixed[2] = {OP_rcCreateContext, 8u};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(trunc_fixed), sizeof(trunc_fixed))).status ==
            PacketStatus::Invalid);

    // 7. Corrupt inner variable-length field: OP_glShaderString claims inner string length 99999 inside 24-byte packet -> Invalid.
    uint32_t bad_var[6] = {OP_glShaderString, 24u, 1u, 99999u, 0u, 0u};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_var), sizeof(bad_var))).status ==
            PacketStatus::Invalid);

    // 8. Negative/huge output allocation in OP_glGenBuffers (size_buffers > kMaxReplyBytes) -> Invalid.
    uint32_t bad_out[4] = {OP_glGenBuffers, 16u, 0x7FFFFFFFu, 0x80000000u};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_out), sizeof(bad_out))).status ==
            PacketStatus::Invalid);
}
