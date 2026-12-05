// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gl_client_state.hpp"

#include <cstring>

namespace qiv::gfx {

namespace {

constexpr uint32_t kGlArrayBuffer = 0x8892u;
constexpr uint32_t kGlElementArrayBuffer = 0x8893u;
constexpr uint32_t kGlFramebuffer = 0x8D40u;
constexpr uint32_t kGlReadFramebuffer = 0x8CA8u;
constexpr uint32_t kGlDrawFramebuffer = 0x8CA9u;
constexpr uint32_t kGlTexture0 = 0x84C0u;
constexpr uint32_t kGlTexture2D = 0x0DE1u;
constexpr uint32_t kGlTextureExternalOes = 0x8D65u;

constexpr uint32_t kGlPackAlignment = 0x0D05u;
constexpr uint32_t kGlPackRowLength = 0x0D02u;
constexpr uint32_t kGlPackSkipRows = 0x0D03u;
constexpr uint32_t kGlPackSkipPixels = 0x0D04u;
constexpr uint32_t kGlUnpackAlignment = 0x0CF5u;
constexpr uint32_t kGlUnpackRowLength = 0x0CF2u;
constexpr uint32_t kGlUnpackSkipRows = 0x0CF3u;
constexpr uint32_t kGlUnpackSkipPixels = 0x0CF4u;

constexpr uint32_t kGlByte = 0x1400u;
constexpr uint32_t kGlUnsignedByte = 0x1401u;
constexpr uint32_t kGlShort = 0x1402u;
constexpr uint32_t kGlUnsignedShort = 0x1403u;
constexpr uint32_t kGlInt = 0x1404u;
constexpr uint32_t kGlUnsignedInt = 0x1405u;
constexpr uint32_t kGlFloat = 0x1406u;
constexpr uint32_t kGlHalfFloat = 0x140Bu;
constexpr uint32_t kGlHalfFloatOes = 0x8D61u;
constexpr uint32_t kGlUnsignedShort565 = 0x8363u;
constexpr uint32_t kGlUnsignedShort4444 = 0x8033u;
constexpr uint32_t kGlUnsignedShort5551 = 0x8034u;
constexpr uint32_t kGlUnsignedInt2101010Rev = 0x8368u;
constexpr uint32_t kGlUnsignedInt248 = 0x84FAu;
constexpr uint32_t kGlUnsignedInt10F11F11FRev = 0x8C3Bu;
constexpr uint32_t kGlUnsignedInt5999Rev = 0x8C3Eu;

uint32_t attrib_type_bytes(uint32_t type) noexcept {
    switch (type) {
        case kGlByte:
        case kGlUnsignedByte:
            return 1u;
        case kGlShort:
        case kGlUnsignedShort:
        case kGlHalfFloat:
        case kGlHalfFloatOes:
            return 2u;
        case kGlInt:
        case kGlUnsignedInt:
        case kGlFloat:
            return 4u;
        default:
            return 0u;
    }
}

uint32_t pixel_element_bytes(uint32_t format, uint32_t type) noexcept {
    // Packed pixel types encode the entire pixel regardless of component count.
    switch (type) {
        case kGlUnsignedShort565:
        case kGlUnsignedShort4444:
        case kGlUnsignedShort5551:
            return 2u;
        case kGlUnsignedInt2101010Rev:
        case kGlUnsignedInt248:
        case kGlUnsignedInt10F11F11FRev:
        case kGlUnsignedInt5999Rev:
            return 4u;
        default:
            break;
    }

    uint32_t comp_bytes = 0u;
    switch (type) {
        case kGlByte:
        case kGlUnsignedByte:
            comp_bytes = 1u;
            break;
        case kGlShort:
        case kGlUnsignedShort:
        case kGlHalfFloat:
        case kGlHalfFloatOes:
            comp_bytes = 2u;
            break;
        case kGlInt:
        case kGlUnsignedInt:
        case kGlFloat:
            comp_bytes = 4u;
            break;
        default:
            return 0u;
    }

    uint32_t comps = 0u;
    switch (format) {
        case 0x1903u: // GL_RED
        case 0x8D94u: // GL_RED_INTEGER
        case 0x1906u: // GL_ALPHA
        case 0x1909u: // GL_LUMINANCE
        case 0x1902u: // GL_DEPTH_COMPONENT
            comps = 1u;
            break;
        case 0x8227u: // GL_RG
        case 0x8228u: // GL_RG_INTEGER
        case 0x190Au: // GL_LUMINANCE_ALPHA
            comps = 2u;
            break;
        case 0x1907u: // GL_RGB
        case 0x8D98u: // GL_RGB_INTEGER
            comps = 3u;
            break;
        case 0x1908u: // GL_RGBA
        case 0x8D99u: // GL_RGBA_INTEGER
        case 0x80E1u: // GL_BGRA_EXT
            comps = 4u;
            break;
        default:
            return 0u;
    }
    return comps * comp_bytes;
}

} // namespace

void GLClientState::bind_buffer(uint32_t target, uint32_t buffer) noexcept {
    if (target == kGlArrayBuffer) {
        bound_array_buffer_ = buffer;
    } else if (target == kGlElementArrayBuffer) {
        bound_element_array_buffer_ = buffer;
    }
}

void GLClientState::bind_framebuffer(uint32_t target, uint32_t fbo) noexcept {
    if (target == kGlFramebuffer) {
        bound_draw_fbo_ = fbo;
        bound_read_fbo_ = fbo;
    } else if (target == kGlDrawFramebuffer) {
        bound_draw_fbo_ = fbo;
    } else if (target == kGlReadFramebuffer) {
        bound_read_fbo_ = fbo;
    }
}

void GLClientState::active_texture(uint32_t unit_enum) noexcept {
    if (unit_enum >= kGlTexture0 && (unit_enum - kGlTexture0) < kMaxTextureUnits) {
        active_tex_unit_ = unit_enum - kGlTexture0;
    }
}

void GLClientState::bind_texture(uint32_t target, uint32_t texture) noexcept {
    if (target == kGlTexture2D) {
        bound_tex_2d_[active_tex_unit_] = texture;
    } else if (target == kGlTextureExternalOes) {
        bound_tex_external_[active_tex_unit_] = texture;
    }
}

void GLClientState::pixel_storei(uint32_t pname, int32_t param) noexcept {
    switch (pname) {
        case kGlUnpackAlignment:
            if (param == 1 || param == 2 || param == 4 || param == 8) {
                pixel_store_.unpack_alignment = param;
            }
            break;
        case kGlPackAlignment:
            if (param == 1 || param == 2 || param == 4 || param == 8) {
                pixel_store_.pack_alignment = param;
            }
            break;
        case kGlUnpackRowLength:
            if (param >= 0) {
                pixel_store_.unpack_row_length = param;
            }
            break;
        case kGlUnpackSkipRows:
            if (param >= 0) {
                pixel_store_.unpack_skip_rows = param;
            }
            break;
        case kGlUnpackSkipPixels:
            if (param >= 0) {
                pixel_store_.unpack_skip_pixels = param;
            }
            break;
        case kGlPackRowLength:
            if (param >= 0) {
                pixel_store_.pack_row_length = param;
            }
            break;
        case kGlPackSkipRows:
            if (param >= 0) {
                pixel_store_.pack_skip_rows = param;
            }
            break;
        case kGlPackSkipPixels:
            if (param >= 0) {
                pixel_store_.pack_skip_pixels = param;
            }
            break;
        default:
            break;
    }
}

void GLClientState::enable_vertex_attrib_array(uint32_t index, bool enabled) noexcept {
    if (index < kMaxVertexAttribs) {
        attribs_[index].enabled = enabled;
    }
}

void GLClientState::vertex_attrib_pointer(
    uint32_t index,
    int32_t size,
    uint32_t type,
    uint8_t normalized,
    int32_t stride,
    const void* ptr) noexcept {
    if (index >= kMaxVertexAttribs) {
        return;
    }
    auto& a = attribs_[index];
    a.is_integer = false;
    a.size = size;
    a.type = type;
    a.normalized = normalized;
    a.stride = stride;
    a.bound_vbo = bound_array_buffer_;
    a.pointer = ptr;
}

void GLClientState::vertex_attrib_ipointer(
    uint32_t index,
    int32_t size,
    uint32_t type,
    int32_t stride,
    const void* ptr) noexcept {
    if (index >= kMaxVertexAttribs) {
        return;
    }
    auto& a = attribs_[index];
    a.is_integer = true;
    a.size = size;
    a.type = type;
    a.normalized = 0u;
    a.stride = stride;
    a.bound_vbo = bound_array_buffer_;
    a.pointer = ptr;
}

bool GLClientState::has_client_vertex_arrays() const noexcept {
    if (bound_vao_ != 0u) {
        return false;
    }
    for (const auto& a : attribs_) {
        if (a.enabled && a.bound_vbo == 0u && a.pointer != nullptr) {
            return true;
        }
    }
    return false;
}

bool GLClientState::stage_client_array(
    uint32_t index,
    int32_t first,
    int32_t count,
    std::vector<uint8_t>& out_tight_bytes) const {
    if (index >= kMaxVertexAttribs || first < 0 || count <= 0) {
        return false;
    }
    const auto& a = attribs_[index];
    if (!a.enabled || a.bound_vbo != 0u || a.pointer == nullptr || a.size < 1 || a.size > 4) {
        return false;
    }
    const uint32_t elem_bytes = attrib_type_bytes(a.type);
    if (elem_bytes == 0u) {
        return false;
    }
    const size_t tight_stride = static_cast<size_t>(a.size) * elem_bytes;
    const size_t src_stride = (a.stride > 0) ? static_cast<size_t>(a.stride) : tight_stride;
    if (a.stride < 0 || src_stride < tight_stride) {
        return false;
    }
    constexpr size_t kMaxStagedBytes = 16u * 1024u * 1024u;
    const uint64_t total_out = static_cast<uint64_t>(count) * tight_stride;
    if (total_out == 0u || total_out > kMaxStagedBytes) {
        return false;
    }

    out_tight_bytes.resize(static_cast<size_t>(total_out));
    const auto* base = static_cast<const uint8_t*>(a.pointer) + static_cast<size_t>(first) * src_stride;
    if (src_stride == tight_stride) {
        std::memcpy(out_tight_bytes.data(), base, static_cast<size_t>(total_out));
    } else {
        for (int32_t i = 0; i < count; ++i) {
            std::memcpy(
                out_tight_bytes.data() + static_cast<size_t>(i) * tight_stride,
                base + static_cast<size_t>(i) * src_stride,
                tight_stride);
        }
    }
    return true;
}

size_t GLClientState::compute_pixel_data_bytes(
    int32_t width,
    int32_t height,
    uint32_t format,
    uint32_t type,
    bool is_pack) const noexcept {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) {
        return 0u;
    }
    const uint32_t bpp = pixel_element_bytes(format, type);
    if (bpp == 0u) {
        return 0u;
    }

