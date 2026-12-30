#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/gfx/packet_validator.hpp>
#include <qiv/gfx/pixel_bounds.hpp>
#include <qiv/gfx/ring_io_stream.hpp>
#include <qiv/gfx/vk_wire_codec.hpp>
#include "qiv_gfx/gl_client_state.hpp"
#include "../../guest/tests/qiv_vk_test_apk/jni/qiv_asg_probe.hpp"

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
#include <sstream>
#include <stdexcept>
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

struct WorkerCheckFailure {
    std::atomic<bool> failed{false};
    const char* check_name = nullptr;
    qiv::gfx::PacketStatus status = qiv::gfx::PacketStatus::Valid;
    uint32_t opcode = 0u;
    uint32_t packet_len = 0u;
    size_t dec_bytes = 0u;
    size_t staging_avail = 0u;

    void record(
        const char* check,
        qiv::gfx::PacketStatus st,
        uint32_t op,
        uint32_t pkt_len,
        size_t decoded,
        size_t avail) {
        if (!failed.load(std::memory_order_relaxed)) {
            check_name = check;
            status = st;
            opcode = op;
            packet_len = pkt_len;
            dec_bytes = decoded;
            staging_avail = avail;
            failed.store(true, std::memory_order_release);
        }
    }
    std::string describe() const {
        std::ostringstream oss;
        oss << "worker_check=" << (check_name != nullptr ? check_name : "<none>")
            << " status=" << static_cast<int>(status)
            << " opcode=" << opcode
            << " packet_len=" << packet_len
            << " dec_bytes=" << dec_bytes
            << " staging_avail=" << staging_avail;
        return oss.str();
    }
};

struct WorkerAbortSentinel final : std::runtime_error {
    explicit WorkerAbortSentinel(const std::string& msg) : std::runtime_error(msg) {}
};

