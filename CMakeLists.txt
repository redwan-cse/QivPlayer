cmake_minimum_required(VERSION 3.31)

project(QivPlayer
    VERSION 0.1.0
    DESCRIPTION "Zero-bloat paravirtualized Android-on-Windows emulator on WHPX"
    LANGUAGES C CXX
)

if(NOT WIN32)
    message(FATAL_ERROR "QivPlayer host build targets Windows x64 only.")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(qiv_compile_options INTERFACE)
target_compile_definitions(qiv_compile_options INTERFACE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
target_compile_options(qiv_compile_options INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /Zc:__cplusplus /EHsc /utf-8>
    $<$<COMPILE_LANGUAGE:C>:/W4 /utf-8>
)

include(FetchContent)

enable_testing()

FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1
    GIT_SHALLOW TRUE
)
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.8
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(Catch2 imgui)

add_library(qiv_imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
)
target_include_directories(qiv_imgui PUBLIC
    "${imgui_SOURCE_DIR}"
    "${imgui_SOURCE_DIR}/backends"
)
target_compile_definitions(qiv_imgui PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
target_link_libraries(qiv_imgui PRIVATE
    d3d11
    dxgi
    user32
)

list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")

find_package(Vulkan REQUIRED)

add_subdirectory(common)
add_subdirectory(host/shell)
add_subdirectory(host/gfx)
add_subdirectory(host/vmm)
add_subdirectory(host/devices)
add_subdirectory(host/app)
add_subdirectory(host/tests)
