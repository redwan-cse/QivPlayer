// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "app/android_profile.hpp"
#include "devices/qiv_asg.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/texture_transcoder.hpp"
#include "gfx/vulkan_backend.hpp"
#include "gfx/vulkan_device_pool.hpp"
#include "gfx/vulkan_resource_table.hpp"
#include "gfx/vulkan_spirv_validator.hpp"
#include "gfx/vulkan_sync_thread.hpp"
#include "gfx/vulkan_wire_decoder.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include <qiv/gfx/vk_wire_codec.hpp>
#include "hardware/qiv/vulkan/resource_tracker_qiv.hpp"
#include "hardware/qiv/vulkan/vk_cmd_recorder.hpp"
#include "vk_qiv_opcodes.h"
#include "vk_qiv_wire.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

TEST_CASE("Vulkan framebuffer metadata checks render area and attachment count", "[gfx][vulkan][framebuffer]") {
    qiv::gfx::VulkanResourceTable::FramebufferEntry framebuffer{};
    framebuffer.width = 32u;
    framebuffer.height = 16u;
    CHECK(framebuffer.contains_render_area(VkRect2D{{0, 0}, {32u, 16u}}));
    CHECK(framebuffer.contains_render_area(VkRect2D{{24, 12}, {8u, 4u}}));
    CHECK_FALSE(framebuffer.contains_render_area(VkRect2D{{24, 12}, {9u, 4u}}));
    CHECK_FALSE(framebuffer.contains_render_area(VkRect2D{{32, 0}, {0u, 16u}}));

    CHECK(framebuffer.accepts_attachment_overrides(0u));
    CHECK_FALSE(framebuffer.accepts_attachment_overrides(1u));
    framebuffer.imageless_attachment_extents = std::vector<VkExtent2D>{{32u, 16u}, {64u, 32u}};
    CHECK(framebuffer.accepts_attachment_overrides(2u));
    CHECK_FALSE(framebuffer.accepts_attachment_overrides(1u));
    CHECK(framebuffer.matches_attachment_extent(0u, {32u, 16u}));
    CHECK_FALSE(framebuffer.matches_attachment_extent(0u, {64u, 32u}));
}

TEST_CASE("Vulkan handle reservations share capacity and return unused credits", "[gfx][vulkan][handle_quota]") {
    using qiv::gfx::VulkanHandleReservation;
    auto registry = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    registry->max_global_handles = 2u;
    auto first = std::make_shared<qiv::gfx::VulkanLiveCounters>();
    auto second = std::make_shared<qiv::gfx::VulkanLiveCounters>();
    first->session_registry = registry;
    second->session_registry = registry;

    {
        VulkanHandleReservation first_allocation(first, 2u);
        REQUIRE(static_cast<bool>(first_allocation));
        VulkanHandleReservation second_allocation(second, 1u);
        CHECK_FALSE(static_cast<bool>(second_allocation));
        first_allocation.commit();
    }
    CHECK(registry->global_handles.load() == 1u);

    VulkanHandleReservation second_allocation(second, 1u);
    REQUIRE(static_cast<bool>(second_allocation));
    second_allocation.commit();
    CHECK(registry->global_handles.load() == 2u);

    first->track(-1);
    second->track(-1);
    CHECK(registry->global_handles.load() == 0u);
}

TEST_CASE("Vulkan deferred cleanup waits for native completion", "[gfx][vulkan][deferred_cleanup]") {
    std::atomic<bool> complete{false};
    std::promise<void> cleanup;
    auto cleaned = cleanup.get_future();
    qiv::gfx::VulkanSyncThread worker(
        [&](uint64_t, uint64_t) {
            if (complete.load(std::memory_order_acquire)) {
                return static_cast<int32_t>(VK_SUCCESS);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return static_cast<int32_t>(VK_TIMEOUT);
        },
        [](uint64_t) {});
    REQUIRE(worker.enqueue_fence_raw(1u, 0u, 1u));
    REQUIRE(worker.defer_until_serial(1u, [&] { cleanup.set_value(); }));
    CHECK(cleaned.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);

    complete.store(true, std::memory_order_release);
    REQUIRE(cleaned.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(worker.completed_serial() == 1u);
}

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

    // Decision D2 (Phase 7B.6B): Auto promotes Vulkan when interop succeeds and falls back
    // to ANGLE when interop is unavailable.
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

    // Effective Vulkan API version clamps phys_api to target_api so pNext chaining stays legal.
    REQUIRE(qiv::gfx::effective_vulkan_api_version(VK_API_VERSION_1_3, VK_API_VERSION_1_1) ==
            VK_API_VERSION_1_1);
    REQUIRE(qiv::gfx::effective_vulkan_api_version(VK_API_VERSION_1_3, VK_API_VERSION_1_2) ==
            VK_API_VERSION_1_2);
    REQUIRE(qiv::gfx::effective_vulkan_api_version(VK_API_VERSION_1_2, VK_API_VERSION_1_3) ==
            VK_API_VERSION_1_2);
    REQUIRE(qiv::gfx::effective_vulkan_api_version(VK_API_VERSION_1_3, VK_API_VERSION_1_3) ==
            VK_API_VERSION_1_3);
    REQUIRE(qiv::gfx::effective_vulkan_api_version(VK_MAKE_API_VERSION(0, 1, 4, 0), VK_API_VERSION_1_3) ==
            VK_API_VERSION_1_3);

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
    {
        const auto& live_caps = vk->host_caps();
        REQUIRE(vk->api_version() == live_caps.api_version);
        REQUIRE(live_caps.api_version >= VK_API_VERSION_1_1);
        REQUIRE(live_caps.api_version <= VK_API_VERSION_1_3);
        REQUIRE((live_caps.vk12_feature_bits & qiv::gfx::kVk12FeatSamplerFilterMinmax) == 0ULL);
        if (live_caps.api_version >= VK_API_VERSION_1_2) {
            REQUIRE((live_caps.vk12_feature_bits & qiv::gfx::kMandatoryVk12) == qiv::gfx::kMandatoryVk12);
        }
        if (live_caps.api_version >= VK_API_VERSION_1_3) {
            REQUIRE((live_caps.vk12_feature_bits & qiv::gfx::kVk12FeatBufferDeviceAddress) != 0ULL);
            REQUIRE((live_caps.vk13_feature_bits & qiv::gfx::kMandatoryVk13) == qiv::gfx::kMandatoryVk13);
        }
        REQUIRE((live_caps.vk13_feature_bits & qiv::gfx::kVk13FeatDescriptorBindingInlineUnifBlock) == 0ULL);
        REQUIRE((live_caps.vk13_feature_bits & qiv::gfx::kVk13FeatTextureCompressionASTC_HDR) == 0ULL);
    }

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
    REQUIRE(vk->validation_error_count() == 0ULL);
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
    // Keep the backing buffer alive across open_reply()'s span lifetime while
    // bounding retained allocations per thread.
    static thread_local std::deque<std::vector<uint8_t>> s_reply_ring;
    while (s_reply_ring.size() >= 8u) {
        s_reply_ring.pop_front();
    }
    auto& reply = s_reply_ring.emplace_back();
    const bool dispatched = decoder.dispatch_packet(req, reply);
    REQUIRE(dispatched);
    QivVkReplyHeader hdr{};
    out_reader = qiv::gfx::VkWireReader::open_reply(reply, hdr);
    REQUIRE(out_reader.has_value());
    return hdr;
}

} // namespace

TEST_CASE("VulkanWireDecoder queries host caps, transfers memory, builds compute pipelines, and cleans up on SIGKILL", "[phase7a][vk][resources][gfx][vulkan][n1][n2][hw]") {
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
        const QivVkHandshakeRequest hs{};
        REQUIRE(w.write_pod(hs));
        const auto req = w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL);
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(*decoder, req, rr);
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(caps));
        REQUIRE(rr->at_end());
        REQUIRE(caps.struct_version == qiv::gfx::kQivVkHostCapsVersion);
        REQUIRE(caps.wire_protocol_version == QIV_VK_WIRE_PROTOCOL_VERSION);
        REQUIRE(caps.opcode_table_hash == QIV_VK_OPCODE_TABLE_HASH);
        REQUIRE(caps.api_version >= VK_API_VERSION_1_1);
        REQUIRE(caps.api_version <= VK_API_VERSION_1_3);
        REQUIRE(vk->api_version() == caps.api_version);
        REQUIRE((caps.vk12_feature_bits & qiv::gfx::kVk12FeatSamplerFilterMinmax) == 0ULL);
        if (caps.api_version >= VK_API_VERSION_1_2) {
            REQUIRE((caps.vk12_feature_bits & qiv::gfx::kMandatoryVk12) == qiv::gfx::kMandatoryVk12);
        }
        if (caps.api_version >= VK_API_VERSION_1_3) {
            REQUIRE((caps.vk12_feature_bits & qiv::gfx::kVk12FeatBufferDeviceAddress) != 0ULL);
            REQUIRE((caps.vk13_feature_bits & qiv::gfx::kMandatoryVk13) == qiv::gfx::kMandatoryVk13);
        }
        REQUIRE((caps.vk13_feature_bits & qiv::gfx::kVk13FeatDescriptorBindingInlineUnifBlock) == 0ULL);
        REQUIRE((caps.vk13_feature_bits & qiv::gfx::kVk13FeatTextureCompressionASTC_HDR) == 0ULL);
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
    qiv::gfx::ColorBufferToken cb_tok{};
    const uint32_t cb_id = angle->create_color_buffer(128u, 128u, 0x1908u /* GL_RGBA */, 0ULL, {}, 0u, &cb_tok);
    REQUIRE(cb_id != 0u);
    REQUIRE_FALSE(qiv::gfx::token_is_zero(cb_tok));
    {
        // S1.6: legacy tokenless bind (16 bytes) MUST fail and poison session.
        auto atk_dec = vk->create_wire_decoder(angle.get());
        REQUIRE(atk_dec != nullptr);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(cb_id));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *atk_dec, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 1ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(atk_dec->session_poisoned());
    }
    {
        // S1.6: wrong 1-bit-flipped token on live ColorBuffer MUST fail and poison session.
        auto atk_dec = vk->create_wire_decoder(angle.get());
        REQUIRE(atk_dec != nullptr);
        qiv::gfx::ColorBufferToken bad_tok = cb_tok;
        bad_tok.bytes[11] ^= 0x04u;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(cb_id));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(bad_tok.bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *atk_dec, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 1ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INVALID_EXTERNAL_HANDLE);
        REQUIRE(atk_dec->session_poisoned());
    }
    {
        // S1.6: all-zero token on live ColorBuffer MUST fail and poison session.
        auto atk_dec = vk->create_wire_decoder(angle.get());
        REQUIRE(atk_dec != nullptr);
        const qiv::gfx::ColorBufferToken zero_tok{};
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(cb_id));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(zero_tok.bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *atk_dec, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 1ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INVALID_EXTERNAL_HANDLE);
        REQUIRE(atk_dec->session_poisoned());
    }
    {
        // S1.6: missing ColorBuffer is a normal resize race -> VK_ERROR_OUT_OF_DATE_KHR, NOT poisoned.
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(999999u));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(cb_tok.bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 11ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_OUT_OF_DATE_KHR);
        REQUIRE_FALSE(decoder->session_poisoned());
    }
    uint64_t sc_img_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(cb_id));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(cb_tok.bytes));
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
        REQUIRE(binding->charged_bytes == 128ULL * 128ULL * 4ULL);
        REQUIRE(decoder->resource_table().swapchain_binding_count() == 1u);
    }
    {
        // S1.7: 1000 repeat binds of the same ColorBuffer leave 1 binding and unchanged counters!
        const uint64_t mem_before = decoder->resource_table().total_memory_bytes();
        const uint32_t handles_before = vk->live_vk_handle_count();
        for (uint32_t i = 0u; i < 1000u; ++i) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(cb_id));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod(cb_tok.bytes));
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rhdr = dispatch_and_open_reply(
                *decoder, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 1000ULL + i), rr);
            REQUIRE(rhdr.vk_result == 0);
            uint64_t repeat_img_id = 0ULL;
            uint32_t out_w = 0u;
            uint32_t out_h = 0u;
            REQUIRE(rr->read_pod(repeat_img_id));
            REQUIRE(rr->read_pod(out_w));
            REQUIRE(rr->read_pod(out_h));
            REQUIRE(repeat_img_id == sc_img_id);
            REQUIRE(out_w == 128u);
            REQUIRE(out_h == 128u);
        }
        REQUIRE(decoder->resource_table().swapchain_binding_count() == 1u);
        REQUIRE(decoder->resource_table().total_memory_bytes() == mem_before);
        REQUIRE(vk->live_vk_handle_count() == handles_before);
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
    REQUIRE(vk->validation_error_count() == 0ULL);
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

    // 1. Truncated outer packet header returns false, writes VK_ERROR_* reply, and poisons session.
    {
        auto neg_decoder = vk->create_wire_decoder(nullptr);
        REQUIRE(neg_decoder != nullptr);
        const std::array<uint8_t, 4> tiny = {1u, 2u, 3u, 4u};
        std::vector<uint8_t> reply;
        REQUIRE_FALSE(neg_decoder->dispatch_packet(tiny, reply));
        QivVkReplyHeader hdr{};
        REQUIRE(qiv::gfx::VkWireReader::open_reply(reply, hdr).has_value());
        REQUIRE(hdr.vk_result < 0);
        REQUIRE(neg_decoder->session_poisoned());
    }

    // 2. Unknown handle IDs return VK_ERROR_* cleanly and poison each offending session.
    {
        auto neg_decoder = vk->create_wire_decoder(nullptr);
        REQUIRE(neg_decoder != nullptr);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0xDEADFACEULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *neg_decoder, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, 1ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
        REQUIRE(neg_decoder->session_poisoned());
    }
    {
        auto neg_decoder = vk->create_wire_decoder(nullptr);
        REQUIRE(neg_decoder != nullptr);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0xDEADFACEULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *neg_decoder, w.finish_packet(QIV_VK_OP_vkDestroyBuffer, 2ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
        REQUIRE(neg_decoder->session_poisoned());
    }

    // 3. Out-of-range memory offset+size and uint64 overflow return VK_ERROR_* and poison session.
    auto alloc_small_mem = [](qiv::gfx::VulkanWireDecoder& d) -> uint64_t {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(1024ULL));
        REQUIRE(w.write_pod<uint32_t>(1u)); // HOST_VISIBLE | HOST_COHERENT
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            d, w.finish_packet(QIV_VK_OP_vkAllocateMemory, 3ULL), rr);
        REQUIRE(rhdr.vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };
    {
        auto neg_decoder = vk->create_wire_decoder(nullptr);
        REQUIRE(neg_decoder != nullptr);
        const uint64_t mem_id = alloc_small_mem(*neg_decoder);
        const std::array<uint8_t, 64> bytes{};
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(1000ULL)); // 1000 + 64 > 1024
        REQUIRE(w.write_bytes(bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *neg_decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 4ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
        REQUIRE(neg_decoder->session_poisoned());
    }
    {
        auto neg_decoder = vk->create_wire_decoder(nullptr);
        REQUIRE(neg_decoder != nullptr);
        const uint64_t mem_id = alloc_small_mem(*neg_decoder);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(std::numeric_limits<uint64_t>::max() - 16ULL));
        REQUIRE(w.write_pod<uint64_t>(64ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *neg_decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, 5ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
        REQUIRE(neg_decoder->session_poisoned());
    }

    // 4. Exceeding per-session mapped memory limit (512 MiB) returns VK_ERROR_OUT_OF_DEVICE_MEMORY (benign, not poisoned).
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(qiv::gfx::VulkanResourceTable::kMaxMappedMemoryBytes + 4096ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, 6ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        REQUIRE_FALSE(decoder->session_poisoned());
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
    REQUIRE(vk->validation_error_count() == 0ULL);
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
        const std::array<qiv::gfx::vk_wire::WireAttachmentDescription2, 1> atts = {{
            {0u, static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM), VK_SAMPLE_COUNT_1_BIT,
             VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
             VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
             0u, 0u, 0u},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription2>(atts));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_pod<uint32_t>(0u)); // viewMask
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        const std::array<qiv::gfx::vk_wire::WireAttachmentRef2, 1> colors2 = {
            qiv::gfx::vk_wire::WireAttachmentRef2{
                0u, static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL), 0u, 0u, 0u}};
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
    REQUIRE(vk->validation_error_count() == 0ULL);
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
    // must fail cleanly before binding entry 0 or modifying bind_count, and poison that session.
    {
        auto neg_dec = vk->create_wire_decoder(nullptr);
        REQUIRE(neg_dec != nullptr);
        auto neg_create_buf = [&](uint64_t size, uint32_t usage, uint64_t seq) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(usage));
            REQUIRE(w.write_pod<uint64_t>(size));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*neg_dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq), rr).vk_result == 0);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };
        auto neg_alloc_mem = [&](uint64_t size, uint32_t type_idx, uint64_t seq) {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(size));
            REQUIRE(w.write_pod<uint32_t>(type_idx));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*neg_dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq), rr).vk_result == 0);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };
        uint64_t bad_b1 = neg_create_buf(256ULL, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 7ULL);
        uint64_t bad_b2 = neg_create_buf(256ULL, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 8ULL);
        uint64_t bad_mem = neg_alloc_mem(offset2 + b2_sz, 0u, 9ULL);

        qiv::gfx::VkWireWriter w;
        const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> entries = {{
            {bad_b1, bad_mem, 0ULL},
            {bad_b2, bad_mem, offset2 + b2_sz}, // >= allocation_size
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(entries));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *neg_dec, w.finish_packet(QIV_VK_OP_vkBindBufferMemory2, 10ULL), rr);
        REQUIRE(rhdr.vk_result < 0);
        REQUIRE(neg_dec->session_poisoned());
        {
            std::lock_guard lock(neg_dec->resource_table().mutex());
            const auto* me = neg_dec->resource_table().find_memory(bad_mem);
            REQUIRE(me != nullptr);
            REQUIRE(me->bind_count == 0u);
        }
    }

    // Negative multi-entry vkBindImageMemory2 sharing incompatible host-visible memory on OPTIMAL images.
    {
        auto neg_dec = vk->create_wire_decoder(nullptr);
        REQUIRE(neg_dec != nullptr);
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
            REQUIRE(dispatch_and_open_reply(*neg_dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq), rr).vk_result == 0);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };
        const uint64_t img1 = create_opt_img(50ULL);
        const uint64_t img2 = create_opt_img(51ULL);
        qiv::gfx::VkWireWriter req_w;
        REQUIRE(req_w.write_pod<uint64_t>(img1));
        std::optional<qiv::gfx::VkWireReader> req_r;
        REQUIRE(dispatch_and_open_reply(*neg_dec, req_w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, 52ULL), req_r).vk_result == 0);
        uint64_t img_sz = 0ULL;
        uint64_t img_align = 1ULL;
        uint32_t guest_bits = 0u;
        REQUIRE(req_r->read_pod(img_sz));
        REQUIRE(req_r->read_pod(img_align));
        REQUIRE(req_r->read_pod(guest_bits));
        if ((guest_bits & 0x2u) == 0u) {
            const uint64_t align_step = std::max<uint64_t>(1ULL, img_align);
            const uint64_t img2_off = ((img_sz + align_step - 1ULL) / align_step) * align_step;
            qiv::gfx::VkWireWriter mw;
            REQUIRE(mw.write_pod<uint64_t>(img2_off + img_sz));
            REQUIRE(mw.write_pod<uint32_t>(1u));
            REQUIRE(mw.write_pod<uint32_t>(0u));
            REQUIRE(mw.write_pod<uint64_t>(0ULL));
            std::optional<qiv::gfx::VkWireReader> mrr;
            REQUIRE(dispatch_and_open_reply(*neg_dec, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, 53ULL), mrr).vk_result == 0);
            uint64_t hv_mem = 0ULL;
            REQUIRE(mrr->read_pod(hv_mem));
            qiv::gfx::VkWireWriter bm;
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> entries = {{
                {img1, hv_mem, 0ULL},
                {img2, hv_mem, img2_off},
            }};
            REQUIRE(bm.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(entries));
            std::optional<qiv::gfx::VkWireReader> bm_r;
            const auto rhdr = dispatch_and_open_reply(*neg_dec, bm.finish_packet(QIV_VK_OP_vkBindImageMemory2, 54ULL), bm_r);
            REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(neg_dec->session_poisoned());
        }
    }

    // 2. Mismatched vkUpdateDescriptorSets payload_kind and unknown descriptor_type (isolated per probe).
    auto create_ubo_dsl_and_set = [](qiv::gfx::VulkanWireDecoder& d, uint64_t& out_dsl, uint64_t& out_dset) {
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
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, 12ULL), rr).vk_result == 0);
            REQUIRE(rr->read_pod(out_dsl));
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
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, 13ULL), rr).vk_result == 0);
            REQUIRE(rr->read_pod(dpool_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dpool_id));
            const std::array<uint64_t, 1> dsls = {out_dsl};
            REQUIRE(w.write_array<uint64_t>(dsls));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, 14ULL), rr).vk_result == 0);
            auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            REQUIRE(ids->size() == 1u);
            out_dset = (*ids)[0];
        }
    };
    uint64_t dsl_id = 0ULL;
    uint64_t dset_id = 0ULL;
    create_ubo_dsl_and_set(*decoder, dsl_id, dset_id);
    (void)dset_id;
    {
        // UBO descriptor type paired with image payload_kind (0) -> must reject & poison.
        auto neg_dec = vk->create_wire_decoder(nullptr);
        uint64_t ndsl = 0ULL, ndset = 0ULL;
        create_ubo_dsl_and_set(*neg_dec, ndsl, ndset);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(ndset));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(0u)); // mismatched payload_kind (expected 1)
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{}));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(*neg_dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, 15ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(neg_dec->session_poisoned());
    }
    {
        // Unknown descriptor_type (0x7FFFFFFF) -> must reject & poison.
        auto neg_dec = vk->create_wire_decoder(nullptr);
        uint64_t ndsl = 0ULL, ndset = 0ULL;
        create_ubo_dsl_and_set(*neg_dec, ndsl, ndset);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(ndset));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0x7FFFFFFFu));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{0ULL, 0ULL, 256ULL}));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(*neg_dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, 16ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(neg_dec->session_poisoned());
    }

    // 3. Invalid template_type and zero dsl_id in vkCreateDescriptorUpdateTemplate.
    if ((caps.ext_bits & qiv::gfx::kVkExtDescriptorUpdateTemplate) != 0ULL) {
        auto send_bad_template = [&](uint32_t tmpl_type, bool use_valid_dsl, uint64_t seq) {
            auto neg_dec = vk->create_wire_decoder(nullptr);
            uint64_t target_dsl = 0ULL;
            if (use_valid_dsl) {
                uint64_t unused_set = 0ULL;
                create_ubo_dsl_and_set(*neg_dec, target_dsl, unused_set);
            }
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
                *neg_dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorUpdateTemplate, seq), rr);
            REQUIRE(rhdr.vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(neg_dec->session_poisoned());
        };
        send_bad_template(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR, true, 17ULL);
        send_bad_template(99u, true, 18ULL);
        send_bad_template(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, false, 19ULL);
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
            auto neg_dec = vk->create_wire_decoder(nullptr);
            uint64_t neg_pl = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
                REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
                std::optional<qiv::gfx::VkWireReader> rr;
                REQUIRE(dispatch_and_open_reply(*neg_dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, 1ULL), rr).vk_result == 0);
                REQUIRE(rr->read_pod(neg_pl));
            }
            uint64_t neg_cs = 0ULL;
            {
                const auto spv = make_minimal_compute_spirv();
                qiv::gfx::VkWireWriter w;
                REQUIRE(w.write_pod<uint32_t>(0u));
                REQUIRE(w.write_bytes(spv.data(), spv.size() * sizeof(uint32_t)));
                std::optional<qiv::gfx::VkWireReader> rr;
                REQUIRE(dispatch_and_open_reply(*neg_dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 2ULL), rr).vk_result == 0);
                REQUIRE(rr->read_pod(neg_cs));
            }
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(flags));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint64_t>(neg_cs));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(neg_pl));
            REQUIRE(w.write_pod<uint64_t>(base_pipe));
            REQUIRE(w.write_pod<int32_t>(base_idx));
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rhdr = dispatch_and_open_reply(
                *neg_dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq), rr);
            REQUIRE(rhdr.vk_result < 0);
            REQUIRE(neg_dec->session_poisoned());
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
    REQUIRE(vk->validation_error_count() == 0ULL);
    REQUIRE(vk->create_wire_decoder(nullptr) == nullptr);
    REQUIRE(vk->live_vk_handle_count() == 0u);
}

namespace {

std::vector<uint32_t> make_task5_compute_double_plus_seven_spirv() {
    // buf.values[gl_GlobalInvocationID.x] = buf.values[gl_GlobalInvocationID.x] * 2u + 7u;
    return {
        0x07230203u, 0x00010000u, 0x000D000Bu, 0x00000022u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
        0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0006000Fu, 0x00000005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Bu, 0x00060010u, 0x00000004u,
        0x00000011u, 0x00000001u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001C2u, 0x000A0004u,
        0x475F4C47u, 0x4C474F4Fu, 0x70635F45u, 0x74735F70u, 0x5F656C79u, 0x656E696Cu, 0x7269645Fu, 0x69746365u,
        0x00006576u, 0x00080004u, 0x475F4C47u, 0x4C474F4Fu, 0x6E695F45u, 0x64756C63u, 0x69645F65u, 0x74636572u,
        0x00657669u, 0x00040005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00030005u, 0x00000008u, 0x00786469u,
        0x00080005u, 0x0000000Bu, 0x475F6C67u, 0x61626F6Cu, 0x766E496Cu, 0x7461636Fu, 0x496E6F69u, 0x00000044u,
        0x00040005u, 0x00000011u, 0x61746144u, 0x00667542u, 0x00050006u, 0x00000011u, 0x00000000u, 0x756C6176u,
        0x00007365u, 0x00030005u, 0x00000013u, 0x00667562u, 0x00040047u, 0x0000000Bu, 0x0000000Bu, 0x0000001Cu,
        0x00040047u, 0x00000010u, 0x00000006u, 0x00000004u, 0x00030047u, 0x00000011u, 0x00000003u, 0x00050048u,
        0x00000011u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000013u, 0x00000021u, 0x00000000u,
        0x00040047u, 0x00000013u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000021u, 0x0000000Bu, 0x00000019u,
        0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u,
        0x00000000u, 0x00040020u, 0x00000007u, 0x00000007u, 0x00000006u, 0x00040017u, 0x00000009u, 0x00000006u,
        0x00000003u, 0x00040020u, 0x0000000Au, 0x00000001u, 0x00000009u, 0x0004003Bu, 0x0000000Au, 0x0000000Bu,
        0x00000001u, 0x0004002Bu, 0x00000006u, 0x0000000Cu, 0x00000000u, 0x00040020u, 0x0000000Du, 0x00000001u,
        0x00000006u, 0x0003001Du, 0x00000010u, 0x00000006u, 0x0003001Eu, 0x00000011u, 0x00000010u, 0x00040020u,
        0x00000012u, 0x00000002u, 0x00000011u, 0x0004003Bu, 0x00000012u, 0x00000013u, 0x00000002u, 0x00040015u,
        0x00000014u, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x00000014u, 0x00000015u, 0x00000000u, 0x00040020u,
        0x00000018u, 0x00000002u, 0x00000006u, 0x0004002Bu, 0x00000006u, 0x0000001Bu, 0x00000002u, 0x0004002Bu,
        0x00000006u, 0x0000001Du, 0x00000007u, 0x0004002Bu, 0x00000006u, 0x00000020u, 0x00000001u, 0x0006002Cu,
        0x00000009u, 0x00000021u, 0x00000020u, 0x00000020u, 0x00000020u, 0x00050036u, 0x00000002u, 0x00000004u,
        0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u, 0x0004003Bu, 0x00000007u, 0x00000008u, 0x00000007u,
        0x00050041u, 0x0000000Du, 0x0000000Eu, 0x0000000Bu, 0x0000000Cu, 0x0004003Du, 0x00000006u, 0x0000000Fu,
        0x0000000Eu, 0x0003003Eu, 0x00000008u, 0x0000000Fu, 0x0004003Du, 0x00000006u, 0x00000016u, 0x00000008u,
        0x0004003Du, 0x00000006u, 0x00000017u, 0x00000008u, 0x00060041u, 0x00000018u, 0x00000019u, 0x00000013u,
        0x00000015u, 0x00000017u, 0x0004003Du, 0x00000006u, 0x0000001Au, 0x00000019u, 0x00050084u, 0x00000006u,
        0x0000001Cu, 0x0000001Au, 0x0000001Bu, 0x00050080u, 0x00000006u, 0x0000001Eu, 0x0000001Cu, 0x0000001Du,
        0x00060041u, 0x00000018u, 0x0000001Fu, 0x00000013u, 0x00000015u, 0x00000016u, 0x0003003Eu, 0x0000001Fu,
        0x0000001Eu, 0x000100FDu, 0x00010038u,
    };
}

std::vector<uint32_t> make_task5_fullscreen_tri_vert_spirv() {
    return {
        0x07230203u, 0x00010000u, 0x000D000Bu, 0x00000030u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
        0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0008000Fu, 0x00000000u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Cu, 0x0000001Fu, 0x0000002Au,
        0x00030003u, 0x00000002u, 0x000001C2u, 0x000A0004u, 0x475F4C47u, 0x4C474F4Fu, 0x70635F45u, 0x74735F70u,
        0x5F656C79u, 0x656E696Cu, 0x7269645Fu, 0x69746365u, 0x00006576u, 0x00080004u, 0x475F4C47u, 0x4C474F4Fu,
        0x6E695F45u, 0x64756C63u, 0x69645F65u, 0x74636572u, 0x00657669u, 0x00040005u, 0x00000004u, 0x6E69616Du,
        0x00000000u, 0x00030005u, 0x00000009u, 0x00736F70u, 0x00060005u, 0x0000000Cu, 0x565F6C67u, 0x65747265u,
        0x646E4978u, 0x00007865u, 0x00060005u, 0x0000001Du, 0x505F6C67u, 0x65567265u, 0x78657472u, 0x00000000u,
        0x00060006u, 0x0000001Du, 0x00000000u, 0x505F6C67u, 0x7469736Fu, 0x006E6F69u, 0x00070006u, 0x0000001Du,
        0x00000001u, 0x505F6C67u, 0x746E696Fu, 0x657A6953u, 0x00000000u, 0x00070006u, 0x0000001Du, 0x00000002u,
        0x435F6C67u, 0x4470696Cu, 0x61747369u, 0x0065636Eu, 0x00070006u, 0x0000001Du, 0x00000003u, 0x435F6C67u,
        0x446C6C75u, 0x61747369u, 0x0065636Eu, 0x00030005u, 0x0000001Fu, 0x00000000u, 0x00040005u, 0x0000002Au,
        0x76755F76u, 0x00000000u, 0x00040047u, 0x0000000Cu, 0x0000000Bu, 0x0000002Au, 0x00030047u, 0x0000001Du,
        0x00000002u, 0x00050048u, 0x0000001Du, 0x00000000u, 0x0000000Bu, 0x00000000u, 0x00050048u, 0x0000001Du,
        0x00000001u, 0x0000000Bu, 0x00000001u, 0x00050048u, 0x0000001Du, 0x00000002u, 0x0000000Bu, 0x00000003u,
        0x00050048u, 0x0000001Du, 0x00000003u, 0x0000000Bu, 0x00000004u, 0x00040047u, 0x0000002Au, 0x0000001Eu,
        0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u,
        0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000002u, 0x00040020u, 0x00000008u, 0x00000007u,
        0x00000007u, 0x00040015u, 0x0000000Au, 0x00000020u, 0x00000001u, 0x00040020u, 0x0000000Bu, 0x00000001u,
        0x0000000Au, 0x0004003Bu, 0x0000000Bu, 0x0000000Cu, 0x00000001u, 0x0004002Bu, 0x0000000Au, 0x0000000Eu,
        0x00000001u, 0x00020014u, 0x0000000Fu, 0x0004002Bu, 0x00000006u, 0x00000011u, 0x40400000u, 0x0004002Bu,
        0x00000006u, 0x00000012u, 0xBF800000u, 0x0004002Bu, 0x0000000Au, 0x00000015u, 0x00000002u, 0x00040017u,
        0x00000019u, 0x00000006u, 0x00000004u, 0x00040015u, 0x0000001Au, 0x00000020u, 0x00000000u, 0x0004002Bu,
        0x0000001Au, 0x0000001Bu, 0x00000001u, 0x0004001Cu, 0x0000001Cu, 0x00000006u, 0x0000001Bu, 0x0006001Eu,
        0x0000001Du, 0x00000019u, 0x00000006u, 0x0000001Cu, 0x0000001Cu, 0x00040020u, 0x0000001Eu, 0x00000003u,
        0x0000001Du, 0x0004003Bu, 0x0000001Eu, 0x0000001Fu, 0x00000003u, 0x0004002Bu, 0x0000000Au, 0x00000020u,
        0x00000000u, 0x0004002Bu, 0x00000006u, 0x00000022u, 0x00000000u, 0x0004002Bu, 0x00000006u, 0x00000023u,
        0x3F800000u, 0x00040020u, 0x00000027u, 0x00000003u, 0x00000019u, 0x00040020u, 0x00000029u, 0x00000003u,
        0x00000007u, 0x0004003Bu, 0x00000029u, 0x0000002Au, 0x00000003u, 0x0004002Bu, 0x00000006u, 0x0000002Cu,
        0x3F000000u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u,
        0x0004003Bu, 0x00000008u, 0x00000009u, 0x00000007u, 0x0004003Du, 0x0000000Au, 0x0000000Du, 0x0000000Cu,
        0x000500AAu, 0x0000000Fu, 0x00000010u, 0x0000000Du, 0x0000000Eu, 0x000600A9u, 0x00000006u, 0x00000013u,
        0x00000010u, 0x00000011u, 0x00000012u, 0x0004003Du, 0x0000000Au, 0x00000014u, 0x0000000Cu, 0x000500AAu,
        0x0000000Fu, 0x00000016u, 0x00000014u, 0x00000015u, 0x000600A9u, 0x00000006u, 0x00000017u, 0x00000016u,
        0x00000011u, 0x00000012u, 0x00050050u, 0x00000007u, 0x00000018u, 0x00000013u, 0x00000017u, 0x0003003Eu,
        0x00000009u, 0x00000018u, 0x0004003Du, 0x00000007u, 0x00000021u, 0x00000009u, 0x00050051u, 0x00000006u,
        0x00000024u, 0x00000021u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000025u, 0x00000021u, 0x00000001u,
        0x00070050u, 0x00000019u, 0x00000026u, 0x00000024u, 0x00000025u, 0x00000022u, 0x00000023u, 0x00050041u,
        0x00000027u, 0x00000028u, 0x0000001Fu, 0x00000020u, 0x0003003Eu, 0x00000028u, 0x00000026u, 0x0004003Du,
        0x00000007u, 0x0000002Bu, 0x00000009u, 0x0005008Eu, 0x00000007u, 0x0000002Du, 0x0000002Bu, 0x0000002Cu,
        0x00050050u, 0x00000007u, 0x0000002Eu, 0x0000002Cu, 0x0000002Cu, 0x00050081u, 0x00000007u, 0x0000002Fu,
        0x0000002Du, 0x0000002Eu, 0x0003003Eu, 0x0000002Au, 0x0000002Fu, 0x000100FDu, 0x00010038u,
    };
}

std::vector<uint32_t> make_task5_textured_frag_spirv() {
    // o_color = vec4(texture(u_eac, v_uv).r, texture(u_astc, v_uv).g, texture(u_astc, v_uv).b, 1.0);
    return {
        0x07230203u, 0x00010000u, 0x000D000Bu, 0x00000028u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
        0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0007000Fu, 0x00000004u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00000011u, 0x0000001Eu, 0x00030010u,
        0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001C2u, 0x000A0004u, 0x475F4C47u, 0x4C474F4Fu,
        0x70635F45u, 0x74735F70u, 0x5F656C79u, 0x656E696Cu, 0x7269645Fu, 0x69746365u, 0x00006576u, 0x00080004u,
        0x475F4C47u, 0x4C474F4Fu, 0x6E695F45u, 0x64756C63u, 0x69645F65u, 0x74636572u, 0x00657669u, 0x00040005u,
        0x00000004u, 0x6E69616Du, 0x00000000u, 0x00030005u, 0x00000009u, 0x00000061u, 0x00040005u, 0x0000000Du,
        0x73615F75u, 0x00006374u, 0x00040005u, 0x00000011u, 0x76755F76u, 0x00000000u, 0x00030005u, 0x00000015u,
        0x00000065u, 0x00040005u, 0x00000016u, 0x61655F75u, 0x00000063u, 0x00040005u, 0x0000001Eu, 0x6F635F6Fu,
        0x00726F6Cu, 0x00040047u, 0x0000000Du, 0x00000021u, 0x00000000u, 0x00040047u, 0x0000000Du, 0x00000022u,
        0x00000000u, 0x00040047u, 0x00000011u, 0x0000001Eu, 0x00000000u, 0x00040047u, 0x00000016u, 0x00000021u,
        0x00000001u, 0x00040047u, 0x00000016u, 0x00000022u, 0x00000000u, 0x00040047u, 0x0000001Eu, 0x0000001Eu,
        0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u,
        0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040020u, 0x00000008u, 0x00000007u,
        0x00000007u, 0x00090019u, 0x0000000Au, 0x00000006u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u,
        0x00000001u, 0x00000000u, 0x0003001Bu, 0x0000000Bu, 0x0000000Au, 0x00040020u, 0x0000000Cu, 0x00000000u,
        0x0000000Bu, 0x0004003Bu, 0x0000000Cu, 0x0000000Du, 0x00000000u, 0x00040017u, 0x0000000Fu, 0x00000006u,
        0x00000002u, 0x00040020u, 0x00000010u, 0x00000001u, 0x0000000Fu, 0x0004003Bu, 0x00000010u, 0x00000011u,
        0x00000001u, 0x00040020u, 0x00000014u, 0x00000007u, 0x00000006u, 0x0004003Bu, 0x0000000Cu, 0x00000016u,
        0x00000000u, 0x00040015u, 0x0000001Au, 0x00000020u, 0x00000000u, 0x0004002Bu, 0x0000001Au, 0x0000001Bu,
        0x00000000u, 0x00040020u, 0x0000001Du, 0x00000003u, 0x00000007u, 0x0004003Bu, 0x0000001Du, 0x0000001Eu,
        0x00000003u, 0x0004002Bu, 0x0000001Au, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x0000001Au, 0x00000023u,
        0x00000002u, 0x0004002Bu, 0x00000006u, 0x00000026u, 0x3F800000u, 0x00050036u, 0x00000002u, 0x00000004u,
        0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u, 0x0004003Bu, 0x00000008u, 0x00000009u, 0x00000007u,
        0x0004003Bu, 0x00000014u, 0x00000015u, 0x00000007u, 0x0004003Du, 0x0000000Bu, 0x0000000Eu, 0x0000000Du,
        0x0004003Du, 0x0000000Fu, 0x00000012u, 0x00000011u, 0x00050057u, 0x00000007u, 0x00000013u, 0x0000000Eu,
        0x00000012u, 0x0003003Eu, 0x00000009u, 0x00000013u, 0x0004003Du, 0x0000000Bu, 0x00000017u, 0x00000016u,
        0x0004003Du, 0x0000000Fu, 0x00000018u, 0x00000011u, 0x00050057u, 0x00000007u, 0x00000019u, 0x00000017u,
        0x00000018u, 0x00050051u, 0x00000006u, 0x0000001Cu, 0x00000019u, 0x00000000u, 0x0003003Eu, 0x00000015u,
        0x0000001Cu, 0x0004003Du, 0x00000006u, 0x0000001Fu, 0x00000015u, 0x00050041u, 0x00000014u, 0x00000021u,
        0x00000009u, 0x00000020u, 0x0004003Du, 0x00000006u, 0x00000022u, 0x00000021u, 0x00050041u, 0x00000014u,
        0x00000024u, 0x00000009u, 0x00000023u, 0x0004003Du, 0x00000006u, 0x00000025u, 0x00000024u, 0x00070050u,
        0x00000007u, 0x00000027u, 0x0000001Fu, 0x00000022u, 0x00000025u, 0x00000026u, 0x0003003Eu, 0x0000001Eu,
        0x00000027u, 0x000100FDu, 0x00010038u,
    };
}

std::array<uint8_t, 16> make_task5_astc_void_extent_block(
    uint8_t r8,
    uint8_t g8,
    uint8_t b8,
    uint8_t a8) noexcept {
    std::array<uint8_t, 16> blk{};
    blk[0] = 0xFCu;
    blk[1] = 0xFDu;
    for (size_t i = 2u; i < 8u; ++i) {
        blk[i] = 0xFFu;
    }
    auto u8_to_u16 = [](uint8_t v) noexcept -> uint16_t {
        return static_cast<uint16_t>((static_cast<uint16_t>(v) << 8) | v);
    };
    const uint16_t r16 = u8_to_u16(r8);
    const uint16_t g16 = u8_to_u16(g8);
    const uint16_t b16 = u8_to_u16(b8);
    const uint16_t a16 = u8_to_u16(a8);
    blk[8]  = static_cast<uint8_t>(r16 & 0xFFu); blk[9]  = static_cast<uint8_t>(r16 >> 8);
    blk[10] = static_cast<uint8_t>(g16 & 0xFFu); blk[11] = static_cast<uint8_t>(g16 >> 8);
    blk[12] = static_cast<uint8_t>(b16 & 0xFFu); blk[13] = static_cast<uint8_t>(b16 >> 8);
    blk[14] = static_cast<uint8_t>(a16 & 0xFFu); blk[15] = static_cast<uint8_t>(a16 >> 8);
    return blk;
}

std::array<uint8_t, 8> make_task5_eac_r11_solid_block(uint8_t base_byte) noexcept {
    const uint64_t word = static_cast<uint64_t>(base_byte) << 56u;
    std::array<uint8_t, 8> blk{};
    for (size_t i = 0u; i < 8u; ++i) {
        blk[i] = static_cast<uint8_t>((word >> (56u - i * 8u)) & 0xFFu);
    }
    return blk;
}

void write_cmd_blob_packet(
    qiv::gfx::VkWireWriter& out,
    uint64_t cmd_buf_id,
    uint32_t begin_flags,
    uint32_t cmd_count,
    const qiv::gfx::VkWireWriter& cmd_stream) {
    REQUIRE(out.write_pod<uint64_t>(cmd_buf_id));
    REQUIRE(out.write_pod<uint32_t>(begin_flags));
    REQUIRE(out.write_pod<uint32_t>(0u)); // has_inheritance = 0
    REQUIRE(out.write_pod<uint32_t>(cmd_count));
    REQUIRE(out.write_bytes(cmd_stream.bytes()));
}

} // namespace

