// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "gfx/angle_backend.hpp"
#include "gfx/texture_transcoder.hpp"
#include "gfx/vulkan_backend.hpp"
#include "gfx/vulkan_resource_table.hpp"
#include "gfx/vulkan_sync_thread.hpp"
#include "gfx/vulkan_wire_decoder.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include <qiv/gfx/vk_wire_codec.hpp>
#include "vk_qiv_opcodes.h"
#include "vk_qiv_wire.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace {

std::vector<uint8_t> composite_published_frame_rgba(
    ID3D11Device* device,
    ID3D11DeviceContext* ctx,
    const qiv::gfx::PublishedFrame& frame) {
    REQUIRE(frame.srv != nullptr);
    REQUIRE(frame.width > 0u);
    REQUIRE(frame.height > 0u);

    D3D11_TEXTURE2D_DESC rt_desc{};
    rt_desc.Width = frame.width;
    rt_desc.Height = frame.height;
    rt_desc.MipLevels = 1u;
    rt_desc.ArraySize = 1u;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc.Count = 1u;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> rt;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&rt_desc, nullptr, &rt)));
    REQUIRE(SUCCEEDED(device->CreateRenderTargetView(rt.Get(), nullptr, &rtv)));

    auto comp = qiv::shell::D3D11Compositor::create(device);
    REQUIRE(comp.has_value());
    ID3D11RenderTargetView* rtv_ptr = rtv.Get();
    D3D11_VIEWPORT vp{
        0.0f, 0.0f, static_cast<float>(frame.width), static_cast<float>(frame.height), 0.0f, 1.0f};
    ctx->OMSetRenderTargets(1u, &rtv_ptr, nullptr);
    ctx->RSSetViewports(1u, &vp);
    comp->draw(
        ctx,
        frame.srv.Get(),
        frame.width,
        frame.height,
        frame.width,
        frame.height,
        frame.y_inverted,
        frame.keyed_mutex.Get());

    D3D11_TEXTURE2D_DESC stg_desc = rt_desc;
    stg_desc.Usage = D3D11_USAGE_STAGING;
    stg_desc.BindFlags = 0u;
    stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stg;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&stg_desc, nullptr, &stg)));
    ctx->CopyResource(stg.Get(), rt.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    REQUIRE(SUCCEEDED(ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)));
    std::vector<uint8_t> out(static_cast<size_t>(frame.width) * frame.height * 4u);
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0u; y < frame.height; ++y) {
        std::memcpy(
            out.data() + static_cast<size_t>(y) * frame.width * 4u,
            src + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(frame.width) * 4u);
    }
    ctx->Unmap(stg.Get(), 0u);
    return out;
}

} // namespace

TEST_CASE("Gfx backend selector and Vulkan wire validator enforce fallback and bounds", "[gfx][vulkan]") {
    using qiv::gfx::GfxBackendChoice;
    using qiv::gfx::parse_gfx_backend_choice;
    using qiv::gfx::resolve_gfx_backend;

    // Auto selects ANGLE without Vulkan interop, Vulkan with interop.
    REQUIRE(resolve_gfx_backend(GfxBackendChoice::Auto, false) == GfxBackendChoice::Angle);
    REQUIRE(resolve_gfx_backend(GfxBackendChoice::Auto, true) == GfxBackendChoice::Vulkan);
    REQUIRE(resolve_gfx_backend(GfxBackendChoice::Angle, true) == GfxBackendChoice::Angle);
    REQUIRE(resolve_gfx_backend(GfxBackendChoice::Angle, false) == GfxBackendChoice::Angle);
    REQUIRE(resolve_gfx_backend(GfxBackendChoice::Vulkan, true) == GfxBackendChoice::Vulkan);
    REQUIRE(resolve_gfx_backend(GfxBackendChoice::Vulkan, false) == GfxBackendChoice::Angle);

    REQUIRE(parse_gfx_backend_choice("auto") == GfxBackendChoice::Auto);
    REQUIRE(parse_gfx_backend_choice("angle") == GfxBackendChoice::Angle);
    REQUIRE(parse_gfx_backend_choice("vulkan") == GfxBackendChoice::Vulkan);
    REQUIRE_FALSE(parse_gfx_backend_choice("dx12").has_value());

    // Generated Vulkan wire header bounds & opcode validation (Review Focus #4).
    QivVkPacketHeader hdr{};
    std::vector<uint8_t> tiny(8u, 0u);
    REQUIRE_FALSE(qiv::gfx::validate_vk_packet_header(tiny.data(), tiny.size(), hdr));

    QivVkPacketHeader bad_op{};
    bad_op.opcode = 0xDEADBEEFu;
    bad_op.packet_len = sizeof(QivVkPacketHeader);
    bad_op.sync_id = 1ULL;
    REQUIRE_FALSE(qiv::gfx::validate_vk_packet_header(
        reinterpret_cast<const uint8_t*>(&bad_op), sizeof(bad_op), hdr));

    QivVkPacketHeader oversized{};
    oversized.opcode = QIV_VK_OP_vkQueueSubmit;
    oversized.packet_len = 64u * 1024u * 1024u;
    oversized.sync_id = 2ULL;
    REQUIRE_FALSE(qiv::gfx::validate_vk_packet_header(
        reinterpret_cast<const uint8_t*>(&oversized), sizeof(oversized), hdr));

    QivVkPacketHeader truncated{};
    truncated.opcode = QIV_VK_OP_vkQueueSubmit;
    truncated.packet_len = 64u;
    truncated.sync_id = 3ULL;
    REQUIRE_FALSE(qiv::gfx::validate_vk_packet_header(
        reinterpret_cast<const uint8_t*>(&truncated), sizeof(truncated), hdr));

    QivVkPacketHeader valid{};
    valid.opcode = QIV_VK_OP_vkQueueSubmit;
    valid.packet_len = sizeof(QivVkPacketHeader);
    valid.sync_id = 42ULL;
    REQUIRE(qiv::gfx::validate_vk_packet_header(
        reinterpret_cast<const uint8_t*>(&valid), sizeof(valid), hdr));
    REQUIRE(hdr.opcode == QIV_VK_OP_vkQueueSubmit);
    REQUIRE(hdr.sync_id == 42ULL);
}

