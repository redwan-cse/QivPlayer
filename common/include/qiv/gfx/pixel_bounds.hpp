// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace qiv::gfx {

// Computes bytes per pixel for all OpenGL ES 3.0 format/type pairs (returns 0 on invalid/unknown).
[[nodiscard]] inline uint32_t gl_pixel_element_bytes(uint32_t format, uint32_t type) noexcept {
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
    constexpr uint32_t kGlFloat32UnsignedInt248Rev = 0x8DADu;

    // Validate format first so invalid formats cannot match packed types.
    uint32_t comps = 0u;
    switch (format) {
        case 0x1901u: // GL_STENCIL_INDEX
        case 0x1902u: // GL_DEPTH_COMPONENT
        case 0x1903u: // GL_RED
        case 0x8D94u: // GL_RED_INTEGER
        case 0x1906u: // GL_ALPHA
        case 0x1909u: // GL_LUMINANCE
            comps = 1u;
            break;
        case 0x8227u: // GL_RG
        case 0x8228u: // GL_RG_INTEGER
        case 0x190Au: // GL_LUMINANCE_ALPHA
        case 0x84F9u: // GL_DEPTH_STENCIL
            comps = 2u;
            break;
        case 0x1907u: // GL_RGB
        case 0x8D98u: // GL_RGB_INTEGER
        case 0x8C40u: // GL_SRGB
            comps = 3u;
            break;
        case 0x1908u: // GL_RGBA
        case 0x8D99u: // GL_RGBA_INTEGER
        case 0x80E1u: // GL_BGRA_EXT
        case 0x8C42u: // GL_SRGB_ALPHA
            comps = 4u;
            break;
        default:
            return 0u;
    }

    // Packed pixel types encode the entire pixel in one fixed word.
    switch (type) {
        case kGlUnsignedShort565:
            return (format == 0x1907u) ? 2u : 0u;
        case kGlUnsignedShort4444:
        case kGlUnsignedShort5551:
            return (format == 0x1908u) ? 2u : 0u;
        case kGlUnsignedInt2101010Rev:
            return (format == 0x1908u || format == 0x8D99u) ? 4u : 0u;
        case kGlUnsignedInt10F11F11FRev:
        case kGlUnsignedInt5999Rev:
            return (format == 0x1907u) ? 4u : 0u;
        case kGlUnsignedInt248:
            return (format == 0x84F9u) ? 4u : 0u;
        case kGlFloat32UnsignedInt248Rev:
            return (format == 0x84F9u) ? 8u : 0u;
        default:
            break;
    }

    if (format == 0x84F9u) {
        // GL_DEPTH_STENCIL is only valid with the two packed depth-stencil types above.
        return 0u;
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

    return comps * comp_bytes;
}

// Overflow-safe OpenGL ES 3.0 Section 3.7.2 / 4.3.2 required client buffer byte count for 2D pixel
// transfers (glTexImage2D, glTexSubImage2D, glReadPixels). Returns 0 on invalid inputs or overflow.
[[nodiscard]] inline uint64_t compute_gl_pixel_transfer_bytes(
    int32_t width,
    int32_t height,
    uint32_t format,
    uint32_t type,
    int32_t alignment,
    int32_t row_length,
    int32_t skip_pixels,
    int32_t skip_rows,
    uint64_t max_bytes = 64ULL * 1024ULL * 1024ULL) noexcept {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) {
        return 0ULL;
    }
    if (alignment != 1 && alignment != 2 && alignment != 4 && alignment != 8) {
        return 0ULL;
    }
    if (row_length < 0 || skip_pixels < 0 || skip_rows < 0) {
        return 0ULL;
    }

    const uint32_t bpp = gl_pixel_element_bytes(format, type);
    if (bpp == 0u) {
        return 0ULL;
    }

    constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
    const uint64_t bpp_u64 = static_cast<uint64_t>(bpp);
    const uint64_t align_u64 = static_cast<uint64_t>(alignment);
    const uint64_t row_pixels =
        (row_length > 0) ? static_cast<uint64_t>(row_length) : static_cast<uint64_t>(width);

    if (row_pixels > kMaxU64 / bpp_u64) {
        return 0ULL;
    }
    const uint64_t raw_row_bytes = row_pixels * bpp_u64;
    if (raw_row_bytes > kMaxU64 - (align_u64 - 1ULL)) {
        return 0ULL;
    }
    const uint64_t row_stride = ((raw_row_bytes + align_u64 - 1ULL) / align_u64) * align_u64;

    const uint64_t last_row_bytes = static_cast<uint64_t>(width) * bpp_u64;
    const uint64_t skip_rows_u64 = static_cast<uint64_t>(skip_rows);
    const uint64_t skip_pixels_u64 = static_cast<uint64_t>(skip_pixels);
    const uint64_t body_rows = static_cast<uint64_t>(height - 1);

    if (row_stride > 0ULL && skip_rows_u64 > kMaxU64 / row_stride) {
        return 0ULL;
    }
    const uint64_t skip_row_bytes = skip_rows_u64 * row_stride;

    if (skip_pixels_u64 > kMaxU64 / bpp_u64) {
        return 0ULL;
    }
    const uint64_t skip_pixel_bytes = skip_pixels_u64 * bpp_u64;
    if (skip_row_bytes > kMaxU64 - skip_pixel_bytes) {
        return 0ULL;
    }
    const uint64_t skip_offset = skip_row_bytes + skip_pixel_bytes;

    if (row_stride > 0ULL && body_rows > kMaxU64 / row_stride) {
        return 0ULL;
    }
    const uint64_t body_stride_bytes = body_rows * row_stride;
    if (body_stride_bytes > kMaxU64 - last_row_bytes) {
        return 0ULL;
    }
    const uint64_t body_bytes = body_stride_bytes + last_row_bytes;

    if (skip_offset > kMaxU64 - body_bytes) {
        return 0ULL;
    }
    const uint64_t total = skip_offset + body_bytes;
    if (total == 0ULL || total > max_bytes) {
        return 0ULL;
    }
    return total;
}