TEST_CASE("VulkanWireDecoder replays compute & dynamic-rendering graphics with 13x17 ASTC/EAC transcoding and async DXGI swapchain present", "[phase7a][vk][pipeline][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Task 5 Pipeline Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);
    const auto& caps = vk->host_caps();
    REQUIRE(vk->vk_submissions_count() == 0ULL);
    REQUIRE(vk->vk_active_sessions_count() == 0u);

    auto decoder = vk->create_wire_decoder(angle.get());
    REQUIRE(decoder != nullptr);

    uint64_t seq = 1ULL;
    auto create_buf = [&](uint64_t size, uint32_t usage) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(usage));
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };
    auto alloc_mem = [&](uint64_t size, uint32_t guest_type, uint32_t ded_type, uint64_t ded_handle) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(guest_type));
        REQUIRE(w.write_pod<uint32_t>(ded_type));
        REQUIRE(w.write_pod<uint64_t>(ded_handle));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };
    auto create_shader = [&](const std::vector<uint32_t>& words) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(words.data(), words.size() * sizeof(uint32_t)));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };

    // Command pool & primary command buffers
    uint64_t cpool_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(cpool_id));
    }
    std::vector<uint64_t> cbs;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(cpool_id));
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(w.write_pod<uint32_t>(3u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result == 0);
        auto ids = rr->read_array<uint64_t>(8u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 3u);
        cbs = std::move(*ids);
    }

    // ------------------------------------------------------------------------
    // Part 1: Compute shader round-trip (buf[i] = buf[i] * 2 + 7)
    // ------------------------------------------------------------------------
    {
        constexpr uint32_t kElemCount = 256u;
        constexpr uint64_t kBufBytes = kElemCount * sizeof(uint32_t);
        const uint64_t ssbo_id = create_buf(kBufBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        const uint64_t ssbo_mem_id = alloc_mem(kBufBytes, 1u, 1u, ssbo_id);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(ssbo_id));
            REQUIRE(w.write_pod<uint64_t>(ssbo_mem_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result == 0);
        }
        std::vector<uint32_t> input_vals(kElemCount);
        for (uint32_t i = 0u; i < kElemCount; ++i) {
            input_vals[i] = i + 1u;
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(ssbo_mem_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_bytes(input_vals.data(), kBufBytes));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), rr).vk_result == 0);
        }

        const uint64_t cs_id = create_shader(make_task5_compute_double_plus_seven_spirv());
        uint64_t dsl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result == 0);
            REQUIRE(rr->read_pod(dsl_id));
        }
        uint64_t pipe_layout_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<uint64_t, 1> dsls = {dsl_id};
            REQUIRE(w.write_array<uint64_t>(dsls));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result == 0);
            REQUIRE(rr->read_pod(pipe_layout_id));
        }
        uint64_t dpool_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u},
            }};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result == 0);
            REQUIRE(rr->read_pod(dpool_id));
        }
        uint64_t dset_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(dpool_id));
            const std::array<uint64_t, 1> dsls = {dsl_id};
            REQUIRE(w.write_array<uint64_t>(dsls));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result == 0);
            auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            dset_id = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(dset_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{ssbo_id, 0ULL, kBufBytes}));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rr).vk_result == 0);
        }
        uint64_t cpipe_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint64_t>(cs_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(pipe_layout_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr).vk_result == 0);
            auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            cpipe_id = (*ids)[0];
        }

        // Record compute command buffer via QIV_VK_OP_QIV_CMD_BUFFER_BLOB
        {
            qiv::gfx::VkWireWriter stream(false);
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindPipeline));
            REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE));
            REQUIRE(stream.write_pod<uint64_t>(cpipe_id));

            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindDescriptorSets));
            REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE));
            REQUIRE(stream.write_pod<uint64_t>(pipe_layout_id));
            REQUIRE(stream.write_pod<uint32_t>(0u));
            const std::array<uint64_t, 1> sets = {dset_id};
            REQUIRE(stream.write_array<uint64_t>(sets));
            REQUIRE(stream.write_pod<uint64_t>(0ULL)); // 0 dynamic offsets

            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdDispatch));
            REQUIRE(stream.write_pod(QivVkPodCmdDispatch{kElemCount, 1u, 1u}));

            qiv::gfx::VkWireWriter bw;
            write_cmd_blob_packet(
                bw, cbs[0], VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, 3u, stream);
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result == 0);
        }

        uint64_t fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateFence, seq++), rr).vk_result == 0);
            REQUIRE(rr->read_pod(fence_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u)); // submitCount
            REQUIRE(w.write_pod<uint64_t>(fence_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 wait semaphores
            REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 wait stages
            const std::array<uint64_t, 1> sub_cbs = {cbs[0]};
            REQUIRE(w.write_array<uint64_t>(sub_cbs));
            REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 signal semaphores
            REQUIRE(w.write_pod<uint8_t>(0u));    // no timeline values
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == 0);
        }
        REQUIRE(vk->vk_submissions_count() >= 1ULL);
        {
            qiv::gfx::VkWireWriter w;
            const std::array<uint64_t, 1> fids = {fence_id};
            REQUIRE(w.write_array<uint64_t>(fids));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(2000ULL * 1000ULL * 1000ULL));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), rr).vk_result == 0);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(ssbo_mem_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(kBufBytes));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rr).vk_result == 0);
            std::span<const uint8_t> dl;
            REQUIRE(rr->read_bytes(dl));
            REQUIRE(dl.size() == kBufBytes);
            std::vector<uint32_t> out_vals(kElemCount);
            std::memcpy(out_vals.data(), dl.data(), kBufBytes);
            for (uint32_t i = 0u; i < kElemCount; ++i) {
                REQUIRE(out_vals[i] == (i + 1u) * 2u + 7u);
            }
        }
    }

    // ------------------------------------------------------------------------
    // Part 2: Graphics + Dynamic Rendering (or RP fallback) + Sync2 + 13x17 ASTC 4x4 & EAC R11 + Swapchain Present
    // ------------------------------------------------------------------------
    constexpr uint32_t kFbW = 256u;
    constexpr uint32_t kFbH = 256u;
    qiv::gfx::ColorBufferToken angle_cb_tok{};
    const uint32_t angle_cb_id = angle->create_color_buffer(kFbW, kFbH, 0x1908u /* GL_RGBA */, 0ULL, {}, 0u, &angle_cb_tok);
    REQUIRE(angle_cb_id != 0u);

    uint64_t sc_img_id = 0ULL;
    uint64_t sc_view_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(angle_cb_id));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(angle_cb_tok.bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, seq++), rr).vk_result == 0);
        uint32_t ow = 0u;
        uint32_t oh = 0u;
        REQUIRE(rr->read_pod(sc_img_id));
        REQUIRE(rr->read_pod(ow));
        REQUIRE(rr->read_pod(oh));
        REQUIRE(ow == kFbW);
        REQUIRE(oh == kFbH);

        qiv::gfx::VkWireWriter vw;
        REQUIRE(vw.write_pod<uint32_t>(0u));
        REQUIRE(vw.write_pod<uint64_t>(sc_img_id));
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
        REQUIRE(dispatch_and_open_reply(*decoder, vw.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), vrr).vk_result == 0);
        REQUIRE(vrr->read_pod(sc_view_id));
    }

    auto create_compressed_tex = [&](uint32_t vk_fmt, uint32_t w, uint32_t h, uint64_t& out_img, uint64_t& out_view) {
        qiv::gfx::VkWireWriter cw;
        REQUIRE(cw.write_pod<uint32_t>(0u));
        REQUIRE(cw.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
        REQUIRE(cw.write_pod<uint32_t>(vk_fmt));
        REQUIRE(cw.write_pod<uint32_t>(w));
        REQUIRE(cw.write_pod<uint32_t>(h));
        REQUIRE(cw.write_pod<uint32_t>(1u));
        REQUIRE(cw.write_pod<uint32_t>(1u));
        REQUIRE(cw.write_pod<uint32_t>(1u));
        REQUIRE(cw.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(cw.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
        REQUIRE(cw.write_pod<uint32_t>(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        REQUIRE(cw.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(cw.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
        REQUIRE(cw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> crr;
        REQUIRE(dispatch_and_open_reply(*decoder, cw.finish_packet(QIV_VK_OP_vkCreateImage, seq++), crr).vk_result == 0);
        REQUIRE(crr->read_pod(out_img));

        qiv::gfx::VkWireWriter mr;
        REQUIRE(mr.write_pod<uint64_t>(out_img));
        std::optional<qiv::gfx::VkWireReader> mrr;
        REQUIRE(dispatch_and_open_reply(*decoder, mr.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), mrr).vk_result == 0);
        uint64_t msz = 0ULL;
        REQUIRE(mrr->read_pod(msz));

        const uint64_t mem_id = alloc_mem(msz, 0u, 2u, out_img);
        qiv::gfx::VkWireWriter bw;
        REQUIRE(bw.write_pod<uint64_t>(out_img));
        REQUIRE(bw.write_pod<uint64_t>(mem_id));
        REQUIRE(bw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> brr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), brr).vk_result == 0);

        qiv::gfx::VkWireWriter vw;
        REQUIRE(vw.write_pod<uint32_t>(0u));
        REQUIRE(vw.write_pod<uint64_t>(out_img));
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
        REQUIRE(dispatch_and_open_reply(*decoder, vw.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), vrr).vk_result == 0);
        REQUIRE(vrr->read_pod(out_view));
    };

    // Review Focus #4: 13x17 non-multiple-of-4 ASTC 4x4 + EAC R11 textures (4x5 = 20 blocks each)
    constexpr uint32_t kTexW = 13u;
    constexpr uint32_t kTexH = 17u;
    uint64_t astc_img_id = 0ULL;
    uint64_t astc_view_id = 0ULL;
    uint64_t eac_img_id = 0ULL;
    uint64_t eac_view_id = 0ULL;
    create_compressed_tex(VK_FORMAT_ASTC_4x4_UNORM_BLOCK, kTexW, kTexH, astc_img_id, astc_view_id);
    create_compressed_tex(VK_FORMAT_EAC_R11_UNORM_BLOCK, kTexW, kTexH, eac_img_id, eac_view_id);

    const uint64_t stg_buf_id = create_buf(4096ULL, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    const uint64_t stg_mem_id = alloc_mem(4096ULL, 1u, 1u, stg_buf_id);
    {
        qiv::gfx::VkWireWriter bw;
        REQUIRE(bw.write_pod<uint64_t>(stg_buf_id));
        REQUIRE(bw.write_pod<uint64_t>(stg_mem_id));
        REQUIRE(bw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> brr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), brr).vk_result == 0);
    }
    {
        std::vector<uint8_t> staging_payload(1024u, 0u);
        const auto astc_blk = make_task5_astc_void_extent_block(20u, 220u, 160u, 255u);
        for (size_t b = 0u; b < 20u; ++b) {
            std::memcpy(staging_payload.data() + b * 16u, astc_blk.data(), 16u);
        }
        const auto eac_blk = make_task5_eac_r11_solid_block(192u);
        for (size_t b = 0u; b < 20u; ++b) {
            std::memcpy(staging_payload.data() + 512u + b * 8u, eac_blk.data(), 8u);
        }
        qiv::gfx::VkWireWriter uw;
        REQUIRE(uw.write_pod<uint64_t>(stg_mem_id));
        REQUIRE(uw.write_pod<uint64_t>(0ULL));
        REQUIRE(uw.write_bytes(staging_payload));
        std::optional<qiv::gfx::VkWireReader> urr;
        REQUIRE(dispatch_and_open_reply(*decoder, uw.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), urr).vk_result == 0);
    }

    uint64_t sampler_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_FILTER_LINEAR));
        REQUIRE(w.write_pod<uint32_t>(VK_FILTER_LINEAR));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLER_MIPMAP_MODE_NEAREST));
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
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateSampler, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(sampler_id));
    }

    uint64_t gdsl_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(2u));
        for (uint32_t b = 0u; b < 2u; ++b) {
            REQUIRE(w.write_pod<uint32_t>(b));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
        }
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(gdsl_id));
    }
    uint64_t gpipe_layout_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<uint64_t, 1> dsls = {gdsl_id};
        REQUIRE(w.write_array<uint64_t>(dsls));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(gpipe_layout_id));
    }
    uint64_t gdpool_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2u},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(gdpool_id));
    }
    uint64_t gdset_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(gdpool_id));
        const std::array<uint64_t, 1> dsls = {gdsl_id};
        REQUIRE(w.write_array<uint64_t>(dsls));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result == 0);
        auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        gdset_id = (*ids)[0];
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(2u));
        REQUIRE(w.write_pod<uint64_t>(gdset_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{
            sampler_id, astc_view_id, static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL), 0u}));

        REQUIRE(w.write_pod<uint64_t>(gdset_id));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorImageInfo{
            sampler_id, eac_view_id, static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL), 0u}));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rr).vk_result == 0);
    }

    const bool use_dyn_rendering = (caps.ext_bits & qiv::gfx::kVkExtDynamicRendering) != 0ULL;
    const bool use_sync2 = (caps.ext_bits & qiv::gfx::kVkExtSynchronization2) != 0ULL;
    const bool use_copy2 = (caps.ext_bits & qiv::gfx::kVkExtCopyCommands2) != 0ULL;
    const bool use_eds = (caps.ext_bits & qiv::gfx::kVkExtExtendedDynamicState) != 0ULL;

    uint64_t fallback_rp_id = 0ULL;
    uint64_t fallback_fb_id = 0ULL;
    if (!use_dyn_rendering) {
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
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        const std::array<qiv::gfx::vk_wire::WireAttachmentRef, 1> colors = {
            qiv::gfx::vk_wire::WireAttachmentRef{0u, static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)}};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(colors));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{}));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(fallback_rp_id));

        qiv::gfx::VkWireWriter fbw;
        REQUIRE(fbw.write_pod<uint32_t>(0u));
        REQUIRE(fbw.write_pod<uint64_t>(fallback_rp_id));
        REQUIRE(fbw.write_pod<uint32_t>(kFbW));
        REQUIRE(fbw.write_pod<uint32_t>(kFbH));
        REQUIRE(fbw.write_pod<uint32_t>(1u));
        const std::array<uint64_t, 1> views = {sc_view_id};
        REQUIRE(fbw.write_array<uint64_t>(views));
        std::optional<qiv::gfx::VkWireReader> fbrr;
        REQUIRE(dispatch_and_open_reply(*decoder, fbw.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), fbrr).vk_result == 0);
        REQUIRE(fbrr->read_pod(fallback_fb_id));
    }

    const uint64_t vs_id = create_shader(make_task5_fullscreen_tri_vert_spirv());
    const uint64_t fs_id = create_shader(make_task5_textured_frag_spirv());
    uint64_t gpipe_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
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

        REQUIRE(w.write_pod<uint8_t>(1u)); // VertexInput
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint8_t>(1u)); // InputAssembly
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint8_t>(0u)); // Tessellation
        REQUIRE(w.write_pod<uint8_t>(1u)); // Viewport
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint8_t>(1u)); // Rasterization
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
        REQUIRE(w.write_pod<uint8_t>(1u)); // Multisample
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<float>(1.0f));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint8_t>(0u)); // DepthStencil
        REQUIRE(w.write_pod<uint8_t>(1u)); // ColorBlend
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_LOGIC_OP_COPY));
        const std::array<float, 4> bc = {0.0f, 0.0f, 0.0f, 0.0f};
        REQUIRE(w.write_pod(bc));
        const std::array<qiv::gfx::vk_wire::WireColorBlendAttachment, 1> cba = {{
            {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0xFu},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireColorBlendAttachment>(cba));
        REQUIRE(w.write_pod<uint8_t>(1u)); // DynamicState
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::vector<uint32_t> dyn = {
            static_cast<uint32_t>(VK_DYNAMIC_STATE_VIEWPORT),
            static_cast<uint32_t>(VK_DYNAMIC_STATE_SCISSOR),
        };
        if (use_eds) {
            dyn.push_back(static_cast<uint32_t>(VK_DYNAMIC_STATE_CULL_MODE));
            dyn.push_back(static_cast<uint32_t>(VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY));
        }
        REQUIRE(w.write_array<uint32_t>(dyn));
        REQUIRE(w.write_pod<uint64_t>(gpipe_layout_id));
        REQUIRE(w.write_pod<uint64_t>(use_dyn_rendering ? 0ULL : fallback_rp_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(-1));
        REQUIRE(w.write_pod<uint8_t>(use_dyn_rendering ? 1u : 0u));
        if (use_dyn_rendering) {
            REQUIRE(w.write_pod<uint32_t>(0u));
            const std::array<uint32_t, 1> fmts = {static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM)};
            REQUIRE(w.write_array<uint32_t>(fmts));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_UNDEFINED));
        }
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr).vk_result == 0);
        auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        gpipe_id = (*ids)[0];
    }

    auto emit_image_barrier = [&](
                                  qiv::gfx::VkWireWriter& stream,
                                  uint32_t& cmd_count,
                                  uint64_t img_id,
                                  uint32_t old_layout,
                                  uint32_t new_layout,
                                  uint64_t src_stage,
                                  uint64_t src_access,
                                  uint64_t dst_stage,
                                  uint64_t dst_access) {
        if (use_sync2) {
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier2));
            REQUIRE(stream.write_pod<uint32_t>(0u)); // dependencyFlags
            REQUIRE(stream.write_pod<uint64_t>(0ULL)); // 0 mem barriers
            REQUIRE(stream.write_pod<uint64_t>(0ULL)); // 0 buf barriers
            const std::array<qiv::gfx::vk_wire::WireImageMemoryBarrier2, 1> imbs = {{
                {src_stage, src_access, dst_stage, dst_access,
                 old_layout, new_layout, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                 img_id, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u}, 0u},
            }};
            REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireImageMemoryBarrier2>(imbs));
        } else {
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier));
            REQUIRE(stream.write_pod<uint32_t>(static_cast<uint32_t>(src_stage)));
            REQUIRE(stream.write_pod<uint32_t>(static_cast<uint32_t>(dst_stage)));
            REQUIRE(stream.write_pod<uint32_t>(0u));
            REQUIRE(stream.write_pod<uint64_t>(0ULL));
            REQUIRE(stream.write_pod<uint64_t>(0ULL));
            const std::array<qiv::gfx::vk_wire::WireImageMemoryBarrier, 1> imbs = {{
                {static_cast<uint32_t>(src_access), static_cast<uint32_t>(dst_access),
                 old_layout, new_layout, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                 img_id, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u}, 0u},
            }};
            REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireImageMemoryBarrier>(imbs));
        }
        ++cmd_count;
    };

    // Record graphics + compressed texture transcode + present command buffer
    {
        qiv::gfx::VkWireWriter stream(false);
        uint32_t cmd_count = 0u;

        emit_image_barrier(
            stream, cmd_count, astc_img_id,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0ULL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        emit_image_barrier(
            stream, cmd_count, eac_img_id,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0ULL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        // ASTC 4x4 13x17 upload via vkCmdCopyBufferToImage
        {
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage));
            REQUIRE(stream.write_pod<uint64_t>(stg_buf_id));
            REQUIRE(stream.write_pod<uint64_t>(astc_img_id));
            REQUIRE(stream.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
            const std::array<qiv::gfx::vk_wire::WireBufferImageCopy, 1> regions = {{
                {0ULL, 0u, 0u, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {kTexW, kTexH, 1u}},
            }};
            REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regions));
            ++cmd_count;
        }
        // EAC R11 13x17 upload via vkCmdCopyBufferToImage2 (or v1 fallback)
        {
            REQUIRE(stream.write_pod<uint32_t>(
                use_copy2 ? QIV_VK_OP_vkCmdCopyBufferToImage2 : QIV_VK_OP_vkCmdCopyBufferToImage));
            REQUIRE(stream.write_pod<uint64_t>(stg_buf_id));
            REQUIRE(stream.write_pod<uint64_t>(eac_img_id));
            REQUIRE(stream.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
            const std::array<qiv::gfx::vk_wire::WireBufferImageCopy, 1> regions = {{
                {512ULL, 0u, 0u, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {kTexW, kTexH, 1u}},
            }};
            REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regions));
            ++cmd_count;
        }

        emit_image_barrier(
            stream, cmd_count, astc_img_id,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        emit_image_barrier(
            stream, cmd_count, eac_img_id,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        if (use_dyn_rendering) {
            emit_image_barrier(
                stream, cmd_count, sc_img_id,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0ULL,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

            qiv::gfx::vk_wire::WireRenderingAttachment att{};
            att.image_view_id = sc_view_id;
            att.image_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            att.load_op = VK_ATTACHMENT_LOAD_OP_CLEAR;
            att.store_op = VK_ATTACHMENT_STORE_OP_STORE;
            const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            std::memcpy(att.clear_value.words, black, sizeof(black));

            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdBeginRendering));
            REQUIRE(stream.write_pod<uint32_t>(0u));
            REQUIRE(stream.write_pod(qiv::gfx::vk_wire::WireRect2D{0, 0, kFbW, kFbH}));
            REQUIRE(stream.write_pod<uint32_t>(1u));
            REQUIRE(stream.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireRenderingAttachment, 1> colors = {att};
            REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireRenderingAttachment>(colors));
            REQUIRE(stream.write_pod<uint8_t>(0u));
            REQUIRE(stream.write_pod<uint8_t>(0u));
            ++cmd_count;
        } else {
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdBeginRenderPass));
            REQUIRE(stream.write_pod<uint64_t>(fallback_rp_id));
            REQUIRE(stream.write_pod<uint64_t>(fallback_fb_id));
            REQUIRE(stream.write_pod(qiv::gfx::vk_wire::WireRect2D{0, 0, kFbW, kFbH}));
            REQUIRE(stream.write_pod<uint32_t>(VK_SUBPASS_CONTENTS_INLINE));
            qiv::gfx::vk_wire::WireClearValue cv{};
            const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            std::memcpy(cv.words, black, sizeof(black));
            const std::array<qiv::gfx::vk_wire::WireClearValue, 1> cvs = {cv};
            REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireClearValue>(cvs));
            ++cmd_count;
        }

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindPipeline));
        REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(stream.write_pod<uint64_t>(gpipe_id));
        ++cmd_count;

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetViewport));
        REQUIRE(stream.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireViewport, 1> vps = {{
            {0.0f, 0.0f, static_cast<float>(kFbW), static_cast<float>(kFbH), 0.0f, 1.0f},
        }};
        REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireViewport>(vps));
        ++cmd_count;

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetScissor));
        REQUIRE(stream.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireRect2D, 1> scs = {{
            {0, 0, kFbW, kFbH},
        }};
        REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireRect2D>(scs));
        ++cmd_count;

        if (use_eds) {
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetCullMode));
            REQUIRE(stream.write_pod(QivVkPodCmdSetCullMode{VK_CULL_MODE_NONE}));
            ++cmd_count;
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetPrimitiveTopology));
            REQUIRE(stream.write_pod(QivVkPodCmdSetPrimitiveTopology{VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST}));
            ++cmd_count;
        }

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindDescriptorSets));
        REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(stream.write_pod<uint64_t>(gpipe_layout_id));
        REQUIRE(stream.write_pod<uint32_t>(0u));
        const std::array<uint64_t, 1> gsets = {gdset_id};
        REQUIRE(stream.write_array<uint64_t>(gsets));
        REQUIRE(stream.write_pod<uint64_t>(0ULL));
        ++cmd_count;

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdDraw));
        REQUIRE(stream.write_pod(QivVkPodCmdDraw{3u, 1u, 0u, 0u}));
        ++cmd_count;

        if (use_dyn_rendering) {
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdEndRendering));
            ++cmd_count;

            emit_image_barrier(
                stream, cmd_count, sc_img_id,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0ULL);
        } else {
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdEndRenderPass));
            ++cmd_count;
        }

        qiv::gfx::VkWireWriter bw;
        write_cmd_blob_packet(
            bw, cbs[1], VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, cmd_count, stream);
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result == 0);
    }

    uint64_t render_sem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SEMAPHORE_TYPE_BINARY));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateSemaphore, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(render_sem_id));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // no fence; async release waits on render_sem_id
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        const std::array<uint64_t, 1> sub_cbs = {cbs[1]};
        REQUIRE(w.write_array<uint64_t>(sub_cbs));
        const std::array<uint64_t, 1> sig_sems = {render_sem_id};
        REQUIRE(w.write_array<uint64_t>(sig_sems));
        REQUIRE(w.write_pod<uint8_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == 0);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(sc_img_id));
        const std::array<uint64_t, 1> wait_sems = {render_sem_id};
        REQUIRE(w.write_array<uint64_t>(wait_sems));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE, seq++), rr).vk_result == 0);
    }

    // Publish via AngleBackend::post_color_buffer (automatically waits for VulkanSyncThread copy)
    REQUIRE(angle->post_color_buffer(angle_cb_id) == 0);
    const auto frame1 = presenter.latest();
    REQUIRE(frame1.width == kFbW);
    REQUIRE(frame1.height == kFbH);
    const auto px1 = composite_published_frame_rgba(sc_res->device(), sc_res->context(), frame1);
    for (const auto [px_x, px_y] : std::array<std::pair<uint32_t, uint32_t>, 3>{{{16u, 16u}, {128u, 128u}, {240u, 240u}}}) {
        const size_t off = (static_cast<size_t>(px_y) * kFbW + px_x) * 4u;
        REQUIRE(px1[off + 0u] >= 175u);
        REQUIRE(px1[off + 0u] <= 210u);
        REQUIRE(px1[off + 1u] >= 200u);
        REQUIRE(px1[off + 1u] <= 235u);
        REQUIRE(px1[off + 2u] >= 140u);
        REQUIRE(px1[off + 2u] <= 180u);
        REQUIRE(px1[off + 3u] == 255u);
    }

    if (!(caps.ext_bits & qiv::gfx::kVkExtNativeASTC_LDR) &&
        !(caps.ext_bits & qiv::gfx::kVkExtNativeETC2)) {
        REQUIRE(vk->transcoded_texture_count() >= 2ULL);
    }
    REQUIRE(vk->vk_submissions_count() >= 2ULL);
    REQUIRE(vk->cpu_readback_count() == 0ULL);
    REQUIRE(angle->cpu_readback_count() == 0ULL);

    // Frame 2: Acquire Android image with semaphore + fence, run vkQueueSubmit2 (when sync2 supported), and release
    uint64_t acq_sem_id = 0ULL;
    uint64_t acq_fence_id = 0ULL;
    {
        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint32_t>(0u));
        REQUIRE(sw.write_pod<uint32_t>(VK_SEMAPHORE_TYPE_BINARY));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> srr;
        REQUIRE(dispatch_and_open_reply(*decoder, sw.finish_packet(QIV_VK_OP_vkCreateSemaphore, seq++), srr).vk_result == 0);
        REQUIRE(srr->read_pod(acq_sem_id));

        qiv::gfx::VkWireWriter fw;
        REQUIRE(fw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> frr;
        REQUIRE(dispatch_and_open_reply(*decoder, fw.finish_packet(QIV_VK_OP_vkCreateFence, seq++), frr).vk_result == 0);
        REQUIRE(frr->read_pod(acq_fence_id));

        qiv::gfx::VkWireWriter aw;
        REQUIRE(aw.write_pod<uint64_t>(sc_img_id));
        REQUIRE(aw.write_pod<uint64_t>(acq_sem_id));
        REQUIRE(aw.write_pod<uint64_t>(acq_fence_id));
        std::optional<qiv::gfx::VkWireReader> arr;
        REQUIRE(dispatch_and_open_reply(*decoder, aw.finish_packet(QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE, seq++), arr).vk_result == 0);

        qiv::gfx::VkWireWriter ww;
        const std::array<uint64_t, 1> fids = {acq_fence_id};
        REQUIRE(ww.write_array<uint64_t>(fids));
        REQUIRE(ww.write_pod<uint32_t>(1u));
        REQUIRE(ww.write_pod<uint64_t>(2000ULL * 1000ULL * 1000ULL));
        std::optional<qiv::gfx::VkWireReader> wrr;
        REQUIRE(dispatch_and_open_reply(*decoder, ww.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), wrr).vk_result == 0);
    }
    {
        qiv::gfx::VkWireWriter stream(false);
        uint32_t cmd_count = 0u;
        emit_image_barrier(
            stream, cmd_count, sc_img_id,
            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0ULL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdClearColorImage));
        REQUIRE(stream.write_pod<uint64_t>(sc_img_id));
        REQUIRE(stream.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
        qiv::gfx::vk_wire::WireClearValue cv{};
        const float green[4] = {0.1f, 0.9f, 0.2f, 1.0f};
        std::memcpy(cv.words, green, sizeof(green));
        REQUIRE(stream.write_pod(cv));
        const std::array<qiv::gfx::vk_wire::WireImageSubresourceRange, 1> ranges = {{
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u},
        }};
        REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireImageSubresourceRange>(ranges));
        ++cmd_count;

        emit_image_barrier(
            stream, cmd_count, sc_img_id,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0ULL);

        qiv::gfx::VkWireWriter bw;
        write_cmd_blob_packet(bw, cbs[2], VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, cmd_count, stream);
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result == 0);
    }
    if (use_sync2) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u)); // submitCount
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
        const std::array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo, 1> waits = {{
            {acq_sem_id, 0ULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0u, 0u},
        }};
        const std::array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo, 1> sub_cbs = {{
            {cbs[2], 0u, 0u},
        }};
        const std::array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo, 1> sigs = {{
            {render_sem_id, 0ULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0u, 0u},
        }};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(waits));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo>(sub_cbs));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(sigs));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkQueueSubmit2, seq++), rr).vk_result == 0);
    } else {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        const std::array<uint64_t, 1> waits = {acq_sem_id};
        const std::array<uint32_t, 1> stages = {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
        const std::array<uint64_t, 1> sub_cbs = {cbs[2]};
        const std::array<uint64_t, 1> sigs = {render_sem_id};
        REQUIRE(w.write_array<uint64_t>(waits));
        REQUIRE(w.write_array<uint32_t>(stages));
        REQUIRE(w.write_array<uint64_t>(sub_cbs));
        REQUIRE(w.write_array<uint64_t>(sigs));
        REQUIRE(w.write_pod<uint8_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == 0);
    }

    // Review Focus #3: Trigger async SIGNAL_RELEASE_ANDROID_IMAGE and immediately abort-teardown session!
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(sc_img_id));
        const std::array<uint64_t, 1> wait_sems = {render_sem_id};
        REQUIRE(w.write_array<uint64_t>(wait_sems));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE, seq++), rr).vk_result == 0);
    }

    decoder.reset();
    REQUIRE(vk->live_vk_handle_count() == 0u);
    REQUIRE(angle->wait_color_buffer_vk_copy(angle_cb_id, 1000u));

    vk->shutdown();
    REQUIRE(vk->validation_error_count() == 0ULL);
    REQUIRE(vk->live_vk_handle_count() == 0u);
    angle->destroy_color_buffer(angle_cb_id);
    angle.reset();
}