    const int32_t align = is_pack ? pixel_store_.pack_alignment : pixel_store_.unpack_alignment;
    const int32_t row_len_cfg = is_pack ? pixel_store_.pack_row_length : pixel_store_.unpack_row_length;
    const int32_t skip_rows = is_pack ? pixel_store_.pack_skip_rows : pixel_store_.unpack_skip_rows;
    const int32_t skip_pixels = is_pack ? pixel_store_.pack_skip_pixels : pixel_store_.unpack_skip_pixels;

    const uint64_t row_pixels = (row_len_cfg > 0) ? static_cast<uint64_t>(row_len_cfg) : static_cast<uint64_t>(width);
    const uint64_t raw_row_bytes = row_pixels * bpp;
    const uint64_t align_u64 = static_cast<uint64_t>(align > 0 ? align : 4);
    const uint64_t row_stride = ((raw_row_bytes + align_u64 - 1ULL) / align_u64) * align_u64;
    const uint64_t last_row_bytes = static_cast<uint64_t>(width) * bpp;

    const uint64_t skip_offset =
        static_cast<uint64_t>(skip_rows) * row_stride + static_cast<uint64_t>(skip_pixels) * bpp;
    const uint64_t body_bytes =
        (height > 1) ? (static_cast<uint64_t>(height - 1) * row_stride + last_row_bytes) : last_row_bytes;
    const uint64_t total = skip_offset + body_bytes;

    constexpr uint64_t kMaxPixelBytes = 64ULL * 1024ULL * 1024ULL;
    if (total > kMaxPixelBytes) {
        return 0u;
    }
    return static_cast<size_t>(total);
}

} // namespace qiv::gfx
