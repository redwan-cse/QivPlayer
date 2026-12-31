// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "gfx/angle_backend.hpp"
#include "gfx/shader_disk_cache.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

struct TempCacheDir {
    std::filesystem::path path;
    explicit TempCacheDir(const char* prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(tick));
        std::filesystem::create_directories(path);
    }
    ~TempCacheDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::vector<uint8_t> make_vk_header_blob(
    uint32_t header_size,
    uint32_t header_version,
    uint32_t vendor_id,
    uint32_t device_id,
    const std::array<uint8_t, 16>& uuid,
    size_t extra_payload = 16u) {
    std::vector<uint8_t> blob(32u + extra_payload, 0x5Au);
    std::memcpy(blob.data() + 0u, &header_size, 4u);
    std::memcpy(blob.data() + 4u, &header_version, 4u);
    std::memcpy(blob.data() + 8u, &vendor_id, 4u);
    std::memcpy(blob.data() + 12u, &device_id, 4u);
    std::memcpy(blob.data() + 16u, uuid.data(), 16u);
    return blob;
}

} // namespace

TEST_CASE("ShaderDiskCache handles round-trip, EGL query contract, corruption recovery, path safety, and LRU cap", "[gfx][cache]") {
    TempCacheDir tmp("qiv_shader_cache_unit");

    // 1. Adapter LUID + driver bucketing path helper.
    LUID luid{};
    luid.HighPart = 0x00000001;
    luid.LowPart = 0x0001A2B3;
    const auto bucket = qiv::gfx::default_shader_cache_dir(luid, 0x001F0000000F1234ULL);
    REQUIRE(bucket.filename().string().find("000000010001a2b3") != std::string::npos);
    REQUIRE(bucket.filename().string().find("001f0000000f1234") != std::string::npos);

    // 2. Put/Get round-trip + EGL size-query contract + hit/miss counters.
    qiv::gfx::ShaderDiskCache cache(tmp.path / "basic", 64ULL * 1024ULL);
    const std::string key_str = "../../escape\\..\\shader_key_01";
    const std::span<const uint8_t> key(
        reinterpret_cast<const uint8_t*>(key_str.data()), key_str.size());
    std::vector<uint8_t> val(256u);
    for (size_t i = 0u; i < val.size(); ++i) {
        val[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }

    REQUIRE(cache.get(key, {}) == 0u);
    REQUIRE(cache.miss_count() == 1u);
    REQUIRE(cache.put(key, val));
    REQUIRE(cache.put_count() == 1u);
    REQUIRE(cache.total_bytes() >= val.size());

    // No file escaped outside cache directory.
    REQUIRE_FALSE(std::filesystem::exists(tmp.path / "shader_key_01"));

    // Empty output buffer queries stored byte size per EGL_ANDROID_blob_cache contract without counting a hit.
    REQUIRE(cache.get(key, {}) == val.size());
    REQUIRE(cache.hit_count() == 0u);
    // Too-small output buffer also returns exact stored size without writing past end or counting a hit.
    std::vector<uint8_t> small_out(16u, 0xEEu);
    REQUIRE(cache.get(key, small_out) == val.size());
    REQUIRE(std::all_of(small_out.begin(), small_out.end(), [](uint8_t b) { return b == 0xEEu; }));
    REQUIRE(cache.hit_count() == 0u);

    // Exact-sized output buffer receives exact payload bytes and increments hit_count exactly once.
    std::vector<uint8_t> out(val.size(), 0u);
    REQUIRE(cache.get(key, out) == val.size());
    REQUIRE(out == val);
    REQUIRE(cache.hit_count() == 1u);

    // 3. Corrupt bit-flip in stored file returns 0 (miss) and unlinks the corrupt file cleanly.
    std::filesystem::path stored_file;
    for (const auto& entry : std::filesystem::directory_iterator(tmp.path / "basic")) {
        if (entry.is_regular_file() && entry.path().extension() == ".qshc") {
            stored_file = entry.path();
            break;
        }
    }
    REQUIRE_FALSE(stored_file.empty());
    {
        std::fstream fs(stored_file, std::ios::binary | std::ios::in | std::ios::out);
        REQUIRE(fs.is_open());
        fs.seekp(-1, std::ios::end);
        char b = 0;
        fs.read(&b, 1);
        b ^= 0x55;
        fs.seekp(-1, std::ios::end);
        fs.write(&b, 1);
    }
    REQUIRE(cache.get(key, out) == 0u);
    REQUIRE_FALSE(std::filesystem::exists(stored_file));

    // 4. Truncated file is also rejected and cleaned up safely.
    REQUIRE(cache.put(key, val));
    {
        std::ofstream trunc(stored_file, std::ios::binary | std::ios::trunc);
        const char stub[8] = {'Q', 'S', 'H', 'C', 1, 0, 0, 0};
        trunc.write(stub, sizeof(stub));
    }
    REQUIRE(cache.get(key, out) == 0u);
    REQUIRE_FALSE(std::filesystem::exists(stored_file));

    // 5. LRU size cap eviction: cap = 4096 bytes, insert 5 x 1200-byte blobs -> <= 4096 bytes.
    qiv::gfx::ShaderDiskCache lru_cache(tmp.path / "lru", 4096u);
    std::vector<uint8_t> payload(1200u, 0xABu);
    for (int i = 0; i < 5; ++i) {
        const std::string k = "lru_entry_" + std::to_string(i);
        payload[0] = static_cast<uint8_t>(i);
        REQUIRE(lru_cache.put(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(k.data()), k.size()),
            payload));
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    REQUIRE(lru_cache.total_bytes() <= 4096u);
    const std::string oldest_k = "lru_entry_0";
    const std::string newest_k = "lru_entry_4";
    std::vector<uint8_t> readback(1200u, 0u);
    REQUIRE(lru_cache.get(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(oldest_k.data()), oldest_k.size()),
        readback) == 0u);
    REQUIRE(lru_cache.get(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(newest_k.data()), newest_k.size()),
        readback) == 1200u);
    REQUIRE(readback[0] == 4u);
}