TEST_CASE("VulkanAsgSession streams >1 MiB replies across 1 MiB from_host ring without deadlock and tracks active sessions", "[phase7a][vk][pipeline][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan ASG Session Loopback Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    struct alignas(64) ToHostBuf {
        std::byte bytes[sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY];
    };
    struct alignas(64) FromHostBuf {
        std::byte bytes[sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY];
    };
    auto to_host_buf = std::make_unique<ToHostBuf>();
    auto from_host_buf = std::make_unique<FromHostBuf>();
    REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
    REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
    auto to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
    auto from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));

    QivAsgContextHeader hdr{};
    hdr.magic = QIV_ASG_MAGIC;
    hdr.version = QIV_ASG_VERSION;
    hdr.state = QIV_ASG_CTX_STATE_ACTIVE;
    hdr.flags = qiv::gfx::VulkanBackend::kAsgFlagVulkanStream;

    HANDLE wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE guest_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(wake_ev != nullptr);
    REQUIRE(guest_ev != nullptr);
    std::atomic<bool> stop_flag{false};

    qiv::devices::AsgContextChannel channel(
        11u, &hdr, to_host, from_host, wake_ev, &stop_flag,
        [&](uint32_t) { SetEvent(guest_ev); });
    auto handler = vk->create_session_factory(angle.get())(11u);
    REQUIRE(handler != nullptr);
    std::thread worker([&]() { handler->run(channel); });

    auto send_and_recv = [&](const std::vector<uint8_t>& pkt) -> std::vector<uint8_t> {
        size_t sent = 0u;
        while (sent < pkt.size()) {
            const uint32_t writable = to_host.writable_bytes();
            if (writable == 0u) {
                if (to_host.host_sleeping()) {
                    SetEvent(wake_ev);
                }
                std::this_thread::yield();
                continue;
            }
            const size_t chunk = std::min<size_t>(pkt.size() - sent, writable);
            bool should_ring = false;
            if (to_host.push(std::as_bytes(std::span<const uint8_t>(pkt.data() + sent, chunk)), should_ring)) {
                sent += chunk;
                if (should_ring) {
                    SetEvent(wake_ev);
                }
            }
        }
        SetEvent(wake_ev);

        std::vector<uint8_t> reply(sizeof(QivVkReplyHeader));
        size_t got = 0u;
        while (got < sizeof(QivVkReplyHeader)) {
            const size_t n = from_host.pop(
                std::as_writable_bytes(std::span<uint8_t>(reply.data() + got, sizeof(QivVkReplyHeader) - got)));
            if (n > 0u) {
                got += n;
            } else {
                WaitForSingleObject(guest_ev, 5u);
            }
        }
        QivVkReplyHeader rhdr{};
        REQUIRE(qiv::gfx::validate_vk_reply_header(reply.data(), reply.size(), rhdr));
        reply.resize(sizeof(QivVkReplyHeader) + rhdr.payload_bytes);
        while (got < reply.size()) {
            const size_t n = from_host.pop(
                std::as_writable_bytes(std::span<uint8_t>(reply.data() + got, reply.size() - got)));
            if (n > 0u) {
                got += n;
            } else {
                WaitForSingleObject(guest_ev, 5u);
            }
        }
        return reply;
    };

    // 1. Handshake
    {
        qiv::gfx::VkWireWriter w;
        const QivVkHandshakeRequest hs{};
        REQUIRE(w.write_pod(hs));
        const auto reply = send_and_recv(w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL));
        QivVkReplyHeader rhdr{};
        auto rr = qiv::gfx::VkWireReader::open_reply(reply, rhdr);
        REQUIRE(rr.has_value());
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(vk->vk_active_sessions_count() == 1u);
    }

    // 2. Allocate 2 MiB host-visible memory, upload 1.5 MiB pattern, download 1.5 MiB (> 1 MiB from_host ring!)
    constexpr uint64_t kLargeBytes = 1536ULL * 1024ULL;
    uint64_t mem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(2ULL * 1024ULL * 1024ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        const auto reply = send_and_recv(w.finish_packet(QIV_VK_OP_vkAllocateMemory, 2ULL));
        QivVkReplyHeader rhdr{};
        auto rr = qiv::gfx::VkWireReader::open_reply(reply, rhdr);
        REQUIRE(rr.has_value());
        REQUIRE(rhdr.vk_result == 0);
        REQUIRE(rr->read_pod(mem_id));
        REQUIRE(mem_id != 0ULL);
    }

    std::vector<uint8_t> pattern(static_cast<size_t>(kLargeBytes));
    for (size_t i = 0u; i < pattern.size(); ++i) {
        pattern[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_bytes(pattern));
        const auto reply = send_and_recv(w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 3ULL));
        QivVkReplyHeader rhdr{};
        REQUIRE(qiv::gfx::VkWireReader::open_reply(reply, rhdr).has_value());
        REQUIRE(rhdr.vk_result == 0);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(kLargeBytes));
        const auto reply = send_and_recv(w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, 4ULL));
        QivVkReplyHeader rhdr{};
        auto rr = qiv::gfx::VkWireReader::open_reply(reply, rhdr);
        REQUIRE(rr.has_value());
        REQUIRE(rhdr.vk_result == 0);
        std::span<const uint8_t> dl;
        REQUIRE(rr->read_bytes(dl));
        REQUIRE(rr->at_end());
        REQUIRE(dl.size() == pattern.size());
        REQUIRE(std::memcmp(dl.data(), pattern.data(), pattern.size()) == 0);
    }

    stop_flag.store(true, std::memory_order_release);
    SetEvent(wake_ev);
    worker.join();
    CloseHandle(wake_ev);
    CloseHandle(guest_ev);

    REQUIRE(vk->vk_active_sessions_count() == 0u);
    REQUIRE(vk->live_vk_handle_count() == 0u);
    vk->shutdown();
    REQUIRE(vk->validation_error_count() == 0ULL);
    angle.reset();
}

TEST_CASE("VulkanWireDecoder replays secondary command buffers, queries, events, copy2, and rejects malformed blobs cleanly", "[phase7a][vk][pipeline][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Task 5 Extended Replay Test";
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

    uint64_t seq = 1ULL;
    auto create_buf = [&](uint64_t size, uint32_t usage) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(usage));
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };
    auto alloc_mem = [&](uint64_t size, uint32_t guest_type, uint32_t ded_type, uint64_t ded_handle) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(guest_type));
        REQUIRE(w.write_pod<uint32_t>(ded_type));
        REQUIRE(w.write_pod<uint64_t>(ded_handle));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };

    const uint64_t b1 = create_buf(1024ULL, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const uint64_t b2 = create_buf(1024ULL, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const uint64_t m1 = alloc_mem(1024ULL, 1u, 1u, b1);
    const uint64_t m2 = alloc_mem(1024ULL, 1u, 1u, b2);
    {
        qiv::gfx::VkWireWriter bw;
        const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 2> entries = {{
            {b1, m1, 0ULL},
            {b2, m2, 0ULL},
        }};
        REQUIRE(bw.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(entries));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory2, seq++), rr).vk_result == 0);
    }

    uint64_t cpool = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(cpool));
    }
    uint64_t prim_cb = 0ULL;
    uint64_t sec_cb = 0ULL;
    uint64_t unsub_cb = 0ULL;
    {
        qiv::gfx::VkWireWriter w1;
        REQUIRE(w1.write_pod<uint64_t>(cpool));
        REQUIRE(w1.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(w1.write_pod<uint32_t>(2u));
        std::optional<qiv::gfx::VkWireReader> r1;
        REQUIRE(dispatch_and_open_reply(*decoder, w1.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), r1).vk_result == 0);
        auto ids = r1->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        prim_cb = (*ids)[0];
        unsub_cb = (*ids)[1];

        qiv::gfx::VkWireWriter w2;
        REQUIRE(w2.write_pod<uint64_t>(cpool));
        REQUIRE(w2.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_SECONDARY));
        REQUIRE(w2.write_pod<uint32_t>(1u));
        std::optional<qiv::gfx::VkWireReader> r2;
        REQUIRE(dispatch_and_open_reply(*decoder, w2.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), r2).vk_result == 0);
        auto sids = r2->read_array<uint64_t>(4u);
        REQUIRE(sids.has_value());
        sec_cb = (*sids)[0];
    }

    uint64_t qp_id = 0ULL;
    uint64_t ev_id = 0ULL;
    {
        qiv::gfx::VkWireWriter qw;
        REQUIRE(qw.write_pod<uint32_t>(0u));
        REQUIRE(qw.write_pod<uint32_t>(VK_QUERY_TYPE_TIMESTAMP));
        REQUIRE(qw.write_pod<uint32_t>(2u));
        REQUIRE(qw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> qrr;
        REQUIRE(dispatch_and_open_reply(*decoder, qw.finish_packet(QIV_VK_OP_vkCreateQueryPool, seq++), qrr).vk_result == 0);
        REQUIRE(qrr->read_pod(qp_id));

        qiv::gfx::VkWireWriter ew;
        REQUIRE(ew.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> err;
        REQUIRE(dispatch_and_open_reply(*decoder, ew.finish_packet(QIV_VK_OP_vkCreateEvent, seq++), err).vk_result == 0);
        REQUIRE(err->read_pod(ev_id));
    }

    // Record secondary CB: vkCmdFillBuffer(b1, 0xCAFEBABEu) + vkCmdCopyBuffer[2](b1 -> b2)
    {
        qiv::gfx::VkWireWriter sec_stream(false);
        REQUIRE(sec_stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdFillBuffer));
        REQUIRE(sec_stream.write_pod(QivVkPodCmdFillBuffer{b1, 0ULL, 1024ULL, 0xCAFEBABEu, 0u}));

        REQUIRE(sec_stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier));
        REQUIRE(sec_stream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TRANSFER_BIT));
        REQUIRE(sec_stream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TRANSFER_BIT));
        REQUIRE(sec_stream.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireMemoryBarrier, 1> mbs = {{
            {VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT},
        }};
        REQUIRE(sec_stream.write_array<qiv::gfx::vk_wire::WireMemoryBarrier>(mbs));
        REQUIRE(sec_stream.write_pod<uint64_t>(0ULL));
        REQUIRE(sec_stream.write_pod<uint64_t>(0ULL));

        const bool use_copy2 = (caps.ext_bits & qiv::gfx::kVkExtCopyCommands2) != 0ULL;
        REQUIRE(sec_stream.write_pod<uint32_t>(use_copy2 ? QIV_VK_OP_vkCmdCopyBuffer2 : QIV_VK_OP_vkCmdCopyBuffer));
        REQUIRE(sec_stream.write_pod<uint64_t>(b1));
        REQUIRE(sec_stream.write_pod<uint64_t>(b2));
        const std::array<qiv::gfx::vk_wire::WireBufferCopy, 1> regions = {{
            {0ULL, 0ULL, 1024ULL},
        }};
        REQUIRE(sec_stream.write_array<qiv::gfx::vk_wire::WireBufferCopy>(regions));

        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint64_t>(sec_cb));
        REQUIRE(sw.write_pod<uint32_t>(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT));
        REQUIRE(sw.write_pod<uint32_t>(1u)); // has_inheritance
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint32_t>(0u));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint32_t>(0u));
        REQUIRE(sw.write_pod<uint32_t>(0u));
        REQUIRE(sw.write_pod<uint32_t>(0u));
        REQUIRE(sw.write_pod<uint8_t>(0u)); // no dynamic rendering inheritance
        REQUIRE(sw.write_pod<uint32_t>(3u));
        REQUIRE(sw.write_bytes(sec_stream.bytes()));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, sw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result == 0);
    }

    // Record primary CB: reset query pool, timestamp 0, set event, wait event, execute secondary, timestamp 1
    {
        qiv::gfx::VkWireWriter pstream(false);
        REQUIRE(pstream.write_pod<uint32_t>(QIV_VK_OP_vkCmdResetQueryPool));
        REQUIRE(pstream.write_pod(QivVkPodCmdResetQueryPool{qp_id, 0u, 2u}));

        REQUIRE(pstream.write_pod<uint32_t>(QIV_VK_OP_vkCmdWriteTimestamp));
        REQUIRE(pstream.write_pod(QivVkPodCmdWriteTimestamp{VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0u, qp_id, 0u, 0u}));

        REQUIRE(pstream.write_pod<uint32_t>(QIV_VK_OP_vkCmdSetEvent));
        REQUIRE(pstream.write_pod<uint64_t>(ev_id));
        REQUIRE(pstream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT));

        REQUIRE(pstream.write_pod<uint32_t>(QIV_VK_OP_vkCmdWaitEvents));
        const std::array<uint64_t, 1> evs = {ev_id};
        REQUIRE(pstream.write_array<uint64_t>(evs));
        REQUIRE(pstream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT));
        REQUIRE(pstream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TRANSFER_BIT));
        REQUIRE(pstream.write_pod<uint64_t>(0ULL));
        REQUIRE(pstream.write_pod<uint64_t>(0ULL));
        REQUIRE(pstream.write_pod<uint64_t>(0ULL));

        REQUIRE(pstream.write_pod<uint32_t>(QIV_VK_OP_vkCmdExecuteCommands));
        const std::array<uint64_t, 1> scbs = {sec_cb};
        REQUIRE(pstream.write_array<uint64_t>(scbs));

        REQUIRE(pstream.write_pod<uint32_t>(QIV_VK_OP_vkCmdWriteTimestamp));
        REQUIRE(pstream.write_pod(QivVkPodCmdWriteTimestamp{VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u, qp_id, 1u, 0u}));

        qiv::gfx::VkWireWriter pw;
        write_cmd_blob_packet(pw, prim_cb, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, 6u, pstream);
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, pw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result == 0);
    }

    uint64_t fence_id = 0ULL;
    {
        qiv::gfx::VkWireWriter fw;
        REQUIRE(fw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, fw.finish_packet(QIV_VK_OP_vkCreateFence, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(fence_id));

        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint32_t>(1u));
        REQUIRE(sw.write_pod<uint64_t>(fence_id));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        const std::array<uint64_t, 1> pcbs = {prim_cb};
        REQUIRE(sw.write_array<uint64_t>(pcbs));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint8_t>(0u));
        std::optional<qiv::gfx::VkWireReader> srr;
        REQUIRE(dispatch_and_open_reply(*decoder, sw.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), srr).vk_result == 0);

        qiv::gfx::VkWireWriter ww;
        const std::array<uint64_t, 1> fids = {fence_id};
        REQUIRE(ww.write_array<uint64_t>(fids));
        REQUIRE(ww.write_pod<uint32_t>(1u));
        REQUIRE(ww.write_pod<uint64_t>(2000ULL * 1000ULL * 1000ULL));
        std::optional<qiv::gfx::VkWireReader> wrr;
        REQUIRE(dispatch_and_open_reply(*decoder, ww.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), wrr).vk_result == 0);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(m2));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(1024ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rr).vk_result == 0);
        std::span<const uint8_t> dl;
        REQUIRE(rr->read_bytes(dl));
        REQUIRE(dl.size() == 1024u);
        uint32_t first_word = 0u;
        std::memcpy(&first_word, dl.data(), sizeof(first_word));
        REQUIRE(first_word == 0xCAFEBABEu);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(qp_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(2u));
        REQUIRE(w.write_pod<uint64_t>(16ULL));
        REQUIRE(w.write_pod<uint64_t>(8ULL));
        REQUIRE(w.write_pod<uint32_t>(VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkGetQueryPoolResults, seq++), rr).vk_result == 0);
        std::span<const uint8_t> ts_bytes;
        REQUIRE(rr->read_bytes(ts_bytes));
        REQUIRE(ts_bytes.size() == 16u);
    }

    // Unsubmitted transcoded vkCmdCopyBufferToImage allocates transient staging that MUST be freed on teardown
    {
        qiv::gfx::VkWireWriter cw;
        REQUIRE(cw.write_pod<uint32_t>(0u));
        REQUIRE(cw.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
        REQUIRE(cw.write_pod<uint32_t>(VK_FORMAT_ASTC_4x4_UNORM_BLOCK));
        REQUIRE(cw.write_pod<uint32_t>(1u));
        REQUIRE(cw.write_pod<uint32_t>(1u));
        REQUIRE(cw.write_pod<uint32_t>(1u));
        REQUIRE(cw.write_pod<uint32_t>(1u));
        REQUIRE(cw.write_pod<uint32_t>(1u));
        REQUIRE(cw.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
        REQUIRE(cw.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
        REQUIRE(cw.write_pod<uint32_t>(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        REQUIRE(cw.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(cw.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
        REQUIRE(cw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> crr;
        REQUIRE(dispatch_and_open_reply(*decoder, cw.finish_packet(QIV_VK_OP_vkCreateImage, seq++), crr).vk_result == 0);
        uint64_t tail_img = 0ULL;
        REQUIRE(crr->read_pod(tail_img));

        qiv::gfx::VkWireWriter mr;
        REQUIRE(mr.write_pod<uint64_t>(tail_img));
        std::optional<qiv::gfx::VkWireReader> mrr;
        REQUIRE(dispatch_and_open_reply(*decoder, mr.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), mrr).vk_result == 0);
        uint64_t msz = 0ULL;
        REQUIRE(mrr->read_pod(msz));
        const uint64_t tmem = alloc_mem(msz, 0u, 2u, tail_img);
        qiv::gfx::VkWireWriter bmw;
        REQUIRE(bmw.write_pod<uint64_t>(tail_img));
        REQUIRE(bmw.write_pod<uint64_t>(tmem));
        REQUIRE(bmw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> bmrr;
        REQUIRE(dispatch_and_open_reply(*decoder, bmw.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), bmrr).vk_result == 0);

        const auto blk = make_task5_astc_void_extent_block(10u, 200u, 50u, 255u);
        qiv::gfx::VkWireWriter uw;
        REQUIRE(uw.write_pod<uint64_t>(m1));
        REQUIRE(uw.write_pod<uint64_t>(0ULL));
        REQUIRE(uw.write_bytes(blk));
        std::optional<qiv::gfx::VkWireReader> urr;
        REQUIRE(dispatch_and_open_reply(*decoder, uw.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), urr).vk_result == 0);

        qiv::gfx::VkWireWriter stream(false);
        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier));
        REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT));
        REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TRANSFER_BIT));
        REQUIRE(stream.write_pod<uint32_t>(0u));
        REQUIRE(stream.write_pod<uint64_t>(0ULL));
        REQUIRE(stream.write_pod<uint64_t>(0ULL));
        const std::array<qiv::gfx::vk_wire::WireImageMemoryBarrier, 1> imbs = {{
            {0u, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, tail_img,
             {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u}, 0u},
        }};
        REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireImageMemoryBarrier>(imbs));

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage));
        REQUIRE(stream.write_pod<uint64_t>(b1));
        REQUIRE(stream.write_pod<uint64_t>(tail_img));
        REQUIRE(stream.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
        const std::array<qiv::gfx::vk_wire::WireBufferImageCopy, 1> regs = {{
            {0ULL, 0u, 0u, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {0, 0, 0}, {1u, 1u, 1u}},
        }};
        REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regs));

        qiv::gfx::VkWireWriter bw;
        write_cmd_blob_packet(bw, unsub_cb, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, 2u, stream);
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result == 0);
    }

    // Malformed blob (truncated / invalid cmd_opcode / mismatched array) must fail cleanly, poison session, without leaks
    {
        qiv::gfx::VkWireWriter bad_stream(false);
        REQUIRE(bad_stream.write_pod<uint32_t>(0xDEADBEEFu));
        qiv::gfx::VkWireWriter bw;
        write_cmd_blob_packet(bw, unsub_cb, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, 1u, bad_stream);
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result < 0);
        REQUIRE(decoder->session_poisoned());
    }

    decoder.reset();
    REQUIRE(vk->live_vk_handle_count() == 0u);
    vk->shutdown();
    REQUIRE(vk->validation_error_count() == 0ULL);
    REQUIRE(vk->live_vk_handle_count() == 0u);
}

TEST_CASE("VulkanWireDecoder explicit vkDestroyImage drains in-flight SIGNAL_RELEASE_ANDROID_IMAGE without dropping pixels or racing validation", "[phase7a][vk][pipeline][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Swapchain Destroy Drain Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    auto decoder = vk->create_wire_decoder(angle.get());
    REQUIRE(decoder != nullptr);

    constexpr uint32_t kFbW = 128u;
    constexpr uint32_t kFbH = 128u;
    qiv::gfx::ColorBufferToken angle_cb_tok{};
    const uint32_t angle_cb_id = angle->create_color_buffer(kFbW, kFbH, 0x1908u /* GL_RGBA */, 0ULL, {}, 0u, &angle_cb_tok);
    REQUIRE(angle_cb_id != 0u);

    uint64_t seq = 1ULL;
    uint64_t sc_img_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(angle_cb_id));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(angle_cb_tok.bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(
            *decoder, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, seq++), rr).vk_result == 0);
        uint32_t ow = 0u;
        uint32_t oh = 0u;
        REQUIRE(rr->read_pod(sc_img_id));
        REQUIRE(rr->read_pod(ow));
        REQUIRE(rr->read_pod(oh));
        REQUIRE(ow == kFbW);
        REQUIRE(oh == kFbH);
    }

    // Create a scratch device buffer so the submission stays queued long enough to race vkDestroyImage if unfixed.
    constexpr uint64_t kFillBytes = 4ULL * 1024ULL * 1024ULL;
    uint64_t fill_buf_id = 0ULL;
    uint64_t fill_mem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter cw;
        REQUIRE(cw.write_pod<uint32_t>(0u));
        REQUIRE(cw.write_pod<uint32_t>(VK_BUFFER_USAGE_TRANSFER_DST_BIT));
        REQUIRE(cw.write_pod<uint64_t>(kFillBytes));
        REQUIRE(cw.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(cw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> crr;
        REQUIRE(dispatch_and_open_reply(*decoder, cw.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), crr).vk_result == 0);
        REQUIRE(crr->read_pod(fill_buf_id));

        qiv::gfx::VkWireWriter mr;
        REQUIRE(mr.write_pod<uint64_t>(fill_buf_id));
        std::optional<qiv::gfx::VkWireReader> mrr;
        REQUIRE(dispatch_and_open_reply(*decoder, mr.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), mrr).vk_result == 0);
        uint64_t msz = 0ULL;
        REQUIRE(mrr->read_pod(msz));

        qiv::gfx::VkWireWriter aw;
        REQUIRE(aw.write_pod<uint64_t>(msz));
        REQUIRE(aw.write_pod<uint32_t>(0u));
        REQUIRE(aw.write_pod<uint32_t>(1u));
        REQUIRE(aw.write_pod<uint64_t>(fill_buf_id));
        std::optional<qiv::gfx::VkWireReader> arr;
        REQUIRE(dispatch_and_open_reply(*decoder, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), arr).vk_result == 0);
        REQUIRE(arr->read_pod(fill_mem_id));

        qiv::gfx::VkWireWriter bw;
        REQUIRE(bw.write_pod<uint64_t>(fill_buf_id));
        REQUIRE(bw.write_pod<uint64_t>(fill_mem_id));
        REQUIRE(bw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> brr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), brr).vk_result == 0);
    }

    uint64_t pool_id = 0ULL;
    uint64_t cb_id = 0ULL;
    uint64_t render_sem_id = 0ULL;
    {
        qiv::gfx::VkWireWriter pw;
        REQUIRE(pw.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(pw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> prr;
        REQUIRE(dispatch_and_open_reply(*decoder, pw.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), prr).vk_result == 0);
        REQUIRE(prr->read_pod(pool_id));

        qiv::gfx::VkWireWriter aw;
        REQUIRE(aw.write_pod<uint64_t>(pool_id));
        REQUIRE(aw.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(aw.write_pod<uint32_t>(1u));
        std::optional<qiv::gfx::VkWireReader> arr;
        REQUIRE(dispatch_and_open_reply(*decoder, aw.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), arr).vk_result == 0);
        auto cbs = arr->read_array<uint64_t>(4u);
        REQUIRE(cbs.has_value());
        REQUIRE(cbs->size() == 1u);
        cb_id = (*cbs)[0];

        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint32_t>(0u));
        REQUIRE(sw.write_pod<uint32_t>(VK_SEMAPHORE_TYPE_BINARY));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> srr;
        REQUIRE(dispatch_and_open_reply(*decoder, sw.finish_packet(QIV_VK_OP_vkCreateSemaphore, seq++), srr).vk_result == 0);
        REQUIRE(srr->read_pod(render_sem_id));
    }

    {
        qiv::gfx::VkWireWriter stream(false);
        uint32_t cmd_count = 0u;
        for (uint32_t i = 0u; i < 16u; ++i) {
            REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdFillBuffer));
            REQUIRE(stream.write_pod(QivVkPodCmdFillBuffer{fill_buf_id, 0ULL, kFillBytes, 0x11223344u + i}));
            ++cmd_count;
        }

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier));
        REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT));
        REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TRANSFER_BIT));
        REQUIRE(stream.write_pod<uint32_t>(0u));
        REQUIRE(stream.write_pod<uint64_t>(0ULL));
        REQUIRE(stream.write_pod<uint64_t>(0ULL));
        const std::array<qiv::gfx::vk_wire::WireImageMemoryBarrier, 1> pre_b = {{
            {0u, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sc_img_id,
             {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u}, 0u},
        }};
        REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireImageMemoryBarrier>(pre_b));
        ++cmd_count;

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdClearColorImage));
        REQUIRE(stream.write_pod<uint64_t>(sc_img_id));
        REQUIRE(stream.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
        qiv::gfx::vk_wire::WireClearValue magenta_cv{};
        const float magenta[4] = {210.0f / 255.0f, 40.0f / 255.0f, 230.0f / 255.0f, 1.0f};
        std::memcpy(magenta_cv.words, magenta, sizeof(magenta));
        REQUIRE(stream.write_pod(magenta_cv));
        const std::array<qiv::gfx::vk_wire::WireImageSubresourceRange, 1> ranges = {{
            {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u},
        }};
        REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireImageSubresourceRange>(ranges));
        ++cmd_count;

        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier));
        REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_STAGE_TRANSFER_BIT));
        REQUIRE(stream.write_pod<uint32_t>(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT));
        REQUIRE(stream.write_pod<uint32_t>(0u));
        REQUIRE(stream.write_pod<uint64_t>(0ULL));
        REQUIRE(stream.write_pod<uint64_t>(0ULL));
        const std::array<qiv::gfx::vk_wire::WireImageMemoryBarrier, 1> post_b = {{
            {VK_ACCESS_TRANSFER_WRITE_BIT, 0u, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sc_img_id,
             {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u}, 0u},
        }};
        REQUIRE(stream.write_array<qiv::gfx::vk_wire::WireImageMemoryBarrier>(post_b));
        ++cmd_count;

        qiv::gfx::VkWireWriter bw;
        write_cmd_blob_packet(bw, cb_id, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, cmd_count, stream);
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result == 0);
    }

    {
        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint32_t>(1u));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        REQUIRE(sw.write_pod<uint64_t>(0ULL));
        const std::array<uint64_t, 1> sub_cbs = {cb_id};
        REQUIRE(sw.write_array<uint64_t>(sub_cbs));
        const std::array<uint64_t, 1> sig_sems = {render_sem_id};
        REQUIRE(sw.write_array<uint64_t>(sig_sems));
        REQUIRE(sw.write_pod<uint8_t>(0u));
        std::optional<qiv::gfx::VkWireReader> srr;
        REQUIRE(dispatch_and_open_reply(*decoder, sw.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), srr).vk_result == 0);
    }

    {
        qiv::gfx::VkWireWriter rw;
        REQUIRE(rw.write_pod<uint64_t>(sc_img_id));
        const std::array<uint64_t, 1> wait_sems = {render_sem_id};
        REQUIRE(rw.write_array<uint64_t>(wait_sems));
        std::optional<qiv::gfx::VkWireReader> rrr;
        REQUIRE(dispatch_and_open_reply(
            *decoder, rw.finish_packet(QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE, seq++), rrr).vk_result == 0);
    }

    // Immediately destroy the swapchain VkImage without waiting for any guest fence (Android swapchain recreate pattern).
    {
        qiv::gfx::VkWireWriter dw;
        REQUIRE(dw.write_pod<uint64_t>(sc_img_id));
        std::optional<qiv::gfx::VkWireReader> drr;
        REQUIRE(dispatch_and_open_reply(*decoder, dw.finish_packet(QIV_VK_OP_vkDestroyImage, seq++), drr).vk_result == 0);
    }

    // AngleBackend MUST still receive the intact magenta frame via VulkanSyncThread copy before vkDestroyImage freed it.
    REQUIRE(angle->post_color_buffer(angle_cb_id) == 0);
    const auto frame = presenter.latest();
    REQUIRE(frame.width == kFbW);
    REQUIRE(frame.height == kFbH);
    const auto px = composite_published_frame_rgba(sc_res->device(), sc_res->context(), frame);
    for (const auto [px_x, px_y] : std::array<std::pair<uint32_t, uint32_t>, 3>{{{8u, 8u}, {64u, 64u}, {120u, 120u}}}) {
        const size_t off = (static_cast<size_t>(px_y) * kFbW + px_x) * 4u;
        REQUIRE(px[off + 0u] >= 200u);
        REQUIRE(px[off + 0u] <= 220u);
        REQUIRE(px[off + 1u] >= 30u);
        REQUIRE(px[off + 1u] <= 50u);
        REQUIRE(px[off + 2u] >= 220u);
        REQUIRE(px[off + 2u] <= 240u);
        REQUIRE(px[off + 3u] == 255u);
    }

    decoder.reset();
    REQUIRE(vk->live_vk_handle_count() == 0u);
    vk->shutdown();
    REQUIRE(vk->validation_error_count() == 0ULL);
    REQUIRE(vk->live_vk_handle_count() == 0u);
    angle->destroy_color_buffer(angle_cb_id);
    angle.reset();
}

