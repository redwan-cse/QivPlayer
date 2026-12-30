// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_video_abi.h>
#include <qiv/video_wire_validation.hpp>
#include "devices/qiv_video.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/video_codec_backend.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"

#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

QivVideoReq make_valid_create_req(uint32_t codec_id, uint32_t w = 1920u, uint32_t h = 1080u) noexcept {
    QivVideoReq req{};
    req.req_id = 1ULL;
    req.opcode = QIV_VIDEO_OP_CREATE_SESSION;
    req.codec_id = codec_id;
    req.caller_uid = 1046u; // AID_MEDIA_CODEC
    req.caller_tgid = 500u;
    req.on_behalf_uid = 10123u;
    req.width = w;
    req.height = h;
    req.bitrate_bps = 4'000'000u;
    req.fps = 30u;
    req.intra_period = 30u;
    return req;
}

QivVideoReq make_valid_decode_surface_req(uint32_t session_id, uint32_t bytes) noexcept {
    QivVideoReq req{};
    req.req_id = 2ULL;
    req.opcode = QIV_VIDEO_OP_SUBMIT_DECODE;
    req.session_id = session_id;
    req.caller_uid = 1046u;
    req.caller_tgid = 500u;
    req.color_buffer_id = 42u;
    req.cb_token[0] = 0x5Au;
    req.sg_slot = 0u;
    req.payload_bytes = bytes;
    req.out_capacity_bytes = 0u;
    req.sg_page_count = (bytes + 4095u) / 4096u;
    return req;
}

} // namespace

TEST_CASE("Phase 7B.5 video ABI layout and bounds", "[video][abi]") {
    CHECK(static_cast<uint32_t>(QIV_DEV_VIDEO) == 9u);
    CHECK(QIV_VIDEO_MAGIC == 0x51564944u);
    CHECK(QIV_VIDEO_VERSION == 1u);
    CHECK(sizeof(QivVideoCaps) == 64u);
    CHECK(sizeof(QivVideoControlPage) == 4096u);
    CHECK(sizeof(QivVideoReq) == 128u);
    CHECK(sizeof(QivVideoRsp) == 64u);
    CHECK(QIV_VIDEO_RING_TOTAL_SIZE == 0x30000u);
    CHECK(QIV_VIDEO_MAX_SG_PAGES == 4096u);
    CHECK(QIV_VIDEO_MAX_SESSIONS == 16u);
    CHECK(QIV_VIDEO_SG_SLOT_COUNT == 4u);
}

TEST_CASE("Phase 7B.5 validate_create_req accepts valid codecs and rejects invalid dims/masks", "[video][abi]") {
    constexpr uint32_t kAllMask =
        QIV_VIDEO_CODEC_AVC_DEC | QIV_VIDEO_CODEC_HEVC_DEC | QIV_VIDEO_CODEC_VP9_DEC |
        QIV_VIDEO_CODEC_AV1_DEC | QIV_VIDEO_CODEC_AVC_ENC | QIV_VIDEO_CODEC_HEVC_ENC;

    for (uint32_t cid = 0u; cid < QIV_VIDEO_CODEC_COUNT; ++cid) {
        const auto req = make_valid_create_req(cid, 1920u, 1080u);
        CHECK(qiv::video::validate_create_req(req, kAllMask) == QIV_VIDEO_STATUS_OK);
    }

    // Unsupported codec in host mask must fail closed.
    {
        const auto req = make_valid_create_req(QIV_VIDEO_CODEC_ID_AV1_DEC, 1920u, 1080u);
        CHECK(qiv::video::validate_create_req(req, QIV_VIDEO_CODEC_AVC_DEC) == QIV_VIDEO_STATUS_ENODEV);
    }

    // Unknown codec ID.
    {
        const auto req = make_valid_create_req(99u, 1920u, 1080u);
        CHECK(qiv::video::validate_create_req(req, kAllMask) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Odd / zero / oversized dimensions.
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 0u, 1080u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 1921u, 1080u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 14u, 16u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 4098u, 2160u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 4096u, 2162u), kAllMask) ==
          QIV_VIDEO_STATUS_EINVAL);
    CHECK(qiv::video::validate_create_req(make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 4096u, 2160u), kAllMask) ==
          QIV_VIDEO_STATUS_OK);
}

