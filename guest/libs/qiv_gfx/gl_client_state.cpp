// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gl_client_state.hpp"

#include <qiv/gfx/pixel_bounds.hpp>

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
constexpr uint32_t kGlUnpackSkipImages = 0x806Du;
constexpr uint32_t kGlUnpackImageHeight = 0x806Eu;

constexpr uint32_t kGlByte = 0x1400u;
constexpr uint32_t kGlUnsignedByte = 0x1401u;
constexpr uint32_t kGlShort = 0x1402u;
constexpr uint32_t kGlUnsignedShort = 0x1403u;
constexpr uint32_t kGlInt = 0x1404u;
constexpr uint32_t kGlUnsignedInt = 0x1405u;
constexpr uint32_t kGlFloat = 0x1406u;
constexpr uint32_t kGlHalfFloat = 0x140Bu;
constexpr uint32_t kGlHalfFloatOes = 0x8D61u;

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

} // namespace

void GLClientState::bind_buffer(uint32_t target, uint32_t buffer) {
    if (target == kGlArrayBuffer) {
        bound_array_buffer_ = buffer;
    } else if (target == kGlElementArrayBuffer) {
        if (bound_vao_ == 0u) {
            bound_element_array_buffer_ = buffer;
        } else {
            vao_element_buffers_[bound_vao_] = buffer;
        }
    }
}

void GLClientState::delete_vertex_array(uint32_t vao) noexcept {
    if (vao == 0u) {
        return;
    }
    vao_element_buffers_.erase(vao);
    if (bound_vao_ == vao) {
        bound_vao_ = 0u;
    }
}

uint32_t GLClientState::bound_element_array_buffer() const noexcept {
    if (bound_vao_ == 0u) {
        return bound_element_array_buffer_;
    }
    auto it = vao_element_buffers_.find(bound_vao_);
    return it != vao_element_buffers_.end() ? it->second : 0u;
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
        case kGlUnpackImageHeight:
            if (param >= 0) {
                pixel_store_.unpack_image_height = param;
            }
            break;
        case kGlUnpackSkipImages:
            if (param >= 0) {
                pixel_store_.unpack_skip_images = param;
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

void GLClientState::vertex_attrib_divisor(uint32_t index, uint32_t divisor) noexcept {
    if (index < kMaxVertexAttribs) {
        attribs_[index].divisor = divisor;
    }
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

bool GLClientState::has_client_per_vertex_arrays() const noexcept {
    if (bound_vao_ != 0u) {
        return false;
    }
    for (const auto& a : attribs_) {
        if (a.enabled && a.bound_vbo == 0u && a.pointer != nullptr && a.divisor == 0u) {
            return true;
        }
    }
    return false;
}

bool GLClientState::stage_client_array_instanced(
    uint32_t index,
    int32_t first,
    int32_t vertex_count,
    int32_t instance_count,
    std::vector<uint8_t>& out_tight_bytes) const {
    if (index >= kMaxVertexAttribs || instance_count <= 0) {
        return false;
    }
    const auto& a = attribs_[index];
    if (a.divisor == 0u) {
        return stage_client_array(index, first, vertex_count, out_tight_bytes);
    }
    const uint64_t inst_elems =
        (static_cast<uint64_t>(instance_count) + static_cast<uint64_t>(a.divisor) - 1ULL) /
        static_cast<uint64_t>(a.divisor);
    if (inst_elems == 0ULL || inst_elems > 0x0FFFFFFFULL) {
        return false;
    }
    return stage_client_array(index, 0, static_cast<int32_t>(inst_elems), out_tight_bytes);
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
    const int32_t align = is_pack ? pixel_store_.pack_alignment : pixel_store_.unpack_alignment;
    const int32_t row_len_cfg = is_pack ? pixel_store_.pack_row_length : pixel_store_.unpack_row_length;
    const int32_t skip_rows = is_pack ? pixel_store_.pack_skip_rows : pixel_store_.unpack_skip_rows;
    const int32_t skip_pixels = is_pack ? pixel_store_.pack_skip_pixels : pixel_store_.unpack_skip_pixels;
    return static_cast<size_t>(compute_gl_pixel_transfer_bytes(
        width, height, format, type, align, row_len_cfg, skip_pixels, skip_rows));
}

size_t GLClientState::compute_pixel_data_3d_bytes(
    int32_t width,
    int32_t height,
    int32_t depth,
    uint32_t format,
    uint32_t type) const noexcept {
    return static_cast<size_t>(compute_gl_pixel_transfer_3d_bytes(
        width,
        height,
        depth,
        format,
        type,
        pixel_store_.unpack_alignment,
        pixel_store_.unpack_row_length,
        pixel_store_.unpack_image_height,
        pixel_store_.unpack_skip_pixels,
        pixel_store_.unpack_skip_rows,
        pixel_store_.unpack_skip_images));
}

} // namespace qiv::gfx