void dispatch_validated_stream(
    qiv::abi::SpscRingView& to_host,
    qiv::gfx::QivHostRingIOStream& host_stream,
    gfxstream::renderControl_qiv_decoder_context_t& rc_dec,
    gfxstream::egl_qiv_decoder_context_t& egl_dec,
    gfxstream::gles2_qiv_decoder_context_t& gl_dec,
    ChecksumCalculator& host_cs,
    std::vector<uint8_t>& staging,
    std::atomic<bool>& stop,
    WorkerCheckFailure& worker_failure) {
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
            const size_t avail = staging.size() - consumed;
            const auto v = qiv::gfx::validate_emugen_packet(
                std::span<const uint8_t>(staging.data() + consumed, avail));
            if (v.status == qiv::gfx::PacketStatus::Incomplete) {
                break;
            }
            if (v.status != qiv::gfx::PacketStatus::Valid) {
                worker_failure.record(
                    "validate_emugen_packet == PacketStatus::Valid",
                    v.status,
                    v.opcode,
                    v.packet_len,
                    0u,
                    avail);
                return;
            }

            uint8_t* pkt = staging.data() + consumed;
            size_t dec_bytes = 0;
            if (v.opcode >= 10000u && v.opcode < 11000u) {
                dec_bytes = rc_dec.decode(pkt, v.packet_len, &host_stream, &host_cs);
            } else if (v.opcode >= 11000u && v.opcode < 20000u) {
                dec_bytes = egl_dec.decode(pkt, v.packet_len, &host_stream, &host_cs);
            } else {
                dec_bytes = gl_dec.decode(pkt, v.packet_len, &host_stream, &host_cs);
            }
            if (dec_bytes != v.packet_len) {
                worker_failure.record(
                    "dec_bytes == v.packet_len",
                    v.status,
                    v.opcode,
                    v.packet_len,
                    dec_bytes,
                    avail);
                return;
            }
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
    WorkerCheckFailure worker_failure{};
    struct ServerThreadGuard {
        std::atomic<bool>& stop_flag;
        std::thread worker;
        void stop_and_join() {
            stop_flag.store(true, std::memory_order_release);
            if (worker.joinable()) {
                worker.join();
            }
        }
        ~ServerThreadGuard() { stop_and_join(); }
    };
    ServerThreadGuard server_guard{
        stop,
        std::thread([&]() {
            g_mock_server = &server_state;
            qiv::gfx::QivHostRingIOStream host_stream(from_host, nullptr);
            ChecksumCalculator host_cs{};
            std::vector<uint8_t> staging;
            dispatch_validated_stream(
                to_host, host_stream, rc_dec, egl_dec, gl_dec, host_cs, staging, stop, worker_failure);
        })};

    auto abort_if_worker_failed = [&]() {
        if (worker_failure.failed.load(std::memory_order_acquire)) {
            throw WorkerAbortSentinel(worker_failure.describe());
        }
    };
    qiv::gfx::QivGuestRingIOStream guest_stream(
        to_host,
        from_host,
        abort_if_worker_failed,
        [&](uint32_t /*timeout_ms*/) {
            abort_if_worker_failed();
            std::this_thread::yield();
        });
    gfxstream::guest::ChecksumCalculator guest_cs{};
    renderControl_qiv_encoder_context_t rc_enc(&guest_stream, &guest_cs);
    egl_qiv_encoder_context_t egl_enc(&guest_stream, &guest_cs);
    gles2_qiv_encoder_context_t gl_enc(&guest_stream, &guest_cs);

    const std::string shader = "#version 300 es\nvoid main() { gl_Position = vec4(0.0); }\n";
    float mat[16]{};
    for (int i = 0; i < 16; ++i) {
        mat[i] = static_cast<float>(i) * 0.5f;
    }
    std::vector<uint8_t> vbo(16384u, 0xABu);
    constexpr uint32_t kIters = 260u; // 260 * 16 KiB > 4.16 MiB

    try {
        const GLint ver = rc_enc.rcGetRendererVersion(&rc_enc);
        REQUIRE(ver == 0x00030000);
        int32_t maj = 0;
        int32_t min = 0;
        const int32_t egl_ok = egl_enc.eglQivInitialize(&egl_enc, &maj, &min);
        REQUIRE(egl_ok == 1);
        REQUIRE(maj == 1);
        REQUIRE(min == 5);

        const uint32_t cb = rc_enc.rcCreateColorBuffer(&rc_enc, 1280u, 720u, 0x1908u);
        REQUIRE(cb == 100u);

        const GLuint vs = gl_enc.glCreateShader(&gl_enc, 0x8B31u);
        REQUIRE(vs == 7u);
        gl_enc.glShaderString(&gl_enc, vs, shader.c_str(), static_cast<GLsizei>(shader.size()));

        gl_enc.glUniformMatrix4fv(&gl_enc, 3, 1, 0, mat);

        // Review Focus #5: Stream >4 MiB of glBufferData + glDrawArrays across a 64 KiB ring (64+ wraps).
        for (uint32_t i = 0; i < kIters; ++i) {
            gl_enc.glBufferData(&gl_enc, 0x8892u, static_cast<GLsizeiptr>(vbo.size()), vbo.data(), 0x88E4u);
            gl_enc.glDrawArrays(&gl_enc, 0x0004u, 0, 3);
        }
        const GLenum gl_err = gl_enc.glGetError(&gl_enc);
        REQUIRE(gl_err == 0u);
        const int32_t flush_rc = rc_enc.rcFlushWindowColorBuffer(&rc_enc, 55u);
        REQUIRE(flush_rc == 0);
    } catch (const WorkerAbortSentinel&) {
        // Worker recorded a check failure and stopped consuming; join below and assert on test thread.
    }

    server_guard.stop_and_join();

    INFO(worker_failure.describe());
    REQUIRE_FALSE(worker_failure.failed.load(std::memory_order_acquire));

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

    // 4. Oversized packetLen (0xFFFFFFFF and > 64 MiB) -> Invalid; 4K RGBA8 (~33.2 MiB) -> Incomplete.
    uint32_t bad_huge[2] = {10000u, 0xFFFFFFFFu};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_huge), sizeof(bad_huge))).status ==
            PacketStatus::Invalid);
    uint32_t bad_65mib[2] = {OP_rcUpdateColorBuffer, 65u * 1024u * 1024u};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_65mib), sizeof(bad_65mib))).status ==
            PacketStatus::Invalid);
    uint32_t ok_4k_hdr[2] = {OP_rcUpdateColorBuffer, 3840u * 2160u * 4u + 64u};
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(ok_4k_hdr), sizeof(ok_4k_hdr))).status ==
            PacketStatus::Incomplete);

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

    // ---- C1 hardening: scalar count/size/NUL-termination invariants ----
    auto span_of = [](const auto& arr) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(arr), sizeof(arr));
    };

    // 9. OP_glGenBuffers: var_n=100000 with size_buffers=0 (stack/heap overflow into &m_zero_sentinel) -> Invalid.
    uint32_t bad_gen_buf_zero[4] = {OP_glGenBuffers, 16u, 100000u, 0u};
    REQUIRE(validate_emugen_packet(span_of(bad_gen_buf_zero)).status == PacketStatus::Invalid);

    // 10. OP_glGenVertexArrays: var_n=10 with size_arrays=4 (mismatch) -> Invalid.
    uint32_t bad_gen_vao[4] = {OP_glGenVertexArrays, 16u, 10u, 4u};
    REQUIRE(validate_emugen_packet(span_of(bad_gen_vao)).status == PacketStatus::Invalid);

    // 11. OP_glGetShaderInfoLog: var_bufSize=200000 with size_infoLog=16 (heap overflow) -> Invalid.
    uint32_t bad_shader_log[6] = {OP_glGetShaderInfoLog, 24u, 1u, 200000u, 4u, 16u};
    REQUIRE(validate_emugen_packet(span_of(bad_shader_log)).status == PacketStatus::Invalid);

    // 12. OP_glGetProgramInfoLog: size_length=2 (partial GLsizei) -> Invalid.
    uint32_t bad_prog_log_len[6] = {OP_glGetProgramInfoLog, 24u, 1u, 64u, 2u, 64u};
    REQUIRE(validate_emugen_packet(span_of(bad_prog_log_len)).status == PacketStatus::Invalid);

    // 13. OP_glGetShaderiv / OP_glGetProgramiv / OP_eglQivGetConfigAttrib: size_out=0 -> Invalid.
    uint32_t bad_shader_iv[5] = {OP_glGetShaderiv, 20u, 1u, 0x8B81u, 0u};
    REQUIRE(validate_emugen_packet(span_of(bad_shader_iv)).status == PacketStatus::Invalid);
    uint32_t bad_prog_iv[5] = {OP_glGetProgramiv, 20u, 1u, 0x8B82u, 2u};
    REQUIRE(validate_emugen_packet(span_of(bad_prog_iv)).status == PacketStatus::Invalid);
    uint32_t bad_cfg_attr[5] = {OP_eglQivGetConfigAttrib, 20u, 1u, 0x3024u, 0u};
    REQUIRE(validate_emugen_packet(span_of(bad_cfg_attr)).status == PacketStatus::Invalid);

    // 14. OP_eglQivInitialize: partial size_major=2 -> Invalid.
    uint32_t bad_egl_init[4] = {OP_eglQivInitialize, 16u, 2u, 4u};
    REQUIRE(validate_emugen_packet(span_of(bad_egl_init)).status == PacketStatus::Invalid);

    // 15. OP_eglQivChooseConfig: max_configs=1 with size_configs=2 -> Invalid.
    uint32_t bad_egl_cfg[6] = {OP_eglQivChooseConfig, 24u, 0u, 0u, 2u, 1u};
    REQUIRE(validate_emugen_packet(span_of(bad_egl_cfg)).status == PacketStatus::Invalid);

    // 16. OP_glShaderString: size_string=4, var_len=10000 (OOB read) -> Invalid.
    uint32_t bad_shader_str[6] = {OP_glShaderString, 24u, 1u, 4u, 0x41414141u, 10000u};
    REQUIRE(validate_emugen_packet(span_of(bad_shader_str)).status == PacketStatus::Invalid);

    // 17. OP_glGetUniformLocation / OP_glGetAttribLocation: unterminated name & empty name -> Invalid.
    uint32_t bad_unif_unterm[5] = {OP_glGetUniformLocation, 20u, 1u, 4u, 0x41424344u};
    REQUIRE(validate_emugen_packet(span_of(bad_unif_unterm)).status == PacketStatus::Invalid);
    uint32_t bad_attr_empty[4] = {OP_glGetAttribLocation, 16u, 1u, 0u};
    REQUIRE(validate_emugen_packet(span_of(bad_attr_empty)).status == PacketStatus::Invalid);

    // 18. OP_glUniformMatrix4fv: count=2 with size_value=64 (needs 128) -> Invalid.
    uint8_t bad_mat[21u + 64u]{};
    const uint32_t mat_op = OP_glUniformMatrix4fv;
    const uint32_t mat_len = static_cast<uint32_t>(sizeof(bad_mat));
    const int32_t mat_cnt = 2;
    const uint32_t mat_sz = 64u;
    std::memcpy(bad_mat + 0, &mat_op, 4);
    std::memcpy(bad_mat + 4, &mat_len, 4);
    std::memcpy(bad_mat + 12, &mat_cnt, 4);
    std::memcpy(bad_mat + 17, &mat_sz, 4);
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(bad_mat, sizeof(bad_mat))).status == PacketStatus::Invalid);

    // 19. OP_glDeleteBuffers / OP_glDeleteVertexArrays: var_n=5 with size_in=4 -> Invalid.
    uint32_t bad_del_buf[5] = {OP_glDeleteBuffers, 20u, 5u, 4u, 1u};
    REQUIRE(validate_emugen_packet(span_of(bad_del_buf)).status == PacketStatus::Invalid);
    uint32_t bad_del_vao[5] = {OP_glDeleteVertexArrays, 20u, 5u, 4u, 1u};
    REQUIRE(validate_emugen_packet(span_of(bad_del_vao)).status == PacketStatus::Invalid);

    // 20. OP_glBufferData: var_size=1024 with size_data=16 -> Invalid.
    uint8_t bad_buf_data[28u + 16u]{};
    const uint32_t bd_op = OP_glBufferData;
    const uint32_t bd_len = static_cast<uint32_t>(sizeof(bad_buf_data));
    const int64_t bd_sz = 1024;
    const uint32_t bd_dsz = 16u;
    std::memcpy(bad_buf_data + 0, &bd_op, 4);
    std::memcpy(bad_buf_data + 4, &bd_len, 4);
    std::memcpy(bad_buf_data + 12, &bd_sz, 8);
    std::memcpy(bad_buf_data + 20, &bd_dsz, 4);
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(bad_buf_data, sizeof(bad_buf_data))).status == PacketStatus::Invalid);

    // 21. OP_glBufferSubData: var_size=64 with size_data=0 (null deref / OOB) -> Invalid.
    uint8_t bad_sub_data[32u]{};
    const uint32_t bsd_op = OP_glBufferSubData;
    const uint32_t bsd_len = static_cast<uint32_t>(sizeof(bad_sub_data));
    const int64_t bsd_sz = 64;
    std::memcpy(bad_sub_data + 0, &bsd_op, 4);
    std::memcpy(bad_sub_data + 4, &bsd_len, 4);
    std::memcpy(bad_sub_data + 20, &bsd_sz, 8);
    REQUIRE(validate_emugen_packet(std::span<const uint8_t>(bad_sub_data, sizeof(bad_sub_data))).status == PacketStatus::Invalid);

    // ---- Phase 4 ES 3.0 + EGLImage + Gralloc/HWC3 opcodes validation ----
    // 22. OP_glGenTextures: n=100000 with size_textures=0 -> Invalid.
    uint32_t bad_gen_tex[4] = {OP_glGenTextures, 16u, 100000u, 0u};
    REQUIRE(validate_emugen_packet(span_of(bad_gen_tex)).status == PacketStatus::Invalid);

    // 23. OP_glBindAttribLocation: unterminated C-string -> Invalid.
    uint32_t bad_bind_attr[6] = {OP_glBindAttribLocation, 24u, 1u, 0u, 4u, 0x41424344u};
    REQUIRE(validate_emugen_packet(span_of(bad_bind_attr)).status == PacketStatus::Invalid);

    // 24. OP_rcUpdateColorBuffer: bytes mismatch vs size_pixels -> Invalid.
    uint32_t bad_upd_cb[12] = {
        OP_rcUpdateColorBuffer, 48u,
        1u, 0u, 0u, 4u, 4u, 0x1908u, 0x1401u,
        4u, /* size_pixels=4 */ 0u,
        64u /* bytes=64 != 4 */
    };
    REQUIRE(validate_emugen_packet(span_of(bad_upd_cb)).status == PacketStatus::Invalid);

    // 25. Valid OP_rcPostColorBuffer and OP_eglQivCreateImageFromColorBuffer -> Valid.
    uint32_t ok_post[3] = {OP_rcPostColorBuffer, 12u, 42u};
    REQUIRE(validate_emugen_packet(span_of(ok_post)).status == PacketStatus::Valid);
    uint32_t ok_img[3] = {OP_eglQivCreateImageFromColorBuffer, 12u, 42u};
    REQUIRE(validate_emugen_packet(span_of(ok_img)).status == PacketStatus::Valid);
    uint32_t ok_egl_tex[4] = {OP_glEGLImageTargetTexture2DOES, 16u, 0x0DE1u, 7u};
    REQUIRE(validate_emugen_packet(span_of(ok_egl_tex)).status == PacketStatus::Valid);

    // 26. Trailing garbage bytes inside pkt_len MUST be rejected (exact wire framing).
    uint32_t trailing_post[4] = {OP_rcPostColorBuffer, 16u, 42u, 0xDEADBEEFu};
    REQUIRE(validate_emugen_packet(span_of(trailing_post)).status == PacketStatus::Invalid);

    // 27. OP_glCompressedTexImage2D with imageSize=16384 and size_data=0 (null data) -> Invalid.
    uint32_t bad_comp_tex[10] = {
        OP_glCompressedTexImage2D, 40u,
        0x0DE1u, 0u, 0x9274u, 64u, 64u, 0u, 16384u, 0u
    };
    REQUIRE(validate_emugen_packet(span_of(bad_comp_tex)).status == PacketStatus::Invalid);
}

