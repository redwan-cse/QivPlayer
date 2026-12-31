// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Pure C++ EGLConfig matching and OpenGL ES version ceiling helpers shared between
// guest libEGL_qiv.so and host unit tests (zero Android/Win32 headers required).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

namespace qiv::gfx {

struct QivEglConfigDesc {
    uint32_t id;
    int32_t red;
    int32_t green;
    int32_t blue;
    int32_t alpha;
    int32_t buffer_size;
    int32_t depth;
    int32_t stencil;
    int32_t sample_buffers;
    int32_t samples;
    int32_t native_visual_id;
};

namespace egl_const {
inline constexpr int32_t kHalPixelFormatRgba8888 = 1;
inline constexpr int32_t kHalPixelFormatRgbx8888 = 2;
inline constexpr int32_t kHalPixelFormatRgb565 = 4;

inline constexpr int32_t kEglFalse = 0;
inline constexpr int32_t kEglTrue = 1;
inline constexpr int32_t kEglDontCare = -1;
inline constexpr int32_t kEglBufferSize = 0x3020;
inline constexpr int32_t kEglAlphaSize = 0x3021;
inline constexpr int32_t kEglBlueSize = 0x3022;
inline constexpr int32_t kEglGreenSize = 0x3023;
inline constexpr int32_t kEglRedSize = 0x3024;
inline constexpr int32_t kEglDepthSize = 0x3025;
inline constexpr int32_t kEglStencilSize = 0x3026;
inline constexpr int32_t kEglConfigCaveat = 0x3027;
inline constexpr int32_t kEglConfigId = 0x3028;
inline constexpr int32_t kEglLevel = 0x3029;
inline constexpr int32_t kEglNativeRenderable = 0x302D;
inline constexpr int32_t kEglNativeVisualId = 0x302E;
inline constexpr int32_t kEglNativeVisualType = 0x302F;
inline constexpr int32_t kEglSamples = 0x3031;
inline constexpr int32_t kEglSampleBuffers = 0x3032;
inline constexpr int32_t kEglSurfaceType = 0x3033;
inline constexpr int32_t kEglTransparentType = 0x3034;
inline constexpr int32_t kEglNone = 0x3038;
inline constexpr int32_t kEglBindToTextureRgb = 0x3039;
inline constexpr int32_t kEglBindToTextureRgba = 0x303A;
inline constexpr int32_t kEglLuminanceSize = 0x303D;
inline constexpr int32_t kEglAlphaMaskSize = 0x303E;
inline constexpr int32_t kEglColorBufferType = 0x303F;
inline constexpr int32_t kEglRenderableType = 0x3040;
inline constexpr int32_t kEglConformant = 0x3042;
inline constexpr int32_t kEglRgbBuffer = 0x308E;
inline constexpr int32_t kEglPbufferBit = 0x0001;
inline constexpr int32_t kEglWindowBit = 0x0004;
inline constexpr int32_t kEglOpenglEs2Bit = 0x0004;
inline constexpr int32_t kEglOpenglEs3Bit = 0x0040;
inline constexpr int32_t kEglContextMajorVersion = 0x3098;
inline constexpr int32_t kEglContextMinorVersion = 0x30FB;
inline constexpr int32_t kEglRecordableAndroid = 0x3142;
inline constexpr int32_t kEglFramebufferTargetAndroid = 0x3147;
} // namespace egl_const

// Standard Android EGLConfigs exposed by libEGL_qiv.so.
// Keeps 0-sample RGBA_8888 D24S8 first (id=1, default for SurfaceFlinger / HWUI / Skia / Chromium),
// followed by RGBX/RGB565 variants (id=2..6), and real 2x/4x MSAA RGBA_8888 D24S8 configs (id=7, 8).
inline constexpr std::array<QivEglConfigDesc, 8> kQivEglConfigs = {{
    {1u, 8, 8, 8, 8, 32, 24, 8, 0, 0, egl_const::kHalPixelFormatRgba8888},
    {2u, 8, 8, 8, 8, 32,  0, 0, 0, 0, egl_const::kHalPixelFormatRgba8888},
    {3u, 8, 8, 8, 0, 24, 24, 8, 0, 0, egl_const::kHalPixelFormatRgbx8888},
    {4u, 8, 8, 8, 0, 24,  0, 0, 0, 0, egl_const::kHalPixelFormatRgbx8888},
    {5u, 5, 6, 5, 0, 16, 24, 8, 0, 0, egl_const::kHalPixelFormatRgb565},
    {6u, 5, 6, 5, 0, 16,  0, 0, 0, 0, egl_const::kHalPixelFormatRgb565},
    {7u, 8, 8, 8, 8, 32, 24, 8, 1, 2, egl_const::kHalPixelFormatRgba8888},
    {8u, 8, 8, 8, 8, 32, 24, 8, 1, 4, egl_const::kHalPixelFormatRgba8888},
}};

[[nodiscard]] inline const QivEglConfigDesc& qiv_egl_find_config_desc(uint32_t id) noexcept {
    for (const auto& cfg : kQivEglConfigs) {
        if (cfg.id == id) {
            return cfg;
        }
    }
    return kQivEglConfigs[0];
}

[[nodiscard]] inline bool qiv_egl_config_matches_attribs(
    const QivEglConfigDesc& cfg,
    const int32_t* attrib_list) noexcept {
    if (attrib_list == nullptr) {
        return true;
    }
    for (size_t i = 0u; i < 128u && attrib_list[i] != egl_const::kEglNone; i += 2u) {
        const int32_t attr = attrib_list[i];
        const int32_t val = attrib_list[i + 1u];
        if (val == egl_const::kEglDontCare) {
            continue;
        }
        switch (attr) {
            case egl_const::kEglConfigId:
                if (static_cast<int32_t>(cfg.id) != val) { return false; }
                break;
            case egl_const::kEglNativeVisualId:
                if (cfg.native_visual_id != val) { return false; }
                break;
            case egl_const::kEglNativeVisualType:
                if (val != 0) { return false; }
                break;
            case egl_const::kEglRedSize:
                if (cfg.red < val) { return false; }
                break;
            case egl_const::kEglGreenSize:
                if (cfg.green < val) { return false; }
                break;
            case egl_const::kEglBlueSize:
                if (cfg.blue < val) { return false; }
                break;
            case egl_const::kEglAlphaSize:
                if (cfg.alpha < val) { return false; }
                break;
            case egl_const::kEglBufferSize:
                if (cfg.buffer_size < val) { return false; }
                break;
            case egl_const::kEglDepthSize:
                if (cfg.depth < val) { return false; }
                break;
            case egl_const::kEglStencilSize:
                if (cfg.stencil < val) { return false; }
                break;
            case egl_const::kEglSurfaceType: {
                constexpr int32_t kSupported = egl_const::kEglWindowBit | egl_const::kEglPbufferBit;
                if ((kSupported & val) != val) { return false; }
                break;
            }
            case egl_const::kEglRenderableType:
            case egl_const::kEglConformant: {
                constexpr int32_t kSupported = egl_const::kEglOpenglEs2Bit | egl_const::kEglOpenglEs3Bit;
                if ((kSupported & val) != val) { return false; }
                break;
            }
            case egl_const::kEglColorBufferType:
                if (val != egl_const::kEglRgbBuffer) { return false; }
                break;
            case egl_const::kEglConfigCaveat:
            case egl_const::kEglTransparentType:
                if (val != egl_const::kEglNone) { return false; }
                break;
            case egl_const::kEglSamples:
                if (val < 0 || cfg.samples < val) { return false; }
                break;
            case egl_const::kEglSampleBuffers:
                if (val < 0 || cfg.sample_buffers < val) { return false; }
                break;
            case egl_const::kEglAlphaMaskSize:
            case egl_const::kEglLuminanceSize:
            case egl_const::kEglLevel:
                if (val > 0) { return false; }
                break;
            case egl_const::kEglNativeRenderable:
            case egl_const::kEglRecordableAndroid:
            case egl_const::kEglFramebufferTargetAndroid:
            case egl_const::kEglBindToTextureRgb:
            case egl_const::kEglBindToTextureRgba:
                if (val != egl_const::kEglTrue && val != egl_const::kEglFalse) { return false; }
                break;
            default:
                break;
        }
    }
    return true;
}

[[nodiscard]] inline std::vector<QivEglConfigDesc> qiv_egl_choose_matching_configs(
    const int32_t* attrib_list) {
    std::vector<QivEglConfigDesc> out;
    out.reserve(kQivEglConfigs.size());
    for (const auto& cfg : kQivEglConfigs) {
        if (qiv_egl_config_matches_attribs(cfg, attrib_list)) {
            out.push_back(cfg);
        }
    }
    return out;
}

inline void qiv_egl_parse_context_version_attribs(
    const int32_t* attrib_list,
    int32_t& out_major,
    int32_t& out_minor) noexcept {
    out_major = 3;
    out_minor = 0;
    if (attrib_list == nullptr) {
        return;
    }
    bool saw_major = false;
    bool saw_minor = false;
    for (size_t i = 0u; i < 64u && attrib_list[i] != egl_const::kEglNone; i += 2u) {
        if (attrib_list[i] == egl_const::kEglContextMajorVersion) {
            out_major = attrib_list[i + 1u];
            saw_major = true;
        } else if (attrib_list[i] == egl_const::kEglContextMinorVersion) {
            out_minor = attrib_list[i + 1u];
            saw_minor = true;
        }
    }
    if (saw_major && !saw_minor) {
        out_minor = 0;
    }
}

[[nodiscard]] inline uint32_t qiv_parse_opengles_version_prop(std::string_view prop_val) noexcept {
    if (prop_val == "196610") {
        return 0x30002u;
    }
    return 0x30000u;
}

// Enforces honest ES 3.0 vs ES 3.2 version ceiling (Review Focus #4):
// - On ES 3.0 (0x30000), rejects (3, 1) and (3, 2) so eglCreateContext returns EGL_BAD_MATCH.
// - On ES 3.2 (0x30002), upgrades any valid ES 3.x request (3, 0 / 3, 1 / 3, 2) to 0x30002
//   per EGL_KHR_create_context backwards-compatibility so standard Android ES 3 apps get ES 3.2.
[[nodiscard]] inline bool qiv_egl_validate_context_version(
    int32_t req_major,
    int32_t req_minor,
    uint32_t backed_gles_version,
    uint32_t& out_packed_version) noexcept {
    out_packed_version = 0u;
    if (req_minor < 0) {
        return false;
    }
    if (req_major == 2) {
        if (req_minor != 0) {
            return false;
        }
        out_packed_version = 0x20000u;
        return true;
    }
    if (req_major == 3) {
        if (req_minor > 2) {
            return false;
        }
        const uint32_t requested =
            (static_cast<uint32_t>(req_major) << 16) | static_cast<uint32_t>(req_minor);
        const uint32_t ceiling = (backed_gles_version >= 0x30002u) ? 0x30002u : 0x30000u;
        if (requested > ceiling) {
            return false;
        }
        out_packed_version = ceiling;
        return true;
    }
    return false;
}

// Resolves actual MSAA renderbuffer sample count per OpenGL ES 3.0 section 4.4.2.1:
// picks the smallest supported sample count >= requested (0 -> 0), rejecting negative
// or above-maximum requests so guest metadata stays truthful to host GL.
[[nodiscard]] inline bool qiv_gles_resolve_msaa_samples(
    int32_t requested,
    const int32_t* supported_desc,
    size_t count,
    int32_t& out_actual) noexcept {
    if (requested < 0) {
        return false;
    }
    if (requested == 0) {
        out_actual = 0;
        return true;
    }
    if (supported_desc == nullptr || count == 0u) {
        return false;
    }
    int32_t best = 0;
    for (size_t i = 0u; i < count; ++i) {
        const int32_t cand = supported_desc[i];
        if (cand >= requested && (best == 0 || cand < best)) {
            best = cand;
        }
    }
    if (best == 0) {
        return false;
    }
    out_actual = best;
    return true;
}

// Validates glMapBufferRange bounds without signed offset + length overflow UB.
[[nodiscard]] inline bool qiv_gles_valid_map_buffer_range(
    int64_t offset,
    int64_t length) noexcept {
    if (offset < 0 || length <= 0 || static_cast<uint64_t>(length) > (64ULL << 20)) {
        return false;
    }
    return static_cast<uint64_t>(offset) <=
           static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) -
               static_cast<uint64_t>(length);
}

} // namespace qiv::gfx