TEST_CASE("VulkanWireDecoder and VulkanAsgSession return VK_ERROR_DEVICE_LOST and exit cleanly after VulkanBackend::shutdown", "[phase7a][vk][pipeline][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Post-Shutdown Dispatch Guard Test";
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

    uint64_t seq = 1ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT));
        REQUIRE(w.write_pod<uint64_t>(256ULL));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == 0);
        REQUIRE(vk->live_vk_handle_count() == 1u);
    }

    vk->shutdown();
    REQUIRE(vk->validation_error_count() == 0ULL);
    REQUIRE(vk->live_vk_handle_count() == 0u);
    REQUIRE(decoder->resource_table().abort_requested());
    REQUIRE(decoder->resource_table().is_destroyed());

    // Direct decoder dispatch after VulkanBackend::shutdown() must return VK_ERROR_DEVICE_LOST without touching destroyed VkDevice.
    {
        qiv::gfx::VkWireWriter w;
        const QivVkHandshakeRequest hs{};
        REQUIRE(w.write_pod(hs));
        const auto pkt = w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++);
        std::vector<uint8_t> raw_reply;
        REQUIRE(decoder->dispatch_packet(pkt, raw_reply));
        QivVkReplyHeader rhdr{};
        REQUIRE(qiv::gfx::VkWireReader::open_reply(raw_reply, rhdr).has_value());
        REQUIRE(rhdr.vk_result == VK_ERROR_DEVICE_LOST);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT));
        REQUIRE(w.write_pod<uint64_t>(256ULL));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        const auto pkt = w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++);
        std::vector<uint8_t> raw_reply;
        REQUIRE(decoder->dispatch_packet(pkt, raw_reply));
        QivVkReplyHeader rhdr{};
        REQUIRE(qiv::gfx::VkWireReader::open_reply(raw_reply, rhdr).has_value());
        REQUIRE(rhdr.vk_result == VK_ERROR_DEVICE_LOST);
        REQUIRE(vk->live_vk_handle_count() == 0u);
    }

    // Even after VulkanBackend itself is destroyed, stale decoder dispatch must still return VK_ERROR_DEVICE_LOST without UAF.
    vk.reset();
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        const auto pkt = w.finish_packet(QIV_VK_OP_vkCreateFence, seq++);
        std::vector<uint8_t> raw_reply;
        REQUIRE(decoder->dispatch_packet(pkt, raw_reply));
        QivVkReplyHeader rhdr{};
        REQUIRE(qiv::gfx::VkWireReader::open_reply(raw_reply, rhdr).has_value());
        REQUIRE(rhdr.vk_result == VK_ERROR_DEVICE_LOST);
    }
    decoder.reset();

    // Also verify VulkanAsgSession::run() exits immediately upon wakeup when VulkanBackend::shutdown() aborted its table.
    auto vk2_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk2_res.has_value());
    auto vk2 = std::move(*vk2_res);

    struct alignas(64) ToHostBuf {
        std::byte bytes[sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY];
    };
    struct alignas(64) FromHostBuf {
        std::byte bytes[sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY];
    };
    auto to_host_buf = std::make_unique<ToHostBuf>();
    auto from_host_buf = std::make_unique<FromHostBuf>();
    REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
    REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
    auto to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
    auto from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));

    QivAsgContextHeader hdr{};
    hdr.magic = QIV_ASG_MAGIC;
    hdr.version = QIV_ASG_VERSION;
    hdr.state = QIV_ASG_CTX_STATE_ACTIVE;
    hdr.flags = qiv::gfx::VulkanBackend::kAsgFlagVulkanStream;

    HANDLE wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE guest_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(wake_ev != nullptr);
    REQUIRE(guest_ev != nullptr);
    std::atomic<bool> stop_flag{false};

    qiv::devices::AsgContextChannel channel(
        12u, &hdr, to_host, from_host, wake_ev, &stop_flag,
        [&](uint32_t) { SetEvent(guest_ev); });
    auto handler = vk2->create_session_factory(nullptr)(12u);
    REQUIRE(handler != nullptr);
    std::thread worker([&]() { handler->run(channel); });

    // Perform handshake so worker enters sleep inside wait_for_bytes with active session registered.
    {
        qiv::gfx::VkWireWriter w;
        const QivVkHandshakeRequest hs{};
        REQUIRE(w.write_pod(hs));
        const auto pkt = w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL);
        bool unused = false;
        REQUIRE(to_host.push(std::as_bytes(std::span<const uint8_t>(pkt)), unused));
        SetEvent(wake_ev);

        std::vector<uint8_t> reply(sizeof(QivVkReplyHeader));
        size_t got = 0u;
        while (got < sizeof(QivVkReplyHeader)) {
            const size_t n = from_host.pop(
                std::as_writable_bytes(std::span<uint8_t>(reply.data() + got, sizeof(QivVkReplyHeader) - got)));
            if (n > 0u) {
                got += n;
            } else {
                WaitForSingleObject(guest_ev, 5u);
            }
        }
        QivVkReplyHeader rhdr{};
        REQUIRE(qiv::gfx::validate_vk_reply_header(reply.data(), reply.size(), rhdr));
        reply.resize(sizeof(QivVkReplyHeader) + rhdr.payload_bytes);
        while (got < reply.size()) {
            const size_t n = from_host.pop(
                std::as_writable_bytes(std::span<uint8_t>(reply.data() + got, reply.size() - got)));
            if (n > 0u) {
                got += n;
            } else {
                WaitForSingleObject(guest_ev, 5u);
            }
        }
        REQUIRE(vk2->vk_active_sessions_count() == 1u);
    }

    // Shutdown VulkanBackend WITHOUT setting channel stop_flag, then wake the channel (with a pending packet).
    // Session MUST exit before touching the destroyed device.
    vk2->shutdown();
    REQUIRE(vk2->validation_error_count() == 0ULL);
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT));
        REQUIRE(w.write_pod<uint64_t>(256ULL));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        const auto pkt = w.finish_packet(QIV_VK_OP_vkCreateBuffer, 2ULL);
        bool unused = false;
        (void)to_host.push(std::as_bytes(std::span<const uint8_t>(pkt)), unused);
    }
    SetEvent(wake_ev);
    worker.join();
    CloseHandle(wake_ev);
    CloseHandle(guest_ev);

    REQUIRE(vk2->vk_active_sessions_count() == 0u);
    REQUIRE(vk2->live_vk_handle_count() == 0u);
}

TEST_CASE("QivVkCmdRecorder emits QIV_VK_OP_QIV_CMD_BUFFER_BLOB packets accepted by VulkanWireDecoder and GPU execution", "[phase7a][vk][pipeline][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer QivVkCmdRecorder Loopback Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);
    const auto& caps = vk->host_caps();

    auto decoder = vk->create_wire_decoder(angle.get());
    REQUIRE(decoder != nullptr);

    uint64_t seq = 1ULL;
    auto create_buf = [&](uint64_t size, uint32_t usage) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(usage));
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };
    auto alloc_mem = [&](uint64_t size, uint32_t guest_type, uint32_t ded_type, uint64_t ded_handle) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(guest_type));
        REQUIRE(w.write_pod<uint32_t>(ded_type));
        REQUIRE(w.write_pod<uint64_t>(ded_handle));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result == 0);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };
    auto bind_buf = [&](uint64_t buf_id, uint64_t mem_id) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result == 0);
    };

    constexpr uint32_t kElems = 64u;
    constexpr uint64_t kBytes = kElems * sizeof(uint32_t);
    const uint64_t src_buf = create_buf(kBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const uint64_t src_mem = alloc_mem(kBytes, 1u, 1u, src_buf);
    bind_buf(src_buf, src_mem);
    const uint64_t dst_buf = create_buf(kBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const uint64_t dst_mem = alloc_mem(kBytes, 1u, 1u, dst_buf);
    bind_buf(dst_buf, dst_mem);

    // Create compute shader & pipeline
    const auto cs_words = make_task5_compute_double_plus_seven_spirv();
    uint64_t cs_mod = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(cs_words.data(), cs_words.size() * sizeof(uint32_t)));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(cs_mod));
    }
    uint64_t dsl_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(dsl_id));
    }
    uint64_t layout_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<uint64_t, 1> dsls = {dsl_id};
        REQUIRE(w.write_array<uint64_t>(dsls));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(layout_id));
    }
    uint64_t dpool_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u}}};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(dpool_id));
    }
    uint64_t dset_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(dpool_id));
        const std::array<uint64_t, 1> dsls = {dsl_id};
        REQUIRE(w.write_array<uint64_t>(dsls));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result == 0);
        auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        dset_id = (*ids)[0];
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(dset_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{src_buf, 0ULL, kBytes}));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rr).vk_result == 0);
    }
    uint64_t pipe_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
        REQUIRE(w.write_pod<uint64_t>(cs_mod));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(layout_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<int32_t>(-1));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr).vk_result == 0);
        auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        pipe_id = (*ids)[0];
    }

    uint64_t cpool_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(cpool_id));
    }
    uint64_t prim_cb_id = 0ULL;
    uint64_t sec_cb_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(cpool_id));
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
        REQUIRE(w.write_pod<uint32_t>(1u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result == 0);
        auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        prim_cb_id = (*ids)[0];

        qiv::gfx::VkWireWriter sw;
        REQUIRE(sw.write_pod<uint64_t>(cpool_id));
        REQUIRE(sw.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_SECONDARY));
        REQUIRE(sw.write_pod<uint32_t>(1u));
        std::optional<qiv::gfx::VkWireReader> srr;
        REQUIRE(dispatch_and_open_reply(*decoder, sw.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), srr).vk_result == 0);
        auto sids = srr->read_array<uint64_t>(4u);
        REQUIRE(sids.has_value());
        sec_cb_id = (*sids)[0];
    }

    // Also test clearing a swapchain image inside secondary CB via QivVkCmdRecorder!
    qiv::gfx::ColorBufferToken angle_cb_tok{};
    const uint32_t angle_cb_id = angle->create_color_buffer(128u, 128u, 0x1908u, 0ULL, {}, 0u, &angle_cb_tok);
    REQUIRE(angle_cb_id != 0u);
    uint64_t sc_img_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(angle_cb_id));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(angle_cb_tok.bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(sc_img_id));
    }

    // Record secondary CB via QivVkCmdRecorder (fill + compute + copy + clear image)
    {
        qiv::vk::QivVkCmdRecorder sec_rec;
        VkCommandBufferInheritanceInfo inh{};
        inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
        REQUIRE(sec_rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &inh));

        sec_rec.cmd_fill_buffer(
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(src_buf)), 0ULL, kBytes, 10u);

        if ((caps.ext_bits & qiv::gfx::kVkExtSynchronization2) != 0ULL) {
            VkMemoryBarrier2 mb2{};
            mb2.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
            mb2.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            mb2.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            mb2.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            mb2.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
            VkDependencyInfo dep{};
            dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep.memoryBarrierCount = 1u;
            dep.pMemoryBarriers = &mb2;
            sec_rec.cmd_pipeline_barrier2(&dep);
        } else {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                               VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
            sec_rec.cmd_pipeline_barrier(
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                0u, 1u, &mb, 0u, nullptr, 0u, nullptr);
        }

        sec_rec.cmd_bind_pipeline(
            VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe_id)));
        const auto vk_ds = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(dset_id));
        sec_rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(layout_id)),
            0u, 1u, &vk_ds, 0u, nullptr);
        sec_rec.cmd_dispatch(kElems, 1u, 1u);

        VkMemoryBarrier mb_post{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        sec_rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 1u, &mb_post, 0u, nullptr, 0u, nullptr);

        VkBufferCopy cp{0ULL, 0ULL, kBytes};
        sec_rec.cmd_copy_buffer(
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(src_buf)),
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(dst_buf)),
            1u, &cp);

        REQUIRE(sec_rec.end());
        REQUIRE(sec_rec.ok());

        const auto blob = sec_rec.build_blob_packet(sec_cb_id, seq++);
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, blob, rr).vk_result == 0);
    }

    // Record primary CB via QivVkCmdRecorder executing secondary CB + clearing swapchain image
    {
        qiv::vk::QivVkCmdRecorder prim_rec;
        REQUIRE(prim_rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        const auto sec_handle = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(sec_cb_id));
        prim_rec.cmd_execute_commands(1u, &sec_handle);

        VkImageMemoryBarrier img_b{};
        img_b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        img_b.srcAccessMask = 0u;
        img_b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        img_b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        img_b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        img_b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        img_b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        img_b.image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(sc_img_id));
        img_b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        prim_rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &img_b);

        VkClearColorValue cv{};
        cv.float32[0] = 0.0f;
        cv.float32[1] = 1.0f;
        cv.float32[2] = 0.0f;
        cv.float32[3] = 1.0f;
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        prim_rec.cmd_clear_color_image(
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(sc_img_id)),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1u, &rng);

        VkImageMemoryBarrier img_b2 = img_b;
        img_b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        img_b2.dstAccessMask = 0u;
        img_b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        img_b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        prim_rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &img_b2);

        REQUIRE(prim_rec.end());
        REQUIRE(prim_rec.ok());

        const auto blob = prim_rec.build_blob_packet(prim_cb_id, seq++);
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, blob, rr).vk_result == 0);
    }

    uint64_t fence_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateFence, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(fence_id));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(fence_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        const std::array<uint64_t, 1> sub_cbs = {prim_cb_id};
        REQUIRE(w.write_array<uint64_t>(sub_cbs));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint8_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == 0);
    }
    {
        qiv::gfx::VkWireWriter w;
        const std::array<uint64_t, 1> fids = {fence_id};
        REQUIRE(w.write_array<uint64_t>(fids));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(2000ULL * 1000ULL * 1000ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), rr).vk_result == 0);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(dst_mem));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(kBytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rr).vk_result == 0);
        std::span<const uint8_t> dl;
        REQUIRE(rr->read_bytes(dl));
        REQUIRE(dl.size() == kBytes);
        std::vector<uint32_t> vals(kElems);
        std::memcpy(vals.data(), dl.data(), kBytes);
        for (uint32_t v : vals) {
            REQUIRE(v == 27u); // 10 * 2 + 7
        }
    }

    // Verify real host physical device probe & guest format/limit helpers on live caps.
    {
        REQUIRE((caps.vk13_feature_bits & qiv::gfx::kVk13FeatTextureCompressionASTC_HDR) == 0ULL);
        VkPhysicalDeviceVulkan13Features f13{};
        f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        qiv::vk::populate_vk13_features(caps, f13);
        REQUIRE(f13.textureCompressionASTC_HDR == VK_FALSE);

        VkPhysicalDeviceLimits lim{};
        qiv::vk::populate_physical_device_limits(caps, lim);
        REQUIRE(lim.maxPerStageResources >= std::max({
            lim.maxPerStageDescriptorSamplers,
            lim.maxPerStageDescriptorUniformBuffers,
            lim.maxPerStageDescriptorStorageBuffers,
            lim.maxPerStageDescriptorSampledImages,
            lim.maxPerStageDescriptorStorageImages,
            lim.maxPerStageDescriptorInputAttachments,
            128u,
        }));
        const float max_vp =
            static_cast<float>(std::max(lim.maxViewportDimensions[0], lim.maxViewportDimensions[1]));
        REQUIRE(lim.viewportBoundsRange[0] <= (-2.0f * max_vp));
        REQUIRE(lim.viewportBoundsRange[1] >= ((2.0f * max_vp) - 1.0f));

        VkFormatFeatureFlags2 flin = 0ULL;
        VkFormatFeatureFlags2 fopt = 0ULL;
        VkFormatFeatureFlags2 fbuf = 0ULL;
        qiv::vk::compute_format_properties(caps, VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK, flin, fopt, fbuf);
        REQUIRE(fopt == 0ULL);

        VkImageFormatProperties ifp{};
        if ((caps.ext_bits & qiv::gfx::kVkExtNativeETC2) == 0ULL &&
            (caps.ext_bits & qiv::gfx::kVkExtTranscodeETC2) != 0ULL) {
            REQUIRE(qiv::vk::compute_image_format_properties(
                caps, VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,
                VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_SAMPLED_BIT, &ifp) == VK_SUCCESS);
            REQUIRE(ifp.maxExtent.width <= qiv::vk::kMaxTranscodedImageDimension);
            REQUIRE(ifp.maxExtent.height <= qiv::vk::kMaxTranscodedImageDimension);
        }
    }

    // Coherent Type-1 shadow bytes must flush via QIV_VK_OP_QIV_MEMORY_UPLOAD before
    // QIV_VK_OP_QIV_CMD_BUFFER_BLOB decodes build_transcoded_copy_regions (without vkQueueSubmit).
    {
        constexpr uint64_t kBlockBytes = 16ULL;
        const uint64_t etc_stage_buf = create_buf(kBlockBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        const uint64_t etc_stage_mem = alloc_mem(4096ULL, 1u, 0u, 0ULL);
        bind_buf(etc_stage_buf, etc_stage_mem);

        const uint64_t etc_rb_buf = create_buf(kBlockBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t etc_rb_mem = alloc_mem(kBlockBytes, 1u, 1u, etc_rb_buf);
        bind_buf(etc_rb_buf, etc_rb_mem);

        uint64_t etc_img_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK));
            REQUIRE(w.write_pod<uint32_t>(4u));
            REQUIRE(w.write_pod<uint32_t>(4u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == 0);
            REQUIRE(rr->read_pod(etc_img_id));
            uint32_t hfmt = 0u, itc = 0u;
            REQUIRE(rr->read_pod(hfmt));
            REQUIRE(rr->read_pod(itc));
        }
        uint64_t etc_img_mem = 0ULL;
        {
            qiv::gfx::VkWireWriter mrw;
            REQUIRE(mrw.write_pod<uint64_t>(etc_img_id));
            std::optional<qiv::gfx::VkWireReader> mrr;
            REQUIRE(dispatch_and_open_reply(
                *decoder, mrw.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements2, seq++), mrr).vk_result == 0);
            uint64_t req_sz = 0ULL;
            REQUIRE(mrr->read_pod(req_sz));
            etc_img_mem = alloc_mem(req_sz, 0u, 2u, etc_img_id);
            qiv::gfx::VkWireWriter bw;
            const std::array<qiv::gfx::vk_wire::WireBindMemoryEntry, 1> binds = {
                qiv::gfx::vk_wire::WireBindMemoryEntry{etc_img_id, etc_img_mem, 0ULL}};
            REQUIRE(bw.write_array<qiv::gfx::vk_wire::WireBindMemoryEntry>(binds));
            std::optional<qiv::gfx::VkWireReader> brr;
            REQUIRE(dispatch_and_open_reply(*decoder, bw.finish_packet(QIV_VK_OP_vkBindImageMemory2, seq++), brr).vk_result == 0);
        }

        uint64_t tc_cb_id = 0ULL;
        {
            qiv::gfx::VkWireWriter aw;
            REQUIRE(aw.write_pod<uint64_t>(cpool_id));
            REQUIRE(aw.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            REQUIRE(aw.write_pod<uint32_t>(1u));
            std::optional<qiv::gfx::VkWireReader> arr;
            REQUIRE(dispatch_and_open_reply(*decoder, aw.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), arr).vk_result == 0);
            auto ids = arr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            tc_cb_id = (*ids)[0];
        }

        // Write solid bright opaque ETC2 RGBA8 block into guest shadow (un-uploaded until EndCommandBuffer).
        std::vector<uint8_t> shadow(4096u, 0u);
        std::vector<uint8_t> mirror(4096u, 0u);
        std::vector<uint8_t> page_synced(1u, 0u);
        const std::array<uint8_t, 16> bright_etc2 = {
            0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
            0xFCu, 0x00u, 0x00u, 0x02u, 0x00u, 0x00u, 0x00u, 0x00u,
        };
        std::memcpy(shadow.data(), bright_etc2.data(), bright_etc2.size());

        qiv::vk::QivVkCmdRecorder tc_rec;
        REQUIRE(tc_rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        VkImageMemoryBarrier to_dst{};
        to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_dst.srcAccessMask = 0u;
        to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_dst.image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(etc_img_id));
        to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        tc_rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &to_dst);

        VkBufferImageCopy cpy{};
        cpy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        cpy.imageExtent = {4u, 4u, 1u};
        tc_rec.cmd_copy_buffer_to_image(
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(etc_stage_buf)),
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(etc_img_id)),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &cpy);

        VkImageMemoryBarrier to_src = to_dst;
        to_src.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        to_src.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        tc_rec.cmd_pipeline_barrier(
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &to_src);

        tc_rec.cmd_copy_image_to_buffer(
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(etc_img_id)),
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(etc_rb_buf)),
            1u, &cpy);

        const uint64_t tc_before = vk->transcoded_texture_count();
        const VkResult end_res = qiv::vk::end_command_buffer_with_sync(
            tc_rec,
            tc_cb_id,
            [&]() noexcept { return seq++; },
            [&]() -> VkResult {
                const auto spans = qiv::vk::collect_shadow_dirty_spans(
                    shadow.data(), mirror.data(), 4096ULL, page_synced,
                    0ULL, 4096ULL, /*force_full=*/false);
                for (const auto& sp : spans) {
                    qiv::gfx::VkWireWriter uw;
                    REQUIRE(uw.write_pod<uint64_t>(etc_stage_mem));
                    REQUIRE(uw.write_pod<uint64_t>(sp.offset));
                    REQUIRE(uw.write_bytes(shadow.data() + sp.offset, static_cast<size_t>(sp.size)));
                    std::optional<qiv::gfx::VkWireReader> urr;
                    REQUIRE(dispatch_and_open_reply(
                        *decoder, uw.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), urr).vk_result == 0);
                    std::memcpy(mirror.data() + sp.offset, shadow.data() + sp.offset, static_cast<size_t>(sp.size));
                }
                page_synced[0] = 1u;
                return VK_SUCCESS;
            },
            [&](const std::vector<uint8_t>& blob) -> VkResult {
                std::optional<qiv::gfx::VkWireReader> brr;
                const auto rhdr = dispatch_and_open_reply(*decoder, blob, brr);
                return static_cast<VkResult>(rhdr.vk_result);
            });
        REQUIRE(end_res == VK_SUCCESS);
        if ((caps.ext_bits & qiv::gfx::kVkExtNativeETC2) == 0ULL &&
            (caps.ext_bits & qiv::gfx::kVkExtTranscodeETC2) != 0ULL) {
            REQUIRE(vk->transcoded_texture_count() == tc_before + 1ULL);
        }

        // Submit & wait so host executes the transcoded staging copy + image->readback copy.
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkResetFences, seq++), rr).vk_result == 0);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(fence_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_array<uint64_t>(std::array<uint64_t, 1>{tc_cb_id}));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint8_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result == 0);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(2000ULL * 1000ULL * 1000ULL));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), rr).vk_result == 0);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(etc_rb_mem));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(kBlockBytes));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rr).vk_result == 0);
            std::span<const uint8_t> dl;
            REQUIRE(rr->read_bytes(dl));
            REQUIRE(dl.size() == kBlockBytes);
            bool any_nonzero = false;
            for (uint8_t b : dl) {
                any_nonzero |= (b != 0u);
            }
            REQUIRE(any_nonzero);
        }
    }

    decoder.reset();
    vk->shutdown();
    REQUIRE(vk->validation_error_count() == 0ULL);
    angle->destroy_color_buffer(angle_cb_id);
    angle.reset();
}

TEST_CASE("VulkanWireDecoder rejects mismatched protocol version and opcode-table hash on handshake",
          "[gfx][vulkan][handshake]") {
    qiv::gfx::QivVkDispatchTable mock_vk{};
    qiv::gfx::VulkanHostServices svc{};
    svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1001u));
    svc.vk = &mock_vk;
    svc.host_caps.struct_version = qiv::gfx::kQivVkHostCapsVersion;
    svc.host_caps.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
    svc.host_caps.opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
    svc.host_caps.api_version = VK_API_VERSION_1_3;

    // 1. Matching handshake succeeds and echoes matching host caps.
    {
        qiv::gfx::VulkanWireDecoder decoder(svc);
        qiv::gfx::VkWireWriter w;
        const QivVkHandshakeRequest hs{};
        REQUIRE(w.write_pod(hs));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL), rr);
        REQUIRE(rhdr.vk_result == VK_SUCCESS);
        REQUIRE_FALSE(decoder.session_poisoned());
        QivVkHostCapsPayload caps{};
        REQUIRE(rr->read_pod(caps));
        REQUIRE(rr->at_end());
        REQUIRE(caps.wire_protocol_version == QIV_VK_WIRE_PROTOCOL_VERSION);
        REQUIRE(caps.opcode_table_hash == QIV_VK_OPCODE_TABLE_HASH);
    }

    // 2. Empty/legacy handshake without version + hash fails closed with VK_ERROR_INCOMPATIBLE_DRIVER.
    {
        qiv::gfx::VulkanWireDecoder decoder(svc);
        qiv::gfx::VkWireWriter w;
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 2ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INCOMPATIBLE_DRIVER);
        REQUIRE(decoder.session_poisoned());
    }

    // 3. Mismatched wire_protocol_version fails closed.
    {
        qiv::gfx::VulkanWireDecoder decoder(svc);
        qiv::gfx::VkWireWriter w;
        QivVkHandshakeRequest hs{};
        hs.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION + 1u;
        REQUIRE(w.write_pod(hs));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 3ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INCOMPATIBLE_DRIVER);
        REQUIRE(decoder.session_poisoned());
    }

    // 4. Mismatched opcode_table_hash fails closed.
    {
        qiv::gfx::VulkanWireDecoder decoder(svc);
        qiv::gfx::VkWireWriter w;
        QivVkHandshakeRequest hs{};
        hs.opcode_table_hash ^= 0x1ULL;
        REQUIRE(w.write_pod(hs));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 4ULL), rr);
        REQUIRE(rhdr.vk_result == VK_ERROR_INCOMPATIBLE_DRIVER);
        REQUIRE(decoder.session_poisoned());
    }
}

namespace {

struct F1MockDriverState {
    uint64_t next_handle = 0x2000ULL;
    uint32_t free_mem_calls = 0u;
    uint32_t destroy_buf_calls = 0u;
    uint32_t destroy_bv_calls = 0u;
    uint32_t destroy_img_calls = 0u;
    uint32_t destroy_iv_calls = 0u;
    uint32_t destroy_fb_calls = 0u;
    uint32_t destroy_pipe_calls = 0u;
    uint32_t flush_mapped_calls = 0u;
    VkDeviceMemory last_flushed_memory = VK_NULL_HANDLE;
    VkDeviceSize last_flushed_offset = 0ULL;
    VkDeviceSize last_flushed_size = 0ULL;
    uint32_t update_ds_calls = 0u;
    uint32_t bind_buf_calls = 0u;
    uint32_t bind_img_calls = 0u;
    uint32_t device_wait_idle_calls = 0u;
    VkResult next_alloc_mem_result = VK_SUCCESS;
    VkResult next_map_mem_result = VK_SUCCESS;
    VkResult next_create_buf_result = VK_SUCCESS;
    VkResult next_gfx_pipe_result = VK_SUCCESS;
    bool next_gfx_pipe_second_null = false;
    VkResult next_comp_pipe_result = VK_SUCCESS;
    bool next_comp_pipe_second_null = false;
    bool prefill_map_on_map = false;
    uint8_t prefill_map_byte = 0xAAu;
    std::vector<VkPipelineCreateFlags> seen_gfx_pipe_flags;
    std::vector<VkPipelineCreateFlags> seen_comp_pipe_flags;
    std::unordered_map<uint64_t, uint64_t> alloc_sizes;
    std::vector<uint8_t> map_backing = std::vector<uint8_t>(65536u, 0u);
};

F1MockDriverState* g_f1_mock = nullptr;

template <typename HandleT>
HandleT f1_alloc_handle() noexcept {
    return reinterpret_cast<HandleT>(static_cast<uintptr_t>(g_f1_mock->next_handle++));
}

VKAPI_ATTR VkResult VKAPI_CALL f1_allocate_memory(
    VkDevice, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks*, VkDeviceMemory* out) {
    const VkResult forced = g_f1_mock->next_alloc_mem_result;
    g_f1_mock->next_alloc_mem_result = VK_SUCCESS;
    if (forced != VK_SUCCESS) {
        *out = VK_NULL_HANDLE;
        return forced;
    }
    *out = f1_alloc_handle<VkDeviceMemory>();
    if (ai != nullptr) {
        g_f1_mock->alloc_sizes[static_cast<uint64_t>(reinterpret_cast<uintptr_t>(*out))] = ai->allocationSize;
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_free_memory(VkDevice, VkDeviceMemory mem, const VkAllocationCallbacks*) {
    ++g_f1_mock->free_mem_calls;
    g_f1_mock->alloc_sizes.erase(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem)));
}
VKAPI_ATTR VkResult VKAPI_CALL f1_map_memory(
    VkDevice, VkDeviceMemory mem, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void** ppData) {
    const VkResult forced = g_f1_mock->next_map_mem_result;
    g_f1_mock->next_map_mem_result = VK_SUCCESS;
    if (forced != VK_SUCCESS) {
        *ppData = nullptr;
        return forced;
    }
    const auto it = g_f1_mock->alloc_sizes.find(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem)));
    const size_t needed = (it != g_f1_mock->alloc_sizes.end()) ? static_cast<size_t>(it->second) : 65536u;
    if (g_f1_mock->map_backing.size() < needed) {
        g_f1_mock->map_backing.resize(needed, 0u);
    }
    if (g_f1_mock->prefill_map_on_map) {
        std::memset(g_f1_mock->map_backing.data(), g_f1_mock->prefill_map_byte, needed);
    }
    *ppData = g_f1_mock->map_backing.data();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_unmap_memory(VkDevice, VkDeviceMemory) {}