TEST_CASE("compute_gl_pixel_transfer_bytes validates all ES 3.0 formats, pack/unpack strides, and integer overflow", "[gfx][codecs]") {
    using qiv::gfx::compute_gl_pixel_transfer_bytes;
    using qiv::gfx::gl_pixel_element_bytes;

    // Standard RGBA8, RGB565, RGBA32F, DEPTH_STENCIL packed types.
    REQUIRE(gl_pixel_element_bytes(0x1908u /*GL_RGBA*/, 0x1401u /*GL_UNSIGNED_BYTE*/) == 4u);
    REQUIRE(gl_pixel_element_bytes(0x1907u /*GL_RGB*/, 0x8363u /*GL_UNSIGNED_SHORT_5_6_5*/) == 2u);
    REQUIRE(gl_pixel_element_bytes(0x1908u /*GL_RGBA*/, 0x1406u /*GL_FLOAT*/) == 16u);
    REQUIRE(gl_pixel_element_bytes(0x84F9u /*GL_DEPTH_STENCIL*/, 0x84FAu /*GL_UNSIGNED_INT_24_8*/) == 4u);
    REQUIRE(gl_pixel_element_bytes(0x84F9u /*GL_DEPTH_STENCIL*/, 0x8DADu /*GL_FLOAT_32_UNSIGNED_INT_24_8_REV*/) == 8u);
    REQUIRE(gl_pixel_element_bytes(0x84F9u /*GL_DEPTH_STENCIL*/, 0x1401u) == 0u);
    REQUIRE(gl_pixel_element_bytes(0xDEADBEEFu, 0x1401u) == 0u);

    // 100x100 RGBA8 MUST require 40,000 bytes (rejects 10,000-byte heap overflow attempt!).
    REQUIRE(compute_gl_pixel_transfer_bytes(100, 100, 0x1908u, 0x1401u, 4, 0, 0, 0) == 40000ULL);
    // 10x10 RGBA8 with PACK_ROW_LENGTH=100, SKIP_ROWS=5, SKIP_PIXELS=2:
    // skip = (5 * 100 + 2) * 4 = 2008; body = (9 * 100 + 10) * 4 = 3640 -> 5648 bytes.
    REQUIRE(compute_gl_pixel_transfer_bytes(10, 10, 0x1908u, 0x1401u, 4, 100, 2, 5) == 5648ULL);

    // Overflowing / malicious PACK_ROW_LENGTH or SKIP_ROWS MUST return 0 safely.
    REQUIRE(compute_gl_pixel_transfer_bytes(16, 16, 0x1908u, 0x1406u, 4, 0x7FFFFFFF, 0, 0) == 0ULL);
    REQUIRE(compute_gl_pixel_transfer_bytes(16, 16, 0x1908u, 0x1401u, 4, 0, 0, 0x7FFFFFFF) == 0ULL);
    REQUIRE(compute_gl_pixel_transfer_bytes(16, 16, 0x1908u, 0x1401u, 3 /*bad align*/, 0, 0, 0) == 0ULL);
    REQUIRE(compute_gl_pixel_transfer_bytes(16, 16, 0x1908u, 0x1401u, 4, -1, 0, 0) == 0ULL);
}

