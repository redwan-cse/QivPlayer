add_library(qiv_gfx_probe STATIC
    interop_probe.cpp
    shader_disk_cache.cpp
    angle_backend.cpp
    render_thread.cpp
    texture_transcoder.cpp
    vulkan_sync_thread.cpp
    vulkan_resource_table.cpp
    vulkan_spirv_validator.cpp
    vulkan_cmd_replay.cpp
    vulkan_wire_decoder.cpp
    vulkan_backend.cpp
    video_codec_backend.cpp
)

target_include_directories(qiv_gfx_probe
    PUBLIC
        "${CMAKE_SOURCE_DIR}/host"
    PRIVATE
        "${spirv-tools_SOURCE_DIR}/include"
        ${Vulkan_INCLUDE_DIRS}
)

target_link_libraries(qiv_gfx_probe
    PUBLIC
        qiv_abi
        qiv_gfx_codecs
        qiv_devices
    PRIVATE
        qiv_compile_options
        SPIRV-Tools-static
        bcrypt
        d3d11
        d3dcompiler
        dxgi
        mfuuid
        Ole32
)
