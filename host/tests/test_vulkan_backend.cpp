// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "gfx/angle_backend.hpp"
#include "gfx/vulkan_backend.hpp"
#include "gfx/vulkan_sync_thread.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include "vk_qiv_opcodes.h"
#include "vk_qiv_wire.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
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