TEST_CASE("GLClientState tracks bindings, pixel store unpacking, and client-memory vertex array staging", "[gfx][codecs]") {
    qiv::gfx::GLClientState state;

    // Default pixel store unpack_alignment == 4 (GLES 3.0 spec 8.4.4.1):
    // 3x2 RGB8 -> row0=12 (aligned), last row=9 (unpadded) -> 21 bytes; 3x1 -> 9 bytes.
    REQUIRE(state.compute_pixel_data_bytes(3, 2, 0x1907u /*GL_RGB*/, 0x1401u /*GL_UNSIGNED_BYTE*/, false) == 21u);
    REQUIRE(state.compute_pixel_data_bytes(3, 1, 0x1907u /*GL_RGB*/, 0x1401u /*GL_UNSIGNED_BYTE*/, false) == 9u);
    state.pixel_storei(0x0CF5u /*GL_UNPACK_ALIGNMENT*/, 1);
    REQUIRE(state.compute_pixel_data_bytes(3, 2, 0x1907u /*GL_RGB*/, 0x1401u /*GL_UNSIGNED_BYTE*/, false) == 18u);

    // UNPACK_ROW_LENGTH=5 with alignment=1 on 3x2 RGBA8: (5*(2-1) + 3)*4 = 32 bytes.
    state.pixel_storei(0x0CF2u /*GL_UNPACK_ROW_LENGTH*/, 5);
    REQUIRE(state.compute_pixel_data_bytes(3, 2, 0x1908u /*GL_RGBA*/, 0x1401u /*GL_UNSIGNED_BYTE*/, false) == 32u);

    // Invalid/negative dims return 0 safely (no overflow).
    REQUIRE(state.compute_pixel_data_bytes(-1, 4, 0x1908u, 0x1401u, false) == 0u);
    REQUIRE(state.compute_pixel_data_bytes(1000000, 1000000, 0x1908u, 0x1401u, false) == 0u);

    // Client-memory vertex attribute pointer tracking when ARRAY_BUFFER == 0.
    const float tri[6] = {0.0f, 0.5f, -0.5f, -0.5f, 0.5f, -0.5f};
    state.bind_buffer(0x8892u /*GL_ARRAY_BUFFER*/, 0u);
    state.enable_vertex_attrib_array(0u, true);
    state.vertex_attrib_pointer(0u, 2, 0x1406u /*GL_FLOAT*/, 0u, 0, tri);
    REQUIRE(state.has_client_vertex_arrays());

    std::vector<uint8_t> staged;
    REQUIRE(state.stage_client_array(0u, 0, 3, staged));
    REQUIRE(staged.size() == sizeof(tri));
    REQUIRE(std::memcmp(staged.data(), tri, sizeof(tri)) == 0);

    // Once bound to a non-zero VBO, client-array staging is no longer needed for that attrib.
    state.bind_buffer(0x8892u, 7u);
    state.vertex_attrib_pointer(0u, 2, 0x1406u, 0u, 8, reinterpret_cast<const void*>(static_cast<uintptr_t>(0)));
    REQUIRE_FALSE(state.has_client_vertex_arrays());
    REQUIRE(state.bound_array_buffer() == 7u);

    // GL_ELEMENT_ARRAY_BUFFER binding is per-VAO in OpenGL ES 3.0.
    state.bind_vertex_array(1u);
    state.bind_buffer(0x8893u /*GL_ELEMENT_ARRAY_BUFFER*/, 42u);
    REQUIRE(state.bound_element_array_buffer() == 42u);
    state.bind_vertex_array(0u);
    REQUIRE(state.bound_element_array_buffer() == 0u);
    state.bind_buffer(0x8893u, 9u);
    REQUIRE(state.bound_element_array_buffer() == 9u);
    state.bind_vertex_array(1u);
    REQUIRE(state.bound_element_array_buffer() == 42u);
    state.delete_vertex_array(1u);
    REQUIRE(state.bound_vao() == 0u);
    REQUIRE(state.bound_element_array_buffer() == 9u);
}

