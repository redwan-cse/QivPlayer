#include <catch2/catch_test_macros.hpp>

#include "gfx/interop_probe.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"

TEST_CASE("has_required_interop_extensions requires both external memory and win32 keyed mutex", "[gfx][interop]") {
    std::string diag;
    REQUIRE_FALSE(qiv::gfx::has_required_interop_extensions(false, false, diag));
    REQUIRE_FALSE(diag.empty());

    diag.clear();
    REQUIRE_FALSE(qiv::gfx::has_required_interop_extensions(true, false, diag));
    REQUIRE_FALSE(diag.empty());

    diag.clear();
    REQUIRE(qiv::gfx::has_required_interop_extensions(true, true, diag));
}

TEST_CASE("probe_dxgi_vulkan_interop handles null device and zero LUID cleanly", "[gfx][interop][hw]") {
    const LUID zero_luid{0, 0};

    const auto null_dev = qiv::gfx::probe_dxgi_vulkan_interop(nullptr, zero_luid);
    REQUIRE_FALSE(null_dev.luid_matched);
    REQUIRE_FALSE(null_dev.nt_handle_import_ok);
    REQUIRE_FALSE(null_dev.layout_transition_ok);
    REQUIRE_FALSE(null_dev.keyed_mutex_roundtrip_ok);
    REQUIRE_FALSE(null_dev.diagnostic.empty());

    qiv::shell::WindowConfig cfg{};
    cfg.title = L"QivPlayer Interop Null LUID Test";
    cfg.width = 320;
    cfg.height = 240;
    cfg.visible = false;
    auto win = qiv::shell::Win32Window::create(cfg);
    REQUIRE(win.has_value());
    auto sc = qiv::shell::D3D11SwapChain::create(win->hwnd(), win->client_width(), win->client_height(), false);
    REQUIRE(sc.has_value());

    const auto bad_luid = qiv::gfx::probe_dxgi_vulkan_interop(sc->device(), zero_luid);
    REQUIRE_FALSE(bad_luid.luid_matched);
    REQUIRE_FALSE(bad_luid.nt_handle_import_ok);
    REQUIRE_FALSE(bad_luid.diagnostic.empty());
}

TEST_CASE("probe_dxgi_vulkan_interop succeeds end-to-end on host DXGI-Vulkan GPU", "[gfx][interop][hw]") {
    qiv::shell::WindowConfig cfg{};
    cfg.title = L"QivPlayer Interop Live Probe";
    cfg.width = 320;
    cfg.height = 240;
    cfg.visible = false;

    auto win = qiv::shell::Win32Window::create(cfg);
    REQUIRE(win.has_value());
    auto sc = qiv::shell::D3D11SwapChain::create(win->hwnd(), win->client_width(), win->client_height(), false);
    REQUIRE(sc.has_value());

    const auto res = qiv::gfx::probe_dxgi_vulkan_interop(
        sc->device(), sc->adapter_info().luid, 256, 256);

    INFO("Vulkan device: " << res.vk_device_name << " | diagnostic: " << res.diagnostic);
    REQUIRE(res.vulkan_available);
    REQUIRE(res.luid_matched);
    REQUIRE(res.nt_handle_import_ok);
    REQUIRE(res.layout_transition_ok);
    REQUIRE(res.keyed_mutex_roundtrip_ok);
    REQUIRE_FALSE(res.vk_device_name.empty());
    REQUIRE(res.vk_api_version >= qiv::gfx::kMinVulkanApiVersion);
}