TEST_CASE("Phase 7B.5 validate_submit_req and validate_sg_page_list reject hostile inputs", "[video][abi]") {
    const auto good = make_valid_decode_surface_req(1u, 65536u);
    CHECK(qiv::video::validate_submit_req(good) == QIV_VIDEO_STATUS_OK);

    // Oversized compressed bitstream (> 4 MiB).
    {
        auto req = make_valid_decode_surface_req(1u, QIV_VIDEO_MAX_COMPRESSED_BYTES + 1u);
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Oversized CPU YUV buffer (> 16 MiB).
    {
        auto req = make_valid_decode_surface_req(1u, 4096u);
        req.flags = QIV_VIDEO_FLAG_CPU_YUV_OUT;
        req.color_buffer_id = 0u;
        std::memset(req.cb_token, 0, sizeof(req.cb_token));
        req.out_capacity_bytes = QIV_VIDEO_MAX_RAW_YUV_BYTES + 4096u;
        req.sg_page_count = (req.out_capacity_bytes + 4095u) / 4096u;
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Out-of-range SG slot.
    {
        auto req = make_valid_decode_surface_req(1u, 4096u);
        req.sg_slot = QIV_VIDEO_SG_SLOT_COUNT;
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Page count mismatch.
    {
        auto req = make_valid_decode_surface_req(1u, 8192u);
        req.sg_page_count = 1u;
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EINVAL);
    }

    // Zero cb_token with non-zero color_buffer_id must fail closed.
    {
        auto req = make_valid_decode_surface_req(1u, 4096u);
        std::memset(req.cb_token, 0, sizeof(req.cb_token));
        CHECK(qiv::video::validate_submit_req(req) == QIV_VIDEO_STATUS_EACCES);
    }

    // SG page list validation: aligned RAM GPAs pass; unaligned / zero / MMIO hole fail.
    {
        const std::array<uint64_t, 2> good_pages = {0x02000000ULL, 0x02001000ULL};
        CHECK(qiv::video::validate_sg_page_list(good_pages, 8192u) == QIV_VIDEO_STATUS_OK);

        const std::array<uint64_t, 1> unaligned = {0x02000001ULL};
        CHECK(qiv::video::validate_sg_page_list(unaligned, 4096u) == QIV_VIDEO_STATUS_EINVAL);

        const std::array<uint64_t, 1> zero_gpa = {0ULL};
        CHECK(qiv::video::validate_sg_page_list(zero_gpa, 4096u) == QIV_VIDEO_STATUS_EINVAL);

        const std::array<uint64_t, 1> mmio_hole = {QIV_GPA_LOW_RAM_LIMIT};
        CHECK(qiv::video::validate_sg_page_list(mmio_hole, 4096u) == QIV_VIDEO_STATUS_EINVAL);

        const std::array<uint64_t, 1> high_ram = {QIV_GPA_HIGH_RAM_BASE + 0x10000ULL};
        CHECK(qiv::video::validate_sg_page_list(high_ram, 4096u) == QIV_VIDEO_STATUS_OK);
    }

    // NV12 size computation with overflow safety.
    CHECK(qiv::video::compute_nv12_size(1920u, 1080u) == 3110400u);
    CHECK(qiv::video::compute_nv12_size(4096u, 2160u) == 13271040u);
    CHECK(qiv::video::compute_nv12_size(0u, 1080u) == 0u);
    CHECK(qiv::video::compute_nv12_size(1921u, 1080u) == 0u);
    CHECK(qiv::video::compute_nv12_size(8192u, 8192u) == 0u);
}

TEST_CASE("Phase 7B.5 VideoSessionQuota isolates per-app-UID decoders, encoders and global cap", "[video][abi]") {
    qiv::video::VideoSessionQuota quota;

    // Trusted system caller (mediacodec uid=1046) charges on_behalf_uid=10123.
    for (uint32_t i = 0u; i < QIV_VIDEO_MAX_APP_DEC_SESSIONS; ++i) {
        CHECK(quota.try_acquire(1046u, 10123u, false));
    }
    // 5th decoder for app 10123 denied, while app 10124 still succeeds.
    CHECK_FALSE(quota.try_acquire(1046u, 10123u, false));
    CHECK(quota.try_acquire(1046u, 10124u, false));

    // App 10123 can still open up to 2 encoders independently of decoders.
    CHECK(quota.try_acquire(1046u, 10123u, true));
    CHECK(quota.try_acquire(1046u, 10123u, true));
    CHECK_FALSE(quota.try_acquire(1046u, 10123u, true));

    // Non-system caller (uid=10123) attempting to spoof on_behalf_uid=10999 is still charged to 10123.
    CHECK_FALSE(quota.try_acquire(10123u, 10999u, false));
    CHECK(quota.uid_decoders(10999u) == 0u);

    // Releasing one decoder for 10123 allows acquiring one again.
    quota.release(1046u, 10123u, false);
    CHECK(quota.try_acquire(1046u, 10123u, false));

    // Global cap (16) enforcement across distinct app UIDs.
    uint32_t acquired_extra = 0u;
    for (uint32_t uid = 10200u; uid < 10230u; ++uid) {
        if (quota.try_acquire(1046u, uid, false)) {
            ++acquired_extra;
        }
    }
    CHECK(quota.total_sessions() == QIV_VIDEO_MAX_SESSIONS);
    CHECK(acquired_extra == QIV_VIDEO_MAX_SESSIONS - 7u);
}

TEST_CASE("Phase 7B.5 AngleBackend GPU-to-GPU video bridge enforces tokens with zero readbacks", "[video][angle_bridge][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Video Bridge Test";
    wcfg.width = 320;
    wcfg.height = 240;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());

    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 320, 240, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    LUID luid{};
    REQUIRE(angle->get_adapter_luid(luid));

    // Create a second D3D11 device on the identical adapter LUID (mimicking MfD3D11VideoBackend).
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    REQUIRE(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    Microsoft::WRL::ComPtr<IDXGIAdapter1> matched_adapter;
    for (UINT idx = 0u;; ++idx) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> cand;
        if (factory->EnumAdapters1(idx, &cand) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 ad{};
        if (SUCCEEDED(cand->GetDesc1(&ad)) &&
            ad.AdapterLuid.LowPart == luid.LowPart &&
            ad.AdapterLuid.HighPart == luid.HighPart) {
            matched_adapter = cand;
            break;
        }
    }
    REQUIRE(matched_adapter != nullptr);

    Microsoft::WRL::ComPtr<ID3D11Device> dev_b;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_b;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(
        matched_adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels,
        2u,
        D3D11_SDK_VERSION,
        &dev_b,
        &obtained,
        &ctx_b)));

    constexpr uint32_t kW = 64u;
    constexpr uint32_t kH = 64u;
    qiv::gfx::ColorBufferToken cb_token{};
    const uint32_t cb = angle->create_color_buffer(kW, kH, 0x1908u, 0ULL, {}, 0u, &cb_token);
    REQUIRE(cb != 0u);

    // Create keyed-mutex NT-handle shared texture on dev_b.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW;
    td.Height = kH;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc = {1u, 0u};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_b;
    REQUIRE(SUCCEEDED(dev_b->CreateTexture2D(&td, nullptr, &shared_b)));
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> km_b;
    REQUIRE(SUCCEEDED(shared_b.As(&km_b)));
    Microsoft::WRL::ComPtr<IDXGIResource1> res_b;
    REQUIRE(SUCCEEDED(shared_b.As(&res_b)));
    HANDLE nt_handle = nullptr;
    REQUIRE(SUCCEEDED(res_b->CreateSharedHandle(
        nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &nt_handle)));
    REQUIRE(nt_handle != nullptr);

    // 1. Decode bridge: dev_b -> ColorBuffer (GPU-to-GPU, zero presentation readbacks).
    std::vector<uint8_t> green_frame(kW * kH * 4u);
    for (size_t i = 0u; i < green_frame.size(); i += 4u) {
        green_frame[i + 0u] = 0x22u;
        green_frame[i + 1u] = 0xCCu;
        green_frame[i + 2u] = 0x44u;
        green_frame[i + 3u] = 0xFFu;
    }
    REQUIRE(km_b->AcquireSync(0u, 1000u) == S_OK);
    ctx_b->UpdateSubresource(shared_b.Get(), 0u, nullptr, green_frame.data(), kW * 4u, 0u);
    ctx_b->Flush();
    REQUIRE(km_b->ReleaseSync(0u) == S_OK);

    CHECK(angle->copy_video_shared_to_color_buffer(cb, cb_token, nt_handle, kW, kH) ==
          qiv::gfx::ColorBufferAuthResult::Ok);
    CHECK(angle->cpu_readback_count() == 0ULL);

    std::vector<uint8_t> rb(kW * kH * 4u, 0u);
    REQUIRE(angle->read_color_buffer(cb, 0u, 0u, kW, kH, 0x1908u, 0x1401u, rb.data(),
                                     static_cast<uint32_t>(rb.size())) == 0);
    CHECK(rb[0] == 0x22u);
    CHECK(rb[1] == 0xCCu);
    CHECK(rb[2] == 0x44u);
    CHECK(rb[3] == 0xFFu);

    // 2. Forged token (1-bit flip) must fail closed with AccessDenied and NOT overwrite ColorBuffer.
    std::vector<uint8_t> red_frame(kW * kH * 4u);
    for (size_t i = 0u; i < red_frame.size(); i += 4u) {
        red_frame[i + 0u] = 0xEEu;
        red_frame[i + 1u] = 0x11u;
        red_frame[i + 2u] = 0x11u;
        red_frame[i + 3u] = 0xFFu;
    }
    REQUIRE(km_b->AcquireSync(0u, 1000u) == S_OK);
    ctx_b->UpdateSubresource(shared_b.Get(), 0u, nullptr, red_frame.data(), kW * 4u, 0u);
    ctx_b->Flush();
    REQUIRE(km_b->ReleaseSync(0u) == S_OK);

    qiv::gfx::ColorBufferToken bad_token = cb_token;
    bad_token.bytes[0] ^= 0x01u;
    const uint64_t denials_before = angle->color_buffer_auth_denials_count();
    CHECK(angle->copy_video_shared_to_color_buffer(cb, bad_token, nt_handle, kW, kH) ==
          qiv::gfx::ColorBufferAuthResult::AccessDenied);
    CHECK(angle->color_buffer_auth_denials_count() == denials_before + 1ULL);
    CHECK(angle->copy_video_shared_to_color_buffer(999999u, cb_token, nt_handle, kW, kH) ==
          qiv::gfx::ColorBufferAuthResult::NotFound);

    // Verify ColorBuffer still holds original green frame.
    std::fill(rb.begin(), rb.end(), 0u);
    REQUIRE(angle->read_color_buffer(cb, 0u, 0u, kW, kH, 0x1908u, 0x1401u, rb.data(),
                                     static_cast<uint32_t>(rb.size())) == 0);
    CHECK(rb[0] == 0x22u);
    CHECK(rb[1] == 0xCCu);
    CHECK(rb[2] == 0x44u);

    // 3. Encode bridge: ColorBuffer -> dev_b (GPU-to-GPU, zero presentation readbacks).
    std::vector<uint8_t> orange_frame(kW * kH * 4u);
    for (size_t i = 0u; i < orange_frame.size(); i += 4u) {
        orange_frame[i + 0u] = 0xAAu;
        orange_frame[i + 1u] = 0x55u;
        orange_frame[i + 2u] = 0x11u;
        orange_frame[i + 3u] = 0xFFu;
    }
    REQUIRE(angle->update_color_buffer(cb, 0u, 0u, kW, kH, 0x1908u, 0x1401u, orange_frame.data(),
                                       static_cast<uint32_t>(orange_frame.size())) == 0);
    uint32_t out_w = 0u;
    uint32_t out_h = 0u;
    CHECK(angle->copy_color_buffer_to_video_shared(cb, bad_token, nt_handle, out_w, out_h) ==
          qiv::gfx::ColorBufferAuthResult::AccessDenied);
    CHECK(angle->copy_color_buffer_to_video_shared(cb, cb_token, nt_handle, out_w, out_h) ==
          qiv::gfx::ColorBufferAuthResult::Ok);
    CHECK(out_w == kW);
    CHECK(out_h == kH);
    CHECK(angle->cpu_readback_count() == 0ULL);

    // Read back shared_b on dev_b via test-only staging texture to confirm pixels arrived.
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0u;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_b;
    REQUIRE(SUCCEEDED(dev_b->CreateTexture2D(&sd, nullptr, &staging_b)));
    REQUIRE(km_b->AcquireSync(0u, 1000u) == S_OK);
    ctx_b->CopyResource(staging_b.Get(), shared_b.Get());
    REQUIRE(km_b->ReleaseSync(0u) == S_OK);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    REQUIRE(SUCCEEDED(ctx_b->Map(staging_b.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)));
    const auto* px = static_cast<const uint8_t*>(mapped.pData);
    CHECK(px[0] == 0xAAu);
    CHECK(px[1] == 0x55u);
    CHECK(px[2] == 0x11u);
    CHECK(px[3] == 0xFFu);
    ctx_b->Unmap(staging_b.Get(), 0u);

    CloseHandle(nt_handle);
    angle->close_color_buffer(cb);
}