TEST_CASE("S1.4 renderControl Qiv token entries validate exact 16-byte tokens and round-trip over SPSC ring",
          "[gfx][codec][codecs]") {
    using qiv::gfx::PacketStatus;
    using qiv::gfx::validate_emugen_packet;

    auto span_of = [](const auto& arr) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&arr), sizeof(arr));
    };

    // 1. Packet validator accepts exact 16-byte tokenBytes and rejects every wrong tokenBytes.
    {
        // OP_rcCreateColorBufferQiv: hdr(8) + width(4) + height(4) + fmt(4) + onBehalfUid(4) + sz_token(4) + tokenBytes(4) = 32
        const uint32_t valid_create[8] = {OP_rcCreateColorBufferQiv, 32u, 128u, 128u, 0x1908u, 10100u, 16u, 16u};
        REQUIRE(validate_emugen_packet(span_of(valid_create)).status == PacketStatus::Valid);

        for (uint32_t bad_len : {0u, 4u, 8u, 15u, 17u, 32u}) {
            const uint32_t bad_create_both[8] = {OP_rcCreateColorBufferQiv, 32u, 128u, 128u, 0x1908u, 10100u, bad_len, bad_len};
            REQUIRE(validate_emugen_packet(span_of(bad_create_both)).status == PacketStatus::Invalid);
            const uint32_t bad_create_mismatch[8] = {OP_rcCreateColorBufferQiv, 32u, 128u, 128u, 0x1908u, 10100u, 16u, bad_len};
            REQUIRE(validate_emugen_packet(span_of(bad_create_mismatch)).status == PacketStatus::Invalid);
        }

        // OP_rcOpenColorBufferQiv: hdr(8) + colorBuffer(4) + sz_token(4) + token(16) + tokenBytes(4) = 36
        uint8_t valid_open[36]{};
        const uint32_t hdr_open[4] = {OP_rcOpenColorBufferQiv, 36u, 7u, 16u};
        std::memcpy(valid_open, hdr_open, sizeof(hdr_open));
        std::memset(valid_open + 16u, 0x5Au, 16u);
        const uint32_t tb16 = 16u;
        std::memcpy(valid_open + 32u, &tb16, sizeof(tb16));
        REQUIRE(validate_emugen_packet(valid_open).status == PacketStatus::Valid);

        for (uint32_t bad_len : {0u, 4u, 8u, 15u, 17u, 32u}) {
            std::vector<uint8_t> pkt(20u + bad_len, 0x33u);
            const uint32_t pkt_len = static_cast<uint32_t>(pkt.size());
            const uint32_t h[4] = {OP_rcOpenColorBufferQiv, pkt_len, 7u, bad_len};
            std::memcpy(pkt.data(), h, sizeof(h));
            std::memcpy(pkt.data() + 16u + bad_len, &bad_len, sizeof(bad_len));
            REQUIRE(validate_emugen_packet(pkt).status == PacketStatus::Invalid);
        }
        uint8_t bad_open_tb[36]{};
        std::memcpy(bad_open_tb, valid_open, sizeof(valid_open));
        const uint32_t tb8 = 8u;
        std::memcpy(bad_open_tb + 32u, &tb8, sizeof(tb8));
        REQUIRE(validate_emugen_packet(bad_open_tb).status == PacketStatus::Invalid);
    }

    // 2. Full SPSC ring encoder <-> decoder round-trip for rcCreateColorBufferQiv and rcOpenColorBufferQiv.
    constexpr uint32_t kRingCap = 16384u;
    struct alignas(64) AlignedRingBuf {
        std::byte bytes[sizeof(QivRingHeader) + kRingCap];
    };
    auto to_host_mem = std::make_unique<AlignedRingBuf>();
    auto from_host_mem = std::make_unique<AlignedRingBuf>();
    REQUIRE(qiv::abi::SpscRingView::init(to_host_mem->bytes, sizeof(to_host_mem->bytes)));
    REQUIRE(qiv::abi::SpscRingView::init(from_host_mem->bytes, sizeof(from_host_mem->bytes)));
    auto to_host = *qiv::abi::SpscRingView::attach(to_host_mem->bytes, sizeof(to_host_mem->bytes));
    auto from_host = *qiv::abi::SpscRingView::attach(from_host_mem->bytes, sizeof(from_host_mem->bytes));

    struct TokenCodecState {
        uint32_t last_on_behalf_uid = 0u;
        uint32_t last_open_cb = 0u;
        std::array<uint8_t, 16> minted_tok{
            0x10u, 0x21u, 0x32u, 0x43u, 0x54u, 0x65u, 0x76u, 0x87u,
            0x98u, 0xA9u, 0xBAu, 0xCBu, 0xDCu, 0xEDu, 0xFEu, 0x0Fu};
        std::array<uint8_t, 16> received_tok{};
    };
    static thread_local TokenCodecState* g_tok_state = nullptr;

    auto mock_create_qiv = [](uint32_t, uint32_t, uint32_t, uint32_t on_behalf, void* token, uint32_t bytes) -> uint32_t {
        if (token == nullptr || bytes != 16u) {
            return 0u;
        }
        g_tok_state->last_on_behalf_uid = on_behalf;
        std::memcpy(token, g_tok_state->minted_tok.data(), 16u);
        return 77u;
    };
    auto mock_open_qiv = [](uint32_t cb, const void* token, uint32_t bytes) -> int32_t {
        if (token == nullptr || bytes != 16u) {
            return -13;
        }
        g_tok_state->last_open_cb = cb;
        std::memcpy(g_tok_state->received_tok.data(), token, 16u);
        return (std::memcmp(token, g_tok_state->minted_tok.data(), 16u) == 0) ? 0 : -13;
    };

    TokenCodecState tok_state{};
    gfxstream::renderControl_qiv_decoder_context_t rc_dec{};
    rc_dec.rcCreateColorBufferQiv = +mock_create_qiv;
    rc_dec.rcOpenColorBufferQiv = +mock_open_qiv;
    gfxstream::egl_qiv_decoder_context_t egl_dec{};
    gfxstream::gles2_qiv_decoder_context_t gl_dec{};

    std::atomic<bool> stop{false};
    WorkerCheckFailure worker_failure{};
    std::thread worker([&]() {
        g_tok_state = &tok_state;
        qiv::gfx::QivHostRingIOStream host_stream(from_host, nullptr);
        ChecksumCalculator host_cs{};
        std::vector<uint8_t> staging;
        dispatch_validated_stream(
            to_host, host_stream, rc_dec, egl_dec, gl_dec, host_cs, staging, stop, worker_failure);
    });

    qiv::gfx::QivGuestRingIOStream guest_stream(to_host, from_host, nullptr, nullptr);
    gfxstream::guest::ChecksumCalculator guest_cs{};
    renderControl_qiv_encoder_context_t rc_enc(&guest_stream, &guest_cs);

    std::array<uint8_t, 16> out_tok{};
    const uint32_t cb_id = rc_enc.rcCreateColorBufferQiv(&rc_enc, 64u, 64u, 0x1908u, 10234u, out_tok.data(), 16u);
    REQUIRE(cb_id == 77u);
    REQUIRE(out_tok == tok_state.minted_tok);
    REQUIRE(rc_enc.rcOpenColorBufferQiv(&rc_enc, cb_id, out_tok.data(), 16u) == 0);
    auto bad_tok = out_tok;
    bad_tok[15] ^= 0x01u;
    REQUIRE(rc_enc.rcOpenColorBufferQiv(&rc_enc, cb_id, bad_tok.data(), 16u) == -13);

    stop.store(true, std::memory_order_release);
    worker.join();
    REQUIRE_FALSE(worker_failure.failed.load(std::memory_order_acquire));
    REQUIRE(tok_state.last_on_behalf_uid == 10234u);
    REQUIRE(tok_state.last_open_cb == 77u);
    REQUIRE(tok_state.received_tok == bad_tok);
}