TEST_CASE("ShaderDiskCache save_named_blob enforces aggregate max_bytes quota and LRU eviction", "[gfx][cache]") {
    TempCacheDir tmp("qiv_named_blob_quota");
    constexpr uint64_t kCapBytes = 64ULL * 1024ULL;
    const auto dir = tmp.path / "named";
    qiv::gfx::ShaderDiskCache cache(dir, kCapBytes);

    // Write 40 distinct 24 KiB named blobs (960 KiB total attempted > 64 KiB cap).
    std::vector<uint8_t> chunk(24u * 1024u, 0x33u);
    for (int i = 0; i < 40; ++i) {
        chunk[0] = static_cast<uint8_t>(i);
        const std::string name = "vk_pcache_uid_" + std::to_string(10000 + i) + ".bin";
        REQUIRE(cache.save_named_blob(name, chunk));
    }

    uint64_t disk_bytes = 0ULL;
    size_t disk_files = 0u;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            disk_bytes += entry.file_size();
            ++disk_files;
        }
    }
    REQUIRE(cache.total_bytes() <= kCapBytes);
    REQUIRE(disk_bytes <= kCapBytes);
    REQUIRE(disk_files <= qiv::gfx::ShaderDiskCache::kMaxNamedBlobs);
    // Most recent blob must still be readable; oldest must have been evicted.
    const auto newest = cache.load_named_blob("vk_pcache_uid_10039.bin", chunk.size());
    REQUIRE(newest.size() == chunk.size());
    REQUIRE(newest[0] == 39u);
    REQUIRE(cache.load_named_blob("vk_pcache_uid_10000.bin", chunk.size()).empty());
}

