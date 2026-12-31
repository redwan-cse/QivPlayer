add_library(qiv_device_presets STATIC
    "${CMAKE_SOURCE_DIR}/host/app/device_presets.cpp"
)
target_include_directories(qiv_device_presets PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)
target_link_libraries(qiv_device_presets PRIVATE
    qiv_compile_options
)

add_library(qiv_shell STATIC
    telemetry.cpp
    win32_window.cpp
    d3d11_swapchain.cpp
    d3d11_compositor.cpp
    fluent_theme.cpp
    screenshot.cpp
    thumbnail_cache.cpp
    map_picker.cpp
    keymap_editor.cpp
    imgui_overlay.cpp
)

target_include_directories(qiv_shell PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_shell
    PUBLIC
        qiv_abi
        qiv_input
        qiv_device_presets
    PRIVATE
        qiv_imgui
        qiv_compile_options
        user32
        comdlg32
        ole32
        shell32
        windowscodecs
        d3d11
        d3dcompiler
        dxgi
        dxguid
        psapi
)