VKAPI_ATTR VkResult VKAPI_CALL f1_flush_mapped_memory_ranges(
    VkDevice, uint32_t range_count, const VkMappedMemoryRange* ranges) {
    ++g_f1_mock->flush_mapped_calls;
    if (range_count > 0u && ranges != nullptr) {
        g_f1_mock->last_flushed_memory = ranges[0].memory;
        g_f1_mock->last_flushed_offset = ranges[0].offset;
        g_f1_mock->last_flushed_size = ranges[0].size;
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_buffer(
    VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*, VkBuffer* out) {
    const VkResult forced = g_f1_mock->next_create_buf_result;
    g_f1_mock->next_create_buf_result = VK_SUCCESS;
    if (forced != VK_SUCCESS) {
        *out = VK_NULL_HANDLE;
        return forced;
    }
    *out = f1_alloc_handle<VkBuffer>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_buffer(VkDevice, VkBuffer, const VkAllocationCallbacks*) {
    ++g_f1_mock->destroy_buf_calls;
}
VKAPI_ATTR void VKAPI_CALL f1_get_buf_reqs(VkDevice, VkBuffer, VkMemoryRequirements* reqs) {
    reqs->size = 4096ULL;
    reqs->alignment = 256ULL;
    reqs->memoryTypeBits = 0x3u;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_bind_buf_mem(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) {
    ++g_f1_mock->bind_buf_calls;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_buf_view(
    VkDevice, const VkBufferViewCreateInfo*, const VkAllocationCallbacks*, VkBufferView* out) {
    *out = f1_alloc_handle<VkBufferView>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_buf_view(VkDevice, VkBufferView, const VkAllocationCallbacks*) {
    ++g_f1_mock->destroy_bv_calls;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_image(
    VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage* out) {
    *out = f1_alloc_handle<VkImage>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_image(VkDevice, VkImage, const VkAllocationCallbacks*) {
    ++g_f1_mock->destroy_img_calls;
}
VKAPI_ATTR void VKAPI_CALL f1_get_img_reqs(VkDevice, VkImage, VkMemoryRequirements* reqs) {
    reqs->size = 8192ULL;
    reqs->alignment = 4096ULL;
    reqs->memoryTypeBits = 0x3u;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_bind_img_mem(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) {
    ++g_f1_mock->bind_img_calls;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_img_view(
    VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView* out) {
    *out = f1_alloc_handle<VkImageView>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_img_view(VkDevice, VkImageView, const VkAllocationCallbacks*) {
    ++g_f1_mock->destroy_iv_calls;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_sampler(
    VkDevice, const VkSamplerCreateInfo*, const VkAllocationCallbacks*, VkSampler* out) {
    *out = f1_alloc_handle<VkSampler>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_sampler(VkDevice, VkSampler, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_rp(
    VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*, VkRenderPass* out) {
    *out = f1_alloc_handle<VkRenderPass>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_rp(VkDevice, VkRenderPass, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_fb(
    VkDevice, const VkFramebufferCreateInfo*, const VkAllocationCallbacks*, VkFramebuffer* out) {
    *out = f1_alloc_handle<VkFramebuffer>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_fb(VkDevice, VkFramebuffer, const VkAllocationCallbacks*) {
    ++g_f1_mock->destroy_fb_calls;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_dsl(
    VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* out) {
    *out = f1_alloc_handle<VkDescriptorSetLayout>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_dsl(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_dp(
    VkDevice, const VkDescriptorPoolCreateInfo*, const VkAllocationCallbacks*, VkDescriptorPool* out) {
    *out = f1_alloc_handle<VkDescriptorPool>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_dp(VkDevice, VkDescriptorPool, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1_alloc_ds(
    VkDevice, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* out) {
    for (uint32_t i = 0u; i < ai->descriptorSetCount; ++i) {
        out[i] = f1_alloc_handle<VkDescriptorSet>();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_update_ds(
    VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t, const VkCopyDescriptorSet*) {
    ++g_f1_mock->update_ds_calls;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_device_wait_idle(VkDevice) {
    ++g_f1_mock->device_wait_idle_calls;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_shader_module(
    VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkShaderModule* out) {
    *out = f1_alloc_handle<VkShaderModule>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_shader_module(VkDevice, VkShaderModule, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_pipeline_layout(
    VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* out) {
    *out = f1_alloc_handle<VkPipelineLayout>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_pipeline_layout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_graphics_pipelines(
    VkDevice, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo* cis,
    const VkAllocationCallbacks*, VkPipeline* out) {
    g_f1_mock->seen_gfx_pipe_flags.clear();
    for (uint32_t i = 0u; i < count; ++i) {
        g_f1_mock->seen_gfx_pipe_flags.push_back(cis[i].flags);
    }
    const VkResult res = g_f1_mock->next_gfx_pipe_result;
    const bool second_null = g_f1_mock->next_gfx_pipe_second_null;
    g_f1_mock->next_gfx_pipe_result = VK_SUCCESS;
    g_f1_mock->next_gfx_pipe_second_null = false;
    for (uint32_t i = 0u; i < count; ++i) {
        if (second_null && i == 1u) {
            out[i] = VK_NULL_HANDLE;
        } else if (res == VK_SUCCESS || res == VK_PIPELINE_COMPILE_REQUIRED) {
            out[i] = f1_alloc_handle<VkPipeline>();
        } else {
            out[i] = VK_NULL_HANDLE;
        }
    }
    return res;
}
VKAPI_ATTR VkResult VKAPI_CALL f1_create_compute_pipelines(
    VkDevice, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo* cis,
    const VkAllocationCallbacks*, VkPipeline* out) {
    g_f1_mock->seen_comp_pipe_flags.clear();
    for (uint32_t i = 0u; i < count; ++i) {
        g_f1_mock->seen_comp_pipe_flags.push_back(cis[i].flags);
    }
    const VkResult res = g_f1_mock->next_comp_pipe_result;
    const bool second_null = g_f1_mock->next_comp_pipe_second_null;
    g_f1_mock->next_comp_pipe_result = VK_SUCCESS;
    g_f1_mock->next_comp_pipe_second_null = false;
    for (uint32_t i = 0u; i < count; ++i) {
        if (second_null && i == 1u) {
            out[i] = VK_NULL_HANDLE;
        } else if (res == VK_SUCCESS || res == VK_PIPELINE_COMPILE_REQUIRED) {
            out[i] = f1_alloc_handle<VkPipeline>();
        } else {
            out[i] = VK_NULL_HANDLE;
        }
    }
    return res;
}
VKAPI_ATTR void VKAPI_CALL f1_destroy_pipeline(VkDevice, VkPipeline, const VkAllocationCallbacks*) {
    ++g_f1_mock->destroy_pipe_calls;
}

qiv::gfx::QivVkDispatchTable make_f1_mock_dispatch() noexcept {
    qiv::gfx::QivVkDispatchTable vk{};
    vk.vkAllocateMemory = &f1_allocate_memory;
    vk.vkFreeMemory = &f1_free_memory;
    vk.vkMapMemory = &f1_map_memory;
    vk.vkUnmapMemory = &f1_unmap_memory;
    vk.vkFlushMappedMemoryRanges = &f1_flush_mapped_memory_ranges;
    vk.vkCreateBuffer = &f1_create_buffer;
    vk.vkDestroyBuffer = &f1_destroy_buffer;
    vk.vkGetBufferMemoryRequirements = &f1_get_buf_reqs;
    vk.vkBindBufferMemory = &f1_bind_buf_mem;
    vk.vkCreateBufferView = &f1_create_buf_view;
    vk.vkDestroyBufferView = &f1_destroy_buf_view;
    vk.vkCreateImage = &f1_create_image;
    vk.vkDestroyImage = &f1_destroy_image;
    vk.vkGetImageMemoryRequirements = &f1_get_img_reqs;
    vk.vkBindImageMemory = &f1_bind_img_mem;
    vk.vkCreateImageView = &f1_create_img_view;
    vk.vkDestroyImageView = &f1_destroy_img_view;
    vk.vkCreateSampler = &f1_create_sampler;
    vk.vkDestroySampler = &f1_destroy_sampler;
    vk.vkCreateRenderPass = &f1_create_rp;
    vk.vkDestroyRenderPass = &f1_destroy_rp;
    vk.vkCreateFramebuffer = &f1_create_fb;
    vk.vkDestroyFramebuffer = &f1_destroy_fb;
    vk.vkCreateDescriptorSetLayout = &f1_create_dsl;
    vk.vkDestroyDescriptorSetLayout = &f1_destroy_dsl;
    vk.vkCreateDescriptorPool = &f1_create_dp;
    vk.vkDestroyDescriptorPool = &f1_destroy_dp;
    vk.vkAllocateDescriptorSets = &f1_alloc_ds;
    vk.vkUpdateDescriptorSets = &f1_update_ds;
    vk.vkDeviceWaitIdle = &f1_device_wait_idle;
    vk.vkCreateShaderModule = &f1_create_shader_module;
    vk.vkDestroyShaderModule = &f1_destroy_shader_module;
    vk.vkCreatePipelineLayout = &f1_create_pipeline_layout;
    vk.vkDestroyPipelineLayout = &f1_destroy_pipeline_layout;
    vk.vkCreateGraphicsPipelines = &f1_create_graphics_pipelines;
    vk.vkCreateComputePipelines = &f1_create_compute_pipelines;
    vk.vkDestroyPipeline = &f1_destroy_pipeline;
    return vk;
}

qiv::gfx::VulkanHostServices make_f1_mock_services(
    const qiv::gfx::QivVkDispatchTable& vk,
    std::shared_ptr<qiv::gfx::VulkanSessionRegistry> reg) noexcept {
    qiv::gfx::VulkanHostServices svc{};
    svc.device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1001u));
    svc.vk = &vk;
    svc.device_local_type_index = 0u;
    svc.host_coherent_type_index = 1u;
    svc.device_local_type_mask = 1u;
    svc.host_coherent_type_mask = 2u;
    svc.memory_properties.memoryTypeCount = 2u;
    svc.memory_properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    svc.memory_properties.memoryTypes[1].propertyFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    svc.host_caps.struct_version = qiv::gfx::kQivVkHostCapsVersion;
    svc.host_caps.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
    svc.host_caps.opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
    svc.host_caps.api_version = VK_API_VERSION_1_3;
    svc.session_registry = std::move(reg);
    return svc;
}

} // namespace

TEST_CASE("F1 Security: dependency refcounts, bind range/alignment, descriptor layout, global quotas, and bounded teardown",
          "[gfx][vulkan][f1]") {
    F1MockDriverState state{};
    g_f1_mock = &state;
    const auto mock_vk = make_f1_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    reg->max_global_memory_bytes = 64ULL * 1024ULL; // 64 KiB cap for quota test

    auto svc = make_f1_mock_services(mock_vk, reg);
    qiv::gfx::VulkanWireDecoder decoder(svc);
    uint64_t seq = 1ULL;

    auto alloc_mem = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t bytes, uint32_t mtype) -> std::pair<VkResult, uint64_t> {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(bytes));
        REQUIRE(w.write_pod<uint32_t>(mtype));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr);
        uint64_t id = 0ULL;
        if (rh.vk_result == VK_SUCCESS) {
            REQUIRE(rr->read_pod(id));
        }
        return {static_cast<VkResult>(rh.vk_result), id};
    };

    auto create_buf = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t size) -> uint64_t {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT));
        REQUIRE(w.write_pod<uint64_t>(size));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        return id;
    };

    auto bind_buf = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t buf_id, uint64_t mem_id, uint64_t off) -> VkResult {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(off));
        std::optional<qiv::gfx::VkWireReader> rr;
        return static_cast<VkResult>(
            dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rr).vk_result);
    };

    // 1. Bind alignment, range overflow, and double-bind checks (isolated per poisoning probe).
    {
        qiv::gfx::VulkanWireDecoder neg_d(svc);
        const auto [r1, m1] = alloc_mem(neg_d, 8192ULL, 1u);
        REQUIRE(r1 == VK_SUCCESS);
        const uint64_t b1 = create_buf(neg_d, 4096ULL);
        REQUIRE(bind_buf(neg_d, b1, m1, 128ULL) == VK_ERROR_INITIALIZATION_FAILED); // misaligned (align=256)
        REQUIRE(neg_d.session_poisoned());
    }
    {
        qiv::gfx::VulkanWireDecoder neg_d(svc);
        const auto [r1, m1] = alloc_mem(neg_d, 8192ULL, 1u);
        REQUIRE(r1 == VK_SUCCESS);
        const uint64_t b1 = create_buf(neg_d, 4096ULL);
        REQUIRE(bind_buf(neg_d, b1, m1, 4096ULL + 256ULL) == VK_ERROR_INITIALIZATION_FAILED); // offset+req_size > 8192
        REQUIRE(neg_d.session_poisoned());
    }
    {
        qiv::gfx::VulkanWireDecoder neg_d(svc);
        const auto [r1, m1] = alloc_mem(neg_d, 8192ULL, 1u);
        REQUIRE(r1 == VK_SUCCESS);
        const uint64_t b1 = create_buf(neg_d, 4096ULL);
        REQUIRE(bind_buf(neg_d, b1, m1, 4096ULL) == VK_SUCCESS);
        REQUIRE(bind_buf(neg_d, b1, m1, 0ULL) == VK_ERROR_INITIALIZATION_FAILED); // double-bind rejected!
        REQUIRE(neg_d.session_poisoned());
    }
    state.free_mem_calls = 0u;
    state.destroy_buf_calls = 0u;

    const auto [m1_res, mem1] = alloc_mem(decoder, 8192ULL, 1u);
    REQUIRE(m1_res == VK_SUCCESS);
    const uint64_t buf1 = create_buf(decoder, 4096ULL);
    REQUIRE(bind_buf(decoder, buf1, mem1, 4096ULL) == VK_SUCCESS);

    // 2. Freeing bound memory defers host vkFreeMemory until bound buffer is destroyed, and blocks reuse/upload/download.
    {
        qiv::gfx::VulkanWireDecoder neg_d(svc);
        const auto [r1, nm1] = alloc_mem(neg_d, 8192ULL, 1u);
        REQUIRE(r1 == VK_SUCCESS);
        const uint64_t nb1 = create_buf(neg_d, 4096ULL);
        const uint64_t nb2 = create_buf(neg_d, 4096ULL);
        REQUIRE(bind_buf(neg_d, nb1, nm1, 0ULL) == VK_SUCCESS);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(nm1));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        REQUIRE(bind_buf(neg_d, nb2, nm1, 0ULL) == VK_ERROR_INITIALIZATION_FAILED); // pending_free rejected!
        REQUIRE(neg_d.session_poisoned());
    }
    {
        qiv::gfx::VulkanWireDecoder neg_d(svc);
        const auto [r1, nm1] = alloc_mem(neg_d, 8192ULL, 1u);
        REQUIRE(r1 == VK_SUCCESS);
        const uint64_t nb1 = create_buf(neg_d, 4096ULL);
        REQUIRE(bind_buf(neg_d, nb1, nm1, 0ULL) == VK_SUCCESS);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(nm1));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        qiv::gfx::VkWireWriter w;
        const std::array<uint8_t, 4> payload = {1u, 2u, 3u, 4u};
        REQUIRE(w.write_pod<uint64_t>(nm1));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_bytes(payload));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), rr).vk_result ==
                VK_ERROR_MEMORY_MAP_FAILED);
        REQUIRE(neg_d.session_poisoned());
    }
    {
        qiv::gfx::VulkanWireDecoder neg_d(svc);
        const auto [r1, nm1] = alloc_mem(neg_d, 8192ULL, 1u);
        REQUIRE(r1 == VK_SUCCESS);
        const uint64_t nb1 = create_buf(neg_d, 4096ULL);
        REQUIRE(bind_buf(neg_d, nb1, nm1, 0ULL) == VK_SUCCESS);
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(nm1));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rr).vk_result == VK_SUCCESS);
        }
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(nm1));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(4ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rr).vk_result ==
                VK_ERROR_MEMORY_MAP_FAILED);
        REQUIRE(neg_d.session_poisoned());
    }
    state.free_mem_calls = 0u;
    state.destroy_buf_calls = 0u;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem1));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(state.free_mem_calls == 0u); // deferred while buf1 is still bound!
    }
    const uint64_t buf_extra = create_buf(decoder, 4096ULL);

    // 3. Destroying buffer while BufferView is alive defers host vkDestroyBuffer (and chained vkFreeMemory) until view dies.
    uint64_t bv1 = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R32_UINT));
        REQUIRE(w.write_pod<uint64_t>(buf1));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(4096ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkCreateBufferView, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(bv1));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf1));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkDestroyBuffer, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(state.destroy_buf_calls == 0u); // deferred while bv1 is alive!
        REQUIRE(state.free_mem_calls == 0u);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(bv1));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkDestroyBufferView, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(state.destroy_bv_calls == 1u);
        REQUIRE(state.destroy_buf_calls == 1u); // flushed now!
        REQUIRE(state.free_mem_calls == 1u);    // chained deferred memory free flushed now!
    }

    // 4. Image -> ImageView -> Framebuffer refcount chain defers parent destruction safely.
    uint64_t img1 = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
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
        REQUIRE(w.write_pod<uint32_t>(0u)); // qf_count
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(img1));
    }
    uint64_t iv1 = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(img1));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(iv1));
    }
    uint64_t rp1 = 0ULL;
    {
        using qiv::gfx::vk_wire::WireAttachmentDescription;
        using qiv::gfx::vk_wire::WireAttachmentRef;
        const std::array<WireAttachmentDescription, 1> attachments = {{
            {.format = VK_FORMAT_R8G8B8A8_UNORM,
             .samples = VK_SAMPLE_COUNT_1_BIT,
             .load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
             .store_op = VK_ATTACHMENT_STORE_OP_STORE,
             .stencil_load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
             .stencil_store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE,
             .initial_layout = VK_IMAGE_LAYOUT_UNDEFINED,
             .final_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        }};
        const std::array<WireAttachmentRef, 1> colors = {{
            {0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        }};
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
        REQUIRE(w.write_array<WireAttachmentDescription>(attachments));
        REQUIRE(w.write_pod<uint32_t>(1u)); // subpass_count
        REQUIRE(w.write_pod<uint32_t>(0u)); // sp_flags
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_array<WireAttachmentRef>(nullptr, 0u)); // inputs
        REQUIRE(w.write_array<WireAttachmentRef>(colors));
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(nullptr, 0u)); // resolves
        REQUIRE(w.write_pod<uint32_t>(0u)); // has_ds
        qiv::gfx::vk_wire::WireAttachmentRef empty_ref{};
        REQUIRE(w.write_pod(empty_ref));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u)); // preserve
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireSubpassDependency>(nullptr, 0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(rp1));
    }
    uint64_t fb1 = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(rp1));
        REQUIRE(w.write_pod<uint32_t>(64u));
        REQUIRE(w.write_pod<uint32_t>(64u));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_array<uint64_t>(std::array<uint64_t, 1>{iv1}));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkCreateFramebuffer, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(fb1));
    }
    // Destroy image & image view while framebuffer still references view -> both deferred!
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(img1));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkDestroyImage, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(state.destroy_img_calls == 0u);
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(iv1));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkDestroyImageView, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(state.destroy_iv_calls == 0u);
        REQUIRE(state.destroy_img_calls == 0u);
    }
    // Destroy framebuffer -> cascades destroy_fb -> destroy_iv -> destroy_img cleanly!
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(fb1));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkDestroyFramebuffer, seq++), rr).vk_result == VK_SUCCESS);
        REQUIRE(state.destroy_fb_calls == 1u);
        REQUIRE(state.destroy_iv_calls == 1u);
        REQUIRE(state.destroy_img_calls == 1u);
    }

    // 5. Descriptor layout validation in vkUpdateDescriptorSets (even after layout handle destroyed!).
    uint64_t dsl1 = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
        REQUIRE(w.write_pod<uint32_t>(1u)); // binding_count
        REQUIRE(w.write_pod<uint32_t>(2u)); // binding=2
        REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
        REQUIRE(w.write_pod<uint32_t>(1u)); // count=1
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u)); // imm_count
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(dsl1));
    }
    uint64_t dp1 = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // flags
        REQUIRE(w.write_pod<uint32_t>(4u)); // max_sets
        REQUIRE(w.write_pod<uint32_t>(0u)); // max_inline_blocks
        qiv::gfx::vk_wire::WireDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4u};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(std::array{ps}));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(dp1));
    }
    uint64_t ds1 = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(dp1));
        REQUIRE(w.write_array<uint64_t>(std::array<uint64_t, 1>{dsl1}));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr);
        REQUIRE(rh.vk_result == VK_SUCCESS);
        auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 1u);
        ds1 = (*ids)[0];
    }
    // Destroy layout handle; DescriptorSetEntry must retain immutable layout snapshot!
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(dsl1));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(decoder, w.finish_packet(QIV_VK_OP_vkDestroyDescriptorSetLayout, seq++), rr).vk_result == VK_SUCCESS);
    }
    const auto [m2_res, mem2] = alloc_mem(decoder, 4096ULL, 0u);
    REQUIRE(m2_res == VK_SUCCESS);
    REQUIRE(bind_buf(decoder, buf_extra, mem2, 0ULL) == VK_SUCCESS);

    auto write_buf_ds = [&](qiv::gfx::VulkanWireDecoder& d,
                            uint64_t target_ds,
                            uint64_t target_buf,
                            uint32_t binding,
                            uint32_t arr_elem,
                            uint32_t desc_type,
                            uint64_t off,
                            uint64_t range) -> VkResult {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u)); // write_count
        REQUIRE(w.write_pod<uint64_t>(target_ds));
        REQUIRE(w.write_pod<uint32_t>(binding));
        REQUIRE(w.write_pod<uint32_t>(arr_elem));
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(desc_type));
        REQUIRE(w.write_pod<uint32_t>(1u)); // payload_kind = buffer
        qiv::gfx::vk_wire::WireDescriptorBufferInfo wb{};
        wb.buffer_id = target_buf;
        wb.offset = off;
        wb.range = range;
        REQUIRE(w.write_pod(wb));
        REQUIRE(w.write_pod<uint32_t>(0u)); // copy_count
        std::optional<qiv::gfx::VkWireReader> rr;
        return static_cast<VkResult>(
            dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rr).vk_result);
    };

    auto run_bad_ds_write = [&](uint32_t binding, uint32_t arr_elem, uint32_t desc_type, uint64_t off, uint64_t range) {
        qiv::gfx::VulkanWireDecoder neg_d(svc);
        uint64_t ndsl = 0ULL, ndp = 0ULL, nds = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(2u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ndsl));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(4u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            qiv::gfx::vk_wire::WireDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4u};
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(std::array{ps}));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(ndp));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(ndp));
            REQUIRE(w.write_array<uint64_t>(std::array<uint64_t, 1>{ndsl}));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            nds = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(ndsl));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(neg_d, w.finish_packet(QIV_VK_OP_vkDestroyDescriptorSetLayout, seq++), rr).vk_result == VK_SUCCESS);
        }
        const uint64_t nbuf = create_buf(neg_d, 4096ULL);
        REQUIRE(write_buf_ds(neg_d, nds, nbuf, binding, arr_elem, desc_type, off, range) ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(neg_d.session_poisoned());
    };

    run_bad_ds_write(99u, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0ULL, 4096ULL);
    run_bad_ds_write(2u, 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0ULL, 4096ULL);
    run_bad_ds_write(2u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0ULL, 4096ULL);
    run_bad_ds_write(2u, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048ULL, 4096ULL);
    REQUIRE(state.update_ds_calls == 0u);
    REQUIRE(write_buf_ds(decoder, ds1, buf_extra, 2u, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0ULL, 4096ULL) ==
            VK_SUCCESS);
    REQUIRE(state.update_ds_calls == 1u);

    // 6. Global quota across multiple sessions sharing one VulkanSessionRegistry (64 KiB cap).
    {
        qiv::gfx::VulkanWireDecoder decoder2(svc);
        const auto [a_res, a_mem] = alloc_mem(decoder2, 48ULL * 1024ULL, 0u);
        REQUIRE(a_res == VK_SUCCESS);
        (void)a_mem;
        // 4 KiB (mem2 in decoder) + 48 KiB (decoder2) = 52 KiB; another 20 KiB exceeds 64 KiB global cap!
        const auto [b_res, b_mem] = alloc_mem(decoder2, 20ULL * 1024ULL, 0u);
        REQUIRE(b_res == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        (void)b_mem;
        // Destroying decoder2 must release its 48 KiB global reservation and NOT call vkDeviceWaitIdle!
        decoder2.destroy_all();
        REQUIRE(state.device_wait_idle_calls == 0u);
        REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 4096ULL);
    }

    decoder.destroy_all();
    REQUIRE(state.device_wait_idle_calls == 0u);
    REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
    g_f1_mock = nullptr;
}

namespace {

struct F1CmdMockState {
    F1MockDriverState base{};
    uint32_t begin_cb_calls = 0u;
    uint32_t end_cb_calls = 0u;
    uint32_t reset_cb_calls = 0u;
    uint32_t cmd_copy_buf_calls = 0u;
    uint32_t cmd_copy_buf_to_img_calls = 0u;
    uint32_t cmd_fill_buf_calls = 0u;
    uint32_t cmd_update_buf_calls = 0u;
    uint32_t cmd_draw_indirect_calls = 0u;
    uint32_t cmd_bind_vb_calls = 0u;
    uint32_t cmd_barrier_calls = 0u;
    uint32_t cmd_bind_pipe_calls = 0u;
    uint32_t create_shader_calls = 0u;
    uint32_t create_fence_calls = 0u;
    uint32_t reset_cmd_pool_calls = 0u;
    uint32_t cmd_copy_img_to_buf_calls = 0u;
    uint32_t cmd_execute_cmds_calls = 0u;
    uint32_t queue_submit_calls = 0u;
    uint32_t create_dut_calls = 0u;
    uint32_t update_ds_with_template_calls = 0u;
    VkResult queue_submit_result = VK_SUCCESS;
};

F1CmdMockState* g_f1_cmd_mock = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL f1c_create_cmd_pool(
    VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* out) {
    *out = f1_alloc_handle<VkCommandPool>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_destroy_cmd_pool(VkDevice, VkCommandPool, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1c_alloc_cbs(
    VkDevice, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out) {
    for (uint32_t i = 0u; i < ai->commandBufferCount; ++i) {
        out[i] = f1_alloc_handle<VkCommandBuffer>();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_free_cbs(VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1c_begin_cb(VkCommandBuffer, const VkCommandBufferBeginInfo*) {
    ++g_f1_cmd_mock->begin_cb_calls;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL f1c_end_cb(VkCommandBuffer) {
    ++g_f1_cmd_mock->end_cb_calls;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL f1c_reset_cb(VkCommandBuffer, VkCommandBufferResetFlags) {
    ++g_f1_cmd_mock->reset_cb_calls;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_copy_buf(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy*) {
    ++g_f1_cmd_mock->cmd_copy_buf_calls;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_copy_buf_to_img(
    VkCommandBuffer, VkBuffer, VkImage, VkImageLayout, uint32_t, const VkBufferImageCopy*) {
    ++g_f1_cmd_mock->cmd_copy_buf_to_img_calls;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_fill_buf(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) {
    ++g_f1_cmd_mock->cmd_fill_buf_calls;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_update_buf(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, const void*) {
    ++g_f1_cmd_mock->cmd_update_buf_calls;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_draw_indirect(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) {
    ++g_f1_cmd_mock->cmd_draw_indirect_calls;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_bind_vb(
    VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*, const VkDeviceSize*) {
    ++g_f1_cmd_mock->cmd_bind_vb_calls;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_barrier(
    VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
    uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
    uint32_t, const VkImageMemoryBarrier*) {
    ++g_f1_cmd_mock->cmd_barrier_calls;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_bind_pipe(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) {
    ++g_f1_cmd_mock->cmd_bind_pipe_calls;
}
VKAPI_ATTR VkResult VKAPI_CALL f1c_create_shader(
    VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkShaderModule* out) {
    ++g_f1_cmd_mock->create_shader_calls;
    *out = f1_alloc_handle<VkShaderModule>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_destroy_shader(VkDevice, VkShaderModule, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1c_create_pipe_layout(
    VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* out) {
    *out = f1_alloc_handle<VkPipelineLayout>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_destroy_pipe_layout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1c_create_compute_pipes(
    VkDevice, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo*,
    const VkAllocationCallbacks*, VkPipeline* out) {
    for (uint32_t i = 0u; i < count; ++i) {
        out[i] = f1_alloc_handle<VkPipeline>();
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_destroy_pipe(VkDevice, VkPipeline, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1c_create_fence(
    VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* out) {
    ++g_f1_cmd_mock->create_fence_calls;
    *out = f1_alloc_handle<VkFence>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_destroy_fence(VkDevice, VkFence, const VkAllocationCallbacks*) {}
VKAPI_ATTR VkResult VKAPI_CALL f1c_get_fence_status(VkDevice, VkFence) {
    return VK_NOT_READY;
}
VKAPI_ATTR VkResult VKAPI_CALL f1c_wait_fences(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) {
    return VK_TIMEOUT;
}
VKAPI_ATTR VkResult VKAPI_CALL f1c_reset_cmd_pool(VkDevice, VkCommandPool, VkCommandPoolResetFlags) {
    ++g_f1_cmd_mock->reset_cmd_pool_calls;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_copy_img_to_buf(
    VkCommandBuffer, VkImage, VkImageLayout, VkBuffer, uint32_t, const VkBufferImageCopy*) {
    ++g_f1_cmd_mock->cmd_copy_img_to_buf_calls;
}
VKAPI_ATTR void VKAPI_CALL f1c_cmd_execute_commands(
    VkCommandBuffer, uint32_t, const VkCommandBuffer*) {
    ++g_f1_cmd_mock->cmd_execute_cmds_calls;
}
VKAPI_ATTR VkResult VKAPI_CALL f1c_queue_submit(
    VkQueue, uint32_t, const VkSubmitInfo*, VkFence) {
    ++g_f1_cmd_mock->queue_submit_calls;
    return g_f1_cmd_mock->queue_submit_result;
}
VKAPI_ATTR VkResult VKAPI_CALL f1c_create_dut(
    VkDevice, const VkDescriptorUpdateTemplateCreateInfo*, const VkAllocationCallbacks*,
    VkDescriptorUpdateTemplate* out) {
    ++g_f1_cmd_mock->create_dut_calls;
    *out = f1_alloc_handle<VkDescriptorUpdateTemplate>();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL f1c_destroy_dut(
    VkDevice, VkDescriptorUpdateTemplate, const VkAllocationCallbacks*) {}
VKAPI_ATTR void VKAPI_CALL f1c_update_ds_with_template(
    VkDevice, VkDescriptorSet, VkDescriptorUpdateTemplate, const void*) {
    ++g_f1_cmd_mock->update_ds_with_template_calls;
}

qiv::gfx::QivVkDispatchTable make_f1_cmd_mock_dispatch() noexcept {
    auto vk = make_f1_mock_dispatch();
    vk.vkCreateCommandPool = &f1c_create_cmd_pool;
    vk.vkDestroyCommandPool = &f1c_destroy_cmd_pool;
    vk.vkAllocateCommandBuffers = &f1c_alloc_cbs;
    vk.vkFreeCommandBuffers = &f1c_free_cbs;
    vk.vkBeginCommandBuffer = &f1c_begin_cb;
    vk.vkEndCommandBuffer = &f1c_end_cb;
    vk.vkResetCommandBuffer = &f1c_reset_cb;
    vk.vkCmdCopyBuffer = &f1c_cmd_copy_buf;
    vk.vkCmdCopyBufferToImage = &f1c_cmd_copy_buf_to_img;
    vk.vkCmdFillBuffer = &f1c_cmd_fill_buf;
    vk.vkCmdUpdateBuffer = &f1c_cmd_update_buf;
    vk.vkCmdDrawIndirect = &f1c_cmd_draw_indirect;
    vk.vkCmdBindVertexBuffers = &f1c_cmd_bind_vb;
    vk.vkCmdPipelineBarrier = &f1c_cmd_barrier;
    vk.vkCmdBindPipeline = &f1c_cmd_bind_pipe;
    vk.vkCreateShaderModule = &f1c_create_shader;
    vk.vkDestroyShaderModule = &f1c_destroy_shader;
    vk.vkCreatePipelineLayout = &f1c_create_pipe_layout;
    vk.vkDestroyPipelineLayout = &f1c_destroy_pipe_layout;
    vk.vkCreateComputePipelines = &f1c_create_compute_pipes;
    vk.vkDestroyPipeline = &f1c_destroy_pipe;
    vk.vkCreateFence = &f1c_create_fence;
    vk.vkDestroyFence = &f1c_destroy_fence;
    vk.vkGetFenceStatus = &f1c_get_fence_status;
    vk.vkWaitForFences = &f1c_wait_fences;
    vk.vkResetCommandPool = &f1c_reset_cmd_pool;
    vk.vkCmdCopyImageToBuffer = &f1c_cmd_copy_img_to_buf;
    vk.vkCmdExecuteCommands = &f1c_cmd_execute_commands;
    vk.vkQueueSubmit = &f1c_queue_submit;
    vk.vkCreateDescriptorUpdateTemplate = &f1c_create_dut;
    vk.vkDestroyDescriptorUpdateTemplate = &f1c_destroy_dut;
    vk.vkUpdateDescriptorSetWithTemplate = &f1c_update_ds_with_template;
    return vk;
}

} // namespace

TEST_CASE("F1 Command Replay: bounds, layout, bind-point, pending-destroy, atomic CB reset, and fail-closed poisoning",
          "[gfx][vulkan][f1_cmd]") {
    F1CmdMockState state{};
    g_f1_mock = &state.base;
    g_f1_cmd_mock = &state;
    const auto mock_vk = make_f1_cmd_mock_dispatch();

    auto make_env = [&]() {
        auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
        auto svc = make_f1_mock_services(mock_vk, reg);
        return std::make_unique<qiv::gfx::VulkanWireDecoder>(svc);
    };

    auto setup_basic_objects = [&](qiv::gfx::VulkanWireDecoder& d,
                                   uint64_t& out_cb,
                                   uint64_t& out_buf,
                                   uint64_t& out_img,
                                   uint64_t& out_compute_pipe) {
        uint64_t seq = 1ULL;
        uint64_t pool_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(pool_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(pool_id));
            REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            REQUIRE(w.write_pod<uint32_t>(1u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            out_cb = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT));
            REQUIRE(w.write_pod<uint64_t>(4096ULL));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(out_buf));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(64u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(2u)); // 2 mip levels
            REQUIRE(w.write_pod<uint32_t>(2u)); // 2 array layers
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(out_img));
        }
        uint64_t sm_id = 0ULL;
        {
            const auto spv = make_minimal_compute_spirv();
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_bytes(spv.data(), spv.size() * sizeof(uint32_t)));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(sm_id));
        }
        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(pl_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint64_t>(sm_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(pl_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            out_compute_pipe = (*ids)[0];
        }
    };

    auto run_bad_blob = [&](const auto& fill_stream_fn, uint32_t cmd_count = 1u) {
        auto d = make_env();
        uint64_t cb = 0ULL, buf = 0ULL, img = 0ULL, cpipe = 0ULL;
        setup_basic_objects(*d, cb, buf, img, cpipe);
        qiv::gfx::VkWireWriter stream(false);
        fill_stream_fn(*d, stream, buf, img, cpipe);
        qiv::gfx::VkWireWriter bw;
        write_cmd_blob_packet(bw, cb, 0u, cmd_count, stream);
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(*d, bw.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, 100ULL), rr);
        REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(d->session_poisoned());
        const auto* cb_entry = d->resource_table().find_command_buffer(cb);
        REQUIRE(cb_entry != nullptr);
        REQUIRE_FALSE(cb_entry->valid_executable);
        // Subsequent valid packet on poisoned session must return VK_ERROR_DEVICE_LOST without calling host Vulkan!
        const uint32_t fences_before = state.create_fence_calls;
        qiv::gfx::VkWireWriter fw;
        REQUIRE(fw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> frr;
        REQUIRE(dispatch_and_open_reply(*d, fw.finish_packet(QIV_VK_OP_vkCreateFence, 101ULL), frr).vk_result ==
                VK_ERROR_DEVICE_LOST);
        REQUIRE(state.create_fence_calls == fences_before);
    };

    // 1. vkCmdCopyBuffer OOB (srcOffset + size > buf->size)
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBuffer));
        REQUIRE(s.write_pod<uint64_t>(buf));
        REQUIRE(s.write_pod<uint64_t>(buf));
        const std::array<qiv::gfx::vk_wire::WireBufferCopy, 1> regs = {{{2048ULL, 0ULL, 4096ULL}}};
        REQUIRE(s.write_array<qiv::gfx::vk_wire::WireBufferCopy>(regs));
    });
    REQUIRE(state.cmd_copy_buf_calls == 0u);

    // 2. vkCmdCopyBufferToImage mipLevel >= mip_levels & extent > mip_dim & layer OOB
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t img, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage));
        REQUIRE(s.write_pod<uint64_t>(buf));
        REQUIRE(s.write_pod<uint64_t>(img));
        REQUIRE(s.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
        const std::array<qiv::gfx::vk_wire::WireBufferImageCopy, 1> regs = {{
            {0ULL, 0u, 0u, {VK_IMAGE_ASPECT_COLOR_BIT, 2u, 0u, 1u}, {0, 0, 0}, {16u, 16u, 1u}},
        }};
        REQUIRE(s.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regs));
    });
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t img, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage));
        REQUIRE(s.write_pod<uint64_t>(buf));
        REQUIRE(s.write_pod<uint64_t>(img));
        REQUIRE(s.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
        // mip 1 is 32x32, so offset(16) + extent(32) = 48 > 32
        const std::array<qiv::gfx::vk_wire::WireBufferImageCopy, 1> regs = {{
            {0ULL, 0u, 0u, {VK_IMAGE_ASPECT_COLOR_BIT, 1u, 0u, 1u}, {16, 0, 0}, {32u, 16u, 1u}},
        }};
        REQUIRE(s.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regs));
    });
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t img, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage));
        REQUIRE(s.write_pod<uint64_t>(buf));
        REQUIRE(s.write_pod<uint64_t>(img));
        REQUIRE(s.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
        // arrayLayers = 2, so baseArrayLayer=1 + layerCount=2 > 2
        const std::array<qiv::gfx::vk_wire::WireBufferImageCopy, 1> regs = {{
            {0ULL, 0u, 0u, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 2u}, {0, 0, 0}, {16u, 16u, 1u}},
        }};
        REQUIRE(s.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(regs));
    });
    REQUIRE(state.cmd_copy_buf_to_img_calls == 0u);

    // 3. vkCmdFillBuffer unaligned offset & vkCmdUpdateBuffer OOB
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdFillBuffer));
        QivVkPodCmdFillBuffer p{buf, 2ULL, 16ULL, 0x11223344u};
        REQUIRE(s.write_pod(p));
    });
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdUpdateBuffer));
        REQUIRE(s.write_pod<uint64_t>(buf));
        REQUIRE(s.write_pod<uint64_t>(4092ULL));
        const std::array<uint8_t, 8> data{};
        REQUIRE(s.write_bytes(data));
    });
    REQUIRE(state.cmd_fill_buf_calls == 0u);
    REQUIRE(state.cmd_update_buf_calls == 0u);

    // 4. vkCmdDrawIndirect OOB, vkCmdBindVertexBuffers OOB, vkCmdPipelineBarrier invalid layout
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdDrawIndirect));
        QivVkPodCmdDrawIndirect p{buf, 4080ULL, 2u, 16u}; // 4080 + 16 + 16 > 4096
        REQUIRE(s.write_pod(p));
    });
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindVertexBuffers));
        REQUIRE(s.write_pod<uint32_t>(0u));
        REQUIRE(s.write_array<uint64_t>(std::array<uint64_t, 1>{buf}));
        REQUIRE(s.write_array<uint64_t>(std::array<uint64_t, 1>{8192ULL}));
    });
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t, uint64_t img, uint64_t) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdPipelineBarrier));
        REQUIRE(s.write_pod<uint32_t>(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT));
        REQUIRE(s.write_pod<uint32_t>(VK_PIPELINE_STAGE_TRANSFER_BIT));
        REQUIRE(s.write_pod<uint32_t>(0u));
        REQUIRE(s.write_array<qiv::gfx::vk_wire::WireMemoryBarrier>(nullptr, 0u));
        REQUIRE(s.write_array<qiv::gfx::vk_wire::WireBufferMemoryBarrier>(nullptr, 0u));
        const std::array<qiv::gfx::vk_wire::WireImageMemoryBarrier, 1> imbs = {{
            {0u, 0u, 0x77777777u, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
             img, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u}, 0u},
        }};
        REQUIRE(s.write_array<qiv::gfx::vk_wire::WireImageMemoryBarrier>(imbs));
    });
    REQUIRE(state.cmd_draw_indirect_calls == 0u);
    REQUIRE(state.cmd_bind_vb_calls == 0u);
    REQUIRE(state.cmd_barrier_calls == 0u);

    // 5. Bind-point mismatch (binding COMPUTE pipeline with GRAPHICS bind point)
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t, uint64_t, uint64_t cpipe) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindPipeline));
        REQUIRE(s.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(s.write_pod<uint64_t>(cpipe));
    });
    REQUIRE(state.cmd_bind_pipe_calls == 0u);

    // 6. Using a pending_destroy buffer or pending_free memory inside a command blob
    run_bad_blob([](qiv::gfx::VulkanWireDecoder& d, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t, uint64_t) {
        // Create a BufferView so vkDestroyBuffer leaves `buf` pending_destroy
        uint64_t seq = 50ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R32_UINT));
            REQUIRE(w.write_pod<uint64_t>(buf));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(4096ULL));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateBufferView, seq++), rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(buf));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkDestroyBuffer, seq++), rr).vk_result == VK_SUCCESS);
        }
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdFillBuffer));
        QivVkPodCmdFillBuffer p{buf, 0ULL, 16ULL, 0u};
        REQUIRE(s.write_pod(p));
    });

    // 7. Atomic recording: cmd #1 valid (vkCmdBindPipeline), cmd #2 OOB (vkCmdCopyBuffer) -> vkResetCommandBuffer called!
    const uint32_t resets_before = state.reset_cb_calls;
    run_bad_blob([](auto&, qiv::gfx::VkWireWriter& s, uint64_t buf, uint64_t, uint64_t cpipe) {
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdBindPipeline));
        REQUIRE(s.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_COMPUTE));
        REQUIRE(s.write_pod<uint64_t>(cpipe));
        REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBuffer));
        REQUIRE(s.write_pod<uint64_t>(buf));
        REQUIRE(s.write_pod<uint64_t>(buf));
        const std::array<qiv::gfx::vk_wire::WireBufferCopy, 1> regs = {{{0ULL, 0ULL, 8192ULL}}};
        REQUIRE(s.write_array<qiv::gfx::vk_wire::WireBufferCopy>(regs));
    }, 2u);
    REQUIRE(state.reset_cb_calls == resets_before + 1u);

    // 8. Normal transient Vulkan errors (VK_NOT_READY, VK_TIMEOUT) must NOT poison the session!
    {
        auto d = make_env();
        uint64_t fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*d, w.finish_packet(QIV_VK_OP_vkCreateFence, 1ULL), rr).vk_result == VK_SUCCESS);
            REQUIRE(rr->read_pod(fence_id));
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint64_t>(fence_id));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*d, w.finish_packet(QIV_VK_OP_vkGetFenceStatus, 2ULL), rr).vk_result == VK_NOT_READY);
            REQUIRE_FALSE(d->session_poisoned());
        }
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*d, w.finish_packet(QIV_VK_OP_vkWaitForFences, 3ULL), rr).vk_result == VK_TIMEOUT);
            REQUIRE_FALSE(d->session_poisoned());
        }
        // Subsequent valid call still succeeds!
        {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(*d, w.finish_packet(QIV_VK_OP_vkCreateFence, 4ULL), rr).vk_result == VK_SUCCESS);
        }
    }

    g_f1_cmd_mock = nullptr;
    g_f1_mock = nullptr;
}