TEST_CASE("ShaderDiskCache::get_copy returns validated bytes atomically and handles misses and corruption", "[gfx][cache]") {
    TempCacheDir tmp("qiv_shader_cache_get_copy");
    const auto dir = tmp.path / "copy";
    qiv::gfx::ShaderDiskCache cache(dir, 128ULL * 1024ULL);

    const std::string key_str = "atomic_copy_key";
    const std::span<const uint8_t> key(
        reinterpret_cast<const uint8_t*>(key_str.data()), key_str.size());
    std::vector<uint8_t> val(512u);
    for (size_t i = 0; i < val.size(); ++i) {
        val[i] = static_cast<uint8_t>((i * 19u + 3u) & 0xFFu);
    }

    // Miss returns empty vector and increments miss_count.
    REQUIRE(cache.get_copy(key).empty());
    REQUIRE(cache.miss_count() == 1u);
    REQUIRE(cache.hit_count() == 0u);

    // Put then atomic get_copy returns exact bytes and increments hit_count once.
    REQUIRE(cache.put(key, val));
    const auto copied = cache.get_copy(key);
    REQUIRE(copied == val);
    REQUIRE(cache.hit_count() == 1u);

    // Overwrite with larger payload -> get_copy returns full new size without truncation.
    std::vector<uint8_t> bigger(2048u, 0x7Cu);
    bigger[2047] = 0xE1u;
    REQUIRE(cache.put(key, bigger));
    const auto copied_big = cache.get_copy(key);
    REQUIRE(copied_big == bigger);
    REQUIRE(cache.hit_count() == 2u);

    // Corrupt file on disk -> get_copy returns empty and cleans up corrupt file.
    std::filesystem::path stored_file;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".qshc") {
            stored_file = entry.path();
            break;
        }
    }
    REQUIRE_FALSE(stored_file.empty());
    {
        std::fstream fs(stored_file, std::ios::binary | std::ios::in | std::ios::out);
        REQUIRE(fs.is_open());
        fs.seekp(-1, std::ios::end);
        char b = 0;
        fs.read(&b, 1);
        b ^= 0xAA;
        fs.seekp(-1, std::ios::end);
        fs.write(&b, 1);
    }
    REQUIRE(cache.get_copy(key).empty());
    REQUIRE_FALSE(std::filesystem::exists(stored_file));
}

TEST_CASE("validate_vk_pipeline_cache_header validates vendor, device, version, size, and UUID strictly", "[gfx][cache]") {
    constexpr uint32_t kVendor = 0x10DEu;
    constexpr uint32_t kDevice = 0x2504u;
    const std::array<uint8_t, 16> uuid = {
        0x10u, 0x21u, 0x32u, 0x43u, 0x54u, 0x65u, 0x76u, 0x87u,
        0x98u, 0xA9u, 0xBAu, 0xCBu, 0xDCu, 0xEDu, 0xFEu, 0x0Fu};

    const auto good = make_vk_header_blob(32u, 1u, kVendor, kDevice, uuid);
    REQUIRE(qiv::gfx::validate_vk_pipeline_cache_header(good, kVendor, kDevice, uuid));

    // Truncated < 32 bytes.
    std::vector<uint8_t> short_blob(good.begin(), good.begin() + 31);
    REQUIRE_FALSE(qiv::gfx::validate_vk_pipeline_cache_header(short_blob, kVendor, kDevice, uuid));

    // Wrong headerSize (< 32 or > blob size).
    REQUIRE_FALSE(qiv::gfx::validate_vk_pipeline_cache_header(
        make_vk_header_blob(16u, 1u, kVendor, kDevice, uuid), kVendor, kDevice, uuid));
    REQUIRE_FALSE(qiv::gfx::validate_vk_pipeline_cache_header(
        make_vk_header_blob(256u, 1u, kVendor, kDevice, uuid), kVendor, kDevice, uuid));

    // Wrong headerVersion.
    REQUIRE_FALSE(qiv::gfx::validate_vk_pipeline_cache_header(
        make_vk_header_blob(32u, 2u, kVendor, kDevice, uuid), kVendor, kDevice, uuid));

    // Wrong vendorID / deviceID.
    REQUIRE_FALSE(qiv::gfx::validate_vk_pipeline_cache_header(
        make_vk_header_blob(32u, 1u, 0x8086u, kDevice, uuid), kVendor, kDevice, uuid));
    REQUIRE_FALSE(qiv::gfx::validate_vk_pipeline_cache_header(
        make_vk_header_blob(32u, 1u, kVendor, 0x1234u, uuid), kVendor, kDevice, uuid));

    // 1-byte UUID mismatch.
    auto bad_uuid = uuid;
    bad_uuid[15] ^= 0x01u;
    REQUIRE_FALSE(qiv::gfx::validate_vk_pipeline_cache_header(
        make_vk_header_blob(32u, 1u, kVendor, kDevice, bad_uuid), kVendor, kDevice, uuid));
}

