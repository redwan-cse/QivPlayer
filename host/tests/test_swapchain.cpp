#include <catch2/catch_test_macros.hpp>

#include "shell/d3d11_swapchain.hpp"
#include "shell/telemetry.hpp"
#include "shell/win32_window.hpp"

#include <dxgi1_4.h>

TEST_CASE("classify_present_hresult separates Ok, Occluded, DeviceLost, and Error", "[shell][d3d11]") {
    REQUIRE(qiv::shell::classify_present_hresult(S_OK) == qiv::shell::PresentStatus::Ok);
    REQUIRE(qiv::shell::classify_present_hresult(DXGI_STATUS_OCCLUDED) == qiv::shell::PresentStatus::Occluded);
    REQUIRE(qiv::shell::classify_present_hresult(DXGI_ERROR_DEVICE_REMOVED) == qiv::shell::PresentStatus::DeviceLost);
    REQUIRE(qiv::shell::classify_present_hresult(DXGI_ERROR_DEVICE_RESET) == qiv::shell::PresentStatus::DeviceLost);
    REQUIRE(qiv::shell::classify_present_hresult(DXGI_ERROR_INVALID_CALL) == qiv::shell::PresentStatus::Error);
}

TEST_CASE("Win32Window and D3D11SwapChain satisfy flip-model, memory, and 0x0 minimize invariants", "[shell][d3d11][hw]") {
    qiv::shell::WindowConfig cfg{};
    cfg.title = L"QivPlayer SwapChain Test";
    cfg.width = 1280;
    cfg.height = 720;
    cfg.visible = false;

    auto win_res = qiv::shell::Win32Window::create(cfg);
    REQUIRE(win_res.has_value());
    auto window = std::move(*win_res);
    REQUIRE(window.hwnd() != nullptr);

    const auto pre_d3d11_mem = qiv::shell::query_process_memory();
    constexpr uint64_t kPreD3D11LimitBytes = 20ULL * 1024ULL * 1024ULL;
    INFO("Pre-D3D11 private working set bytes: " << pre_d3d11_mem.private_working_set_bytes);
    REQUIRE(pre_d3d11_mem.private_working_set_bytes < kPreD3D11LimitBytes);

    auto sc_res = qiv::shell::D3D11SwapChain::create(
        window.hwnd(), window.client_width(), window.client_height(), false);
    REQUIRE(sc_res.has_value());
    auto sc = std::move(*sc_res);

    REQUIRE(sc.device() != nullptr);
    REQUIRE(sc.context() != nullptr);
    REQUIRE(sc.swapchain() != nullptr);
    REQUIRE((sc.adapter_info().luid.LowPart != 0 || sc.adapter_info().luid.HighPart != 0));

    DXGI_SWAP_CHAIN_DESC1 desc{};
    REQUIRE(SUCCEEDED(sc.swapchain()->GetDesc1(&desc)));
    REQUIRE(desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD);
    REQUIRE((desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0);

    const float clear_rgba[4] = {0.06f, 0.08f, 0.12f, 1.0f};
    for (int i = 0; i < 5; ++i) {
        REQUIRE(sc.wait_for_next_frame(1000));
        sc.begin_frame(clear_rgba);
        const auto status = sc.present(false, false);
        REQUIRE((status == qiv::shell::PresentStatus::Ok ||
                 status == qiv::shell::PresentStatus::Occluded));
    }

    // Review Focus #1: Minimized 0x0 resize must be a clean no-op without crash or RTV leak.
    REQUIRE(sc.resize(0, 0));
    REQUIRE(sc.resize(800, 600));

    REQUIRE(sc.wait_for_next_frame(1000));
    sc.begin_frame(clear_rgba);
    const auto post_resize = sc.present(false, false);
    REQUIRE((post_resize == qiv::shell::PresentStatus::Ok ||
             post_resize == qiv::shell::PresentStatus::Occluded));
}

TEST_CASE("D3D11SwapChain::create supports both discrete GPU preference and default adapter selection", "[shell][d3d11][swapchain][hw]") {
    qiv::shell::WindowConfig cfg{};
    cfg.title = L"QivPlayer Discrete GPU Test";
    cfg.width = 640;
    cfg.height = 480;
    cfg.visible = false;

    auto win_res = qiv::shell::Win32Window::create(cfg);
    REQUIRE(win_res.has_value());
    auto window = std::move(*win_res);

    {
        auto sc_discrete = qiv::shell::D3D11SwapChain::create(
            window.hwnd(), 640u, 480u, false, true);
        REQUIRE(sc_discrete.has_value());
        REQUIRE_FALSE(sc_discrete->adapter_info().description.empty());
        REQUIRE((sc_discrete->adapter_info().luid.LowPart != 0 ||
                 sc_discrete->adapter_info().luid.HighPart != 0));
    }
    {
        auto sc_default = qiv::shell::D3D11SwapChain::create(
            window.hwnd(), 640u, 480u, false, false);
        REQUIRE(sc_default.has_value());
        REQUIRE_FALSE(sc_default->adapter_info().description.empty());
    }
}