TEST_CASE("F1 SPIR-V Validation: valid shaders pass; malformed, OOB-limit, and broken SSA shaders fail before host driver",
          "[gfx][vulkan][f1_spirv]") {
    // 1. Valid minimal SPIR-V modules pass validator.
    {
        const auto comp = make_minimal_compute_spirv();
        const auto res_comp = qiv::gfx::validate_guest_spirv(comp, VK_API_VERSION_1_3);
        INFO(res_comp.diagnostic);
        REQUIRE(res_comp.valid);

        const auto vert = make_minimal_vertex_spirv();
        const auto res_vert = qiv::gfx::validate_guest_spirv(vert, VK_API_VERSION_1_3);
        INFO(res_vert.diagnostic);
        REQUIRE(res_vert.valid);

        const auto frag = make_minimal_fragment_spirv();
        const auto res_frag = qiv::gfx::validate_guest_spirv(frag, VK_API_VERSION_1_3);
        INFO(res_frag.diagnostic);
        REQUIRE(res_frag.valid);
    }

    // 2. Bad magic, truncated instruction, invalid opcode, broken SSA, ID bound > 65536, > 4 MiB all fail.
    {
        const std::array<uint32_t, 5> bad_magic = {0x12345678u, 0x00010000u, 0u, 2u, 0u};
        REQUIRE_FALSE(qiv::gfx::validate_guest_spirv(bad_magic, VK_API_VERSION_1_3).valid);

        auto truncated = make_minimal_compute_spirv();
        truncated.pop_back();
        REQUIRE_FALSE(qiv::gfx::validate_guest_spirv(truncated, VK_API_VERSION_1_3).valid);

        // Invalid opcode (word count=1, opcode=0xFFFF)
        auto bad_op = make_minimal_compute_spirv();
        bad_op.push_back((1u << 16u) | 0xFFFFu);
        REQUIRE_FALSE(qiv::gfx::validate_guest_spirv(bad_op, VK_API_VERSION_1_3).valid);

        // Broken SSA / type mismatch: corrupt OpFunction result type ID to an undefined ID (999)
        auto broken_ssa = make_minimal_compute_spirv();
        // Replace the OpEntryPoint function ID with an undefined ID 99
        bool mutated = false;
        for (size_t i = 5u; i + 2u < broken_ssa.size(); ) {
            const uint32_t wc = broken_ssa[i] >> 16u;
            const uint32_t op = broken_ssa[i] & 0xFFFFu;
            if (wc == 0u || i + wc > broken_ssa.size()) {
                break;
            }
            if (op == 15u /* OpEntryPoint */ && wc >= 3u) {
                broken_ssa[i + 2u] = 99u; // undefined function ID!
                mutated = true;
                break;
            }
            i += wc;
        }
        REQUIRE(mutated);
        REQUIRE_FALSE(qiv::gfx::validate_guest_spirv(broken_ssa, VK_API_VERSION_1_3).valid);

        // ID bound > 65536 (exceeds strict universal limit!)
        auto huge_bound = make_minimal_compute_spirv();
        huge_bound[3] = 70000u;
        REQUIRE_FALSE(qiv::gfx::validate_guest_spirv(huge_bound, VK_API_VERSION_1_3).valid);

        // Bytecode > 4 MiB (> 1,048,576 words)
        std::vector<uint32_t> oversized(1048577u, 0u);
        oversized[0] = 0x07230203u;
        oversized[1] = 0x00010000u;
        oversized[3] = 2u;
        REQUIRE_FALSE(qiv::gfx::validate_guest_spirv(oversized, VK_API_VERSION_1_3).valid);
    }

    // 3. End-to-end mock-dispatch decoder: invalid SPIR-V returns VK_ERROR_INITIALIZATION_FAILED,
    // poisons session, and NEVER invokes host vkCreateShaderModule (0 calls).
    F1CmdMockState state{};
    g_f1_mock = &state.base;
    g_f1_cmd_mock = &state;
    const auto mock_vk = make_f1_cmd_mock_dispatch();

    auto send_shader = [&](const std::vector<uint32_t>& spv, VkResult expected_res, bool expected_poison) {
        auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
        auto svc = make_f1_mock_services(mock_vk, reg);
        qiv::gfx::VulkanWireDecoder d(svc);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(spv.data(), spv.size() * sizeof(uint32_t)));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 1ULL), rr);
        REQUIRE(rh.vk_result == expected_res);
        REQUIRE(d.session_poisoned() == expected_poison);
    };

    auto bad_ssa = make_minimal_compute_spirv();
    bad_ssa[3] = 70000u; // exceeds max_id_bound=65536
    send_shader(bad_ssa, VK_ERROR_INITIALIZATION_FAILED, true);
    REQUIRE(state.create_shader_calls == 0u);

    auto truncated = make_minimal_compute_spirv();
    truncated.pop_back();
    send_shader(truncated, VK_ERROR_INITIALIZATION_FAILED, true);
    REQUIRE(state.create_shader_calls == 0u);

    // Valid compute SPIR-V passes validation and invokes host vkCreateShaderModule once.
    send_shader(make_minimal_compute_spirv(), VK_SUCCESS, false);
    REQUIRE(state.create_shader_calls == 1u);

    g_f1_cmd_mock = nullptr;
    g_f1_mock = nullptr;
}

TEST_CASE("F9 Present Bridge: app-thread SIGNAL_RELEASE_ANDROID_IMAGE settles copy before returning so compositor never stalls",
          "[gfx][vulkan][f9][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer F9 Vulkan Release Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    auto decoder = vk->create_wire_decoder(angle.get());
    REQUIRE(decoder != nullptr);

    qiv::gfx::ColorBufferToken cb1_tok{};
    const uint32_t cb1 = angle->create_color_buffer(64u, 64u, 0x1908u, 0ULL, {}, 0u, &cb1_tok);
    const uint32_t cb2 = angle->create_color_buffer(64u, 64u, 0x1908u);
    REQUIRE(cb1 != 0u);
    REQUIRE(cb2 != 0u);

    uint64_t seq = 1ULL;
    uint64_t sc_img = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(cb1));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(cb1_tok.bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, seq++), rr).vk_result == 0);
        REQUIRE(rr->read_pod(sc_img));
    }
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(sc_img));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE, seq++), rr).vk_result == 0);
    }

    // Release on app thread: SIGNAL_RELEASE_ANDROID_IMAGE must wait until copy settles before returning!
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(sc_img));
        REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE, seq++), rr).vk_result == 0);
    }
    // Immediately after SIGNAL_RELEASE_ANDROID_IMAGE returns, wait_color_buffer_vk_copy(cb1, 0ms) is ALREADY ready!
    REQUIRE(angle->wait_color_buffer_vk_copy(cb1, 0u));
    REQUIRE(angle->consume_color_buffer_vk_copy_ok(cb1));
    REQUIRE(angle->post_color_buffer(cb1) == 0);
    REQUIRE(angle->dropped_vk_frames_count() == 0ULL);

    // Posting cb2 concurrently runs at full speed with zero CPU readback.
    for (uint32_t i = 0u; i < 35u; ++i) {
        REQUIRE(angle->post_color_buffer(cb2) == 0);
    }

    decoder.reset();
    angle->destroy_color_buffer(cb2);
    angle->destroy_color_buffer(cb1);
    vk->shutdown();
    REQUIRE(vk->validation_error_count() == 0ULL);
    REQUIRE(vk->cpu_readback_count() == 0ULL);
    REQUIRE(angle->cpu_readback_count() == 0ULL);
}

TEST_CASE("F1 Review Fixes: secondary CB lifetime epochs, descriptor template validation, image copy buffer bounds, and strict session poisoning",
          "[gfx][vulkan][f1_cmd]") {
    F1CmdMockState state{};
    g_f1_mock = &state.base;
    g_f1_cmd_mock = &state;
    const auto mock_vk = make_f1_cmd_mock_dispatch();

    auto make_env = [&](bool enable_inline_ubo = true) {
        auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
        auto svc = make_f1_mock_services(mock_vk, reg);
        svc.queue = reinterpret_cast<VkQueue>(static_cast<uintptr_t>(0x1002u));
        svc.inline_uniform_block_enabled = enable_inline_ubo;
        return std::make_unique<qiv::gfx::VulkanWireDecoder>(svc);
    };

    auto create_cmd_pool = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t& seq) -> uint64_t {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rr).vk_result == VK_SUCCESS);
        uint64_t pool_id = 0ULL;
        REQUIRE(rr->read_pod(pool_id));
        return pool_id;
    };

    auto alloc_cb = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t& seq, uint64_t pool_id, uint32_t level) -> uint64_t {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(pool_id));
        REQUIRE(w.write_pod<uint32_t>(level));
        REQUIRE(w.write_pod<uint32_t>(1u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rr).vk_result == VK_SUCCESS);
        auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 1u);
        return (*ids)[0];
    };

    auto record_cb_blob = [&](qiv::gfx::VulkanWireDecoder& d,
                              uint64_t& seq,
                              uint64_t cb_id,
                              uint32_t has_inheritance,
                              uint32_t cmd_count,
                              const qiv::gfx::VkWireWriter& cmd_stream) -> VkResult {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(cb_id));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(has_inheritance));
        if (has_inheritance != 0u) {
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint8_t>(0u));
        }
        REQUIRE(w.write_pod<uint32_t>(cmd_count));
        REQUIRE(w.write_bytes(cmd_stream.bytes()));
        std::optional<qiv::gfx::VkWireReader> rr;
        return static_cast<VkResult>(
            dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, seq++), rr).vk_result);
    };

    auto submit_cb = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t& seq, uint64_t cb_id) -> VkResult {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
        REQUIRE(w.write_array<uint32_t>(nullptr, 0u));
        REQUIRE(w.write_array<uint64_t>(&cb_id, 1u));
        REQUIRE(w.write_array<uint64_t>(nullptr, 0u));
        REQUIRE(w.write_pod<uint8_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        return static_cast<VkResult>(
            dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rr).vk_result);
    };

    auto record_execute_secondary = [&](qiv::gfx::VulkanWireDecoder& d,
                                        uint64_t& seq,
                                        uint64_t primary_cb,
                                        uint64_t sec_cb) -> VkResult {
        qiv::gfx::VkWireWriter stream(false);
        REQUIRE(stream.write_pod<uint32_t>(QIV_VK_OP_vkCmdExecuteCommands));
        REQUIRE(stream.write_array<uint64_t>(&sec_cb, 1u));
        return record_cb_blob(d, seq, primary_cb, 0u, 1u, stream);
    };

    // 1a. Freeing secondary CB after primary recorded vkCmdExecuteCommands must fail vkQueueSubmit & poison.
    {
        auto d = make_env();
        uint64_t seq = 1ULL;
        const uint64_t pool_id = create_cmd_pool(*d, seq);
        const uint64_t pcb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        const uint64_t scb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        const qiv::gfx::VkWireWriter empty_stream(false);
        REQUIRE(record_cb_blob(*d, seq, scb, 1u, 0u, empty_stream) == VK_SUCCESS);
        REQUIRE(record_execute_secondary(*d, seq, pcb, scb) == VK_SUCCESS);

        qiv::gfx::VkWireWriter fw;
        REQUIRE(fw.write_pod<uint64_t>(pool_id));
        REQUIRE(fw.write_array<uint64_t>(&scb, 1u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*d, fw.finish_packet(QIV_VK_OP_vkFreeCommandBuffers, seq++), rr).vk_result == VK_SUCCESS);

        const uint32_t submits_before = state.queue_submit_calls;
        REQUIRE(submit_cb(*d, seq, pcb) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(d->session_poisoned());
        REQUIRE(state.queue_submit_calls == submits_before);
    }

    // 1b. Resetting secondary's command pool invalidates referencing primary CB.
    {
        auto d = make_env();
        uint64_t seq = 1ULL;
        const uint64_t ppool = create_cmd_pool(*d, seq);
        const uint64_t spool = create_cmd_pool(*d, seq);
        const uint64_t pcb = alloc_cb(*d, seq, ppool, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        const uint64_t scb = alloc_cb(*d, seq, spool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        const qiv::gfx::VkWireWriter empty_stream(false);
        REQUIRE(record_cb_blob(*d, seq, scb, 1u, 0u, empty_stream) == VK_SUCCESS);
        REQUIRE(record_execute_secondary(*d, seq, pcb, scb) == VK_SUCCESS);

        qiv::gfx::VkWireWriter rw;
        REQUIRE(rw.write_pod<uint64_t>(spool));
        REQUIRE(rw.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*d, rw.finish_packet(QIV_VK_OP_vkResetCommandPool, seq++), rr).vk_result == VK_SUCCESS);

        const uint32_t submits_before = state.queue_submit_calls;
        REQUIRE(submit_cb(*d, seq, pcb) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(d->session_poisoned());
        REQUIRE(state.queue_submit_calls == submits_before);
    }

    // 1c. Destroying secondary's command pool invalidates referencing primary CB.
    {
        auto d = make_env();
        uint64_t seq = 1ULL;
        const uint64_t ppool = create_cmd_pool(*d, seq);
        const uint64_t spool = create_cmd_pool(*d, seq);
        const uint64_t pcb = alloc_cb(*d, seq, ppool, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        const uint64_t scb = alloc_cb(*d, seq, spool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        const qiv::gfx::VkWireWriter empty_stream(false);
        REQUIRE(record_cb_blob(*d, seq, scb, 1u, 0u, empty_stream) == VK_SUCCESS);
        REQUIRE(record_execute_secondary(*d, seq, pcb, scb) == VK_SUCCESS);

        qiv::gfx::VkWireWriter dw;
        REQUIRE(dw.write_pod<uint64_t>(spool));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*d, dw.finish_packet(QIV_VK_OP_vkDestroyCommandPool, seq++), rr).vk_result == VK_SUCCESS);

        const uint32_t submits_before = state.queue_submit_calls;
        REQUIRE(submit_cb(*d, seq, pcb) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(d->session_poisoned());
        REQUIRE(state.queue_submit_calls == submits_before);
    }

    // 1d. Re-recording secondary CB bumps its epoch and invalidates primary CB recorded against earlier epoch.
    {
        auto d = make_env();
        uint64_t seq = 1ULL;
        const uint64_t pool_id = create_cmd_pool(*d, seq);
        const uint64_t pcb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        const uint64_t scb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        const qiv::gfx::VkWireWriter empty_stream(false);
        REQUIRE(record_cb_blob(*d, seq, scb, 1u, 0u, empty_stream) == VK_SUCCESS);
        REQUIRE(record_execute_secondary(*d, seq, pcb, scb) == VK_SUCCESS);
        REQUIRE(record_cb_blob(*d, seq, scb, 1u, 0u, empty_stream) == VK_SUCCESS);

        const uint32_t submits_before = state.queue_submit_calls;
        REQUIRE(submit_cb(*d, seq, pcb) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(d->session_poisoned());
        REQUIRE(state.queue_submit_calls == submits_before);
    }

    // 1e. Nested vkCmdExecuteCommands inside a secondary CB must be rejected at recording time.
    {
        auto d = make_env();
        uint64_t seq = 1ULL;
        const uint64_t pool_id = create_cmd_pool(*d, seq);
        const uint64_t scb1 = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        const uint64_t scb2 = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        const qiv::gfx::VkWireWriter empty_stream(false);
        REQUIRE(record_cb_blob(*d, seq, scb1, 1u, 0u, empty_stream) == VK_SUCCESS);

        qiv::gfx::VkWireWriter nested(false);
        REQUIRE(nested.write_pod<uint32_t>(QIV_VK_OP_vkCmdExecuteCommands));
        REQUIRE(nested.write_array<uint64_t>(&scb1, 1u));
        const uint32_t exec_before = state.cmd_execute_cmds_calls;
        REQUIRE(record_cb_blob(*d, seq, scb2, 1u, 1u, nested) == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(d->session_poisoned());
        REQUIRE(state.cmd_execute_cmds_calls == exec_before);
    }

    // 1f. Valid primary + unchanged secondary CB submits cleanly.
    {
        auto d = make_env();
        uint64_t seq = 1ULL;
        const uint64_t pool_id = create_cmd_pool(*d, seq);
        const uint64_t pcb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        const uint64_t scb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        const qiv::gfx::VkWireWriter empty_stream(false);
        REQUIRE(record_cb_blob(*d, seq, scb, 1u, 0u, empty_stream) == VK_SUCCESS);
        REQUIRE(record_execute_secondary(*d, seq, pcb, scb) == VK_SUCCESS);

        const uint32_t submits_before = state.queue_submit_calls;
        REQUIRE(submit_cb(*d, seq, pcb) == VK_SUCCESS);
        REQUIRE_FALSE(d->session_poisoned());
        REQUIRE(state.queue_submit_calls == submits_before + 1u);
    }

    // 2. vkUpdateDescriptorSetWithTemplate: layout compatibility, parent pending_destroy, inline UBO alignment.
    {
        auto create_dsl = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t& seq, uint32_t dtype, uint32_t count) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(dtype));
            REQUIRE(w.write_pod<uint32_t>(count));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_ALL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rr).vk_result == VK_SUCCESS);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };

        auto create_template = [&](qiv::gfx::VulkanWireDecoder& d,
                                   uint64_t& seq,
                                   uint64_t dsl_id,
                                   uint32_t dtype,
                                   uint32_t array_elem,
                                   uint32_t count) -> std::pair<VkResult, uint64_t> {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET));
            REQUIRE(w.write_pod<uint64_t>(dsl_id));
            REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint32_t>(0u));
            qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry e{};
            e.dst_binding = 0u;
            e.dst_array_element = array_elem;
            e.descriptor_count = count;
            e.descriptor_type = dtype;
            REQUIRE(w.write_array<qiv::gfx::vk_wire::WireDescriptorUpdateTemplateEntry>(&e, 1u));
            std::optional<qiv::gfx::VkWireReader> rr;
            const auto rh = dispatch_and_open_reply(
                d, w.finish_packet(QIV_VK_OP_vkCreateDescriptorUpdateTemplate, seq++), rr);
            uint64_t id = 0ULL;
            if (rh.vk_result == VK_SUCCESS) {
                REQUIRE(rr->read_pod(id));
            }
            return {static_cast<VkResult>(rh.vk_result), id};
        };

        auto alloc_ds = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t& seq, uint64_t dsl_id, uint32_t dtype) -> uint64_t {
            qiv::gfx::VkWireWriter pw;
            REQUIRE(pw.write_pod<uint32_t>(0u));
            REQUIRE(pw.write_pod<uint32_t>(4u));
            REQUIRE(pw.write_pod<uint32_t>(0u));
            const qiv::gfx::vk_wire::WireDescriptorPoolSize ps{dtype, 4u};
            REQUIRE(pw.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(&ps, 1u));
            std::optional<qiv::gfx::VkWireReader> prr;
            REQUIRE(dispatch_and_open_reply(d, pw.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), prr).vk_result == VK_SUCCESS);
            uint64_t pool_id = 0ULL;
            REQUIRE(prr->read_pod(pool_id));

            qiv::gfx::VkWireWriter aw;
            REQUIRE(aw.write_pod<uint64_t>(pool_id));
            REQUIRE(aw.write_array<uint64_t>(&dsl_id, 1u));
            std::optional<qiv::gfx::VkWireReader> arr;
            REQUIRE(dispatch_and_open_reply(d, aw.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), arr).vk_result == VK_SUCCESS);
            auto ids = arr->read_array<uint64_t>(4u);
            REQUIRE(ids.has_value());
            return (*ids)[0];
        };

        // 2a. Mismatched descriptor set layout (COMBINED_IMAGE_SAMPLER template used on STORAGE_BUFFER set).
        {
            auto d = make_env(true);
            uint64_t seq = 1ULL;
            const uint64_t dsl_img = create_dsl(*d, seq, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u);
            const uint64_t dsl_buf = create_dsl(*d, seq, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u);
            const auto [tres, tmpl_img] = create_template(*d, seq, dsl_img, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0u, 1u);
            REQUIRE(tres == VK_SUCCESS);
            const uint64_t set_buf = alloc_ds(*d, seq, dsl_buf, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);

            qiv::gfx::VkWireWriter uw;
            REQUIRE(uw.write_pod<uint64_t>(set_buf));
            REQUIRE(uw.write_pod<uint64_t>(tmpl_img));
            const qiv::gfx::vk_wire::WireDescriptorImageInfo di{};
            REQUIRE(uw.write_pod(di));
            const uint32_t calls_before = state.update_ds_with_template_calls;
            std::optional<qiv::gfx::VkWireReader> urr;
            REQUIRE(dispatch_and_open_reply(*d, uw.finish_packet(QIV_VK_OP_vkUpdateDescriptorSetWithTemplate, seq++), urr).vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(d->session_poisoned());
            REQUIRE(state.update_ds_with_template_calls == calls_before);
        }

        // 2b. Parent VkImage pending_destroy blocks ImageView descriptor template binding.
        {
            auto d = make_env(true);
            uint64_t seq = 1ULL;
            const uint64_t dsl_img = create_dsl(*d, seq, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u);
            const auto [tres, tmpl_img] = create_template(*d, seq, dsl_img, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0u, 1u);
            REQUIRE(tres == VK_SUCCESS);
            const uint64_t set_img = alloc_ds(*d, seq, dsl_img, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);

            qiv::gfx::VkWireWriter iw;
            REQUIRE(iw.write_pod<uint32_t>(0u));
            REQUIRE(iw.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(iw.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(iw.write_pod<uint32_t>(4u));
            REQUIRE(iw.write_pod<uint32_t>(4u));
            REQUIRE(iw.write_pod<uint32_t>(1u));
            REQUIRE(iw.write_pod<uint32_t>(1u));
            REQUIRE(iw.write_pod<uint32_t>(1u));
            REQUIRE(iw.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(iw.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(iw.write_pod<uint32_t>(VK_IMAGE_USAGE_SAMPLED_BIT));
            REQUIRE(iw.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(iw.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(iw.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> irr;
            REQUIRE(dispatch_and_open_reply(*d, iw.finish_packet(QIV_VK_OP_vkCreateImage, seq++), irr).vk_result == VK_SUCCESS);
            uint64_t img_id = 0ULL;
            REQUIRE(irr->read_pod(img_id));

            qiv::gfx::VkWireWriter ivw;
            REQUIRE(ivw.write_pod<uint32_t>(0u));
            REQUIRE(ivw.write_pod<uint64_t>(img_id));
            REQUIRE(ivw.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            REQUIRE(ivw.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(ivw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(ivw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(ivw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(ivw.write_pod<uint32_t>(VK_COMPONENT_SWIZZLE_IDENTITY));
            REQUIRE(ivw.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            REQUIRE(ivw.write_pod<uint32_t>(0u));
            REQUIRE(ivw.write_pod<uint32_t>(1u));
            REQUIRE(ivw.write_pod<uint32_t>(0u));
            REQUIRE(ivw.write_pod<uint32_t>(1u));
            std::optional<qiv::gfx::VkWireReader> ivrr;
            REQUIRE(dispatch_and_open_reply(*d, ivw.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), ivrr).vk_result == VK_SUCCESS);
            uint64_t iv_id = 0ULL;
            REQUIRE(ivrr->read_pod(iv_id));

            qiv::gfx::VkWireWriter diw;
            REQUIRE(diw.write_pod<uint64_t>(img_id));
            std::optional<qiv::gfx::VkWireReader> dirr;
            REQUIRE(dispatch_and_open_reply(*d, diw.finish_packet(QIV_VK_OP_vkDestroyImage, seq++), dirr).vk_result == VK_SUCCESS);

            qiv::gfx::VkWireWriter uw;
            REQUIRE(uw.write_pod<uint64_t>(set_img));
            REQUIRE(uw.write_pod<uint64_t>(tmpl_img));
            qiv::gfx::vk_wire::WireDescriptorImageInfo di{};
            di.image_view_id = iv_id;
            di.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            REQUIRE(uw.write_pod(di));
            const uint32_t calls_before = state.update_ds_with_template_calls;
            std::optional<qiv::gfx::VkWireReader> urr;
            REQUIRE(dispatch_and_open_reply(*d, uw.finish_packet(QIV_VK_OP_vkUpdateDescriptorSetWithTemplate, seq++), urr).vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(d->session_poisoned());
            REQUIRE(state.update_ds_with_template_calls == calls_before);
        }

        // 2c. Parent VkBuffer pending_destroy blocks BufferView descriptor template binding.
        {
            auto d = make_env(true);
            uint64_t seq = 1ULL;
            const uint64_t dsl_bv = create_dsl(*d, seq, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1u);
            const auto [tres, tmpl_bv] = create_template(*d, seq, dsl_bv, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 0u, 1u);
            REQUIRE(tres == VK_SUCCESS);
            const uint64_t set_bv = alloc_ds(*d, seq, dsl_bv, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER);

            qiv::gfx::VkWireWriter bw;
            REQUIRE(bw.write_pod<uint32_t>(0u));
            REQUIRE(bw.write_pod<uint32_t>(VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT));
            REQUIRE(bw.write_pod<uint64_t>(256ULL));
            REQUIRE(bw.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(bw.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> brr;
            REQUIRE(dispatch_and_open_reply(*d, bw.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), brr).vk_result == VK_SUCCESS);
            uint64_t buf_id = 0ULL;
            REQUIRE(brr->read_pod(buf_id));

            qiv::gfx::VkWireWriter bvw;
            REQUIRE(bvw.write_pod<uint32_t>(0u));
            REQUIRE(bvw.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(bvw.write_pod<uint64_t>(buf_id));
            REQUIRE(bvw.write_pod<uint64_t>(0ULL));
            REQUIRE(bvw.write_pod<uint64_t>(256ULL));
            std::optional<qiv::gfx::VkWireReader> bvrr;
            REQUIRE(dispatch_and_open_reply(*d, bvw.finish_packet(QIV_VK_OP_vkCreateBufferView, seq++), bvrr).vk_result == VK_SUCCESS);
            uint64_t bv_id = 0ULL;
            REQUIRE(bvrr->read_pod(bv_id));

            qiv::gfx::VkWireWriter dbw;
            REQUIRE(dbw.write_pod<uint64_t>(buf_id));
            std::optional<qiv::gfx::VkWireReader> dbrr;
            REQUIRE(dispatch_and_open_reply(*d, dbw.finish_packet(QIV_VK_OP_vkDestroyBuffer, seq++), dbrr).vk_result == VK_SUCCESS);

            qiv::gfx::VkWireWriter uw;
            REQUIRE(uw.write_pod<uint64_t>(set_bv));
            REQUIRE(uw.write_pod<uint64_t>(tmpl_bv));
            REQUIRE(uw.write_pod<uint64_t>(bv_id));
            const uint32_t calls_before = state.update_ds_with_template_calls;
            std::optional<qiv::gfx::VkWireReader> urr;
            REQUIRE(dispatch_and_open_reply(*d, uw.finish_packet(QIV_VK_OP_vkUpdateDescriptorSetWithTemplate, seq++), urr).vk_result == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(d->session_poisoned());
            REQUIRE(state.update_ds_with_template_calls == calls_before);
        }

        // 2d. Inline uniform block dstArrayElement not multiple of 4 rejected at template creation.
        {
            auto d = make_env(true);
            uint64_t seq = 1ULL;
            const uint64_t dsl_iub = create_dsl(*d, seq, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16u);
            const uint32_t dut_before = state.create_dut_calls;
            const auto [tres, tmpl_bad] = create_template(*d, seq, dsl_iub, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 2u, 4u);
            (void)tmpl_bad;
            REQUIRE(tres == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(d->session_poisoned());
            REQUIRE(state.create_dut_calls == dut_before);
        }
    }

    // 3. vkCmdCopyBufferToImage & vkCmdCopyImageToBuffer buffer byte-span validation.
    {
        auto create_buf = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t& seq, uint64_t bytes) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT));
            REQUIRE(w.write_pod<uint64_t>(bytes));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result == VK_SUCCESS);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };

        auto create_rgba_img = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t& seq, uint32_t w_px, uint32_t h_px) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            REQUIRE(w.write_pod<uint32_t>(w_px));
            REQUIRE(w.write_pod<uint32_t>(h_px));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
            REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            REQUIRE(w.write_pod<uint32_t>(0u));
            std::optional<qiv::gfx::VkWireReader> rr;
            REQUIRE(dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rr).vk_result == VK_SUCCESS);
            uint64_t id = 0ULL;
            REQUIRE(rr->read_pod(id));
            return id;
        };

        qiv::gfx::vk_wire::WireBufferImageCopy reg{};
        reg.buffer_offset = 0ULL;
        reg.buffer_row_length = 0u;
        reg.buffer_image_height = 0u;
        reg.image_subresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        reg.image_offset = {0, 0, 0};
        reg.image_extent = {32u, 32u, 1u};

        // 3a. CopyBufferToImage with 256B buffer < 4096B image region.
        {
            auto d = make_env();
            uint64_t seq = 1ULL;
            const uint64_t pool_id = create_cmd_pool(*d, seq);
            const uint64_t cb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
            const uint64_t small_buf = create_buf(*d, seq, 256ULL);
            const uint64_t img = create_rgba_img(*d, seq, 32u, 32u);

            qiv::gfx::VkWireWriter s(false);
            REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage));
            REQUIRE(s.write_pod<uint64_t>(small_buf));
            REQUIRE(s.write_pod<uint64_t>(img));
            REQUIRE(s.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
            REQUIRE(s.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(&reg, 1u));
            const uint32_t calls_before = state.cmd_copy_buf_to_img_calls;
            REQUIRE(record_cb_blob(*d, seq, cb, 0u, 1u, s) == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(d->session_poisoned());
            REQUIRE(state.cmd_copy_buf_to_img_calls == calls_before);
        }

        // 3b. CopyImageToBuffer with 256B buffer < 4096B image region.
        {
            auto d = make_env();
            uint64_t seq = 1ULL;
            const uint64_t pool_id = create_cmd_pool(*d, seq);
            const uint64_t cb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
            const uint64_t small_buf = create_buf(*d, seq, 256ULL);
            const uint64_t img = create_rgba_img(*d, seq, 32u, 32u);

            qiv::gfx::VkWireWriter s(false);
            REQUIRE(s.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyImageToBuffer));
            REQUIRE(s.write_pod<uint64_t>(img));
            REQUIRE(s.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL));
            REQUIRE(s.write_pod<uint64_t>(small_buf));
            REQUIRE(s.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(&reg, 1u));
            const uint32_t calls_before = state.cmd_copy_img_to_buf_calls;
            REQUIRE(record_cb_blob(*d, seq, cb, 0u, 1u, s) == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(d->session_poisoned());
            REQUIRE(state.cmd_copy_img_to_buf_calls == calls_before);
        }

        // 3c. CopyBufferToImage with exact 4096B passes; buffer_offset = 4 fails.
        {
            auto d = make_env();
            uint64_t seq = 1ULL;
            const uint64_t pool_id = create_cmd_pool(*d, seq);
            const uint64_t cb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
            const uint64_t exact_buf = create_buf(*d, seq, 4096ULL);
            const uint64_t img = create_rgba_img(*d, seq, 32u, 32u);

            qiv::gfx::VkWireWriter s_ok(false);
            REQUIRE(s_ok.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage));
            REQUIRE(s_ok.write_pod<uint64_t>(exact_buf));
            REQUIRE(s_ok.write_pod<uint64_t>(img));
            REQUIRE(s_ok.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
            REQUIRE(s_ok.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(&reg, 1u));
            const uint32_t calls_before = state.cmd_copy_buf_to_img_calls;
            REQUIRE(record_cb_blob(*d, seq, cb, 0u, 1u, s_ok) == VK_SUCCESS);
            REQUIRE_FALSE(d->session_poisoned());
            REQUIRE(state.cmd_copy_buf_to_img_calls == calls_before + 1u);

            auto reg_off = reg;
            reg_off.buffer_offset = 4ULL;
            qiv::gfx::VkWireWriter s_bad(false);
            REQUIRE(s_bad.write_pod<uint32_t>(QIV_VK_OP_vkCmdCopyBufferToImage));
            REQUIRE(s_bad.write_pod<uint64_t>(exact_buf));
            REQUIRE(s_bad.write_pod<uint64_t>(img));
            REQUIRE(s_bad.write_pod<uint32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
            REQUIRE(s_bad.write_array<qiv::gfx::vk_wire::WireBufferImageCopy>(&reg_off, 1u));
            REQUIRE(record_cb_blob(*d, seq, cb, 0u, 1u, s_bad) == VK_ERROR_INITIALIZATION_FAILED);
            REQUIRE(d->session_poisoned());
            REQUIRE(state.cmd_copy_buf_to_img_calls == calls_before + 1u);
        }
    }

    // 6. is_benign_vk_result must NOT exempt FEATURE_NOT_PRESENT, EXTENSION_NOT_PRESENT, or DEVICE_LOST.
    {
        auto d = make_env(false);
        qiv::gfx::VkWireWriter pw;
        REQUIRE(pw.write_pod<uint32_t>(0u));
        REQUIRE(pw.write_pod<uint32_t>(1u));
        REQUIRE(pw.write_pod<uint32_t>(1u)); // max_inline_blocks = 1 when disabled -> FEATURE_NOT_PRESENT
        const qiv::gfx::vk_wire::WireDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16u};
        REQUIRE(pw.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(&ps, 1u));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*d, pw.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, 1ULL), rr).vk_result ==
                VK_ERROR_FEATURE_NOT_PRESENT);
        REQUIRE(d->session_poisoned());
    }
    {
        auto d = make_env(true);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*d, w.finish_packet(QIV_VK_OP_vkQueueSubmit2, 1ULL), rr).vk_result ==
                VK_ERROR_EXTENSION_NOT_PRESENT);
        REQUIRE(d->session_poisoned());
    }
    {
        state.queue_submit_result = VK_ERROR_DEVICE_LOST;
        auto d = make_env(true);
        uint64_t seq = 1ULL;
        const uint64_t pool_id = create_cmd_pool(*d, seq);
        const uint64_t pcb = alloc_cb(*d, seq, pool_id, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        const qiv::gfx::VkWireWriter empty_stream(false);
        REQUIRE(record_cb_blob(*d, seq, pcb, 0u, 0u, empty_stream) == VK_SUCCESS);
        REQUIRE(submit_cb(*d, seq, pcb) == VK_ERROR_DEVICE_LOST);
        REQUIRE(d->session_poisoned());
        state.queue_submit_result = VK_SUCCESS;
    }

    g_f1_cmd_mock = nullptr;
    g_f1_mock = nullptr;
}

TEST_CASE("F9 Mutex Release: table.mutex() is not held across android image wait loops and destroy_all unblocks cleanly",
          "[gfx][vulkan][f9][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer F9 Mutex Wait Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    auto decoder = vk->create_wire_decoder(angle.get());
    REQUIRE(decoder != nullptr);

    qiv::gfx::ColorBufferToken cb1_tok{};
    const uint32_t cb1 = angle->create_color_buffer(64u, 64u, 0x1908u, 0ULL, {}, 0u, &cb1_tok);
    REQUIRE(cb1 != 0u);

    uint64_t sc_img = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(cb1));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(cb1_tok.bytes));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*decoder, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 1ULL), rr).vk_result == 0);
        REQUIRE(rr->read_pod(sc_img));
    }

    const uint64_t pending_ticket = angle->mark_color_buffer_vk_copy_pending(cb1);
    REQUIRE(pending_ticket > 0ULL);

    qiv::gfx::VkWireWriter aw;
    REQUIRE(aw.write_pod<uint64_t>(sc_img));
    REQUIRE(aw.write_pod<uint64_t>(0ULL));
    REQUIRE(aw.write_pod<uint64_t>(0ULL));
    const auto acq_pkt = aw.finish_packet(QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE, 2ULL);

    std::atomic<bool> waiter_started{false};
    std::vector<uint8_t> reply;
    std::thread waiter([&]() {
        waiter_started.store(true, std::memory_order_release);
        (void)decoder->dispatch_packet(acq_pkt, reply);
    });

    while (!waiter_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    // Acquire table.mutex() while ACQUIRE_ANDROID_IMAGE is inside its 2s wait loop.
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::lock_guard tbl_lock(decoder->resource_table().mutex());
        const auto lock_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        REQUIRE(lock_ms < 250);
    }

    // destroy_all() unblocks the wait cleanly with VK_ERROR_DEVICE_LOST without waiting the remaining ~1.9s.
    const auto dt0 = std::chrono::steady_clock::now();
    decoder->destroy_all();
    waiter.join();
    const auto destroy_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - dt0).count();
    REQUIRE(destroy_ms < 300);

    QivVkReplyHeader rhdr{};
    REQUIRE(qiv::gfx::validate_vk_reply_header(reply.data(), reply.size(), rhdr));
    REQUIRE(rhdr.vk_result == VK_ERROR_DEVICE_LOST);

    decoder.reset();
    angle->destroy_color_buffer(cb1);
    vk->shutdown();
}