TEST_CASE("ANGLE EGL_ANDROID_blob_cache persists compiled GLES 3.0 shaders across backend restarts", "[gfx][cache][hw]") {
    TempCacheDir tmp("qiv_angle_blob_cache");

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer ANGLE BlobCache Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());
    REQUIRE(sc_res->adapter_info().driver_version != 0ULL);

    constexpr const char* kVs =
        "#version 300 es\n"
        "layout(location = 0) in vec2 aPos;\n"
        "uniform vec2 uOffset;\n"
        "out vec2 vPos;\n"
        "void main() { vPos = aPos + uOffset; gl_Position = vec4(vPos, 0.0, 1.0); }\n";
    constexpr const char* kFs =
        "#version 300 es\n"
        "precision highp float;\n"
        "in vec2 vPos;\n"
        "uniform vec4 uTint;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = vec4(abs(vPos), 0.5, 1.0) * uTint; }\n";

    auto compile_and_link = [&](qiv::gfx::AngleBackend& angle) {
        const uint32_t surf = angle.create_window_surface(1u, 64u, 64u);
        const uint32_t ctx = angle.create_context(1u, 0u, 3u);
        REQUIRE(surf != 0u);
        REQUIRE(ctx != 0u);
        uint32_t bctx = 0u;
        uint32_t bsurf = 0u;
        REQUIRE(angle.make_current(ctx, surf, surf, bctx, bsurf) == 0);

        const auto& p = angle.procs();
        const GLuint vs = p.glCreateShader(0x8B31u);
        const GLint vs_len = static_cast<GLint>(std::strlen(kVs));
        p.glShaderSource(vs, 1, &kVs, &vs_len);
        p.glCompileShader(vs);
        GLint ok = 0;
        p.glGetShaderiv(vs, 0x8B81u, &ok);
        REQUIRE(ok == 1);

        const GLuint fs = p.glCreateShader(0x8B30u);
        const GLint fs_len = static_cast<GLint>(std::strlen(kFs));
        p.glShaderSource(fs, 1, &kFs, &fs_len);
        p.glCompileShader(fs);
        ok = 0;
        p.glGetShaderiv(fs, 0x8B81u, &ok);
        REQUIRE(ok == 1);

        const GLuint prog = p.glCreateProgram();
        p.glAttachShader(prog, vs);
        p.glAttachShader(prog, fs);
        p.glLinkProgram(prog);
        ok = 0;
        p.glGetProgramiv(prog, 0x8B82u, &ok);
        REQUIRE(ok == 1);

        p.glUseProgram(prog);
        p.glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
        p.glClear(0x00004000u);
        p.glDrawArrays(0x0004u, 0, 3);
        p.glFlush();

        p.glDeleteProgram(prog);
        p.glDeleteShader(vs);
        p.glDeleteShader(fs);
        REQUIRE(angle.make_current(0u, 0u, 0u, bctx, bsurf) == 0);
        angle.destroy_context(ctx);
        angle.destroy_window_surface(surf);
    };

    qiv::gfx::FramePresenter presenter;
    // Session 1: Cold cache -> populates disk blobs via EGL_ANDROID_blob_cache.
    {
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, tmp.path);
        INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
        REQUIRE(angle_res.has_value());
        compile_and_link(**angle_res);
        REQUIRE((*angle_res)->shader_cache_puts() > 0u);
        REQUIRE((*angle_res)->shader_cache_bytes() > 0u);
    }

    // Session 2: Warm cache -> fresh AngleBackend gets disk cache hits on the same shader program.
    {
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, tmp.path);
        INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
        REQUIRE(angle_res.has_value());
        compile_and_link(**angle_res);
        REQUIRE((*angle_res)->shader_cache_hits() > 0u);
    }
}

TEST_CASE("VulkanBackend persists and validates VkPipelineCache across restarts", "[gfx][cache][hw]") {
    TempCacheDir tmp("qiv_vk_pipeline_cache");

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan PipelineCache Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    // Session 1: Cold cache -> shutdown serializes vk_pipeline_cache.bin.
    {
        auto vk_res = qiv::gfx::VulkanBackend::create(
            sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, tmp.path);
        INFO((vk_res.has_value() ? std::string("OK") : vk_res.error()));
        REQUIRE(vk_res.has_value());
        REQUIRE_FALSE((*vk_res)->pipeline_cache_loaded());
        (*vk_res)->shutdown();
    }

    const auto cache_file = tmp.path / "vk_pipeline_cache.bin";
    REQUIRE(std::filesystem::is_regular_file(cache_file));
    REQUIRE(std::filesystem::file_size(cache_file) >= 32u);

    // Session 2: Warm cache -> validates header & loads persisted VkPipelineCache cleanly.
    {
        auto vk_res = qiv::gfx::VulkanBackend::create(
            sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, tmp.path);
        INFO((vk_res.has_value() ? std::string("OK") : vk_res.error()));
        REQUIRE(vk_res.has_value());
        REQUIRE((*vk_res)->pipeline_cache_loaded());
        REQUIRE((*vk_res)->pipeline_cache_bytes() >= 32u);
        (*vk_res)->shutdown();
    }

    // Session 3: Corrupt UUID in vk_pipeline_cache.bin -> rejected safely without failing startup.
    {
        std::fstream fs(cache_file, std::ios::binary | std::ios::in | std::ios::out);
        REQUIRE(fs.is_open());
        fs.seekp(16, std::ios::beg);
        char b = 0;
        fs.read(&b, 1);
        b ^= 0xFF;
        fs.seekp(16, std::ios::beg);
        fs.write(&b, 1);
    }
    {
        auto vk_res = qiv::gfx::VulkanBackend::create(
            sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, tmp.path);
        INFO((vk_res.has_value() ? std::string("OK") : vk_res.error()));
        REQUIRE(vk_res.has_value());
        REQUIRE_FALSE((*vk_res)->pipeline_cache_loaded());
        (*vk_res)->shutdown();
    }
}