TEST_CASE("VulkanSyncThread advances completed_serial monotonically and stops cleanly under hung fences", "[gfx][vulkan]") {
    std::atomic<uint64_t> last_irq_sync{0ULL};
    std::atomic<uint32_t> completed_callbacks{0u};

    {
        qiv::gfx::VulkanSyncThread sync_thread(
            /*wait_hook=*/[](uint64_t /*fence_raw*/, uint64_t /*timeout_ns*/) -> int32_t {
                return 0; // VK_SUCCESS immediately
            },
            /*destroy_hook=*/[](uint64_t /*fence_raw*/) {},
            /*signal_irq_fn=*/[&](uint64_t sync_id) {
                last_irq_sync.store(sync_id, std::memory_order_release);
            });

        REQUIRE(sync_thread.completed_serial() == 0ULL);
        for (uint64_t s = 1ULL; s <= 5ULL; ++s) {
            REQUIRE(sync_thread.enqueue_fence_raw(
                s,
                100ULL + s,
                s,
                [&]() { completed_callbacks.fetch_add(1u, std::memory_order_relaxed); },
                false));
        }
        REQUIRE(sync_thread.wait_for_serial(5ULL, 2000u));
        REQUIRE(sync_thread.completed_serial() == 5ULL);
        REQUIRE(completed_callbacks.load(std::memory_order_acquire) == 5u);
        REQUIRE(last_irq_sync.load(std::memory_order_acquire) == 105ULL);
        sync_thread.stop();
    }

    // Abrupt SIGKILL teardown with a hung fence (VK_TIMEOUT forever) MUST NOT deadlock stop()
    // AND must invoke on_abort cleanup callbacks so zero command buffers / Vulkan handles leak!
    std::atomic<uint32_t> destroyed_fences{0u};
    std::atomic<uint32_t> aborted_callbacks{0u};
    const auto t0 = std::chrono::steady_clock::now();
    {
        qiv::gfx::VulkanSyncThread hung_sync(
            /*wait_hook=*/[](uint64_t /*fence_raw*/, uint64_t /*timeout_ns*/) -> int32_t {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                return 2; // VK_TIMEOUT
            },
            /*destroy_hook=*/[&](uint64_t /*fence_raw*/) {
                destroyed_fences.fetch_add(1u, std::memory_order_relaxed);
            },
            /*signal_irq_fn=*/[](uint64_t) {});

        REQUIRE(hung_sync.enqueue_fence_raw(
            999ULL, 777ULL, 1ULL, {}, true,
            [&]() { aborted_callbacks.fetch_add(1u, std::memory_order_relaxed); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        hung_sync.stop();
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    REQUIRE(elapsed_ms < 1000);
    REQUIRE(destroyed_fences.load(std::memory_order_acquire) == 1u);
    REQUIRE(aborted_callbacks.load(std::memory_order_acquire) == 1u);
}

TEST_CASE("VulkanBackend renders zero-copy shared DXGI-Vulkan frame via SyncThread and tears down cleanly", "[gfx][vulkan][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Backend Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(),
        sc_res->adapter_info().luid,
        &presenter,
        nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    REQUIRE(vk->cpu_readback_count() == 0ULL);
    REQUIRE(vk->live_vk_handle_count() == 0u);

    constexpr uint32_t kW = 128u;
    constexpr uint32_t kH = 128u;
    auto cb_res = vk->create_shared_color_buffer(kW, kH);
    REQUIRE(cb_res.has_value());
    const uint32_t cb_id = *cb_res;
    REQUIRE(vk->active_color_buffer_count() == 1u);
    REQUIRE(vk->live_vk_handle_count() > 0u);

    // Submit real Vulkan render pass clearing top half RED and bottom half BLUE from VK_IMAGE_LAYOUT_GENERAL,
    // signaled via SyncThread fence (zero vkQueueWaitIdle!).
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    auto submit_res = vk->submit_split_clear_and_present(cb_id, red, blue, 1001ULL);
    REQUIRE(submit_res.has_value());
    const uint64_t serial = *submit_res;
    REQUIRE(serial >= 1ULL);
    REQUIRE(vk->wait_for_completed_serial(serial, 2000u));
    REQUIRE(vk->completed_serial() >= serial);
    REQUIRE(vk->cpu_readback_count() == 0ULL);
    REQUIRE(presenter.presented_frame_count() >= 1ULL);

    const auto published = presenter.latest();
    REQUIRE(published.srv != nullptr);
    REQUIRE(published.keyed_mutex != nullptr);
    REQUIRE(published.width == kW);
    REQUIRE(published.height == kH);
    REQUIRE_FALSE(published.y_inverted);

    // Composite via D3D11Compositor and verify exact top-down RED top / BLUE bottom pixels!
    const auto pixels = composite_published_frame_rgba(sc_res->device(), sc_res->context(), published);
    const size_t top_off = (static_cast<size_t>(16u) * kW + 64u) * 4u;
    const size_t bot_off = (static_cast<size_t>(kH - 16u) * kW + 64u) * 4u;
    REQUIRE(pixels[top_off + 0u] >= 250u);
    REQUIRE(pixels[top_off + 1u] <= 5u);
    REQUIRE(pixels[top_off + 2u] <= 5u);
    REQUIRE(pixels[bot_off + 0u] <= 5u);
    REQUIRE(pixels[bot_off + 1u] <= 5u);
    REQUIRE(pixels[bot_off + 2u] >= 250u);

    // Simulate SIGKILL abrupt guest teardown: destroy ColorBuffer + release all handles cleanly (0 leaks).
    vk->destroy_shared_color_buffer(cb_id);
    REQUIRE(vk->active_color_buffer_count() == 0u);
    vk->shutdown();
    REQUIRE(vk->live_vk_handle_count() == 0u);
}

namespace {

std::vector<uint32_t> make_minimal_compute_spirv() {
    // Minimal valid SPIR-V 1.0 compute shader:
    // OpCapability Shader, OpMemoryModel Logical GLSL450, OpEntryPoint GLCompute %4 "main",
    // OpExecutionMode %4 LocalSize 1 1 1, void main() {}
    return {
        0x07230203u, 0x00010000u, 0x00000000u, 5u, 0u,
        (2u << 16) | 17u, 1u,
        (3u << 16) | 14u, 0u, 1u,
        (5u << 16) | 15u, 5u, 4u, 0x6E69616Du, 0x00000000u,
        (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
}

std::vector<uint32_t> make_minimal_vertex_spirv() {
    return {
        0x07230203u, 0x00010000u, 0x00000000u, 5u, 0u,
        (2u << 16) | 17u, 1u,
        (3u << 16) | 14u, 0u, 1u,
        (5u << 16) | 15u, 0u, 4u, 0x6E69616Du, 0x00000000u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
}

std::vector<uint32_t> make_minimal_fragment_spirv() {
    return {
        0x07230203u, 0x00010000u, 0x00000000u, 5u, 0u,
        (2u << 16) | 17u, 1u,
        (3u << 16) | 14u, 0u, 1u,
        (5u << 16) | 15u, 4u, 4u, 0x6E69616Du, 0x00000000u,
        (3u << 16) | 16u, 4u, 7u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
}

QivVkReplyHeader dispatch_and_open_reply(
    qiv::gfx::VulkanWireDecoder& decoder,
    const std::vector<uint8_t>& req,
    std::optional<qiv::gfx::VkWireReader>& out_reader) {
    std::vector<uint8_t> reply;
    const bool dispatched = decoder.dispatch_packet(req, reply);
    REQUIRE(dispatched);
    QivVkReplyHeader hdr{};
    out_reader = qiv::gfx::VkWireReader::open_reply(reply, hdr);
    REQUIRE(out_reader.has_value());
    return hdr;
}

} // namespace

TEST_CASE("VulkanWireDecoder queries host caps, transfers memory, builds compute pipelines, and cleans up on SIGKILL", "[phase7a][vk][resources][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Wire Decoder Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());

    const auto cache_dir = std::filesystem::temp_directory_path() / "qiv_phase7a_task4_vk_cache";
    std::filesystem::remove_all(cache_dir);
    std::filesystem::create_directories(cache_dir);

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(),
        sc_res->adapter_info().luid,
        &presenter,
        nullptr,
        cache_dir);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    auto decoder = vk->create_wire_decoder(angle.get());
    REQUIRE(decoder != nullptr);

    // 1. QIV_VK_OP_QIV_QUERY_HOST_CAPS
    QivVkHostCapsPayload caps{};
    {
        qiv::gfx::VkWireWriter w;
        const auto req = w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL);
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(*decoder, req, rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(caps));
        REQUIRE(rr->at_end());
        REQUIRE(caps.struct_version == qiv::gfx::kQivVkHostCapsVersion);
        REQUIRE(caps.api_version >= VK_API_VERSION_1_1);
        REQUIRE(caps.device_local_heap_bytes > 0ULL);
        REQUIRE(caps.host_visible_heap_bytes > 0ULL);
        REQUIRE(caps.max_image_dimension_2d >= 4096u);
        REQUIRE(caps.device_name[0] != '\0');
    }

    // 2. vkCreateBuffer + vkGetBufferMemoryRequirements2 + vkAllocateMemory + vkBindBufferMemory + UPLOAD/DOWNLOAD
    uint64_t buf_id = 0ULL;
    uint64_t mem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
        REQUIRE(w.write_pod<uint32_t>(
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT));
        REQUIRE(w.write_pod<uint64_t>(8192ULL)); // size
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u)); // queue_family_count
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateBuffer, 2ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(buf_id));
        REQUIRE(buf_id != 0ULL);
        REQUIRE(rr->at_end());
    }
    uint64_t req_size = 0ULL;
    uint32_t req_type_bits = 0u;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements2, 3ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        uint64_t align = 0ULL;
        uint32_t prefers_ded = 0u;
        uint32_t requires_ded = 0u;
        uint32_t reserved = 0u;
        REQUIRE(rr->read_pod(req_size));
        REQUIRE(rr->read_pod(align));
        REQUIRE(rr->read_pod(req_type_bits));
        REQUIRE(rr->read_pod(prefers_ded));
        REQUIRE(rr->read_pod(requires_ded));
        REQUIRE(rr->read_pod(reserved));
        REQUIRE(rr->at_end());
        REQUIRE(req_size >= 8192ULL);
        REQUIRE((req_type_bits & 0x2u) != 0u); // HOST_VISIBLE | HOST_COHERENT type 1 supported
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(req_size));
        REQUIRE(w.write_pod<uint32_t>(1u)); // guest type 1: HOST_VISIBLE | HOST_COHERENT
        REQUIRE(w.write_pod<uint32_t>(0u)); // dedicated_type = none
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, 4ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(mem_id));
        REQUIRE(mem_id != 0ULL);
        REQUIRE(rr->at_end());
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, 5ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->at_end());
    }

    // Upload 4 KiB at offset 1024 and download back byte-for-byte
    std::vector<uint8_t> pattern(4096u);
    for (size_t i = 0u; i < pattern.size(); ++i) {
        pattern[i] = static_cast<uint8_t>((i * 37u + 0x5Au) & 0xFFu);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(1024ULL));
        REQUIRE(w.write_bytes(pattern));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 6ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->at_end());
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(1024ULL));
        REQUIRE(w.write_pod<uint64_t>(4096ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, 7ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        std::span<const uint8_t> downloaded;
        REQUIRE(rr->read_bytes(downloaded));
        REQUIRE(rr->at_end());
        REQUIRE(downloaded.size() == pattern.size());
        REQUIRE(std::memcmp(downloaded.data(), pattern.data(), pattern.size()) == 0);
    }

    // 3. Minimal SPIR-V compute VkShaderModule + VkDescriptorSetLayout + VkPipelineLayout + VkComputePipeline
    uint64_t shader_id = 0ULL;
    {
        const auto spirv = make_minimal_compute_spirv();
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
        REQUIRE(w.write_bytes(spirv.data(), spirv.size() * sizeof(uint32_t)));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 8ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(shader_id));
        REQUIRE(shader_id != 0ULL);
    }
    uint64_t dsl_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
        REQUIRE(w.write_pod<uint32_t>(1u)); // binding_count
        REQUIRE(w.write_pod<uint32_t>(0u)); // binding
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(1u)); // descriptorCount
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u)); // immutable_sampler_count
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, 9ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(dsl_id));
        REQUIRE(dsl_id != 0ULL);
    }
    uint64_t pipe_layout_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<uint64_t, 1> dsls = {dsl_id};
        REQUIRE(w.write_array<uint64_t>(dsls));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 push constant ranges
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, 10ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(pipe_layout_id));
        REQUIRE(pipe_layout_id != 0ULL);
    }
    uint64_t compute_pipe_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // pipelineCache (host uses persistent cache)
        REQUIRE(w.write_pod<uint32_t>(1u));   // createInfoCount
        REQUIRE(w.write_pod<uint32_t>(0u));   // flags
        REQUIRE(w.write_pod<uint32_t>(0u));   // stage_flags
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
        REQUIRE(w.write_pod<uint64_t>(shader_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u)); // has_specialization
        REQUIRE(w.write_pod<uint64_t>(pipe_layout_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // basePipelineHandle
        REQUIRE(w.write_pod<int32_t>(-1));    // basePipelineIndex
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, 11ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        auto ids = rr->read_array<uint64_t>(8u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 1u);
        compute_pipe_id = (*ids)[0];
        REQUIRE(compute_pipe_id != 0ULL);
        REQUIRE(rr->at_end());
    }
    REQUIRE(vk->save_pipeline_cache());
    REQUIRE(vk->pipeline_cache_bytes() >= 32ULL);

    // 4. QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER + ASTC/EAC vkCreateImage transcode mapping
    const uint32_t cb_id = angle->create_color_buffer(128u, 128u, 0x1908u /* GL_RGBA */);
    REQUIRE(cb_id != 0u);
    uint64_t sc_img_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(cb_id));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 12ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        uint32_t out_w = 0u;
        uint32_t out_h = 0u;
        REQUIRE(rr->read_pod(sc_img_id));
        REQUIRE(rr->read_pod(out_w));
        REQUIRE(rr->read_pod(out_h));
        REQUIRE(rr->at_end());
        REQUIRE(sc_img_id != 0ULL);
        REQUIRE(out_w == 128u);
        REQUIRE(out_h == 128u);
        const auto* binding = decoder->resource_table().find_swapchain_binding(sc_img_id);
        REQUIRE(binding != nullptr);
        REQUIRE(binding->angle_cb_id == cb_id);
        REQUIRE(binding->d3d_texture != nullptr);
        REQUIRE(binding->keyed_mutex != nullptr);
        REQUIRE(binding->vk_image != VK_NULL_HANDLE);
        REQUIRE(binding->vk_memory != VK_NULL_HANDLE);
    }

    // ASTC 4x4 UNORM + EAC R11 UNORM images: bind device-local memory before vkCreateImageView
    {
        auto create_compressed_img = [&](uint32_t vk_fmt, uint32_t expected_bc_fmt, bool native_supported) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(vk_fmt));
            REQUIRE(w.write_pod<uint32_t>(13u));
            REQUIRE(w.write_pod<uint32_t>(17u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rhdr = dispatch_and_open_reply(
                *decoder, w.finish_packet(QIV_VK_OP_vkCreateImage, 13ULL), rr);
            REQUIRE(rhdr.vk_result == 0);
            uint64_t img_id = 0ULL;
            uint32_t host_fmt = 0u;
            uint32_t is_transcoded = 0u;
            REQUIRE(rr->read_pod(img_id));
            REQUIRE(rr->read_pod(host_fmt));
            REQUIRE(rr->read_pod(is_transcoded));
            REQUIRE(img_id != 0ULL);
            if (!native_supported) {
                REQUIRE(is_transcoded == 1u);
                REQUIRE(host_fmt == expected_bc_fmt);
                const auto* tinfo = decoder->resource_table().find_transcoded_image(img_id);
                REQUIRE(tinfo != nullptr);
                REQUIRE(tinfo->guest_vk_format == vk_fmt);
                REQUIRE(tinfo->host_vk_format == expected_bc_fmt);
            }

            qiv::gfx::VkWireWriter mrw;
            REQUIRE(mrw.write_pod<uint64_t>(img_id));
            std::optional<qiv::gfx::VkWireReader> mrr;
            const auto mhdr = dispatch_and_open_reply(
                *decoder, mrw.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements2, 14ULL), mrr);
            REQUIRE(mhdr.vk_result == 0);
            uint64_t img_mem_size = 0ULL;
            uint64_t img_align = 0ULL;
            uint32_t img_type_bits = 0u;
            uint32_t pded = 0u;
            uint32_t rded = 0u;
            uint32_t resv = 0u;
            REQUIRE(mrr->read_pod(img_mem_size));
            REQUIRE(mrr->read_pod(img_align));
            REQUIRE(mrr->read_pod(img_type_bits));
            REQUIRE(mrr->read_pod(pded));
            REQUIRE(mrr->read_pod(rded));
            REQUIRE(mrr->read_pod(resv));
            REQUIRE((img_type_bits & 0x1u) != 0u);

            qiv::gfx::VkWireWriter aw;
            REQUIRE(aw.write_pod<uint64_t>(img_mem_size));
            REQUIRE(aw.write_pod<uint32_t>(0u)); // DEVICE_LOCAL
            REQUIRE(aw.write_pod<uint32_t>(2u)); // dedicated image
            REQUIRE(aw.write_pod<uint64_t>(img_id));
            std::optional<qiv::gfx::VkWireReader> arr;
            const auto ahdr = dispatch_and_open_reply(
                *decoder, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, 15ULL), arr);
            REQUIRE(ahdr.vk_result == 0);
            uint64_t img_mem_id = 0ULL;
            REQUIRE(arr->read_pod(img_mem_id));

            qiv::gfx::VkWireWriter bw;
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 1> binds = {
                qiv::gfx::vk_wire::WireBindMemoryEntry{img_id, img_mem_id, 0ULL}};
            REQUIRE(bw.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(binds));
            std::optional<qiv::gfx::VkWireReader> brr;
            const auto bhdr = dispatch_and_open_reply(
                *decoder, bw.finish_packet(QIV_VK_OP_vkBindImageMemory2, 16ULL), brr);
            REQUIRE(bhdr.vk_result == 0);

            qiv::gfx::VkWireWriter vw;
            REQUIRE(vw.write_pod<uint32_t>(0u));
            REQUIRE(vw.write_pod<uint64_t>(img_id));
            REQUIRE(vw.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            REQUIRE(vw.write_pod<uint32_t>(vk_fmt));
            REQUIRE(vw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(vw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(vw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(vw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(vw.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(vw.write_pod<uint32_t>(0u));
            REQUIRE(vw.write_pod<uint32_t>(1u));
            REQUIRE(vw.write_pod<uint32_t>(0u));
            REQUIRE(vw.write_pod<uint32_t>(1u));
            std::optional<qiv::gfx::VkWireReader> vrr;
            const auto vrhdr = dispatch_and_open_reply(
                *decoder, vw.finish_packet(QIV_VK_OP_vkCreateImageView, 17ULL), vrr);
            REQUIRE(vrhdr.vk_result == 0);
            uint64_t view_id = 0ULL;
            REQUIRE(vrr->read_pod(view_id));
            REQUIRE(view_id != 0ULL);
        };
        create_compressed_img(
            VK_FORMAT_ASTC_4x4_UNORM_BLOCK,
            VK_FORMAT_BC7_UNORM_BLOCK,
            (caps.ext_bits & qiv::gfx::kVkExtNativeASTC_LDR) != 0ULL);
        create_compressed_img(
            VK_FORMAT_EAC_R11_UNORM_BLOCK,
            VK_FORMAT_BC4_UNORM_BLOCK,
            (caps.ext_bits & qiv::gfx::kVkExtNativeETC2) != 0ULL);
    }

    // 5. Abrupt session teardown (SIGKILL simulation) with live handles + pending copy ticket -> 0 leaks & unblocked ColorBuffer!
    const uint64_t pending_ticket = angle->mark_color_buffer_vk_copy_pending(cb_id);
    REQUIRE(pending_ticket > 0ULL);
    decoder->resource_table().set_swapchain_pending_ticket(sc_img_id, pending_ticket);
    REQUIRE(vk->live_vk_handle_count() > 0u);
    decoder.reset();
    REQUIRE(vk->live_vk_handle_count() == 0u);
    REQUIRE(angle->wait_color_buffer_vk_copy(cb_id, 500u));

    // Verify saved VkPipelineCache loads cleanly in a second VulkanBackend instance.
    vk->shutdown();
    auto vk2_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(),
        sc_res->adapter_info().luid,
        &presenter,
        nullptr,
        cache_dir);
    REQUIRE(vk2_res.has_value());
    REQUIRE((*vk2_res)->pipeline_cache_loaded());
    (*vk2_res)->shutdown();

    angle->destroy_color_buffer(cb_id);
    angle.reset();
    std::filesystem::remove_all(cache_dir);
}

TEST_CASE("VulkanWireDecoder rejects malformed packets, overflows, and per-session handle caps cleanly", "[phase7a][vk][resources][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Decoder Bounds Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    auto decoder = vk->create_wire_decoder(nullptr);
    REQUIRE(decoder != nullptr);

    // 1. Truncated outer packet header returns false and writes VK_ERROR_* reply.
    {
        const std::array<uint8_t, 4> tiny = {1u, 2u, 3u, 4u};
        std::vector<uint8_t> reply;
        REQUIRE_FALSE(decoder->dispatch_packet(tiny, reply));
        QivVkReplyHeader hdr{};
        REQUIRE(qiv::gfx::VkWireReader::open_reply(reply, hdr).has_value());
        REQUIRE(hdr.vk_result < 0);
    }

    // 2. Unknown handle IDs return VK_ERROR_* cleanly.
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0xDEADFACEULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, 1ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0xDEADFACEULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkDestroyBuffer, 2ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
    }

    // 3. Out-of-range memory offset+size and uint64 overflow return VK_ERROR_*.
    uint64_t mem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(1024ULL));
        REQUIRE(w.write_pod<uint32_t>(1u)); // HOST_VISIBLE | HOST_COHERENT
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, 3ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(mem_id));
    }
    {
        const std::array<uint8_t, 64> bytes{};
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(1000ULL)); // 1000 + 64 > 1024
        REQUIRE(w.write_bytes(bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 4ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(std::numeric_limits<uint64_t>::max() - 16ULL));
        REQUIRE(w.write_pod<uint64_t>(64ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, 5ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
    }

    // 4. Exceeding per-session mapped memory limit (512 MiB) returns VK_ERROR_*.
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(qiv::gfx::VulkanResourceTable::kMaxMappedMemoryBytes + 4096ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, 6ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
    }

    // 5. Exceeding per-session handle cap (kMaxPerTypeHandles = 4096) returns VK_ERROR_* without leaking.
    for (uint32_t i = 0u; i < qiv::gfx::VulkanResourceTable::kMaxPerTypeHandles; ++i) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkCreateFence, 100ULL + i), rr);
        REQUIRE(rhdr.vk_result == 0);
    }
    const uint32_t before_cap = vk->live_vk_handle_count();
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkCreateFence, 9999ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
    }
    REQUIRE(vk->live_vk_handle_count() == before_cap);

    decoder.reset();
    REQUIRE(vk->live_vk_handle_count() == 0u);
    vk->shutdown();
    REQUIRE(vk->live_vk_handle_count() == 0u);
}