// Overflow-safe OpenGL ES 3.0 3D / 2D-array pixel transfer byte count (glTexImage3D, glTexSubImage3D).
[[nodiscard]] inline uint64_t compute_gl_pixel_transfer_3d_bytes(
    int32_t width,
    int32_t height,
    int32_t depth,
    uint32_t format,
    uint32_t type,
    int32_t alignment,
    int32_t row_length,
    int32_t image_height,
    int32_t skip_pixels,
    int32_t skip_rows,
    int32_t skip_images,
    uint64_t max_bytes = 64ULL * 1024ULL * 1024ULL) noexcept {
    if (width <= 0 || height <= 0 || depth <= 0 ||
        width > 16384 || height > 16384 || depth > 2048) {
        return 0ULL;
    }
    if (alignment != 1 && alignment != 2 && alignment != 4 && alignment != 8) {
        return 0ULL;
    }
    if (row_length < 0 || image_height < 0 || skip_pixels < 0 || skip_rows < 0 || skip_images < 0) {
        return 0ULL;
    }

    const uint32_t bpp = gl_pixel_element_bytes(format, type);
    if (bpp == 0u) {
        return 0ULL;
    }

    constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
    const uint64_t bpp_u64 = static_cast<uint64_t>(bpp);
    const uint64_t align_u64 = static_cast<uint64_t>(alignment);
    const uint64_t row_pixels =
        (row_length > 0) ? static_cast<uint64_t>(row_length) : static_cast<uint64_t>(width);
    if (row_pixels > kMaxU64 / bpp_u64) {
        return 0ULL;
    }
    const uint64_t raw_row_bytes = row_pixels * bpp_u64;
    if (raw_row_bytes > kMaxU64 - (align_u64 - 1ULL)) {
        return 0ULL;
    }
    const uint64_t row_stride = ((raw_row_bytes + align_u64 - 1ULL) / align_u64) * align_u64;

    const uint64_t img_rows =
        (image_height > 0) ? static_cast<uint64_t>(image_height) : static_cast<uint64_t>(height);
    if (row_stride > 0ULL && img_rows > kMaxU64 / row_stride) {
        return 0ULL;
    }
    const uint64_t slice_stride = img_rows * row_stride;

    const uint64_t last_slice_bytes = compute_gl_pixel_transfer_bytes(
        width, height, format, type, alignment, row_length, skip_pixels, skip_rows, max_bytes);
    if (last_slice_bytes == 0ULL) {
        return 0ULL;
    }
    const uint64_t full_slices = static_cast<uint64_t>(skip_images) + static_cast<uint64_t>(depth - 1);
    if (slice_stride > 0ULL && full_slices > kMaxU64 / slice_stride) {
        return 0ULL;
    }
    const uint64_t prefix_bytes = full_slices * slice_stride;
    if (prefix_bytes > kMaxU64 - last_slice_bytes) {
        return 0ULL;
    }
    const uint64_t total = prefix_bytes + last_slice_bytes;
    if (total == 0ULL || total > max_bytes) {
        return 0ULL;
    }
    return total;
}

} // namespace qiv::gfx