TEST_CASE("S1.3 VulkanSessionRegistry enforces per-uid memory ceilings and system reserve across multiple sessions",
          "[gfx][vulkan][f8]") {
    F1MockDriverState state{};
    g_f1_mock = &state;
    const auto mock_vk = make_f1_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();

    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    constexpr uint64_t kGiB = 1024ULL * kMiB;

    auto make_session = [&](qiv::devices::GuestPrincipal who) {
        auto svc = make_f1_mock_services(mock_vk, reg);
        svc.principal = who;
        return std::make_unique<qiv::gfx::VulkanWireDecoder>(svc);
    };

    uint64_t seq = 1ULL;
    auto alloc_mem = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t bytes, uint32_t mtype) -> std::pair<VkResult, uint64_t> {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(bytes));
        REQUIRE(w.write_pod<uint32_t>(mtype));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr);
        uint64_t id = 0ULL;
        if (rh.vk_result == VK_SUCCESS) {
            REQUIRE(rr->read_pod(id));
        }
        return {static_cast<VkResult>(rh.vk_result), id};
    };

    auto free_mem = [&](qiv::gfx::VulkanWireDecoder& d, uint64_t mem_id) -> VkResult {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        std::optional<qiv::gfx::VkWireReader> rr;
        return static_cast<VkResult>(
            dispatch_and_open_reply(d, w.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rr).vk_result);
    };

    const qiv::devices::GuestPrincipal app_a{10100u, 2001u};
    const qiv::devices::GuestPrincipal app_a_second{10100u, 2002u};
    const qiv::devices::GuestPrincipal app_b{10101u, 2003u};
    const qiv::devices::GuestPrincipal sys_sf{1000u, 500u};

    // 1. Two sessions of app A share one 2 GiB per-uid ceiling; refusal does not poison either session.
    {
        auto dec_a1 = make_session(app_a);
        auto dec_a2 = make_session(app_a_second);
        auto dec_b = make_session(app_b);
        auto dec_sys = make_session(sys_sf);

        const auto [r_a1, m_a1] = alloc_mem(*dec_a1, 1536ULL * kMiB, 0u);
        REQUIRE(r_a1 == VK_SUCCESS);
        REQUIRE(m_a1 != 0ULL);

        const auto [r_a2, m_a2] = alloc_mem(*dec_a2, 512ULL * kMiB, 0u);
        REQUIRE(r_a2 == VK_SUCCESS);
        REQUIRE(m_a2 != 0ULL);

        // App A is now at 2 GiB across two sessions; one more page must fail cleanly without poisoning.
        REQUIRE(reg->uid_memory_bytes(app_a.uid) == 2ULL * kGiB);
        const auto [r_a2_over, m_a2_over] = alloc_mem(*dec_a2, 4096ULL, 0u);
        REQUIRE(r_a2_over == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        REQUIRE(m_a2_over == 0ULL);
        REQUIRE_FALSE(dec_a2->session_poisoned());
        REQUIRE_FALSE(dec_a1->session_poisoned());

        // App B still has its own budget up to the 3.5 GiB app pool cap (4 GiB - 512 MiB system reserve).
        const auto [r_b1, m_b1] = alloc_mem(*dec_b, 1536ULL * kMiB, 0u);
        REQUIRE(r_b1 == VK_SUCCESS);
        REQUIRE(m_b1 != 0ULL);

        // App pool is now 3.5 GiB; App B cannot consume the 512 MiB system reserve.
        const auto [r_b_over, m_b_over] = alloc_mem(*dec_b, 4096ULL, 0u);
        REQUIRE(r_b_over == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        REQUIRE(m_b_over == 0ULL);
        REQUIRE_FALSE(dec_b->session_poisoned());

        // System service can still allocate the full 512 MiB reserve, hitting the 4 GiB global ceiling.
        const auto [r_sys, m_sys] = alloc_mem(*dec_sys, 512ULL * kMiB, 0u);
        REQUIRE(r_sys == VK_SUCCESS);
        REQUIRE(m_sys != 0ULL);
        const auto [r_sys_over, m_sys_over] = alloc_mem(*dec_sys, 4096ULL, 0u);
        REQUIRE(r_sys_over == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        REQUIRE(m_sys_over == 0ULL);
        REQUIRE_FALSE(dec_sys->session_poisoned());

        // Freeing one allocation in A1 lets A2 allocate again immediately.
        REQUIRE(free_mem(*dec_a1, m_a1) == VK_SUCCESS);
        const auto [r_a2_retry, m_a2_retry] = alloc_mem(*dec_a2, 4096ULL, 0u);
        REQUIRE(r_a2_retry == VK_SUCCESS);
        REQUIRE(m_a2_retry != 0ULL);
    }
    REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
    REQUIRE(reg->global_mapped_bytes.load(std::memory_order_acquire) == 0ULL);
    REQUIRE(reg->uid_memory_bytes(app_a.uid) == 0ULL);
    REQUIRE(reg->uid_memory_bytes(app_b.uid) == 0ULL);
    REQUIRE(reg->uid_memory_bytes(sys_sf.uid) == 0ULL);
    REQUIRE(reg->tracked_memory_uid_count() == 0u);

    // 2. Host-visible (mapped) memory: two sessions of app A share the 512 MiB per-uid mapped ceiling,
    //    while app B and system reserve (256 MiB of 1 GiB) remain protected.
    {
        auto dec_a1 = make_session(app_a);
        auto dec_a2 = make_session(app_a_second);
        auto dec_b = make_session(app_b);
        auto dec_sys = make_session(sys_sf);

        const auto [r_a1, m_a1] = alloc_mem(*dec_a1, 256ULL * kMiB, 1u);
        REQUIRE(r_a1 == VK_SUCCESS);
        const auto [r_a2, m_a2] = alloc_mem(*dec_a2, 256ULL * kMiB, 1u);
        REQUIRE(r_a2 == VK_SUCCESS);
        const auto [r_a2_over, m_a2_over] = alloc_mem(*dec_a2, 4096ULL, 1u);
        REQUIRE(r_a2_over == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        REQUIRE(m_a2_over == 0ULL);
        REQUIRE_FALSE(dec_a2->session_poisoned());

        const auto [r_b1, m_b1] = alloc_mem(*dec_b, 256ULL * kMiB, 1u);
        REQUIRE(r_b1 == VK_SUCCESS);
        const auto [r_b_over, m_b_over] = alloc_mem(*dec_b, 4096ULL, 1u);
        REQUIRE(r_b_over == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        REQUIRE(m_b_over == 0ULL);
        REQUIRE_FALSE(dec_b->session_poisoned());

        const auto [r_sys, m_sys] = alloc_mem(*dec_sys, 256ULL * kMiB, 1u);
        REQUIRE(r_sys == VK_SUCCESS);
        REQUIRE(reg->global_mapped_bytes.load(std::memory_order_acquire) == 1ULL * kGiB);
        REQUIRE(reg->uid_mapped_bytes(app_a.uid) == 512ULL * kMiB);
        REQUIRE(reg->uid_mapped_bytes(app_b.uid) == 256ULL * kMiB);
        REQUIRE(reg->uid_mapped_bytes(sys_sf.uid) == 256ULL * kMiB);
        (void)m_a1;
        (void)m_a2;
        (void)m_b1;
        (void)m_sys;
    }
    REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
    REQUIRE(reg->global_mapped_bytes.load(std::memory_order_acquire) == 0ULL);
    REQUIRE(reg->tracked_memory_uid_count() == 0u);
}

TEST_CASE("S1.6 Vulkan wire v3 enforces token-bearing ColorBuffer bind payload and rejects v2 handshakes",
          "[gfx][vulkan][n1]") {
    static_assert(QIV_VK_WIRE_PROTOCOL_VERSION == 4u);

    // 1. Gralloc ColorBuffer resolver extracts both host_handle and exact 16-byte token.
    const uint8_t kTok[QIV_GRALLOC_TOKEN_BYTES] = {
        0x10u, 0x20u, 0x30u, 0x40u, 0x50u, 0x60u, 0x70u, 0x80u,
        0x90u, 0xA0u, 0xB0u, 0xC0u, 0xD0u, 0xE0u, 0xF0u, 0x05u};
    QivGrallocHandle gh{};
    qiv_gralloc_handle_init(&gh, 55u, 640u, 480u, 640u, 0x34324152u,
                            QIV_GRALLOC_USAGE_GPU_RENDER_TARGET, -1, kTok);
    const auto resolved = qiv::vk::resolve_gralloc_color_buffer(&gh);
    REQUIRE(resolved.has_value());
    REQUIRE(resolved->host_handle == 55u);
    REQUIRE(std::memcmp(resolved->token.data(), kTok, sizeof(kTok)) == 0);

    // 2. Wire decoder rejects v2 handshake and legacy 16-byte tokenless bind payload.
    F1MockDriverState state{};
    g_f1_mock = &state;
    const auto mock_vk = make_f1_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    auto svc = make_f1_mock_services(mock_vk, reg);

    {
        qiv::gfx::VulkanWireDecoder d(svc);
        qiv::gfx::QivVkHandshakeRequest old_v2{};
        old_v2.wire_protocol_version = 2u;
        old_v2.opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod(old_v2));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(
            d, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL), rr);
        REQUIRE(rh.vk_result == VK_ERROR_INCOMPATIBLE_DRIVER);
        REQUIRE(d.session_poisoned());
    }
    {
        qiv::gfx::VulkanWireDecoder d(svc);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(55u));
        REQUIRE(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
        REQUIRE(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(
            d, w.finish_packet(QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER, 1ULL), rr);
        REQUIRE(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(d.session_poisoned());
    }
}

TEST_CASE("S1.7 admit_color_buffer_bind deduplicates, caps 64 bindings/session, budgets RGBA8 bytes, and refunds on retire/teardown",
          "[gfx][vulkan][n2]") {
    using qiv::gfx::BindAdmission;
    using qiv::gfx::SwapchainBindingInfo;
    using qiv::gfx::VulkanHandleReservation;
    using qiv::gfx::VulkanResourceTable;

    F1MockDriverState state{};
    g_f1_mock = &state;
    const auto mock_vk = make_f1_mock_dispatch();

    // 1. 1000 repeat binds of one ColorBuffer leave 1 binding and unchanged memory/handle counters.
    {
        auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
        auto svc = make_f1_mock_services(mock_vk, reg);
        svc.principal = {10100u, 3001u};
        auto table = VulkanResourceTable::create(svc);

        const BindAdmission first = qiv::gfx::admit_color_buffer_bind(*table, 42u, 1920u, 1080u);
        REQUIRE(first.kind == BindAdmission::Kind::Admit);
        REQUIRE(first.charge_bytes == 1920ULL * 1080ULL * 4ULL);

        REQUIRE(table->try_charge_swapchain_memory(first.charge_bytes));
        VulkanHandleReservation res(table->live_counters(), 2u);
        REQUIRE(static_cast<bool>(res));
        res.commit();
        const uint64_t img_id = table->add_image(res, VulkanResourceTable::ImageEntry{
            .handle = f1_alloc_handle<VkImage>(),
            .width = 1920u,
            .height = 1080u,
            .is_swapchain_image = true,
        });
        SwapchainBindingInfo bi{};
        bi.angle_cb_id = 42u;
        bi.vk_image = table->find_image(img_id)->handle;
        bi.vk_memory = f1_alloc_handle<VkDeviceMemory>();
        bi.width = 1920u;
        bi.height = 1080u;
        bi.charged_bytes = first.charge_bytes;
        table->set_swapchain_binding(img_id, std::move(bi));

        for (uint32_t i = 0u; i < 1000u; ++i) {
            const BindAdmission repeat = qiv::gfx::admit_color_buffer_bind(*table, 42u, 1920u, 1080u);
            REQUIRE(repeat.kind == BindAdmission::Kind::UseExisting);
            REQUIRE(repeat.existing_image_id == img_id);
            REQUIRE(repeat.charge_bytes == 0ULL);
        }
        REQUIRE(table->swapchain_binding_count() == 1u);
        REQUIRE(table->total_memory_bytes() == first.charge_bytes);
        REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == first.charge_bytes);
        REQUIRE(reg->uid_memory_bytes(10100u) == first.charge_bytes);

        // Retiring the swapchain image returns bytes to session, per-uid, and global budgets.
        REQUIRE(table->retire_swapchain_image(img_id));
        REQUIRE(table->swapchain_binding_count() == 0u);
        REQUIRE(table->swapchain_image_for_color_buffer(42u) == 0ULL);
        REQUIRE(table->total_memory_bytes() == 0ULL);
        REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
        REQUIRE(reg->uid_memory_bytes(10100u) == 0ULL);
        REQUIRE(reg->tracked_memory_uid_count() == 0u);
        table->destroy_all();
    }

    // 2. Cap at 64 bindings per session; 65th distinct ColorBuffer is refused with VK_ERROR_OUT_OF_DEVICE_MEMORY.
    {
        auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
        auto svc = make_f1_mock_services(mock_vk, reg);
        svc.principal = {10101u, 3002u};
        auto table = VulkanResourceTable::create(svc);

        for (uint32_t cb = 1u; cb <= VulkanResourceTable::kMaxSwapchainBindingsPerSession; ++cb) {
            const BindAdmission a = qiv::gfx::admit_color_buffer_bind(*table, cb, 64u, 64u);
            REQUIRE(a.kind == BindAdmission::Kind::Admit);
            REQUIRE(table->try_charge_swapchain_memory(a.charge_bytes));
            VulkanHandleReservation res(table->live_counters(), 2u);
            REQUIRE(static_cast<bool>(res));
            res.commit();
            const uint64_t id = table->add_image(res, VulkanResourceTable::ImageEntry{
                .handle = f1_alloc_handle<VkImage>(),
                .width = 64u,
                .height = 64u,
                .is_swapchain_image = true,
            });
            SwapchainBindingInfo bi{};
            bi.angle_cb_id = cb;
            bi.vk_image = table->find_image(id)->handle;
            bi.vk_memory = f1_alloc_handle<VkDeviceMemory>();
            bi.width = 64u;
            bi.height = 64u;
            bi.charged_bytes = a.charge_bytes;
            table->set_swapchain_binding(id, std::move(bi));
        }
        REQUIRE(table->swapchain_binding_count() == 64u);
        const BindAdmission over64 = qiv::gfx::admit_color_buffer_bind(*table, 65u, 64u, 64u);
        REQUIRE(over64.kind == BindAdmission::Kind::Refuse);
        REQUIRE(over64.refuse_with == VK_ERROR_OUT_OF_DEVICE_MEMORY);

        // Existing cb #1 still deduplicates cleanly even at the 64-binding cap.
        const BindAdmission existing1 = qiv::gfx::admit_color_buffer_bind(*table, 1u, 64u, 64u);
        REQUIRE(existing1.kind == BindAdmission::Kind::UseExisting);

        // Teardown via destroy_all() returns every charged byte cleanly to zero.
        table->destroy_all();
        REQUIRE(table->swapchain_binding_count() == 0u);
        REQUIRE(table->total_memory_bytes() == 0ULL);
        REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
        REQUIRE(reg->tracked_memory_uid_count() == 0u);
    }

    // 3. Bind past per-uid / global budget returns VK_ERROR_OUT_OF_DEVICE_MEMORY.
    {
        auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
        reg->max_global_memory_bytes = 32ULL * 1024ULL * 1024ULL;
        reg->reserved_system_memory_bytes = 8ULL * 1024ULL * 1024ULL;
        reg->max_per_app_uid_memory_bytes = 16ULL * 1024ULL * 1024ULL; // 16 MiB per-uid cap
        auto svc = make_f1_mock_services(mock_vk, reg);
        svc.principal = {10102u, 3003u};
        auto table = VulkanResourceTable::create(svc);

        // 2048x2048 RGBA8 = 16 MiB -> fits once, second distinct CB exceeds 16 MiB per-uid budget!
        const BindAdmission b1 = qiv::gfx::admit_color_buffer_bind(*table, 100u, 2048u, 2048u);
        REQUIRE(b1.kind == BindAdmission::Kind::Admit);
        REQUIRE(b1.charge_bytes == 16ULL * 1024ULL * 1024ULL);
        REQUIRE(table->try_charge_swapchain_memory(b1.charge_bytes));

        const BindAdmission b2 = qiv::gfx::admit_color_buffer_bind(*table, 101u, 64u, 64u);
        REQUIRE(b2.kind == BindAdmission::Kind::Refuse);
        REQUIRE(b2.refuse_with == VK_ERROR_OUT_OF_DEVICE_MEMORY);

        table->release_swapchain_memory(b1.charge_bytes);
        REQUIRE(table->total_memory_bytes() == 0ULL);
        REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
        REQUIRE(reg->tracked_memory_uid_count() == 0u);
        table->destroy_all();
    }
}

TEST_CASE("S2.1 Benign VkResult codes and partial VK_PIPELINE_COMPILE_REQUIRED do not poison the session",
          "[gfx][vulkan][n4]") {
    F1MockDriverState state{};
    g_f1_mock = &state;
    const auto mock_vk = make_f1_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
    std::atomic<uint32_t> live_handles{0u};
    auto svc = make_f1_mock_services(mock_vk, reg);
    svc.live_vk_handles = &live_handles;

    auto dec = std::make_unique<qiv::gfx::VulkanWireDecoder>(svc);
    uint64_t seq = 1ULL;

    auto create_shader = [&](const std::vector<uint32_t>& words) -> uint64_t {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(words.data(), words.size() * sizeof(uint32_t)));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rr).vk_result ==
                VK_SUCCESS);
        uint64_t id = 0ULL;
        REQUIRE(rr->read_pod(id));
        REQUIRE(id != 0ULL);
        return id;
    };

    const uint64_t vs_id = create_shader(make_minimal_vertex_spirv());
    const uint64_t fs_id = create_shader(make_minimal_fragment_spirv());
    const uint64_t cs_id = create_shader(make_minimal_compute_spirv());

    uint64_t layout_id = 0ULL;
    {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rr).vk_result ==
                VK_SUCCESS);
        REQUIRE(rr->read_pod(layout_id));
    }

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
        REQUIRE(w.write_pod<uint32_t>(1u));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        const std::array<qiv::gfx::vk_wire::WireAttachmentRef, 1> colors = {
            qiv::gfx::vk_wire::WireAttachmentRef{0u, static_cast<uint32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)}};
        REQUIRE(w.write_array<qiv::gfx::vk_wire::WireAttachmentRef>(colors));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef{}));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass, seq++), rr).vk_result ==
                VK_SUCCESS);
        REQUIRE(rr->read_pod(rp_id));
    }

    auto create_probe_buffer = [&]() -> VkResult {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(VK_BUFFER_USAGE_TRANSFER_SRC_BIT));
        REQUIRE(w.write_pod<uint64_t>(256ULL));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<qiv::gfx::VkWireReader> rr;
        return static_cast<VkResult>(
            dispatch_and_open_reply(*dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rr).vk_result);
    };

    // 1. Graphics pipelines: VK_PIPELINE_COMPILE_REQUIRED with element 0 valid and element 1 null.
    {
        const uint32_t handles_before = live_handles.load(std::memory_order_acquire);
        const uint32_t global_before = reg->global_handles.load(std::memory_order_acquire);
        state.next_gfx_pipe_result = VK_PIPELINE_COMPILE_REQUIRED;
        state.next_gfx_pipe_second_null = true;

        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // cache
        REQUIRE(w.write_pod<uint32_t>(2u));   // createInfoCount
        const std::array<uint32_t, 2> flags_arr = {
            0u, static_cast<uint32_t>(VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT)};
        for (uint32_t idx = 0u; idx < 2u; ++idx) {
            REQUIRE(w.write_pod<uint32_t>(flags_arr[idx]));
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
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint8_t>(0u));
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            const qiv::gfx::vk_wire::WireViewport vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
            REQUIRE(w.write_array(&vp, 1u));
            REQUIRE(w.write_pod<uint32_t>(1u));
            const qiv::gfx::vk_wire::WireRect2D sc{0, 0, 64u, 64u};
            REQUIRE(w.write_array(&sc, 1u));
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
            REQUIRE(w.write_pod<uint8_t>(1u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<float>(1.0f));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<uint8_t>(0u));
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
            REQUIRE(w.write_pod<uint8_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(layout_id));
            REQUIRE(w.write_pod<uint64_t>(rp_id));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
            REQUIRE(w.write_pod<uint8_t>(0u));
        }

        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(
            *dec, w.finish_packet(QIV_VK_OP_vkCreateGraphicsPipelines, seq++), rr);
        REQUIRE(rh.vk_result == VK_PIPELINE_COMPILE_REQUIRED);
        REQUIRE_FALSE(dec->session_poisoned());
        REQUIRE(state.seen_gfx_pipe_flags.size() == 2u);
        REQUIRE(state.seen_gfx_pipe_flags[1] == VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT);
        REQUIRE(state.destroy_pipe_calls == 0u);
        const auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 2u);
        REQUIRE((*ids)[0] != 0ULL);
        REQUIRE((*ids)[1] == 0ULL);
        REQUIRE(rr->at_end());
        REQUIRE(live_handles.load(std::memory_order_acquire) == handles_before + 1u);
        REQUIRE(reg->global_handles.load(std::memory_order_acquire) == global_before + 1u);
        REQUIRE(create_probe_buffer() == VK_SUCCESS);
    }

    // 2. Compute pipelines: VK_PIPELINE_COMPILE_REQUIRED with element 0 valid and element 1 null.
    {
        const uint32_t handles_before = live_handles.load(std::memory_order_acquire);
        const uint32_t global_before = reg->global_handles.load(std::memory_order_acquire);
        state.next_comp_pipe_result = VK_PIPELINE_COMPILE_REQUIRED;
        state.next_comp_pipe_second_null = true;

        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(2u));
        const std::array<uint32_t, 2> flags_arr = {
            0u, static_cast<uint32_t>(VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT)};
        for (uint32_t idx = 0u; idx < 2u; ++idx) {
            REQUIRE(w.write_pod<uint32_t>(flags_arr[idx]));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            REQUIRE(w.write_pod<uint64_t>(cs_id));
            REQUIRE(w.write_string("main"));
            REQUIRE(w.write_pod<uint32_t>(0u));
            REQUIRE(w.write_pod<uint64_t>(layout_id));
            REQUIRE(w.write_pod<uint64_t>(0ULL));
            REQUIRE(w.write_pod<int32_t>(-1));
        }

        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(
            *dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rr);
        REQUIRE(rh.vk_result == VK_PIPELINE_COMPILE_REQUIRED);
        REQUIRE_FALSE(dec->session_poisoned());
        REQUIRE(state.seen_comp_pipe_flags.size() == 2u);
        REQUIRE(state.seen_comp_pipe_flags[1] == VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT);
        REQUIRE(state.destroy_pipe_calls == 0u);
        const auto ids = rr->read_array<uint64_t>(4u);
        REQUIRE(ids.has_value());
        REQUIRE(ids->size() == 2u);
        REQUIRE((*ids)[0] != 0ULL);
        REQUIRE((*ids)[1] == 0ULL);
        REQUIRE(rr->at_end());
        REQUIRE(live_handles.load(std::memory_order_acquire) == handles_before + 1u);
        REQUIRE(reg->global_handles.load(std::memory_order_acquire) == global_before + 1u);
        REQUIRE(create_probe_buffer() == VK_SUCCESS);
    }

    // 3. Normal Vulkan spec error codes must NOT poison the session.
    auto alloc_mem_expect = [&](uint32_t mtype, VkResult expected) {
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(4096ULL));
        REQUIRE(w.write_pod<uint32_t>(mtype));
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        const auto rh = dispatch_and_open_reply(
            *dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr);
        REQUIRE(rh.vk_result == expected);
        REQUIRE_FALSE(dec->session_poisoned());
        REQUIRE(create_probe_buffer() == VK_SUCCESS);
    };

    state.next_alloc_mem_result = VK_ERROR_TOO_MANY_OBJECTS;
    alloc_mem_expect(0u, VK_ERROR_TOO_MANY_OBJECTS);

    state.next_alloc_mem_result = VK_ERROR_FRAGMENTATION;
    alloc_mem_expect(0u, VK_ERROR_FRAGMENTATION);

    state.next_map_mem_result = VK_ERROR_MEMORY_MAP_FAILED;
    alloc_mem_expect(1u, VK_ERROR_MEMORY_MAP_FAILED);

    // 4. Device loss and protocol-error codes STILL poison the session.
    {
        state.next_create_buf_result = VK_ERROR_DEVICE_LOST;
        REQUIRE(create_probe_buffer() == VK_ERROR_DEVICE_LOST);
        REQUIRE(dec->session_poisoned());
    }
    dec->destroy_all();
    REQUIRE(state.destroy_pipe_calls == 2u);
    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);

    // Separate session checks VK_ERROR_UNKNOWN and VK_ERROR_INITIALIZATION_FAILED still poison.
    {
        auto d2 = std::make_unique<qiv::gfx::VulkanWireDecoder>(svc);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(99999ULL)); // unknown buffer
        REQUIRE(w.write_pod<uint64_t>(88888ULL));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*d2, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, 1ULL), rr).vk_result ==
                VK_ERROR_UNKNOWN);
        REQUIRE(d2->session_poisoned());
        d2->destroy_all();
    }
    {
        auto d3 = std::make_unique<qiv::gfx::VulkanWireDecoder>(svc);
        qiv::gfx::VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u)); // truncated vkCreateBuffer payload
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*d3, w.finish_packet(QIV_VK_OP_vkCreateBuffer, 1ULL), rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(d3->session_poisoned());
        d3->destroy_all();
    }
    REQUIRE(live_handles.load(std::memory_order_acquire) == 0u);
    REQUIRE(reg->global_handles.load(std::memory_order_acquire) == 0u);
}

TEST_CASE("S2.2 Host-visible vkAllocateMemory zeroes mapped memory and flushes non-coherent allocations",
          "[gfx][vulkan][n3]") {
    F1MockDriverState state{};
    g_f1_mock = &state;
    state.prefill_map_on_map = true;
    state.prefill_map_byte = 0xAAu;
    const auto mock_vk = make_f1_mock_dispatch();
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();

    constexpr uint64_t kBytes = 16384ULL;

    // 1. Host-visible + host-coherent memory: full range reads as 0x00 and no flush is needed.
    {
        auto svc = make_f1_mock_services(mock_vk, reg);
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;

        qiv::gfx::VkWireWriter aw;
        REQUIRE(aw.write_pod<uint64_t>(kBytes));
        REQUIRE(aw.write_pod<uint32_t>(1u)); // guest host-visible type
        REQUIRE(aw.write_pod<uint32_t>(0u));
        REQUIRE(aw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(dec, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result ==
                VK_SUCCESS);
        uint64_t mem_id = 0ULL;
        REQUIRE(rr->read_pod(mem_id));
        REQUIRE(mem_id != 0ULL);
        REQUIRE(state.flush_mapped_calls == 0u);

        qiv::gfx::VkWireWriter dw;
        REQUIRE(dw.write_pod<uint64_t>(mem_id));
        REQUIRE(dw.write_pod<uint64_t>(0ULL));
        REQUIRE(dw.write_pod<uint64_t>(kBytes));
        REQUIRE(dispatch_and_open_reply(dec, dw.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rr).vk_result ==
                VK_SUCCESS);
        std::span<const uint8_t> bytes;
        REQUIRE(rr->read_bytes(bytes));
        REQUIRE(bytes.size() == kBytes);
        bool all_zero = true;
        for (uint8_t b : bytes) {
            if (b != 0u) {
                all_zero = false;
                break;
            }
        }
        REQUIRE(all_zero);
        dec.destroy_all();
    }

    // 2. Host-visible NON-coherent memory: zeroes full range AND calls vkFlushMappedMemoryRanges.
    {
        state.flush_mapped_calls = 0u;
        state.last_flushed_memory = VK_NULL_HANDLE;
        auto svc = make_f1_mock_services(mock_vk, reg);
        svc.memory_properties.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT; // non-coherent
        qiv::gfx::VulkanWireDecoder dec(svc);
        uint64_t seq = 1ULL;

        qiv::gfx::VkWireWriter aw;
        REQUIRE(aw.write_pod<uint64_t>(kBytes));
        REQUIRE(aw.write_pod<uint32_t>(1u));
        REQUIRE(aw.write_pod<uint32_t>(0u));
        REQUIRE(aw.write_pod<uint64_t>(0ULL));
        std::optional<qiv::gfx::VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(dec, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rr).vk_result ==
                VK_SUCCESS);
        uint64_t mem_id = 0ULL;
        REQUIRE(rr->read_pod(mem_id));
        REQUIRE(mem_id != 0ULL);
        REQUIRE(state.flush_mapped_calls == 1u);
        REQUIRE(state.last_flushed_memory != VK_NULL_HANDLE);
        REQUIRE(state.last_flushed_offset == 0ULL);
        REQUIRE(state.last_flushed_size == VK_WHOLE_SIZE);

        qiv::gfx::VkWireWriter dw;
        REQUIRE(dw.write_pod<uint64_t>(mem_id));
        REQUIRE(dw.write_pod<uint64_t>(0ULL));
        REQUIRE(dw.write_pod<uint64_t>(kBytes));
        REQUIRE(dispatch_and_open_reply(dec, dw.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rr).vk_result ==
                VK_SUCCESS);
        std::span<const uint8_t> bytes;
        REQUIRE(rr->read_bytes(bytes));
        REQUIRE(bytes.size() == kBytes);
        bool all_zero = true;
        for (uint8_t b : bytes) {
            if (b != 0u) {
                all_zero = false;
                break;
            }
        }
        REQUIRE(all_zero);
        dec.destroy_all();
    }
    REQUIRE(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
    REQUIRE(reg->global_mapped_bytes.load(std::memory_order_acquire) == 0ULL);
}

TEST_CASE("S2.8: honest Vulkan version cap, mandatory features, driver identity, and stencil layout backing", "[gfx][vulkan][caps]") {
    static_assert(qiv::gfx::kVkApiVersion1_0 == VK_API_VERSION_1_0);
    static_assert(qiv::gfx::kVkApiVersion1_1 == VK_API_VERSION_1_1);
    static_assert(qiv::gfx::kVkApiVersion1_2 == VK_API_VERSION_1_2);
    static_assert(qiv::gfx::kVkApiVersion1_3 == VK_API_VERSION_1_3);

    // 1. Table test for highest_fully_backed_api (Vulkan 1.1 & 1.2 mandatory requirements + D5 cap).
    {
        using qiv::gfx::GuestVkBacking;
        using qiv::gfx::highest_fully_backed_api;
        using qiv::gfx::kMandatoryVk11;
        using qiv::gfx::kMandatoryVk12;

        const GuestVkBacking full{.v11 = kMandatoryVk11, .v12 = kMandatoryVk12};
        REQUIRE(highest_fully_backed_api(VK_MAKE_API_VERSION(0, 1, 4, 0), full) == VK_API_VERSION_1_2);
        REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, full) == VK_API_VERSION_1_2);
        REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_2, full) == VK_API_VERSION_1_2);
        REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_1, full) == VK_API_VERSION_1_1);
        REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_0, full) == VK_API_VERSION_1_0);

        // Dropping any single mandatory Vulkan 1.2 feature forces downgrade to Vulkan 1.1.
        const std::array<uint64_t, 7> kVk12MandatoryBits = {
            qiv::gfx::kVk12FeatSubgroupBroadcastDynamicId,
            qiv::gfx::kVk12FeatImagelessFramebuffer,
            qiv::gfx::kVk12FeatUniformBufferStandardLayout,
            qiv::gfx::kVk12FeatShaderSubgroupExtendedTypes,
            qiv::gfx::kVk12FeatSeparateDepthStencilLayouts,
            qiv::gfx::kVk12FeatHostQueryReset,
            qiv::gfx::kVk12FeatTimelineSemaphore,
        };
        for (uint64_t bit : kVk12MandatoryBits) {
            GuestVkBacking missing = full;
            missing.v12 &= ~bit;
            REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, missing) == VK_API_VERSION_1_1);
            REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_2, missing) == VK_API_VERSION_1_1);
        }

        // Dropping mandatory Vulkan 1.1 multiview forces downgrade to Vulkan 1.0.
        GuestVkBacking no_v11 = full;
        no_v11.v11 &= ~qiv::gfx::kVk11FeatMultiview;
        REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, no_v11) == VK_API_VERSION_1_0);
    }

    // 2. gfx_sku_for and append_gfx_sku_cmdline emit vk12 / vk11 / angle strictly from guest_api.
    {
        REQUIRE(qiv::gfx::gfx_sku_for(false, VK_API_VERSION_1_2) == "angle");
        REQUIRE(qiv::gfx::gfx_sku_for(true, VK_API_VERSION_1_0) == "angle");
        REQUIRE(qiv::gfx::gfx_sku_for(true, VK_API_VERSION_1_1) == "vk11");
        REQUIRE(qiv::gfx::gfx_sku_for(true, VK_API_VERSION_1_2) == "vk12");
        REQUIRE(qiv::gfx::gfx_sku_for(true, VK_API_VERSION_1_3) == "vk13");

        std::string cmd = "androidboot.hardware=qivplayer";
        qiv::app::append_gfx_sku_cmdline(cmd, true, VK_API_VERSION_1_3);
        REQUIRE(cmd == "androidboot.hardware=qivplayer androidboot.product.vendor.sku=vk13");
        qiv::app::append_gfx_sku_cmdline(cmd, true, VK_API_VERSION_1_2);
        REQUIRE(cmd == "androidboot.hardware=qivplayer androidboot.product.vendor.sku=vk12");
        qiv::app::append_gfx_sku_cmdline(cmd, true, VK_API_VERSION_1_1);
        REQUIRE(cmd == "androidboot.hardware=qivplayer androidboot.product.vendor.sku=vk11");
        qiv::app::append_gfx_sku_cmdline(cmd, true, VK_API_VERSION_1_0);
        REQUIRE(cmd == "androidboot.hardware=qivplayer androidboot.product.vendor.sku=angle");
    }

    // 3. Neutral driver identity reports driverName == "QivPlayer", conformanceVersion == {0,0,0,0},
    //    and keeps the existing non-preset driverID (D6).
    {
        VkDriverId driver_id{};
        char driver_name[VK_MAX_DRIVER_NAME_SIZE]{};
        char driver_info[VK_MAX_DRIVER_INFO_SIZE]{};
        VkConformanceVersion conf{1u, 3u, 0u, 0u};
        qiv::vk::fill_driver_properties(
            0x1AE0u, VK_API_VERSION_1_2, driver_id, driver_name, driver_info, conf);
        REQUIRE(std::string_view(driver_name) == "QivPlayer");
        REQUIRE(driver_id == VK_DRIVER_ID_GOOGLE_SWIFTSHADER);
        REQUIRE(conf.major == 0u);
        REQUIRE(conf.minor == 0u);
        REQUIRE(conf.subminor == 0u);
        REQUIRE(conf.patch == 0u);

        qiv::vk::fill_driver_properties(
            0x5143u, VK_API_VERSION_1_2, driver_id, driver_name, driver_info, conf);
        REQUIRE(std::string_view(driver_name) == "Qualcomm Technologies Inc. Adreno Vulkan Driver");
        REQUIRE(driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY);
        REQUIRE(conf.major == 0u);
    }

    // 4. default_qiv_vk_caps caps at Vulkan 1.2 (D5); populate_vk12_features propagates both
    //    separateDepthStencilLayouts and subgroupBroadcastDynamicId.
    REQUIRE(qiv::vk::default_qiv_vk_caps().api_version == VK_API_VERSION_1_2);
    {
        QivVkHostCapsPayload hc{};
        hc.vk12_feature_bits =
            qiv::gfx::kVk12FeatSeparateDepthStencilLayouts | qiv::gfx::kVk12FeatSubgroupBroadcastDynamicId;
        VkPhysicalDeviceVulkan12Features f12{};
        f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        qiv::vk::populate_vk12_features(hc, f12);
        REQUIRE(f12.separateDepthStencilLayouts == VK_TRUE);
        REQUIRE(f12.subgroupBroadcastDynamicId == VK_TRUE);
        REQUIRE(f12.samplerFilterMinmax == VK_FALSE);

        const auto exts = qiv::vk::build_honest_device_extensions(hc);
        bool has_sep_ds = false;
        for (const auto& e : exts) {
            if (std::string_view(e.name) == "VK_KHR_separate_depth_stencil_layouts") {
                has_sep_ds = true;
            }
        }
        REQUIRE(has_sep_ds);

        hc.vk12_feature_bits = 0ULL;
        qiv::vk::populate_vk12_features(hc, f12);
        REQUIRE(f12.separateDepthStencilLayouts == VK_FALSE);
        REQUIRE(f12.subgroupBroadcastDynamicId == VK_FALSE);
    }

    // 5. handle_create_render_pass2 chains VkAttachmentDescriptionStencilLayout &
    //    VkAttachmentReferenceStencilLayout when backed, rejects invalid stencil layouts,
    //    and returns VK_ERROR_FEATURE_NOT_PRESENT when separateDepthStencilLayouts is unbacked.
    {
        struct Rp2MockState {
            uint32_t calls = 0u;
            bool saw_att_stencil = false;
            VkImageLayout att_s_init = VK_IMAGE_LAYOUT_UNDEFINED;
            VkImageLayout att_s_final = VK_IMAGE_LAYOUT_UNDEFINED;
            bool saw_ref_stencil = false;
            VkImageLayout ref_s_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        };
        static Rp2MockState* g_rp2_mock = nullptr;
        Rp2MockState st{};
        g_rp2_mock = &st;

        qiv::gfx::QivVkDispatchTable mock_vk{};
        mock_vk.vkCreateRenderPass2 = [](VkDevice,
                                         const VkRenderPassCreateInfo2* ci,
                                         const VkAllocationCallbacks*,
                                         VkRenderPass* out_rp) -> VkResult {
            ++g_rp2_mock->calls;
            if (ci != nullptr && ci->attachmentCount == 1u && ci->pAttachments != nullptr &&
                ci->pAttachments[0].pNext != nullptr) {
                const auto* sl = static_cast<const VkAttachmentDescriptionStencilLayout*>(
                    ci->pAttachments[0].pNext);
                if (sl->sType == VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT) {
                    g_rp2_mock->saw_att_stencil = true;
                    g_rp2_mock->att_s_init = sl->stencilInitialLayout;
                    g_rp2_mock->att_s_final = sl->stencilFinalLayout;
                }
            }
            if (ci != nullptr && ci->subpassCount == 1u && ci->pSubpasses != nullptr &&
                ci->pSubpasses[0].pDepthStencilAttachment != nullptr &&
                ci->pSubpasses[0].pDepthStencilAttachment->pNext != nullptr) {
                const auto* rsl = static_cast<const VkAttachmentReferenceStencilLayout*>(
                    ci->pSubpasses[0].pDepthStencilAttachment->pNext);
                if (rsl->sType == VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT) {
                    g_rp2_mock->saw_ref_stencil = true;
                    g_rp2_mock->ref_s_layout = rsl->stencilLayout;
                }
            }
            *out_rp = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(0x6600u + g_rp2_mock->calls));
            return VK_SUCCESS;
        };
        mock_vk.vkDestroyRenderPass = [](VkDevice, VkRenderPass, const VkAllocationCallbacks*) {};

        auto build_rp2_pkt = [](uint32_t has_att_sl,
                                uint32_t att_s_init,
                                uint32_t att_s_final,
                                uint32_t has_ref_sl,
                                uint32_t ref_s_layout,
                                uint64_t seq) {
            qiv::gfx::VkWireWriter w;
            (void)w.write_pod<uint32_t>(0u);
            const std::array<qiv::gfx::vk_wire::WireAttachmentDescription2, 1> atts = {{
                {0u, static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT_S8_UINT), VK_SAMPLE_COUNT_1_BIT,
                 VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                 VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                 has_att_sl, att_s_init, att_s_final},
            }};
            (void)w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription2>(atts);
            (void)w.write_pod<uint32_t>(1u);
            (void)w.write_pod<uint32_t>(0u);
            (void)w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS);
            (void)w.write_pod<uint32_t>(0u);
            (void)w.write_pod<uint64_t>(0ULL);
            (void)w.write_pod<uint64_t>(0ULL);
            (void)w.write_pod<uint64_t>(0ULL);
            (void)w.write_pod<uint32_t>(1u);
            const qiv::gfx::vk_wire::WireAttachmentRef2 ds_ref{
                0u, static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL), 0u,
                has_ref_sl, ref_s_layout};
            (void)w.write_pod(ds_ref);
            (void)w.write_pod<uint32_t>(0u);
            (void)w.write_pod<uint32_t>(0u);
            (void)w.write_pod<uint32_t>(0u);
            (void)w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{});
            (void)w.write_pod<uint64_t>(0ULL);
            (void)w.write_pod<uint64_t>(0ULL);
            (void)w.write_pod<uint64_t>(0ULL);
            return w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, seq);
        };

        auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
        auto svc = make_f1_mock_services(mock_vk, reg);
        svc.host_caps.vk12_feature_bits = qiv::gfx::kVk12FeatSeparateDepthStencilLayouts;
        qiv::gfx::VulkanWireDecoder dec(svc);
        std::optional<qiv::gfx::VkWireReader> rr;

        const auto valid_pkt = build_rp2_pkt(
            1u, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL,
            1u, VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL, 1ULL);
        REQUIRE(dispatch_and_open_reply(dec, valid_pkt, rr).vk_result == VK_SUCCESS);
        REQUIRE(st.calls == 1u);
        REQUIRE(st.saw_att_stencil);
        REQUIRE(st.att_s_init == VK_IMAGE_LAYOUT_UNDEFINED);
        REQUIRE(st.att_s_final == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL);
        REQUIRE(st.saw_ref_stencil);
        REQUIRE(st.ref_s_layout == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL);

        // Invalid stencil layout (COLOR_ATTACHMENT_OPTIMAL) must be rejected before calling host.
        const auto bad_layout_pkt = build_rp2_pkt(
            1u, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            0u, 0u, 2ULL);
        REQUIRE(dispatch_and_open_reply(dec, bad_layout_pkt, rr).vk_result ==
                VK_ERROR_INITIALIZATION_FAILED);
        REQUIRE(st.calls == 1u);
        dec.destroy_all();

        // When host caps lack separateDepthStencilLayouts, stencil layout pNext must be rejected.
        svc.host_caps.vk12_feature_bits = 0ULL;
        qiv::gfx::VulkanWireDecoder dec_no_feat(svc);
        REQUIRE(dispatch_and_open_reply(dec_no_feat, valid_pkt, rr).vk_result ==
                VK_ERROR_FEATURE_NOT_PRESENT);
        REQUIRE(st.calls == 1u);
        dec_no_feat.destroy_all();
        g_rp2_mock = nullptr;
    }
}

