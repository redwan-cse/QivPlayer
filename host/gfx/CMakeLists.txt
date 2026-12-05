add_library(qiv_gfx_probe STATIC
    interop_probe.cpp
)

target_include_directories(qiv_gfx_probe
    PUBLIC
        "${CMAKE_SOURCE_DIR}/host"
    PRIVATE
        ${Vulkan_INCLUDE_DIRS}
)

target_link_libraries(qiv_gfx_probe
    PRIVATE
        qiv_compile_options
        d3d11
        dxgi
)