TEST_CASE("W1 S1.8 guest probe packet builders match host emugen & Vulkan v3 wire validators", "[gfx][codec][probe]") {
    static_assert(qiv::probe::kAsgMagic == QIV_ASG_MAGIC);
    static_assert(qiv::probe::kAsgVersion == QIV_ASG_VERSION);
    static_assert(qiv::probe::kAsgSlotSize == QIV_ASG_SLOT_SIZE);
    static_assert(qiv::probe::kAsgToHostCap == QIV_ASG_TO_HOST_RING_CAPACITY);
    static_assert(qiv::probe::kAsgFromHostCap == QIV_ASG_FROM_HOST_RING_CAPACITY);
    static_assert(qiv::probe::kOpRcOpenColorBuffer == OP_rcOpenColorBuffer);
    static_assert(qiv::probe::kOpRcUpdateColorBuffer == OP_rcUpdateColorBuffer);
    static_assert(qiv::probe::kOpRcReadColorBuffer == OP_rcReadColorBuffer);
    static_assert(qiv::probe::kOpRcPostColorBuffer == OP_rcPostColorBuffer);
    static_assert(qiv::probe::kOpRcOpenColorBufferQiv == OP_rcOpenColorBufferQiv);
    static_assert(qiv::probe::kVkWireProtocolVersion == QIV_VK_WIRE_PROTOCOL_VERSION);
    static_assert(qiv::probe::kVkOpcodeTableHash == QIV_VK_OPCODE_TABLE_HASH);
    static_assert(qiv::probe::kVkOpQueryHostCaps == QIV_VK_OP_QIV_QUERY_HOST_CAPS);
    static_assert(qiv::probe::kVkOpBindAndroidColorBuffer == QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER);

    const std::array<uint8_t, 16> zero_tok{};
    const auto p_old = qiv::probe::build_rc_open_cb_pkt(42u);
    const auto v_old = qiv::gfx::validate_emugen_packet(p_old);
    REQUIRE(v_old.status == qiv::gfx::PacketStatus::Valid);
    REQUIRE(v_old.opcode == OP_rcOpenColorBuffer);
    REQUIRE(v_old.packet_len == p_old.size());

    const auto p_qiv = qiv::probe::build_rc_open_cb_qiv_pkt(42u, zero_tok);
    const auto v_qiv = qiv::gfx::validate_emugen_packet(p_qiv);
    REQUIRE(v_qiv.status == qiv::gfx::PacketStatus::Valid);
    REQUIRE(v_qiv.opcode == OP_rcOpenColorBufferQiv);
    REQUIRE(v_qiv.packet_len == p_qiv.size());

    const auto p_read = qiv::probe::build_rc_read_cb_pkt(42u, 4u, 4u, 64u);
    const auto v_read = qiv::gfx::validate_emugen_packet(p_read);
    REQUIRE(v_read.status == qiv::gfx::PacketStatus::Valid);
    REQUIRE(v_read.opcode == OP_rcReadColorBuffer);
    REQUIRE(v_read.packet_len == p_read.size());

    std::array<uint8_t, 64> px{};
    px.fill(0xFFu);
    const auto p_upd = qiv::probe::build_rc_update_cb_pkt(42u, 4u, 4u, px.data(), 64u);
    const auto v_upd = qiv::gfx::validate_emugen_packet(p_upd);
    REQUIRE(v_upd.status == qiv::gfx::PacketStatus::Valid);
    REQUIRE(v_upd.opcode == OP_rcUpdateColorBuffer);
    REQUIRE(v_upd.packet_len == p_upd.size());

    const auto p_post = qiv::probe::build_rc_post_cb_pkt(42u);
    const auto v_post = qiv::gfx::validate_emugen_packet(p_post);
    REQUIRE(v_post.status == qiv::gfx::PacketStatus::Valid);
    REQUIRE(v_post.opcode == OP_rcPostColorBuffer);
    REQUIRE(v_post.packet_len == p_post.size());

    const auto p_hs = qiv::probe::build_vk_handshake_pkt(1ULL);
    QivVkPacketHeader hdr{};
    REQUIRE(qiv::gfx::validate_vk_packet_header(p_hs.data(), p_hs.size(), hdr));
    REQUIRE(hdr.opcode == QIV_VK_OP_QIV_QUERY_HOST_CAPS);
    REQUIRE(hdr.packet_len == p_hs.size());

    const auto p_bind = qiv::probe::build_vk_bind_cb_pkt(2ULL, 42u, zero_tok);
    REQUIRE(qiv::gfx::validate_vk_packet_header(p_bind.data(), p_bind.size(), hdr));
    REQUIRE(hdr.opcode == QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER);
    REQUIRE(hdr.packet_len == p_bind.size());
}