TEST_CASE("VulkanWireDecoder covers render passes, graphics pipelines, descriptor templates, sync, queries, and shutdown order", "[phase7a][vk][resources][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Full Opcode Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);
    const auto& caps = vk->host_caps();

    auto decoder = vk->create_wire_decoder(nullptr);
    REQUIRE(decoder != nullptr);

    // 1. Buffer + BufferView + Sampler + Image + ImageView
    uint64_t buf_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT));
        REQUIRE(w.write_pod<uint64_t>(4096ULL));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateBuffer, 1ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(buf_id));
    }
    uint64_t buf_mem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(4096ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, 2ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(buf_mem_id));

        qiv::gfx::VkWireWriter bw;
        REQUIRE(bw.write_pod<uint64_t>(buf_id));
        REQUIRE(bw.write_pod<uint64_t>(buf_mem_id));
        REQUIRE(bw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> brr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, 3ULL), brr).vk_result == 0);
    }
    uint64_t buf_view_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R32G32B32A32_SFLOAT));
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(VK_WHOLE_SIZE));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateBufferView, 4ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(buf_view_id));
    }
    uint64_t sampler_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_FILTER_LINEAR));
        REQUIRE(w.write_pod<uint32_t>(VK_FILTER_LINEAR));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_MIPMAP_MODE_LINEAR));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(1.0f));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_COMPARE_OP_ALWAYS));
        REQUIRE(w.write_pod<float>(0.0f));
        REQUIRE(w.write_pod<float>(1.0f));
        REQUIRE(w.write_pod<uint32_t>(VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateSampler, 5ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(sampler_id));
    }

    // Color attachment image + view
    uint64_t img_id = 0ULL;
    uint64_t view_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(64u));
        REQUIRE(w.write_pod<uint32_t>(64u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateImage, 6ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(img_id));

        qiv::gfx::VkWireWriter mr;
        REQUIRE(mr.write_pod<uint64_t>(img_id));
        std::optional<qiv::gfx::VkWireReader> mrr;
        REQUIRE(dispatch_and_open_reply(*decoder, mr.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, 7ULL), mrr).vk_result == 0);
        uint64_t msize = 0ULL;
        REQUIRE(mrr->read_pod(msize));

        qiv::gfx::VkWireWriter aw;
        REQUIRE(aw.write_pod<uint64_t>(msize));
        REQUIRE(aw.write_pod<uint32_t>(0u));
        REQUIRE(aw.write_pod<uint32_t>(2u));
        REQUIRE(aw.write_pod<uint64_t>(img_id));
        std::optional<qiv::gfx::VkWireReader> arr;
        REQUIRE(dispatch_and_open_reply(*decoder, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, 8ULL), arr).vk_result == 0);
        uint64_t imem = 0ULL;
        REQUIRE(arr->read_pod(imem));

        qiv::gfx::VkWireWriter bw;
        REQUIRE(bw.write_pod<uint64_t>(img_id));
        REQUIRE(bw.write_pod<uint64_t>(imem));
        REQUIRE(bw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> brr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_vkBindImageMemory, 9ULL), brr).vk_result == 0);

        qiv::gfx::VkWireWriter vw;
        REQUIRE(vw.write_pod<uint32_t>(0u));
        REQUIRE(vw.write_pod<uint64_t>(img_id));
        REQUIRE(vw.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
        REQUIRE(vw.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(vw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
        REQUIRE(vw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
        REQUIRE(vw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
        REQUIRE(vw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
        REQUIRE(vw.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
        REQUIRE(vw.write_pod<uint32_t>(0u));
        REQUIRE(vw.write_pod<uint32_t>(1u));
        REQUIRE(vw.write_pod<uint32_t>(0u));
        REQUIRE(vw.write_pod<uint32_t>(1u));
        std::optional<qiv::gfx::VkWireReader> vrr;
        REQUIRE(dispatch_and_open_reply(*decoder, vw.finish_packet(QIV_VK_OP_vkCreateImageView, 10ULL), vrr).vk_result == 0);
        REQUIRE(vrr->read_pod(view_id));
    }

    // 2. DescriptorSetLayout + PipelineLayout + DescriptorPool + Sets + Update + UpdateTemplate
    uint64_t dsl_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(2u));
        // binding 0: UBO
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_ALL_GRAPHICS));
        REQUIRE(w.write_pod<uint32_t>(0u));
        // binding 1: combined image sampler with immutable sampler
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(sampler_id));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, 11ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(dsl_id));
    }
    uint64_t pipe_layout_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<uint64_t, 1> dsls = {dsl_id};
        const std::array<qiv::gfx::vk_wire::WirePushConstantRange, 1> pcs = {
            qiv::gfx::vk_wire::WirePushConstantRange{VK_SHADER_STAGE_VERTEX_BIT, 0u, 16u}};
        REQUIRE(w.write_array<uint64_t>(dsls));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(pcs));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, 12ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(pipe_layout_id));
    }
    uint64_t dpool_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT));
        REQUIRE(w.write_pod<uint32_t>(4u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 2> sizes = {{
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4u},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4u},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(sizes));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, 13ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(dpool_id));
    }
    uint64_t dset_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(dpool_id));
        const std::array<uint64_t, 1> dsls = {dsl_id};
        REQUIRE(w.write_array<uint64_t>(dsls));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, 14ULL), rr).vk_result == 0);
        auto ids = rr->read_array<uint64_t>(8u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 1u);
        dset_id = (*ids)[0];
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(2u)); // 2 writes
        // write 0: UBO
        REQUIRE(w.write_pod<uint64_t>(dset_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(1u)); // buffer kind
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{buf_id, 0ULL, 256ULL}));
        // write 1: combined image sampler
        REQUIRE(w.write_pod<uint64_t>(dset_id));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
        REQUIRE(w.write_pod<uint32_t>(0u)); // image kind
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{
            0ULL, view_id, static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL), 0u}));
        REQUIRE(w.write_pod<uint32_t>(0u)); // 0 copies
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, 15ULL), rr).vk_result == 0);
    }
    if ((caps.ext_bits & qiv::gfx::kVkExtDescriptorUpdateTemplate) != 0ULL) {
        uint64_t tmpl_id = 0ULL;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET));
        REQUIRE(w.write_pod<uint64_t>(dsl_id));
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry, 1> entries = {
            qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry{
                0u, 0u, 1u, static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), 0u, 24u}};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry>(entries));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorUpdateTemplate, 16ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(tmpl_id));

        qiv::gfx::VkWireWriter uw;
        REQUIRE(uw.write_pod<uint64_t>(dset_id));
        REQUIRE(uw.write_pod<uint64_t>(tmpl_id));
        REQUIRE(uw.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{buf_id, 0ULL, 256ULL}));
        std::optional<qiv::gfx::VkWireReader> urr;
        REQUIRE(dispatch_and_open_reply(*decoder, uw.finish_packet(QIV_VK_OP_vkUpdateDescriptorSetWithTemplate, 17ULL), urr).vk_result == 0);
    }

    // 3. RenderPass + RenderPass2 + Framebuffer + GraphicsPipeline (both RP & Dynamic Rendering)
    uint64_t rp_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireAttachmentDescription, 1> atts = {{
            {0u, static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM), VK_SAMPLE_COUNT_1_BIT,
             VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
             VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(atts));
        REQUIRE(w.write_pod<uint32_t>(1u)); // 1 subpass
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 input atts
        const std::array<qiv::gfx::vk_wire::WireAttachmentRef, 1> colors = {
            qiv::gfx::vk_wire::WireAttachmentRef{0u, static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)}};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(colors));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 resolves
        REQUIRE(w.write_pod<uint32_t>(0u));   // has_ds
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{}));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 preserve
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 dependencies
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, 18ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(rp_id));
    }
    if ((caps.ext_bits & qiv::gfx::kVkExtCreateRenderpass2) != 0ULL) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireAttachmentDescription, 1> atts = {{
            {0u, static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM), VK_SAMPLE_COUNT_1_BIT,
             VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
             VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(atts));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_pod<uint32_t>(0u)); // viewMask
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        const std::array<qiv::gfx::vk_wire::WireAttachmentRef2, 1> colors2 = {
            qiv::gfx::vk_wire::WireAttachmentRef2{0u, static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL), 0u}};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef2>(colors2));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{}));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{}));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t rp2_id = 0ULL;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, 19ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(rp2_id));
        REQUIRE(rp2_id != 0ULL);
    }
    uint64_t fb_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(rp_id));
        REQUIRE(w.write_pod<uint32_t>(64u));
        REQUIRE(w.write_pod<uint32_t>(64u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        const std::array<uint64_t, 1> views = {view_id};
        REQUIRE(w.write_array<uint64_t>(views));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, 20ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(fb_id));
    }

    uint64_t vs_id = 0ULL;
    uint64_t fs_id = 0ULL;
    {
        const auto vs = make_minimal_vertex_spirv();
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(vs.data(), vs.size() * sizeof(uint32_t)));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 21ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(vs_id));
    }
    {
        const auto fs = make_minimal_fragment_spirv();
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(fs.data(), fs.size() * sizeof(uint32_t)));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 22ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(fs_id));
    }
    {
        auto encode_gfx_pipeline = [&](uint64_t target_rp, bool dyn_ren) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u)); // createInfoCount
            REQUIRE(w.write_pod<uint32_t>(0u)); // flags
            REQUIRE(w.write_pod<uint32_t>(2u)); // 2 stages
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
            REQUIRE(w.write_pod<uint64_t>(vs_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint64_t>(fs_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            // VertexInput
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            // InputAssembly
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
            REQUIRE(w.write_pod<uint32_t>(0u));
            // Tessellation (absent)
            REQUIRE(w.write_pod<uint8_t>(0u));
            // Viewport
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(0ULL)); // dynamic viewport
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(0ULL)); // dynamic scissor
            // Rasterization
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_POLYGON_MODE_FILL));
            REQUIRE(w.write_pod<uint32_t>(VK_CULL_MODE_NONE));
            REQUIRE(w.write_pod<uint32_t>(VK_FRONT_FACE_COUNTER_CLOCKWISE));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(0.0f));
            REQUIRE(w.write_pod<float>(1.0f));
            // Multisample
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<float>(1.0f));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            // DepthStencil (absent)
            REQUIRE(w.write_pod<uint8_t>(0u));
            // ColorBlend
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_LOGIC_OP_COPY));
            const std::array<float, 4> bc = {0.0f, 0.0f, 0.0f, 0.0f};
            REQUIRE(w.write_pod(bc));
            const std::array<qiv::gfx::vk_wire::WireColorBlendAttachment, 1> cba = {{
                {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0xFu},
            }};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireColorBlendAttachment>(cba));
            // DynamicState
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<uint32_t, 2> dyn_states = {
                static_cast<uint32_t>(VK_DYNAMIC_STATE_VIEWPORT),
                static_cast<uint32_t>(VK_DYNAMIC_STATE_SCISSOR)};
            REQUIRE(w.write_array<uint32_t>(dyn_states));
            // Layout / RP / Base
            REQUIRE(w.write_pod<uint64_t>(pipe_layout_id));
            REQUIRE(w.write_pod<uint64_t>(target_rp));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            REQUIRE(w.write_pod<uint8_t>(dyn_ren ? 1u : 0u));
            if (dyn_ren) {
                REQUIRE(w.write_pod<uint32_t>(0u));
                const std::array<uint32_t, 1> fmts = {static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM)};
                REQUIRE(w.write_array<uint32_t>(fmts));
                REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
                REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
            }
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rhdr = dispatch_and_open_reply(
                *decoder, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, 23ULL), rr);
            REQUIRE(rhdr.vk_result == 0);
            auto pids = rr->read_array<uint64_t>(8u);
            REQUIRE(pids.has_value());
            REQUIRE(pids->size() == 1u);
            REQUIRE((*pids)[0] != 0ULL);
        };
        encode_gfx_pipeline(rp_id, false);
        if ((caps.ext_bits & qiv::gfx::kVkExtDynamicRendering) != 0ULL) {
            encode_gfx_pipeline(0ULL, true);
        }
    }

    // 4. CommandPool + CommandBuffers + Fence + Timeline Semaphore + Event + QueryPool
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, 24ULL), rr).vk_result == 0);
        uint64_t cpool = 0ULL;
        REQUIRE(rr->read_pod(cpool));

        qiv::gfx::VkWireWriter aw;
        REQUIRE(aw.write_pod<uint64_t>(cpool));
        REQUIRE(aw.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(aw.write_pod<uint32_t>(2u));
        std::optional<qiv::gfx::VkWireReader> arr;
        REQUIRE(dispatch_and_open_reply(*decoder, aw.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, 25ULL), arr).vk_result == 0);
        auto cbs = arr->read_array<uint64_t>(8u);
        REQUIRE(cbs.has_value());
        REQUIRE(cbs->size() == 2u);

        qiv::gfx::VkWireWriter fw;
        REQUIRE(fw.write_pod<uint64_t>(cpool));
        const std::array<uint64_t, 1> one_cb = {(*cbs)[0]};
        REQUIRE(fw.write_array<uint64_t>(one_cb));
        std::optional<qiv::gfx::VkWireReader> frr;
        REQUIRE(dispatch_and_open_reply(*decoder, fw.finish_packet(QIV_VK_OP_vkFreeCommandBuffers, 26ULL), frr).vk_result == 0);
    }

    if ((caps.ext_bits & qiv::gfx::kVkExtTimelineSemaphore) != 0ULL) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SEMAPHORE_TYPE_TIMELINE));
        REQUIRE(w.write_pod<uint64_t>(10ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateSemaphore, 27ULL), rr).vk_result == 0);
        uint64_t sem_id = 0ULL;
        REQUIRE(rr->read_pod(sem_id));

        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint64_t>(sem_id));
        REQUIRE(sw.write_pod<uint64_t>(42ULL));
        std::optional<qiv::gfx::VkWireReader> srr;
        REQUIRE(dispatch_and_open_reply(*decoder, sw.finish_packet(QIV_VK_OP_vkSignalSemaphore, 28ULL), srr).vk_result == 0);

        qiv::gfx::VkWireWriter cw;
        REQUIRE(cw.write_pod<uint64_t>(sem_id));
        std::optional<qiv::gfx::VkWireReader> crr;
        REQUIRE(dispatch_and_open_reply(*decoder, cw.finish_packet(QIV_VK_OP_vkGetSemaphoreCounterValue, 29ULL), crr).vk_result == 0);
        uint64_t counter = 0ULL;
        REQUIRE(crr->read_pod(counter));
        REQUIRE(counter == 42ULL);

        qiv::gfx::VkWireWriter ww;
        REQUIRE(ww.write_pod<uint32_t>(0u));
        const std::array<uint64_t, 1> sids = {sem_id};
        const std::array<uint64_t, 1> svals = {42ULL};
        REQUIRE(ww.write_array<uint64_t>(sids));
        REQUIRE(ww.write_array<uint64_t>(svals));
        REQUIRE(ww.write_pod<uint64_t>(1000000ULL));
        std::optional<qiv::gfx::VkWireReader> wrr;
        REQUIRE(dispatch_and_open_reply(*decoder, ww.finish_packet(QIV_VK_OP_vkWaitSemaphores, 30ULL), wrr).vk_result == 0);
    }

    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateEvent, 31ULL), rr).vk_result == 0);
        uint64_t ev_id = 0ULL;
        REQUIRE(rr->read_pod(ev_id));

        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint64_t>(ev_id));
        std::optional<qiv::gfx::VkWireReader> srr;
        REQUIRE(dispatch_and_open_reply(*decoder, sw.finish_packet(QIV_VK_OP_vkSetEvent, 32ULL), srr).vk_result == 0);

        qiv::gfx::VkWireWriter gw;
        REQUIRE(gw.write_pod<uint64_t>(ev_id));
        std::optional<qiv::gfx::VkWireReader> grr;
        REQUIRE(dispatch_and_open_reply(*decoder, gw.finish_packet(QIV_VK_OP_vkGetEventStatus, 33ULL), grr).vk_result == VK_EVENT_SET);

        qiv::gfx::VkWireWriter rw;
        REQUIRE(rw.write_pod<uint64_t>(ev_id));
        std::optional<qiv::gfx::VkWireReader> rrr;
        REQUIRE(dispatch_and_open_reply(*decoder, rw.finish_packet(QIV_VK_OP_vkResetEvent, 34ULL), rrr).vk_result == 0);
    }

    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
        REQUIRE(w.write_pod<uint32_t>(4u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateQueryPool, 35ULL), rr).vk_result == 0);
        uint64_t qp_id = 0ULL;
        REQUIRE(rr->read_pod(qp_id));

        if ((caps.vk12_feature_bits & qiv::gfx::kVk12FeatHostQueryReset) != 0ULL) {
            qiv::gfx::VkWireWriter rw;
            REQUIRE(rw.write_pod<uint64_t>(qp_id));
            REQUIRE(rw.write_pod<uint32_t>(0u));
            REQUIRE(rw.write_pod<uint32_t>(4u));
            std::optional<qiv::gfx::VkWireReader> rrr;
            REQUIRE(dispatch_and_open_reply(*decoder, rw.finish_packet(QIV_VK_OP_vkResetQueryPool, 36ULL), rrr).vk_result == 0);
        }
    }

    // Verify VulkanBackend::shutdown() cleanly tears down active sessions BEFORE decoder is reset.
    REQUIRE(vk->live_vk_handle_count() > 0u);
    vk->shutdown();
    REQUIRE(vk->live_vk_handle_count() == 0u);
    REQUIRE(vk->create_wire_decoder(nullptr) == nullptr);
    decoder.reset();
    REQUIRE(vk->live_vk_handle_count() == 0u);
}