TEST_CASE("Phase 7B.6A: Honest Vulkan 1.3 capability ladder and per-UID VkDevicePool isolation & saturation", "[gfx][vulkan][caps]") {
    using namespace qiv::gfx;

    // 1. Honest Vulkan 1.3 ladder requires host_api >= 1.3 + buffer_device_address + kVk12FeatBufferDeviceAddress + kMandatoryVk13.
    const GuestVkBacking vk13_full{
        .v11 = kMandatoryVk11,
        .v12 = kMandatoryVk12 | kVk12FeatBufferDeviceAddress,
        .v13 = kMandatoryVk13,
        .buffer_device_address = true,
    };
    REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, vk13_full) == VK_API_VERSION_1_3);
    REQUIRE(highest_fully_backed_api(VK_MAKE_API_VERSION(0, 1, 4, 0), vk13_full) == VK_API_VERSION_1_3);
    REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_2, vk13_full) == VK_API_VERSION_1_2);
    REQUIRE(gfx_sku_for(true, VK_API_VERSION_1_3) == "vk13");

    // Without per-UID buffer_device_address flag, stays honestly capped at 1.2!
    GuestVkBacking no_bda_flag = vk13_full;
    no_bda_flag.buffer_device_address = false;
    REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, no_bda_flag) == VK_API_VERSION_1_2);

    // Without kVk12FeatBufferDeviceAddress bit, stays honestly capped at 1.2!
    GuestVkBacking no_bda_bit = vk13_full;
    no_bda_bit.v12 &= ~kVk12FeatBufferDeviceAddress;
    REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, no_bda_bit) == VK_API_VERSION_1_2);

    // Dropping ANY single mandatory Vulkan 1.3 feature bit forces downgrade to 1.2!
    const std::array<uint64_t, 12> kVk13Bits = {
        kVk13FeatInlineUniformBlock,
        kVk13FeatPipelineCreationCacheControl,
        kVk13FeatPrivateData,
        kVk13FeatShaderDemoteToHelperInvocation,
        kVk13FeatShaderTerminateInvocation,
        kVk13FeatSubgroupSizeControl,
        kVk13FeatComputeFullSubgroups,
        kVk13FeatSynchronization2,
        kVk13FeatShaderZeroInitializeWorkgroupMem,
        kVk13FeatDynamicRendering,
        kVk13FeatShaderIntegerDotProduct,
        kVk13FeatMaintenance4,
    };
    for (uint64_t bit : kVk13Bits) {
        GuestVkBacking missing = vk13_full;
        missing.v13 &= ~bit;
        REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, missing) == VK_API_VERSION_1_2);
    }

    // 2. Review Focus #4: VkDevicePool isolation, K=16 saturation, pending-retirement protection, and 15s idle eviction.
    uint64_t next_dev_id = 0x1000ULL;
    uint32_t destroyed_count = 0u;
    uint64_t fake_clock_ms = 1000ULL;

    VkDevicePoolCallbacks cbs{};
    cbs.now_ms = [&]() noexcept { return fake_clock_ms; };
    cbs.create_device = [&](uint32_t uid, bool is_system)
        -> std::expected<std::shared_ptr<VkDevicePoolEntry>, VkResult> {
        auto e = std::make_shared<VkDevicePoolEntry>();
        e->uid = uid;
        e->is_system = is_system;
        e->device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(++next_dev_id));
        e->bda_enabled = true;
        return e;
    };
    cbs.destroy_device = [&](VkDevicePoolEntry& e) noexcept {
        ++destroyed_count;
        e.device = VK_NULL_HANDLE;
    };

    VkDevicePool pool(std::move(cbs));

    // System UIDs share the single system VkDevice.
    auto sys0 = pool.acquire_for_principal({.uid = 0u, .tgid = 1u});
    auto sys1 = pool.acquire_for_principal({.uid = 1000u, .tgid = 2u});
    REQUIRE(sys0.has_value());
    REQUIRE(sys1.has_value());
    REQUIRE(sys0->entry()->device == sys1->entry()->device);
    REQUIRE(pool.active_app_uid_device_count() == 0u);

    // Same app UID shares its own per-UID VkDevice; distinct app UIDs NEVER share!
    auto appA1 = pool.acquire_for_principal({.uid = 10100u, .tgid = 10u});
    auto appA2 = pool.acquire_for_principal({.uid = 10100u, .tgid = 11u});
    auto appB1 = pool.acquire_for_principal({.uid = 10101u, .tgid = 12u});
    REQUIRE(appA1.has_value());
    REQUIRE(appA2.has_value());
    REQUIRE(appB1.has_value());
    REQUIRE(appA1->entry()->device == appA2->entry()->device);
    REQUIRE(appA1->entry()->device != appB1->entry()->device);
    REQUIRE(appA1->entry()->device != sys0->entry()->device);
    REQUIRE(pool.active_app_uid_device_count() == 2u);

    // Fill remaining 14 slots to reach K = 16 active distinct app UIDs.
    std::vector<VkDeviceLease> active_leases;
    active_leases.push_back(std::move(*appA1));
    active_leases.push_back(std::move(*appA2));
    active_leases.push_back(std::move(*appB1));
    for (uint32_t i = 2u; i < VkDevicePool::kMaxAppUidDevices; ++i) {
        auto r = pool.acquire_for_principal({.uid = 10100u + i, .tgid = 100u + i});
        REQUIRE(r.has_value());
        active_leases.push_back(std::move(*r));
    }
    REQUIRE(pool.active_app_uid_device_count() == VkDevicePool::kMaxAppUidDevices);

    // 17th distinct app UID while all 16 are active -> VK_ERROR_TOO_MANY_OBJECTS!
    auto overflow = pool.acquire_for_principal({.uid = 10999u, .tgid = 999u});
    REQUIRE_FALSE(overflow.has_value());
    REQUIRE(overflow.error() == VK_ERROR_TOO_MANY_OBJECTS);

    // Release UID 10100 leases while simulating 1 pending retired handle -> STILL refuses eviction!
    auto uid10100_entry = active_leases[0].entry();
    uid10100_entry->pending_retirements.fetch_add(1u, std::memory_order_acq_rel);
    active_leases[0].reset();
    active_leases[1].reset();
    auto blocked_by_retire = pool.acquire_for_principal({.uid = 10999u, .tgid = 999u});
    REQUIRE_FALSE(blocked_by_retire.has_value());
    REQUIRE(blocked_by_retire.error() == VK_ERROR_TOO_MANY_OBJECTS);
    REQUIRE(destroyed_count == 0u);

    // Once pending retirements drain to 0, 17th UID evicts strictly-idle UID 10100 cleanly!
    uid10100_entry->pending_retirements.fetch_sub(1u, std::memory_order_acq_rel);
    uid10100_entry.reset();
    auto ok17 = pool.acquire_for_principal({.uid = 10999u, .tgid = 999u});
    REQUIRE(ok17.has_value());
    REQUIRE(destroyed_count == 1u);
    REQUIRE(pool.active_app_uid_device_count() == VkDevicePool::kMaxAppUidDevices);

    // 15s idle expiry test: release ok17, advance clock 16s, evict_expired_idle destroys it.
    ok17->reset();
    fake_clock_ms += 16000ULL;
    pool.evict_expired_idle();
    REQUIRE(destroyed_count == 2u);
    REQUIRE(pool.active_app_uid_device_count() == VkDevicePool::kMaxAppUidDevices - 1u);

    // Per-UID VRAM accounting tracks deltas accurately and clamps at 0.
    pool.account_uid_vram(10101u, 1024 * 1024);
    REQUIRE(pool.uid_vram_bytes(10101u) == 1024ULL * 1024ULL);
    pool.account_uid_vram(10101u, -512 * 1024);
    REQUIRE(pool.uid_vram_bytes(10101u) == 512ULL * 1024ULL);
    pool.account_uid_vram(10101u, -1024 * 1024);
    REQUIRE(pool.uid_vram_bytes(10101u) == 0ULL);

    active_leases.clear();
    sys0->reset();
    sys1->reset();
    pool.shutdown();
    REQUIRE(pool.active_app_uid_device_count() == 0u);
}

TEST_CASE("Phase 7B.6A: Per-UID VkDevicePool live isolation and Vulkan 1.3 bufferDeviceAddress compute round-trip", "[vulkan][hw]") {
    using namespace qiv::gfx;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vk13 BDA Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto vk_res = VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    // 1. RTX 3060 / modern Vulkan 1.3 host must honestly report VK_API_VERSION_1_3 with BDA + kMandatoryVk13.
    const auto& caps = vk->host_caps();
    REQUIRE(vk->api_version() == VK_API_VERSION_1_3);
    REQUIRE(caps.api_version == VK_API_VERSION_1_3);
    REQUIRE((caps.vk12_feature_bits & kVk12FeatBufferDeviceAddress) != 0ULL);
    REQUIRE((caps.vk13_feature_bits & kMandatoryVk13) == kMandatoryVk13);

    // 2. Distinct app UIDs receive distinct live VkDevice handles; same UID shares; system shares.
    auto dec_sys0 = vk->create_wire_decoder(nullptr, {.uid = 0u, .tgid = 1u});
    auto dec_sys1 = vk->create_wire_decoder(nullptr, {.uid = 1000u, .tgid = 2u});
    auto dec_a1 = vk->create_wire_decoder(nullptr, {.uid = 10100u, .tgid = 10u});
    auto dec_a2 = vk->create_wire_decoder(nullptr, {.uid = 10100u, .tgid = 11u});
    auto dec_b1 = vk->create_wire_decoder(nullptr, {.uid = 10101u, .tgid = 12u});
    REQUIRE(dec_sys0 != nullptr);
    REQUIRE(dec_sys1 != nullptr);
    REQUIRE(dec_a1 != nullptr);
    REQUIRE(dec_a2 != nullptr);
    REQUIRE(dec_b1 != nullptr);

    REQUIRE(dec_sys0->resource_table().services().device == dec_sys1->resource_table().services().device);
    REQUIRE(dec_a1->resource_table().services().device == dec_a2->resource_table().services().device);
    REQUIRE(dec_a1->resource_table().services().device != dec_b1->resource_table().services().device);
    REQUIRE(dec_a1->resource_table().services().device != dec_sys0->resource_table().services().device);
    REQUIRE(vk->active_app_uid_device_count() == 2u);

    // 3. Allocate a BDA-enabled buffer on UID 10100 and query its 64-bit GPU device address.
    uint64_t buf_id = 0ULL;
    {
        VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint32_t>(
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT));
        REQUIRE(w.write_pod<uint64_t>(256ULL));
        REQUIRE(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
        REQUIRE(w.write_pod<uint32_t>(0u));
        std::optional<VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec_a1, w.finish_packet(QIV_VK_OP_vkCreateBuffer, 1ULL), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(buf_id));
        REQUIRE(buf_id != 0ULL);
    }
    uint64_t mem_id = 0ULL;
    {
        VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(4096ULL));
        REQUIRE(w.write_pod<uint32_t>(1u)); // HOST_VISIBLE | HOST_COHERENT
        REQUIRE(w.write_pod<uint32_t>(0u)); // non-dedicated
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        REQUIRE(w.write_pod<uint32_t>(static_cast<uint32_t>(VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)));
        std::optional<VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec_a1, w.finish_packet(QIV_VK_OP_vkAllocateMemory, 2ULL), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(mem_id));
        REQUIRE(mem_id != 0ULL);
    }
    {
        VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        REQUIRE(w.write_pod<uint64_t>(mem_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL));
        std::optional<VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec_a1, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, 3ULL), rr).vk_result == VK_SUCCESS);
    }
    uint64_t gpu_va = 0ULL;
    {
        VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(buf_id));
        std::optional<VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec_a1, w.finish_packet(QIV_VK_OP_vkGetBufferDeviceAddress, 4ULL), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(gpu_va));
        REQUIRE(gpu_va != 0ULL);
    }

    // 4. SPIR-V validator gates PhysicalStorageBufferAddresses strictly on allow_bda.
    // Minimal SPIR-V 1.5 compute shader declaring PhysicalStorageBufferAddresses (cap 5347) + PhysicalStorageBuffer64 (5348).
    const std::vector<uint32_t> bda_spv = {
        0x07230203u, 0x00010500u, 0x00000000u, 5u, 0u,
        (2u << 16) | 17u, 1u,       // OpCapability Shader
        (2u << 16) | 17u, 5347u,    // OpCapability PhysicalStorageBufferAddresses
        (3u << 16) | 14u, 5348u, 1u, // OpMemoryModel PhysicalStorageBuffer64 GLSL450
        (5u << 16) | 15u, 5u, 4u, 0x6E69616Du, 0x00000000u,
        (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,
        (2u << 16) | 19u, 1u,
        (3u << 16) | 33u, 2u, 1u,
        (5u << 16) | 54u, 1u, 4u, 0u, 2u,
        (2u << 16) | 248u, 3u,
        (1u << 16) | 253u,
        (1u << 16) | 56u,
    };
    REQUIRE_FALSE(validate_guest_spirv(bda_spv, VK_API_VERSION_1_3, /*allow_bda=*/false).valid);
    REQUIRE(validate_guest_spirv(bda_spv, VK_API_VERSION_1_3, /*allow_bda=*/true).valid);

    // Also verify vkCreateShaderModule accepts BDA SPIR-V on isolated UID 10100 device!
    {
        VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(bda_spv.data(), bda_spv.size() * sizeof(uint32_t)));
        std::optional<VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec_a1, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 5ULL), rr).vk_result == VK_SUCCESS);
    }

    dec_b1.reset();
    dec_a2.reset();
    dec_a1.reset();
    dec_sys1.reset();
    dec_sys0.reset();
    vk->shutdown();
    REQUIRE(vk->validation_error_count() == 0ULL);
    REQUIRE(vk->live_vk_handle_count() == 0u);
}

TEST_CASE("VulkanWireDecoder handles VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT and periodic cache flush",
          "[gfx][vulkan][hw]") {
    using namespace qiv::gfx;

    qiv::shell::WindowConfig wcfg{};
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         ("qiv_7b6b_vk_periodic_pcache_" + std::to_string(GetCurrentProcessId()) + "_" +
                          std::to_string(GetTickCount64()));
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    FramePresenter presenter;
    auto vk_res = VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, tmp_dir);
    INFO((vk_res.has_value() ? std::string("OK") : vk_res.error()));
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);
    vk->set_periodic_cache_save_policy_for_testing(1u, 0u);

    auto dec = vk->create_wire_decoder(nullptr, {.uid = 0u, .tgid = 1u});
    REQUIRE(dec != nullptr);

    // Minimal valid SPIR-V 1.0 empty compute shader.
    const std::vector<uint32_t> comp_spv = {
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

    uint64_t mod_id = 0ULL;
    {
        VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_bytes(comp_spv.data(), comp_spv.size() * sizeof(uint32_t)));
        std::optional<VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 1ULL), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(mod_id));
        REQUIRE(mod_id != 0ULL);
    }
    uint64_t layout_id = 0ULL;
    {
        VkWireWriter w;
        REQUIRE(w.write_pod<uint32_t>(0u));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 descriptor set layouts
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // 0 push constant ranges
        std::optional<VkWireReader> rr;
        REQUIRE(dispatch_and_open_reply(*dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, 2ULL), rr).vk_result == VK_SUCCESS);
        REQUIRE(rr->read_pod(layout_id));
        REQUIRE(layout_id != 0ULL);
    }

    auto encode_compute_pipe = [&](uint32_t flags, uint64_t serial) {
        VkWireWriter w;
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // pipelineCache
        REQUIRE(w.write_pod<uint32_t>(1u));   // createInfoCount
        REQUIRE(w.write_pod<uint32_t>(flags));
        REQUIRE(w.write_pod<uint32_t>(0u));   // stage flags
        REQUIRE(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
        REQUIRE(w.write_pod<uint64_t>(mod_id));
        REQUIRE(w.write_string("main"));
        REQUIRE(w.write_pod<uint32_t>(0u));   // has_specialization
        REQUIRE(w.write_pod<uint64_t>(layout_id));
        REQUIRE(w.write_pod<uint64_t>(0ULL)); // basePipelineHandle
        REQUIRE(w.write_pod<int32_t>(-1));    // basePipelineIndex
        return w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, serial);
    };

    // 1. Probe with FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT: must not trip validation/protocol errors.
    {
        std::optional<VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(
            *dec, encode_compute_pipe(VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, 3ULL), rr);
        REQUIRE((rhdr.vk_result == VK_PIPELINE_COMPILE_REQUIRED || rhdr.vk_result == VK_SUCCESS));
        REQUIRE(vk->validation_error_count() == 0ULL);
        REQUIRE(vk->protocol_violation_count() == 0ULL);
    }

    // 2. Full compile increments async_pipeline_compiles_count and triggers periodic disk save BEFORE shutdown.
    {
        std::optional<VkWireReader> rr;
        const auto rhdr = dispatch_and_open_reply(*dec, encode_compute_pipe(0u, 4ULL), rr);
        REQUIRE(rhdr.vk_result == VK_SUCCESS);
        REQUIRE(vk->async_pipeline_compiles_count() >= 1ULL);
        REQUIRE(vk->validation_error_count() == 0ULL);
        REQUIRE(vk->protocol_violation_count() == 0ULL);
        REQUIRE(std::filesystem::is_regular_file(tmp_dir / "vk_pipeline_cache.bin"));
    }

    dec.reset();
    vk->shutdown();
    std::filesystem::remove_all(tmp_dir, ec);
}

TEST_CASE("VK_KHR_external_semaphore_fd extension and QivSyncFdImportHelper fd ownership & quota mapping", "[gfx][vulkan][sync_fd]") {
    // 1. build_honest_device_extensions advertises VK_KHR_external_semaphore_fd (spec v1).
    {
        QivVkHostCapsPayload hc{};
        const auto exts = qiv::vk::build_honest_device_extensions(hc);
        uint32_t sync_fd_ver = 0u;
        uint32_t ext_sem_ver = 0u;
        for (const auto& e : exts) {
            if (std::string_view(e.name) == "VK_KHR_external_semaphore_fd") {
                sync_fd_ver = e.spec_version;
            } else if (std::string_view(e.name) == "VK_KHR_external_semaphore") {
                ext_sem_ver = e.spec_version;
            }
        }
        REQUIRE(sync_fd_ver == 1u);
        REQUIRE(ext_sem_ver == 1u);
    }

    // 2. QivSyncFdImportHelper Review Focus #5: fd ownership on every error path,
    //    fd == -1 already-signaled handling, overwrite close, export + ENOSPC quota mapping.
    static std::vector<int>* g_closed_fds = nullptr;
    std::vector<int> closed_fds;
    g_closed_fds = &closed_fds;
    auto track_close = [](int fd) noexcept {
        if (g_closed_fds != nullptr) {
            g_closed_fds->push_back(fd);
        }
    };

    {
        qiv::vk::QivSyncFdImportHelper helper(track_close);
        constexpr uint64_t kSemExport = 101ULL;
        constexpr uint64_t kSemPlain = 102ULL;
        helper.register_semaphore(kSemExport, /*exportable_sync_fd=*/true);
        helper.register_semaphore(kSemPlain, /*exportable_sync_fd=*/false);
        REQUIRE(helper.is_exportable(kSemExport));
        REQUIRE_FALSE(helper.is_exportable(kSemPlain));

        // Invalid handle type must fail AND close fd >= 0.
        REQUIRE(helper.import_sync_fd(
                    kSemPlain,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    10) == VK_ERROR_INVALID_EXTERNAL_HANDLE);
        REQUIRE(closed_fds == std::vector<int>{10});

        // Missing TEMPORARY_BIT for SYNC_FD must fail AND close fd >= 0.
        REQUIRE(helper.import_sync_fd(
                    kSemPlain,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    0u,
                    11) == VK_ERROR_INVALID_EXTERNAL_HANDLE);
        REQUIRE(closed_fds == std::vector<int>{10, 11});

        // Unknown flags must fail AND close fd >= 0.
        REQUIRE(helper.import_sync_fd(
                    kSemPlain,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT | 0x8000u,
                    12) == VK_ERROR_INVALID_EXTERNAL_HANDLE);
        REQUIRE(closed_fds == std::vector<int>{10, 11, 12});

        // Unknown / zero semaphore must fail AND close fd >= 0, never close(-1).
        REQUIRE(helper.import_sync_fd(
                    0ULL,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    13) == VK_ERROR_INVALID_EXTERNAL_HANDLE);
        REQUIRE(helper.import_sync_fd(
                    999ULL,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    -1) == VK_ERROR_INVALID_EXTERNAL_HANDLE);
        REQUIRE(closed_fds == std::vector<int>{10, 11, 12, 13});

        // Valid fd == -1 import means already signaled; never calls close(-1).
        REQUIRE(helper.import_sync_fd(
                    kSemPlain,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    -1) == VK_SUCCESS);
        int wait_fd = 99;
        REQUIRE(helper.consume_for_wait(kSemPlain, wait_fd));
        REQUIRE(wait_fd == -1);
        REQUIRE_FALSE(helper.consume_for_wait(kSemPlain, wait_fd));
        REQUIRE(closed_fds == std::vector<int>{10, 11, 12, 13});

        // Overwriting an existing imported fd closes the replaced fd cleanly.
        REQUIRE(helper.import_sync_fd(
                    kSemPlain,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    42) == VK_SUCCESS);
        REQUIRE(helper.import_sync_fd(
                    kSemPlain,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    43) == VK_SUCCESS);
        REQUIRE(closed_fds == std::vector<int>{10, 11, 12, 13, 42});
        REQUIRE(helper.consume_for_wait(kSemPlain, wait_fd));
        REQUIRE(wait_fd == 43);

        // Export on non-exportable semaphore without temporary import fails cleanly.
        int out_fd = -1;
        bool need_consume = false;
        REQUIRE(helper.export_sync_fd(
                    kSemPlain,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    [](uint64_t, uint32_t, int&) noexcept { return 55; },
                    out_fd,
                    need_consume) == VK_ERROR_INVALID_EXTERNAL_HANDLE);

        // Export on exportable semaphore: ENOSPC maps to VK_ERROR_TOO_MANY_OBJECTS without consuming!
        constexpr uint64_t kSyncId = (1ULL << 48) | 7ULL;
        helper.record_host_signal(kSemExport, kSyncId);
        REQUIRE(helper.export_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    [](uint64_t sid, uint32_t flags, int& out_errno) noexcept {
                        if (sid != kSyncId || flags != 0u) {
                            out_errno = EINVAL;
                            return -1;
                        }
                        out_errno = ENOSPC;
                        return -1;
                    },
                    out_fd,
                    need_consume) == VK_ERROR_TOO_MANY_OBJECTS);

        // Retry export after quota frees up succeeds and requests host binary consume.
        REQUIRE(helper.export_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    [](uint64_t sid, uint32_t flags, int& out_errno) noexcept {
                        out_errno = 0;
                        return (sid == kSyncId && flags == 0u) ? 88 : -1;
                    },
                    out_fd,
                    need_consume) == VK_SUCCESS);
        REQUIRE(out_fd == 88);
        REQUIRE(need_consume);

        // Second export (after copy transference reset) uses QIV_ASG_SYNC_FLAG_SIGNALED & no host consume.
        uint32_t seen_flags = 0u;
        REQUIRE(helper.export_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    [&](uint64_t sid, uint32_t flags, int& out_errno) noexcept {
                        out_errno = 0;
                        seen_flags = flags;
                        return (sid == 0ULL && flags == QIV_ASG_SYNC_FLAG_SIGNALED) ? 89 : -1;
                    },
                    out_fd,
                    need_consume) == VK_SUCCESS);
        REQUIRE(out_fd == 89);
        REQUIRE(seen_flags == QIV_ASG_SYNC_FLAG_SIGNALED);
        REQUIRE_FALSE(need_consume);

        // Re-exporting a temporarily imported fd transfers that fd directly without host consume.
        REQUIRE(helper.import_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    77) == VK_SUCCESS);
        REQUIRE(helper.export_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    [](uint64_t, uint32_t, int&) noexcept { return -1; },
                    out_fd,
                    need_consume) == VK_SUCCESS);
        REQUIRE(out_fd == 77);
        REQUIRE_FALSE(need_consume);

        // Destroying semaphore & helper closes any remaining unconsumed imported fds.
        REQUIRE(helper.import_sync_fd(
                    kSemPlain,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    91) == VK_SUCCESS);
        helper.destroy_semaphore(kSemPlain);
        REQUIRE(closed_fds == std::vector<int>{10, 11, 12, 13, 42, 91});

        REQUIRE(helper.import_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    92) == VK_SUCCESS);

        // Minor #3: Unlocked re-lock TOCTOU guard during export_sync_fd must preserve newer
        // concurrent record_host_signal() or import_sync_fd() mutations without clobbering or leaking.
        // First clear temp fd 92 via consume_for_wait so kSemExport exports kOldSync cleanly.
        REQUIRE(helper.consume_for_wait(kSemExport, wait_fd));
        REQUIRE(wait_fd == 92);
        constexpr uint64_t kOldSync = (1ULL << 48) | 10ULL;
        constexpr uint64_t kNewSync = (1ULL << 48) | 11ULL;
        helper.record_host_signal(kSemExport, kOldSync);
        REQUIRE(helper.export_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    [&](uint64_t sid, uint32_t flags, int& out_errno) noexcept {
                        out_errno = 0;
                        // Simulate concurrent newer queue signal while mutex is released.
                        helper.record_host_signal(kSemExport, kNewSync);
                        return (sid == kOldSync && flags == 0u) ? 93 : -1;
                    },
                    out_fd,
                    need_consume) == VK_SUCCESS);
        CHECK(out_fd == 93);
        CHECK_FALSE(need_consume);
        // Subsequent export must still observe kNewSync (not clobbered to 0)!
        uint64_t observed_sync = 0ULL;
        REQUIRE(helper.export_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    [&](uint64_t sid, uint32_t flags, int& out_errno) noexcept {
                        out_errno = 0;
                        observed_sync = sid;
                        return (flags == 0u) ? 94 : -1;
                    },
                    out_fd,
                    need_consume) == VK_SUCCESS);
        CHECK(observed_sync == kNewSync);
        CHECK(need_consume);

        // Concurrent import_sync_fd while exporting a temporarily-signaled (-1) fd must preserve fd 95.
        REQUIRE(helper.import_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    -1) == VK_SUCCESS);
        REQUIRE(helper.export_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    [&](uint64_t, uint32_t flags, int& out_errno) noexcept {
                        out_errno = 0;
                        (void)helper.import_sync_fd(
                            kSemExport,
                            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                            VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                            95);
                        return (flags == QIV_ASG_SYNC_FLAG_SIGNALED) ? 96 : -1;
                    },
                    out_fd,
                    need_consume) == VK_SUCCESS);
        CHECK(out_fd == 96);
        CHECK_FALSE(need_consume);
        REQUIRE(helper.consume_for_wait(kSemExport, wait_fd));
        CHECK(wait_fd == 95);

        // Leave fd 97 imported so helper destructor cleanup is also verified.
        REQUIRE(helper.import_sync_fd(
                    kSemExport,
                    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                    97) == VK_SUCCESS);
    }
    REQUIRE(closed_fds == std::vector<int>{10, 11, 12, 13, 42, 91, 97});
    g_closed_fds = nullptr;
}