TEST_CASE("AngleBackend enables GL_KHR_parallel_shader_compile and warms shader cache on D3D11 and Vulkan",
          "[gfx][cache][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Parallel Shader Compile Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    const char* kVs =
        "#version 300 es\n"
        "layout(location=0) in vec2 pos;\n"
        "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
    const char* kFs =
        "#version 300 es\n"
        "precision mediump float;\n"
        "out vec4 fragColor;\n"
        "void main() { fragColor = vec4(0.4, 0.7, 0.2, 1.0); }\n";

    auto link_once = [&](qiv::gfx::AngleBackend& angle) {
        const uint32_t surf = angle.create_window_surface(1u, 64u, 64u);
        const uint32_t ctx = angle.create_context(1u, 0u, 3u);
        uint32_t bctx = 0u, bsurf = 0u;
        REQUIRE(angle.make_current(ctx, surf, surf, bctx, bsurf) == 0);
        const auto& p = angle.procs();
        const GLuint vs = p.glCreateShader(0x8B31u);
        const GLint vs_len = static_cast<GLint>(std::strlen(kVs));
        p.glShaderSource(vs, 1, &kVs, &vs_len);
        p.glCompileShader(vs);
        const GLuint fs = p.glCreateShader(0x8B30u);
        const GLint fs_len = static_cast<GLint>(std::strlen(kFs));
        p.glShaderSource(fs, 1, &kFs, &fs_len);
        p.glCompileShader(fs);
        const GLuint prog = p.glCreateProgram();
        p.glAttachShader(prog, vs);
        p.glAttachShader(prog, fs);
        p.glLinkProgram(prog);
        GLint linked = 0;
        p.glGetProgramiv(prog, 0x8B82u, &linked);
        REQUIRE(linked == 1);
        p.glUseProgram(prog);
        p.glDrawArrays(0x0004u, 0, 3);
        p.glFlush();
        p.glDeleteProgram(prog);
        p.glDeleteShader(vs);
        p.glDeleteShader(fs);
        REQUIRE(angle.make_current(0u, 0u, 0u, bctx, bsurf) == 0);
        angle.destroy_context(ctx);
        angle.destroy_window_surface(surf);
    };

    for (const auto sub : {qiv::gfx::AngleSubBackend::D3D11, qiv::gfx::AngleSubBackend::Vulkan}) {
        TempCacheDir tmp(sub == qiv::gfx::AngleSubBackend::Vulkan ? "qiv_angle_vk_psc" : "qiv_angle_d3d_psc");
        qiv::gfx::FramePresenter presenter;
        {
            auto a1 = qiv::gfx::AngleBackend::create(
                sc_res->device(), &presenter, {}, tmp.path,
                qiv::gfx::ShaderDiskCache::kDefaultMaxBytes, {}, {}, sub);
            INFO((a1.has_value() ? std::string("OK") : a1.error()));
            REQUIRE(a1.has_value());
            REQUIRE((*a1)->parallel_shader_compile_active());
            link_once(**a1);
            REQUIRE((*a1)->shader_cache_puts() > 0ULL);
        }
        {
            auto a2 = qiv::gfx::AngleBackend::create(
                sc_res->device(), &presenter, {}, tmp.path,
                qiv::gfx::ShaderDiskCache::kDefaultMaxBytes, {}, {}, sub);
            REQUIRE(a2.has_value());
            REQUIRE((*a2)->parallel_shader_compile_active());
            link_once(**a2);
            REQUIRE((*a2)->shader_cache_hits() > 0ULL);
        }
    }
}
