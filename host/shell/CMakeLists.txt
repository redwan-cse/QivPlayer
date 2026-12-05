add_library(qiv_shell STATIC
    telemetry.cpp
    win32_window.cpp
    d3d11_swapchain.cpp
    d3d11_compositor.cpp
    imgui_overlay.cpp
)

target_include_directories(qiv_shell PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_shell
    PUBLIC
        qiv_abi
    PRIVATE
        qiv_imgui
        qiv_compile_options
        user32
        d3d11
        d3dcompiler
        dxgi
        dxguid
        psapi
)