TEST_CASE("QivGuestRingIOStream aborts readFully and writeFully cleanly on host GPU worker reset", "[gfx][codec]") {
    constexpr uint32_t kCap = 4096u;
    struct alignas(64) AlignedRingBuf {
        std::byte bytes[sizeof(QivRingHeader) + kCap];
    };
    auto to_mem = std::make_unique<AlignedRingBuf>();
    auto from_mem = std::make_unique<AlignedRingBuf>();
    REQUIRE(qiv::abi::SpscRingView::init(to_mem->bytes, sizeof(to_mem->bytes)));
    REQUIRE(qiv::abi::SpscRingView::init(from_mem->bytes, sizeof(from_mem->bytes)));
    auto to_host = qiv::abi::SpscRingView::attach(to_mem->bytes, sizeof(to_mem->bytes));
    auto from_host = qiv::abi::SpscRingView::attach(from_mem->bytes, sizeof(from_mem->bytes));
    REQUIRE(to_host.has_value());
    REQUIRE(from_host.has_value());

    std::atomic<bool> host_aborted{false};
    qiv::gfx::QivGuestRingIOStream stream(
        *to_host,
        *from_host,
        nullptr,
        [](uint32_t) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); },
        64u,
        [&]() { return host_aborted.load(std::memory_order_acquire); });

    // readFully must break out without deadlocking when host_aborted flips true, and zero-fill buf.
    std::array<uint8_t, 16> reply{};
    reply.fill(0xA5u);
    std::thread killer([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        host_aborted.store(true, std::memory_order_release);
    });
    const unsigned char* ptr = stream.readFully(reply.data(), reply.size());
    killer.join();
    REQUIRE(ptr == nullptr);
    REQUIRE(stream.broken());
    for (uint8_t b : reply) {
        REQUIRE(b == 0u);
    }

    // Subsequent writeFully on a broken stream must fail immediately without spinning.
    std::array<uint8_t, 64> payload{};
    payload.fill(0x5Au);
    REQUIRE(stream.writeFully(payload.data(), payload.size()) == -1);
}