TEST_CASE("VulkanWireDecoder rejects descriptor mismatches, invalid pipeline bases, template types, and handles multi-entry BindBufferMemory2 and INT64_MAX wait timeouts safely", "[phase7a][vk][resources][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Round1 Fix Tests";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);
    const auto& caps = vk->host_caps();

    auto decoder = vk->create_wire_decoder(nullptr);
    REQUIRE(decoder != nullptr);

    auto create_buf = [&](uint64_t size, uint32_t usage, uint64_t seq) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(usage));
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        REQUIRE(id != 0ULL);
        return id;
    };
    auto get_buf_reqs = [&](uint64_t buf_id, uint64_t seq, uint64_t& out_size, uint64_t& out_align) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq), rr).vk_result == 0);
        REQUIRE(rr->read_pod(out_size));
        REQUIRE(rr->read_pod(out_align));
        if (out_align == 0ULL) {
            out_align = 1ULL;
        }
    };
    auto alloc_mem = [&](uint64_t size, uint32_t guest_type, uint64_t seq) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(guest_type));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        REQUIRE(id != 0ULL);
        return id;
    };

    // 1. Multi-entry vkBindBufferMemory2 sharing a single memory_id (both valid batch & rejected batch).
    uint64_t shared_b1 = create_buf(256ULL, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1ULL);
    uint64_t shared_b2 = create_buf(256ULL, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 2ULL);
    uint64_t b1_sz = 0ULL;
    uint64_t b1_align = 1ULL;
    uint64_t b2_sz = 0ULL;
    uint64_t b2_align = 1ULL;
    get_buf_reqs(shared_b1, 3ULL, b1_sz, b1_align);
    get_buf_reqs(shared_b2, 4ULL, b2_sz, b2_align);
    const uint64_t offset2 = ((b1_sz + b2_align - 1ULL) / b2_align) * b2_align;
    const uint64_t shared_mem_id = alloc_mem(offset2 + b2_sz, 0u, 5ULL);

    {
        qiv::gfx::VkWireWriter w;
        const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> entries = {{
            {shared_b1, shared_mem_id, 0ULL},
            {shared_b2, shared_mem_id, offset2},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(entries));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkBindBufferMemory2, 6ULL), rr).vk_result == 0);
        std::lock_guard lock(decoder->resource_table().mutex());
        const auto* me = decoder->resource_table().find_memory(shared_mem_id);
        REQUIRE(me != nullptr);
        REQUIRE(me->bind_count == 2u);
    }

    // Negative multi-entry vkBindBufferMemory2 sharing one memory_id: entry 1 offset out-of-range
    // must fail cleanly before binding entry 0 or modifying bind_count.
    {
        uint64_t bad_b1 = create_buf(256ULL, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 7ULL);
        uint64_t bad_b2 = create_buf(256ULL, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 8ULL);
        uint64_t bad_mem = alloc_mem(offset2 + b2_sz, 0u, 9ULL);

        qiv::gfx::VkWireWriter w;
        const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> entries = {{
            {bad_b1, bad_mem, 0ULL},
            {bad_b2, bad_mem, offset2 + b2_sz}, // >= allocation_size
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(entries));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkBindBufferMemory2, 10ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
        {
            std::lock_guard lock(decoder->resource_table().mutex());
            const auto* me = decoder->resource_table().find_memory(bad_mem);
            REQUIRE(me != nullptr);
            REQUIRE(me->bind_count == 0u);
        }

        // Clean single bind afterward succeeds (bad_b1 was not bound in the failed batch).
        qiv::gfx::VkWireWriter sb;
        REQUIRE(sb.write_pod<uint64_t>(bad_b1));
        REQUIRE(sb.write_pod<uint64_t>(bad_mem));
        REQUIRE(sb.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> srr;
        REQUIRE(dispatch_and_open_reply(*decoder, sb.finish_packet(QIV_VK_OP_vkBindBufferMemory, 11ULL), srr).vk_result == 0);
    }

    // Negative multi-entry vkBindImageMemory2 sharing incompatible host-visible memory on OPTIMAL images.
    {
        auto create_opt_img = [&](uint64_t seq) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateImage, seq), rr).vk_result == 0);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };
        const uint64_t img1 = create_opt_img(50ULL);
        const uint64_t img2 = create_opt_img(51ULL);
        qiv::gfx::VkWireWriter req_w;
        REQUIRE(req_w.write_pod<uint64_t>(img1));
        std::optional<qiv::gfx::VkWireReader> req_r;
        REQUIRE(dispatch_and_open_reply(*decoder, req_w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, 52ULL), req_r).vk_result == 0);
        uint64_t img_sz = 0ULL;
        uint64_t img_align = 1ULL;
        uint32_t guest_bits = 0u;
        REQUIRE(req_r->read_pod(img_sz));
        REQUIRE(req_r->read_pod(img_align));
        REQUIRE(req_r->read_pod(guest_bits));
        if ((guest_bits & 0x2u) == 0u) {
            const uint64_t align_step = std::max<uint64_t>(1ULL, img_align);
            const uint64_t img2_off = ((img_sz + align_step - 1ULL) / align_step) * align_step;
            const uint64_t hv_mem = alloc_mem(img2_off + img_sz, 1u, 53ULL);
            qiv::gfx::VkWireWriter bm;
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> entries = {{
                {img1, hv_mem, 0ULL},
                {img2, hv_mem, img2_off},
            }};
            REQUIRE(bm.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(entries));
            std::optional<qiv::gfx::VkWireReader> bm_r;
            const auto rhdr = dispatch_and_open_reply(*decoder, bm.finish_packet(QIV_VK_OP_vkBindImageMemory2, 54ULL), bm_r);
            REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        }
    }

    // 2. Mismatched vkUpdateDescriptorSets payload_kind and unknown descriptor_type.
    uint64_t dsl_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u)); // 1 binding
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_ALL));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, 12ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(dsl_id));
    }
    uint64_t dpool_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(2u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> sizes = {{
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2u},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(sizes));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, 13ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(dpool_id));
    }
    uint64_t dset_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(dpool_id));
        const std::array<uint64_t, 1> dsls = {dsl_id};
        REQUIRE(w.write_array<uint64_t>(dsls));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, 14ULL), rr).vk_result == 0);
        auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 1u);
        dset_id = (*ids)[0];
    }
    {
        // UBO descriptor type paired with image payload_kind (0) -> must reject.
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(dset_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(0u)); // mismatched payload_kind (expected 1)
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{}));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, 15ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
    }
    {
        // Unknown descriptor_type (0x7FFFFFFF) -> must reject even if payload_kind matches range.
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(dset_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0x7FFFFFFFu));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{shared_b1, 0ULL, 256ULL}));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, 16ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
    }

    // 3. Invalid template_type and zero dsl_id in vkCreateDescriptorUpdateTemplate.
    if ((caps.ext_bits & qiv::gfx::kVkExtDescriptorUpdateTemplate) != 0ULL) {
        auto send_bad_template = [&](uint32_t tmpl_type, uint64_t target_dsl, uint64_t seq) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(tmpl_type));
            REQUIRE(w.write_pod<uint64_t>(target_dsl));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry, 1> entries = {
                qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry{
                    0u, 0u, 1u, static_cast<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), 0u, 24u}};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry>(entries));
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rhdr = dispatch_and_open_reply(
                *decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorUpdateTemplate, seq), rr);
            REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        };
        send_bad_template(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR, dsl_id, 17ULL);
        send_bad_template(99u, dsl_id, 18ULL);
        send_bad_template(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, 0ULL, 19ULL);
    }

    // 4. Out-of-range basePipelineIndex & derivative mismatch in compute/graphics pipelines.
    uint64_t pipe_layout_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<uint64_t, 1> dsls = {dsl_id};
        REQUIRE(w.write_array<uint64_t>(dsls));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 push constants
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, 20ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(pipe_layout_id));
    }
    uint64_t cs_id = 0ULL;
    uint64_t vs_id = 0ULL;
    uint64_t fs_id = 0ULL;
    {
        auto create_shader = [&](const std::vector<uint32_t>& words, uint64_t seq) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_bytes(words.data(), words.size() * sizeof(uint32_t)));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq), rr).vk_result == 0);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };
        cs_id = create_shader(make_minimal_compute_spirv(), 21ULL);
        vs_id = create_shader(make_minimal_vertex_spirv(), 22ULL);
        fs_id = create_shader(make_minimal_fragment_spirv(), 23ULL);
    }
    const uint32_t handles_before_pipes = vk->live_vk_handle_count();
    {
        auto send_bad_compute = [&](uint32_t flags, uint64_t base_pipe, int32_t base_idx, uint64_t seq) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(flags));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint64_t>(cs_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(pipe_layout_id));
            REQUIRE(w.write_pod<uint64_t>(base_pipe));
            REQUIRE(w.write_pod<int32_t>(base_idx));
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rhdr = dispatch_and_open_reply(
                *decoder, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq), rr);
            REQUIRE(rhdr.vk_result < 0);
        };
        send_bad_compute(VK_PIPELINE_CREATE_DERIVATIVE_BIT, 0ULL, 0, 24ULL);  // base_idx == i (self)
        send_bad_compute(VK_PIPELINE_CREATE_DERIVATIVE_BIT, 0ULL, 99, 25ULL); // out-of-range
        send_bad_compute(0u, 0ULL, -2, 26ULL);                                // < -1
        send_bad_compute(0u, 0ULL, 0, 27ULL);                                 // non-derivative with base_idx >= 0

        // Valid batch derivative: entry 0 ALLOW_DERIVATIVES, entry 1 DERIVATIVE referencing basePipelineIndex = 0.
        qiv::gfx::VkWireWriter bw;
        REQUIRE(bw.write_pod<uint64_t>(0ULL));
        REQUIRE(bw.write_pod<uint32_t>(2u));
        auto write_compute_item = [&](uint32_t flags, int32_t base_idx) {
            REQUIRE(bw.write_pod<uint32_t>(flags));
            REQUIRE(bw.write_pod<uint32_t>(0u));
            REQUIRE(bw.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(bw.write_pod<uint64_t>(cs_id));
            REQUIRE(bw.write_string("main"));
            REQUIRE(bw.write_pod<uint32_t>(0u));
            REQUIRE(bw.write_pod<uint64_t>(pipe_layout_id));
            REQUIRE(bw.write_pod<uint64_t>(0ULL));
            REQUIRE(bw.write_pod<int32_t>(base_idx));
        };
        write_compute_item(VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT, -1);
        write_compute_item(VK_PIPELINE_CREATE_DERIVATIVE_BIT, 0);
        std::optional<qiv::gfx::VkWireReader> brr;
        const auto br_hdr = dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_vkCreateComputePipelines, 55ULL), brr);
        REQUIRE(br_hdr.vk_result == 0);
        auto bpids = brr->read_array<uint64_t>(4u);
        REQUIRE(bpids.has_value());
        REQUIRE(bpids->size() == 2u);
        // Destroy the 2 created pipelines so handles_before_pipes accounting below stays exact.
        for (uint64_t pid : *bpids) {
            qiv::gfx::VkWireWriter dw;
            REQUIRE(dw.write_pod<uint64_t>(pid));
            std::optional<qiv::gfx::VkWireReader> drr;
            REQUIRE(dispatch_and_open_reply(*decoder, dw.finish_packet(QIV_VK_OP_vkDestroyPipeline, 56ULL), drr).vk_result == 0);
        }
        REQUIRE(vk->live_vk_handle_count() == handles_before_pipes);
    }
    {
        uint64_t rp_id = 0ULL;
        qiv::gfx::VkWireWriter rw;
        REQUIRE(rw.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireAttachmentDescription, 1> atts = {{
            {0u, static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM), VK_SAMPLE_COUNT_1_BIT,
             VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
             VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL},
        }};
        REQUIRE(rw.write_array<qiv::gfx::vk_wire::WireAttachmentDescription>(atts));
        REQUIRE(rw.write_pod<uint32_t>(1u));
        REQUIRE(rw.write_pod<uint32_t>(0u));
        REQUIRE(rw.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(rw.write_pod<uint64_t>(0ULL));
        const std::array<qiv::gfx::vk_wire::WireAttachmentRef, 1> colors = {
            qiv::gfx::vk_wire::WireAttachmentRef{0u, static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)}};
        REQUIRE(rw.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(colors));
        REQUIRE(rw.write_pod<uint64_t>(0ULL));
        REQUIRE(rw.write_pod<uint32_t>(0u));
        REQUIRE(rw.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{}));
        REQUIRE(rw.write_pod<uint64_t>(0ULL));
        REQUIRE(rw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rrr;
        REQUIRE(dispatch_and_open_reply(*decoder, rw.finish_packet(QIV_VK_OP_vkCreateRenderPass, 28ULL), rrr).vk_result == 0);
        REQUIRE(rrr->read_pod(rp_id));

        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_CREATE_DERIVATIVE_BIT));
        REQUIRE(w.write_pod<uint32_t>(2u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_VERTEX_BIT));
        REQUIRE(w.write_pod<uint64_t>(vs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
        REQUIRE(w.write_pod<uint64_t>(fs_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u)); // no vi
        REQUIRE(w.write_pod<uint8_t>(0u)); // no ia
        REQUIRE(w.write_pod<uint8_t>(0u)); // no tess
        REQUIRE(w.write_pod<uint8_t>(0u)); // no vp
        REQUIRE(w.write_pod<uint8_t>(0u)); // no rs
        REQUIRE(w.write_pod<uint8_t>(0u)); // no ms
        REQUIRE(w.write_pod<uint8_t>(0u)); // no ds
        REQUIRE(w.write_pod<uint8_t>(0u)); // no cb
        REQUIRE(w.write_pod<uint8_t>(0u)); // no dyn
        REQUIRE(w.write_pod<uint64_t>(pipe_layout_id));
        REQUIRE(w.write_pod<uint64_t>(rp_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(0)); // out-of-range basePipelineIndex == 0 when i == 0
        REQUIRE(w.write_pod<uint8_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, 29ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
        // Only rp_id was added since handles_before_pipes; zero leaked VkPipeline handles.
        REQUIRE(vk->live_vk_handle_count() == handles_before_pipes + 1u);
    }

    // 5. INT64_MAX timeout in vkWaitForFences must NOT overflow steady_clock::time_point into the past.
    {
        auto wait_decoder = vk->create_wire_decoder(nullptr);
        REQUIRE(wait_decoder != nullptr);

        uint64_t sig_fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter fw;
            REQUIRE(fw.write_pod<uint32_t>(VK_FENCE_CREATE_SIGNALED_BIT));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*wait_decoder, fw.finish_packet(QIV_VK_OP_vkCreateFence, 1ULL), rr).vk_result == 0);
            REQUIRE(rr->read_pod(sig_fence_id));

            qiv::gfx::VkWireWriter ww;
            const std::array<uint64_t, 1> fids = {sig_fence_id};
            REQUIRE(ww.write_array<uint64_t>(fids));
            REQUIRE(ww.write_pod<uint32_t>(1u));
            REQUIRE(ww.write_pod<uint64_t>(static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
            std::optional<qiv::gfx::VkWireReader> wrr;
            REQUIRE(dispatch_and_open_reply(*wait_decoder, ww.finish_packet(QIV_VK_OP_vkWaitForFences, 2ULL), wrr).vk_result == 0);
        }

        uint64_t unsig_fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter fw;
            REQUIRE(fw.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*wait_decoder, fw.finish_packet(QIV_VK_OP_vkCreateFence, 3ULL), rr).vk_result == 0);
            REQUIRE(rr->read_pod(unsig_fence_id));

            qiv::gfx::VkWireWriter ww;
            const std::array<uint64_t, 1> fids = {unsig_fence_id};
            REQUIRE(ww.write_array<uint64_t>(fids));
            REQUIRE(ww.write_pod<uint32_t>(1u));
            REQUIRE(ww.write_pod<uint64_t>(static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
            const auto pkt = ww.finish_packet(QIV_VK_OP_vkWaitForFences, 4ULL);

            const auto t0 = std::chrono::steady_clock::now();
            std::thread aborter([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                wait_decoder->request_abort();
            });
            std::optional<qiv::gfx::VkWireReader> wrr;
            const auto rhdr = dispatch_and_open_reply(*wait_decoder, pkt, wrr);
            aborter.join();
            const auto elapsed = std::chrono::steady_clock::now() - t0;
            REQUIRE(rhdr.vk_result == VK_TIMEOUT);
            REQUIRE(elapsed >= std::chrono::milliseconds(25));
        }

        wait_decoder.reset();
    }

    decoder.reset();
    REQUIRE(vk->live_vk_handle_count() == 0u);
    vk->shutdown();
    REQUIRE(vk->create_wire_decoder(nullptr) == nullptr);
    REQUIRE(vk->live_vk_handle_count() == 0u);
}
