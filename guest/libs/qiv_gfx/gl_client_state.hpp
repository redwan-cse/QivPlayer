// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace qiv::gfx {

// Portable guest-side OpenGL ES 3.0 shadow state tracker (zero Win32/Android deps).
// Tracks VAO/VBO/IBO/FBO/texture bindings, pixel-store unpack/pack alignment, and
// client-memory vertex attribute arrays (when GL_ARRAY_BUFFER == 0) so libGLESv2_qiv
// can upload transient client-side arrays cleanly over the emugen SPSC wire.
class GLClientState {
public:
    static constexpr uint32_t kMaxVertexAttribs = 16u;
    static constexpr uint32_t kMaxTextureUnits = 32u;

    struct VertexAttribState {
        bool enabled = false;
        bool is_integer = false;
        int32_t size = 4;
        uint32_t type = 0x1406u; // GL_FLOAT
        uint8_t normalized = 0u;
        int32_t stride = 0;
        uint32_t bound_vbo = 0u;
        uint32_t divisor = 0u;
        const void* pointer = nullptr;
    };

    struct PixelStoreState {
        int32_t unpack_alignment = 4;
        int32_t pack_alignment = 4;
        int32_t unpack_row_length = 0;
        int32_t unpack_image_height = 0;
        int32_t unpack_skip_rows = 0;
        int32_t unpack_skip_pixels = 0;
        int32_t unpack_skip_images = 0;
        int32_t pack_row_length = 0;
        int32_t pack_skip_rows = 0;
        int32_t pack_skip_pixels = 0;
    };

    void bind_buffer(uint32_t target, uint32_t buffer);
    void delete_buffer(uint32_t buffer) noexcept;
    void bind_vertex_array(uint32_t vao) noexcept { bound_vao_ = vao; }
    void delete_vertex_array(uint32_t vao) noexcept;
    void bind_framebuffer(uint32_t target, uint32_t fbo) noexcept;
    void active_texture(uint32_t unit_enum) noexcept;
    void bind_texture(uint32_t target, uint32_t texture) noexcept;
    void use_program(uint32_t program) noexcept { current_program_ = program; }
    void pixel_storei(uint32_t pname, int32_t param) noexcept;

    void enable_vertex_attrib_array(uint32_t index, bool enabled);
    void vertex_attrib_pointer(
        uint32_t index,
        int32_t size,
        uint32_t type,
        uint8_t normalized,
        int32_t stride,
        const void* ptr);
    void vertex_attrib_ipointer(
        uint32_t index,
        int32_t size,
        uint32_t type,
        int32_t stride,
        const void* ptr);
    void vertex_attrib_divisor(uint32_t index, uint32_t divisor);

    [[nodiscard]] bool has_client_vertex_arrays() const noexcept;
    [[nodiscard]] bool has_client_per_vertex_arrays() const noexcept;
    [[nodiscard]] bool has_server_per_vertex_arrays() const noexcept;
    [[nodiscard]] bool stage_client_array(
        uint32_t index,
        int32_t first,
        int32_t count,
        std::vector<uint8_t>& out_tight_bytes,
        bool preserve_first_offset = false) const;
    [[nodiscard]] bool stage_client_array_instanced(
        uint32_t index,
        int32_t first,
        int32_t vertex_count,
        int32_t instance_count,
        std::vector<uint8_t>& out_tight_bytes,
        bool preserve_first_offset = false) const;

    // Overflow-safe byte count computation for glTexImage2D / glTexSubImage2D / glReadPixels.
    // Returns 0 on invalid/negative dimensions, unsupported format/type, or >64 MiB overflow.
    [[nodiscard]] size_t compute_pixel_data_bytes(
        int32_t width,
        int32_t height,
        uint32_t format,
        uint32_t type,
        bool is_pack) const noexcept;
    [[nodiscard]] size_t compute_pixel_data_3d_bytes(
        int32_t width,
        int32_t height,
        int32_t depth,
        uint32_t format,
        uint32_t type) const noexcept;

    [[nodiscard]] uint32_t bound_array_buffer() const noexcept { return bound_array_buffer_; }
    [[nodiscard]] uint32_t bound_element_array_buffer() const noexcept;
    [[nodiscard]] uint32_t bound_vao() const noexcept { return bound_vao_; }
    [[nodiscard]] uint32_t bound_draw_fbo() const noexcept { return bound_draw_fbo_; }
    [[nodiscard]] uint32_t bound_read_fbo() const noexcept { return bound_read_fbo_; }
    [[nodiscard]] uint32_t current_program() const noexcept { return current_program_; }
    [[nodiscard]] uint32_t active_texture_index() const noexcept { return active_tex_unit_; }
    [[nodiscard]] const VertexAttribState& attrib(uint32_t idx) const noexcept;
    [[nodiscard]] const PixelStoreState& pixel_store() const noexcept { return pixel_store_; }

private:
    using AttribArray = std::array<VertexAttribState, kMaxVertexAttribs>;
    [[nodiscard]] AttribArray& active_attribs();
    [[nodiscard]] const AttribArray& active_attribs_const() const noexcept;

    uint32_t bound_array_buffer_ = 0u;
    uint32_t bound_element_array_buffer_ = 0u; // Used for default VAO (0)
    uint32_t bound_vao_ = 0u;
    std::unordered_map<uint32_t, uint32_t> vao_element_buffers_;
    std::unordered_map<uint32_t, AttribArray> vao_attribs_;
    uint32_t bound_draw_fbo_ = 0u;
    uint32_t bound_read_fbo_ = 0u;
    uint32_t current_program_ = 0u;
    uint32_t active_tex_unit_ = 0u;
    std::array<uint32_t, kMaxTextureUnits> bound_tex_2d_{};
    std::array<uint32_t, kMaxTextureUnits> bound_tex_external_{};
    AttribArray attribs_{};
    PixelStoreState pixel_store_{};
};

} // namespace qiv::gfx