TEST_CASE("OpenGL ES 3.1/3.2 packet validator rejects hostile counts, sizes, missing NUL, and truncated frames",
          "[gfx][codecs]") {
    using qiv::gfx::PacketStatus;
    using qiv::gfx::validate_emugen_packet;

    auto span_of = [](const auto& arr) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(arr), sizeof(arr));
    };

    // 1. OP_glGetProgramResourceivBuf: negative propCount and negative bufSize -> Invalid.
    const uint32_t bad_res_neg_props[10] = {
        OP_glGetProgramResourceivBuf, 40u,
        1u, 0x92E6u, 0u, static_cast<uint32_t>(-1), 0u, 1u, 4u, 4u};
    REQUIRE(validate_emugen_packet(span_of(bad_res_neg_props)).status == PacketStatus::Invalid);

    const uint32_t bad_res_neg_buf[11] = {
        OP_glGetProgramResourceivBuf, 44u,
        1u, 0x92E6u, 0u, 1u, 4u, 0x92F9u, static_cast<uint32_t>(-4), 4u, 0u};
    REQUIRE(validate_emugen_packet(span_of(bad_res_neg_buf)).status == PacketStatus::Invalid);

    const uint32_t ok_res_iv[11] = {
        OP_glGetProgramResourceivBuf, 44u,
        1u, 0x92E6u, 0u, 1u, 4u, 0x92F9u, 1u, 4u, 4u};
    REQUIRE(validate_emugen_packet(span_of(ok_res_iv)).status == PacketStatus::Valid);

    // 2. OP_glGetProgramResourceNameBuf: oversized bufSize (> kMaxReplyBytes) & mismatched size -> Invalid.
    const uint32_t bad_res_name_huge[8] = {
        OP_glGetProgramResourceNameBuf, 32u,
        1u, 0x92E6u, 0u, 1048576u, 4u, 1048576u};
    REQUIRE(validate_emugen_packet(span_of(bad_res_name_huge)).status == PacketStatus::Invalid);

    const uint32_t bad_res_name_mismatch[8] = {
        OP_glGetProgramResourceNameBuf, 32u,
        1u, 0x92E6u, 0u, 128u, 4u, 16u};
    REQUIRE(validate_emugen_packet(span_of(bad_res_name_mismatch)).status == PacketStatus::Invalid);

    const uint32_t ok_res_name[8] = {
        OP_glGetProgramResourceNameBuf, 32u,
        1u, 0x92E6u, 0u, 64u, 4u, 64u};
    REQUIRE(validate_emugen_packet(span_of(ok_res_name)).status == PacketStatus::Valid);

    // 3. OP_glGetProgramResourceIndex: missing NUL terminator -> Invalid; NUL-terminated -> Valid.
    const uint32_t bad_res_idx_nonul[6] = {
        OP_glGetProgramResourceIndex, 24u, 1u, 0x92E6u, 4u, 0x44434241u};
    REQUIRE(validate_emugen_packet(span_of(bad_res_idx_nonul)).status == PacketStatus::Invalid);

    const uint32_t ok_res_idx[6] = {
        OP_glGetProgramResourceIndex, 24u, 1u, 0x92E6u, 4u, 0x00004241u};
    REQUIRE(validate_emugen_packet(span_of(ok_res_idx)).status == PacketStatus::Valid);

    // 4. OP_glDispatchCompute: truncated payload -> Invalid; exact 20 bytes -> Valid.
    const uint32_t bad_dispatch_trunc[4] = {OP_glDispatchCompute, 16u, 1u, 1u};
    REQUIRE(validate_emugen_packet(span_of(bad_dispatch_trunc)).status == PacketStatus::Invalid);

    const uint32_t ok_dispatch[5] = {OP_glDispatchCompute, 20u, 4u, 1u, 1u};
    REQUIRE(validate_emugen_packet(span_of(ok_dispatch)).status == PacketStatus::Valid);

    // 5. OP_glProgramUniform4fv: mismatched count vs byte size -> Invalid.
    const uint32_t bad_prog_unif[10] = {
        OP_glProgramUniform4fv, 40u, 1u, 0u, 4u, 16u, 0u, 0u, 0u, 0u};
    REQUIRE(validate_emugen_packet(span_of(bad_prog_unif)).status == PacketStatus::Invalid);

    // 6. OP_glGetBufferSubDataBuf: oversized (> kMaxReplyBytes) & mismatched size -> Invalid.
    uint8_t buf_sub_pkt[28]{};
    auto build_buf_sub = [&](uint32_t data_bytes, uint32_t wire_sz) {
        const uint32_t op = OP_glGetBufferSubDataBuf;
        const uint32_t len = 28u;
        const uint32_t target = 0x90D2u; // GL_SHADER_STORAGE_BUFFER
        const int64_t off = 0;
        std::memcpy(buf_sub_pkt + 0, &op, 4);
        std::memcpy(buf_sub_pkt + 4, &len, 4);
        std::memcpy(buf_sub_pkt + 8, &target, 4);
        std::memcpy(buf_sub_pkt + 12, &off, 8);
        std::memcpy(buf_sub_pkt + 20, &data_bytes, 4);
        std::memcpy(buf_sub_pkt + 24, &wire_sz, 4);
    };
    build_buf_sub(1048576u, 1048576u);
    REQUIRE(validate_emugen_packet(buf_sub_pkt).status == PacketStatus::Invalid);
    build_buf_sub(64u, 16u);
    REQUIRE(validate_emugen_packet(buf_sub_pkt).status == PacketStatus::Invalid);
    build_buf_sub(64u, 64u);
    REQUIRE(validate_emugen_packet(buf_sub_pkt).status == PacketStatus::Valid);
}