TEST_CASE("Phase 7B.5 MfD3D11VideoBackend rejects software/WARP adapters so fallback uses mediaswcodec", "[video][mf_backend]") {
    DXGI_ADAPTER_DESC1 sw_desc{};
    sw_desc.Flags = DXGI_ADAPTER_FLAG_SOFTWARE;
    CHECK(qiv::gfx::MfD3D11VideoBackend::is_warp_or_software_adapter(sw_desc));

    DXGI_ADAPTER_DESC1 warp_desc{};
    warp_desc.VendorId = 0x1414u;
    warp_desc.DeviceId = 0x008Cu;
    CHECK(qiv::gfx::MfD3D11VideoBackend::is_warp_or_software_adapter(warp_desc));

    DXGI_ADAPTER_DESC1 nv_desc{};
    nv_desc.VendorId = 0x10DEu;
    nv_desc.DeviceId = 0x2504u;
    CHECK_FALSE(qiv::gfx::MfD3D11VideoBackend::is_warp_or_software_adapter(nv_desc));
}

TEST_CASE("Phase 7B.5 MfD3D11VideoBackend real GPU H.264 1080p encode-decode round-trip with zero readbacks", "[video][mf_backend][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer MF Video Backend Test";
    wcfg.width = 320;
    wcfg.height = 240;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());

    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 320, 240, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    LUID luid{};
    REQUIRE(angle->get_adapter_luid(luid));

    auto vid_res = qiv::gfx::MfD3D11VideoBackend::create(angle.get(), luid);
    INFO((vid_res.has_value() ? std::string("OK") : vid_res.error()));
    REQUIRE(vid_res.has_value());
    auto video = std::move(*vid_res);

    const uint32_t mask = video->supported_codecs_mask();
    CHECK((mask & QIV_VIDEO_CODEC_AVC_DEC) != 0u);
    CHECK((mask & QIV_VIDEO_CODEC_AVC_ENC) != 0u);

    constexpr uint32_t kW = 1920u;
    constexpr uint32_t kH = 1080u;

    qiv::gfx::ColorBufferToken src_tok{};
    const uint32_t src_cb = angle->create_color_buffer(kW, kH, 0x1908u, 0ULL, {}, 0u, &src_tok);
    REQUIRE(src_cb != 0u);
    qiv::gfx::ColorBufferToken dst_tok{};
    const uint32_t dst_cb = angle->create_color_buffer(kW, kH, 0x1908u, 0ULL, {}, 0u, &dst_tok);
    REQUIRE(dst_cb != 0u);

    // Fill source ColorBuffer with vivid green (R=0x20, G=0xD0, B=0x30, A=0xFF).
    std::vector<uint8_t> src_rgba(static_cast<size_t>(kW) * kH * 4u);
    for (size_t i = 0u; i < src_rgba.size(); i += 4u) {
        src_rgba[i + 0u] = 0x20u;
        src_rgba[i + 1u] = 0xD0u;
        src_rgba[i + 2u] = 0x30u;
        src_rgba[i + 3u] = 0xFFu;
    }
    REQUIRE(angle->update_color_buffer(
                src_cb, 0u, 0u, kW, kH, 0x1908u, 0x1401u, src_rgba.data(),
                static_cast<uint32_t>(src_rgba.size())) == 0);

    // 1. Hardware H.264 1080p encode from GPU ColorBuffer (zero readbacks).
    qiv::devices::VideoCreateParams enc_p{};
    enc_p.codec_id = QIV_VIDEO_CODEC_ID_AVC_ENC;
    enc_p.width = kW;
    enc_p.height = kH;
    enc_p.bitrate_bps = 4'000'000u;
    enc_p.fps = 30u;
    enc_p.intra_period = 30u;
    enc_p.color_aspect = QIV_VIDEO_COLOR_BT709;
    REQUIRE(video->create_session(1u, enc_p) == QIV_VIDEO_STATUS_OK);
    CHECK(video->live_sessions() == 1u);

    std::vector<std::vector<uint8_t>> encoded_aus;
    std::vector<uint8_t> out_buf(1024u * 1024u, 0u);
    for (uint32_t f = 0u; f < 6u; ++f) {
        qiv::devices::VideoSubmitRequest sreq{};
        sreq.opcode = QIV_VIDEO_OP_SUBMIT_ENCODE;
        sreq.flags = (f == 0u) ? QIV_VIDEO_FLAG_KEYFRAME : 0u;
        sreq.color_buffer_id = src_cb;
        sreq.cb_token = src_tok.bytes;
        sreq.out_buffer = out_buf;
        sreq.pts_us = static_cast<uint64_t>(f) * 33'333ULL;
        const auto srsp = video->submit_encode(1u, sreq);
        REQUIRE(srsp.status == QIV_VIDEO_STATUS_OK);
        if ((srsp.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u && srsp.out_bytes > 0u) {
            encoded_aus.emplace_back(out_buf.begin(), out_buf.begin() + srsp.out_bytes);
        }
    }
    // Drain any remaining encoded frames.
    for (int d = 0; d < 4; ++d) {
        qiv::devices::VideoSubmitRequest dreq{};
        dreq.opcode = QIV_VIDEO_OP_DRAIN;
        dreq.out_buffer = out_buf;
        const auto drsp = video->drain_session(1u, dreq);
        if (drsp.status != QIV_VIDEO_STATUS_OK || (drsp.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) == 0u ||
            drsp.out_bytes == 0u) {
            break;
        }
        encoded_aus.emplace_back(out_buf.begin(), out_buf.begin() + drsp.out_bytes);
    }
    REQUIRE_FALSE(encoded_aus.empty());
    CHECK(angle->cpu_readback_count() == 0ULL);

    // 2. Hardware H.264 1080p decode into dst_cb (exercises 1920x1088 -> 1920x1080 crop & STREAM_CHANGE).
    qiv::devices::VideoCreateParams dec_p{};
    dec_p.codec_id = QIV_VIDEO_CODEC_ID_AVC_DEC;
    dec_p.width = kW;
    dec_p.height = kH;
    dec_p.fps = 30u;
    dec_p.color_aspect = QIV_VIDEO_COLOR_BT709;
    REQUIRE(video->create_session(2u, dec_p) == QIV_VIDEO_STATUS_OK);
    CHECK(video->live_sessions() == 2u);

    bool decoded_any = false;
    uint32_t last_crop_w = 0u;
    uint32_t last_crop_h = 0u;
    for (size_t i = 0u; i < encoded_aus.size(); ++i) {
        qiv::devices::VideoSubmitRequest dreq{};
        dreq.opcode = QIV_VIDEO_OP_SUBMIT_DECODE;
        dreq.color_buffer_id = dst_cb;
        dreq.cb_token = dst_tok.bytes;
        dreq.in_bytes = encoded_aus[i];
        dreq.pts_us = static_cast<uint64_t>(i) * 33'333ULL;
        const auto drsp = video->submit_decode(2u, dreq);
        REQUIRE(drsp.status == QIV_VIDEO_STATUS_OK);
        if ((drsp.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u) {
            decoded_any = true;
            last_crop_w = static_cast<uint32_t>(drsp.crop_right - drsp.crop_left);
            last_crop_h = static_cast<uint32_t>(drsp.crop_bottom - drsp.crop_top);
        }
    }
    if (!decoded_any) {
        qiv::devices::VideoSubmitRequest drain{};
        drain.opcode = QIV_VIDEO_OP_DRAIN;
        drain.color_buffer_id = dst_cb;
        drain.cb_token = dst_tok.bytes;
        const auto drsp = video->drain_session(2u, drain);
        if (drsp.status == QIV_VIDEO_STATUS_OK && (drsp.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u) {
            decoded_any = true;
            last_crop_w = static_cast<uint32_t>(drsp.crop_right - drsp.crop_left);
            last_crop_h = static_cast<uint32_t>(drsp.crop_bottom - drsp.crop_top);
        }
    }
    REQUIRE(decoded_any);
    CHECK(last_crop_w == kW);
    CHECK(last_crop_h == kH);
    CHECK(angle->cpu_readback_count() == 0ULL);

    // Verify decoded center pixel matches green within YUV420 quantization tolerance.
    std::vector<uint8_t> center_px(4u, 0u);
    REQUIRE(angle->read_color_buffer(dst_cb, kW / 2u, kH / 2u, 1u, 1u, 0x1908u, 0x1401u,
                                     center_px.data(), 4u) == 0);
    CHECK(center_px[0] < 80u);
    CHECK(center_px[1] > 160u);
    CHECK(center_px[2] < 90u);

    // 3. CPU ByteBuffer NV12 decode mode works without incrementing presentation readbacks.
    REQUIRE(video->flush_session(2u).status == QIV_VIDEO_STATUS_OK);
    std::vector<uint8_t> nv12_out(qiv::video::compute_nv12_size(kW, kH), 0u);
    bool cpu_decoded = false;
    for (size_t i = 0u; i < encoded_aus.size() && !cpu_decoded; ++i) {
        qiv::devices::VideoSubmitRequest creq{};
        creq.opcode = QIV_VIDEO_OP_SUBMIT_DECODE;
        creq.flags = QIV_VIDEO_FLAG_CPU_YUV_OUT;
        creq.in_bytes = encoded_aus[i];
        creq.out_buffer = nv12_out;
        creq.pts_us = static_cast<uint64_t>(i) * 33'333ULL;
        const auto crsp = video->submit_decode(2u, creq);
        REQUIRE(crsp.status == QIV_VIDEO_STATUS_OK);
        if ((crsp.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u && crsp.out_bytes == nv12_out.size()) {
            cpu_decoded = true;
        }
    }
    if (!cpu_decoded) {
        qiv::devices::VideoSubmitRequest drain{};
        drain.opcode = QIV_VIDEO_OP_DRAIN;
        drain.flags = QIV_VIDEO_FLAG_CPU_YUV_OUT;
        drain.out_buffer = nv12_out;
        const auto drsp = video->drain_session(2u, drain);
        if (drsp.status == QIV_VIDEO_STATUS_OK && (drsp.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u) {
            cpu_decoded = (drsp.out_bytes == nv12_out.size());
        }
    }
    CHECK(cpu_decoded);
    CHECK(angle->cpu_readback_count() == 0ULL);

    // 4. Malformed bitstream resilience + zero leaks after destroy & shutdown.
    std::vector<uint8_t> garbage(4096u, 0xFFu);
    garbage[0] = 0u;
    garbage[1] = 0u;
    garbage[2] = 0u;
    garbage[3] = 1u;
    garbage[4] = 0x67u;
    qiv::devices::VideoSubmitRequest bad_req{};
    bad_req.opcode = QIV_VIDEO_OP_SUBMIT_DECODE;
    bad_req.color_buffer_id = dst_cb;
    bad_req.cb_token = dst_tok.bytes;
    bad_req.in_bytes = garbage;
    (void)video->submit_decode(2u, bad_req);

    video->destroy_session(1u);
    video->destroy_session(2u);
    CHECK(video->live_sessions() == 0u);
    CHECK(video->live_surfaces() == 0u);
    video->shutdown();
    CHECK(video->live_sessions() == 0u);
    CHECK(video->live_surfaces() == 0u);

    angle->close_color_buffer(src_cb);
    angle->close_color_buffer(dst_cb);
}

namespace {

class MockVideoCodecBackend final : public qiv::devices::IVideoCodecBackend {
public:
    uint32_t mask = QIV_VIDEO_CODEC_AVC_DEC | QIV_VIDEO_CODEC_AVC_ENC;
    bool deny_cb_token = false;
    uint32_t create_calls = 0u;
    uint32_t destroy_calls = 0u;
    uint32_t decode_calls = 0u;
    uint32_t encode_calls = 0u;
    std::vector<uint8_t> last_in_bytes;
    std::vector<uint8_t> canned_out;
    std::unordered_map<uint32_t, bool> active;

    [[nodiscard]] uint32_t supported_codecs_mask() const noexcept override { return mask; }
    [[nodiscard]] int32_t create_session(uint32_t sid, const qiv::devices::VideoCreateParams&) override {
        ++create_calls;
        active[sid] = true;
        return QIV_VIDEO_STATUS_OK;
    }
    void destroy_session(uint32_t sid) noexcept override {
        if (active.erase(sid) > 0u) {
            ++destroy_calls;
        }
    }
    [[nodiscard]] qiv::devices::VideoSubmitResult configure_session(
        uint32_t sid, const qiv::devices::VideoSubmitRequest&) override {
        qiv::devices::VideoSubmitResult r{};
        r.status = active.contains(sid) ? QIV_VIDEO_STATUS_OK : QIV_VIDEO_STATUS_ENOENT;
        return r;
    }
    [[nodiscard]] qiv::devices::VideoSubmitResult submit_decode(
        uint32_t sid, const qiv::devices::VideoSubmitRequest& req) override {
        qiv::devices::VideoSubmitResult r{};
        if (!active.contains(sid)) {
            r.status = QIV_VIDEO_STATUS_ENOENT;
            return r;
        }
        if (deny_cb_token && req.color_buffer_id != 0u) {
            r.status = QIV_VIDEO_STATUS_EACCES;
            return r;
        }
        ++decode_calls;
        last_in_bytes.assign(req.in_bytes.begin(), req.in_bytes.end());
        r.status = QIV_VIDEO_STATUS_OK;
        r.out_flags = QIV_VIDEO_FLAG_OUTPUT_READY;
        r.pts_us = req.pts_us;
        if (!canned_out.empty() && req.out_buffer.size() >= canned_out.size()) {
            std::memcpy(req.out_buffer.data(), canned_out.data(), canned_out.size());
            r.out_bytes = static_cast<uint32_t>(canned_out.size());
        }
        return r;
    }
    [[nodiscard]] qiv::devices::VideoSubmitResult submit_encode(
        uint32_t sid, const qiv::devices::VideoSubmitRequest& req) override {
        qiv::devices::VideoSubmitResult r{};
        if (!active.contains(sid)) {
            r.status = QIV_VIDEO_STATUS_ENOENT;
            return r;
        }
        ++encode_calls;
        r.status = QIV_VIDEO_STATUS_OK;
        r.out_flags = QIV_VIDEO_FLAG_OUTPUT_READY | QIV_VIDEO_FLAG_KEYFRAME;
        r.pts_us = req.pts_us;
        if (!canned_out.empty() && req.out_buffer.size() >= canned_out.size()) {
            std::memcpy(req.out_buffer.data(), canned_out.data(), canned_out.size());
            r.out_bytes = static_cast<uint32_t>(canned_out.size());
        }
        return r;
    }
    [[nodiscard]] qiv::devices::VideoSubmitResult flush_session(uint32_t sid) override {
        qiv::devices::VideoSubmitResult r{};
        r.status = active.contains(sid) ? QIV_VIDEO_STATUS_OK : QIV_VIDEO_STATUS_ENOENT;
        return r;
    }
    [[nodiscard]] qiv::devices::VideoSubmitResult drain_session(
        uint32_t sid, const qiv::devices::VideoSubmitRequest&) override {
        qiv::devices::VideoSubmitResult r{};
        r.status = active.contains(sid) ? QIV_VIDEO_STATUS_OK : QIV_VIDEO_STATUS_ENOENT;
        return r;
    }
    [[nodiscard]] uint32_t live_sessions() const noexcept override {
        return static_cast<uint32_t>(active.size());
    }
    [[nodiscard]] uint32_t live_surfaces() const noexcept override { return 0u; }
    void shutdown() noexcept override { active.clear(); }
};

} // namespace

TEST_CASE("Phase 7B.5 QivVideoDispatcher enforces quotas, ownership, forged tokens, SG bounds and teardown", "[video][device]") {
    MockVideoCodecBackend backend;
    std::unordered_map<uint64_t, std::array<uint8_t, 4096>> guest_ram;
    const uint64_t page0_gpa = 0x02000000ULL;
    guest_ram[page0_gpa].fill(0x3Cu);

    std::array<uint64_t, QIV_VIDEO_SG_SLOT_COUNT * QIV_VIDEO_MAX_SG_PAGES> sg_table{};
    sg_table[0] = page0_gpa;

    qiv::devices::QivVideoMemoryOps mem_ops{};
    mem_ops.read_gpa = [&guest_ram](uint64_t gpa, std::span<std::byte> dst) noexcept -> bool {
        const uint64_t page = gpa & ~0xFFFULL;
        const size_t off = static_cast<size_t>(gpa & 0xFFFULL);
        const auto it = guest_ram.find(page);
        if (it == guest_ram.end() || off + dst.size() > 4096u) {
            return false;
        }
        std::memcpy(dst.data(), it->second.data() + off, dst.size());
        return true;
    };
    mem_ops.write_gpa = [&guest_ram](uint64_t gpa, std::span<const std::byte> src) noexcept -> bool {
        const uint64_t page = gpa & ~0xFFFULL;
        const size_t off = static_cast<size_t>(gpa & 0xFFFULL);
        const auto it = guest_ram.find(page);
        if (it == guest_ram.end() || off + src.size() > 4096u) {
            return false;
        }
        std::memcpy(it->second.data() + off, src.data(), src.size());
        return true;
    };
    mem_ops.sg_slot_view = [&sg_table](uint32_t slot, uint32_t page_count) noexcept -> std::span<const uint64_t> {
        if (slot >= QIV_VIDEO_SG_SLOT_COUNT || page_count > QIV_VIDEO_MAX_SG_PAGES) {
            return {};
        }
        return std::span<const uint64_t>(sg_table.data() + static_cast<size_t>(slot) * QIV_VIDEO_MAX_SG_PAGES, page_count);
    };

    qiv::devices::QivVideoDispatcher disp(&backend, mem_ops);

    // 1. Per-app-UID quota isolation: app 10123 opens 4 decoders -> 5th fails ENOSPC; app 10124 succeeds.
    std::vector<uint32_t> sids_a;
    for (uint32_t i = 0u; i < QIV_VIDEO_MAX_APP_DEC_SESSIONS; ++i) {
        auto creq = make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 1280u, 720u);
        creq.on_behalf_uid = 10123u;
        const auto crsp = disp.handle_request(creq);
        REQUIRE(crsp.status == QIV_VIDEO_STATUS_OK);
        REQUIRE(crsp.session_id != 0u);
        sids_a.push_back(crsp.session_id);
    }
    {
        auto fifth = make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 1280u, 720u);
        fifth.on_behalf_uid = 10123u;
        CHECK(disp.handle_request(fifth).status == QIV_VIDEO_STATUS_ENOSPC);
    }
    uint32_t sid_b = 0u;
    {
        auto other_app = make_valid_create_req(QIV_VIDEO_CODEC_ID_AVC_DEC, 1280u, 720u);
        other_app.caller_tgid = 501u;
        other_app.on_behalf_uid = 10124u;
        const auto r = disp.handle_request(other_app);
        REQUIRE(r.status == QIV_VIDEO_STATUS_OK);
        sid_b = r.session_id;
    }

    // 2. Cross-process session hijacking must fail closed with EACCES.
    {
        auto hijack = make_valid_decode_surface_req(sids_a[0], 128u);
        hijack.caller_uid = 10124u;
        hijack.caller_tgid = 999u;
        CHECK(disp.handle_request(hijack).status == QIV_VIDEO_STATUS_EACCES);
    }

    // 3. Valid SG decode transfers exact payload bytes to backend.
    {
        auto sub = make_valid_decode_surface_req(sids_a[0], 256u);
        const auto r = disp.handle_request(sub);
        CHECK(r.status == QIV_VIDEO_STATUS_OK);
        CHECK(backend.decode_calls == 1u);
        REQUIRE(backend.last_in_bytes.size() == 256u);
        CHECK(backend.last_in_bytes[0] == 0x3Cu);
    }

    // 4. Forged ColorBufferToken (zero token in wire or backend denial) fails EACCES & counts rejections.
    {
        const uint64_t rej_before = disp.rejected_requests();
        auto zero_tok = make_valid_decode_surface_req(sids_a[0], 256u);
        std::memset(zero_tok.cb_token, 0, sizeof(zero_tok.cb_token));
        CHECK(disp.handle_request(zero_tok).status == QIV_VIDEO_STATUS_EACCES);
        CHECK(disp.rejected_requests() > rej_before);

        backend.deny_cb_token = true;
        auto wrong_tok = make_valid_decode_surface_req(sids_a[0], 256u);
        CHECK(disp.handle_request(wrong_tok).status == QIV_VIDEO_STATUS_EACCES);
        backend.deny_cb_token = false;
    }

    // 5. Invalid/unaligned SG page GPA fails closed before calling backend.
    {
        const uint32_t calls_before = backend.decode_calls;
        sg_table[0] = 0x02000003ULL; // unaligned
        auto bad_sg = make_valid_decode_surface_req(sids_a[0], 256u);
        CHECK(disp.handle_request(bad_sg).status == QIV_VIDEO_STATUS_EINVAL);
        CHECK(backend.decode_calls == calls_before);

        sg_table[0] = 0x09990000ULL; // unmapped GPA
        CHECK(disp.handle_request(bad_sg).status == QIV_VIDEO_STATUS_EIO);
        CHECK(backend.decode_calls == calls_before);
        sg_table[0] = page0_gpa;
    }

    // 6. Teardown destroys every active session cleanly.
    CHECK(disp.live_sessions() == QIV_VIDEO_MAX_APP_DEC_SESSIONS + 1u);
    CHECK(sid_b != 0u);
    disp.destroy_all_sessions();
    CHECK(disp.live_sessions() == 0u);
    CHECK(backend.live_sessions() == 0u);
}
