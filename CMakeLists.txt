cmake_minimum_required(VERSION 3.28)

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

option(QIV_WARNINGS_AS_ERRORS "Treat compiler warnings as errors (/WX)" OFF)
option(QIV_ENABLE_ASAN "Enable AddressSanitizer (-fsanitize=address)" OFF)
option(QIV_ENABLE_VK_WIRE_RECORDER "Enable Vulkan wire packet recorder for fuzz seed capture (non-Release only)" OFF)
set(QIV_IDENTITY_POLICY "PresetsOptIn" CACHE STRING
    "Identity preset policy: PresetsOptIn (public release default), NeutralOnly (fallback), or PresetsDefault (internal dev only)")
set_property(CACHE QIV_IDENTITY_POLICY PROPERTY STRINGS "PresetsOptIn" "NeutralOnly" "PresetsDefault")

if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set(_qiv_play_flow_default OFF)
    set(_qiv_test_hooks_default OFF)
    set(_qiv_is_public_release 1)
else()
    set(_qiv_play_flow_default ON)
    set(_qiv_test_hooks_default ON)
    set(_qiv_is_public_release 0)
endif()
option(QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW
    "Enable experimental Google Play integration (internal developer testing only; prohibited in Release)"
    ${_qiv_play_flow_default})
option(QIV_ENABLE_TEST_HOOKS
    "Enable test-only host device hooks such as NAT loopback alias (prohibited in Release)"
    ${_qiv_test_hooks_default})
option(QIV_DEV_ANGLE_FALLBACK
    "Allow QIV_ANGLE_DIR environment fallback for ANGLE DLLs (prohibited in Release)"
    OFF)
set(QIV_ANGLE_STAGE_BIN "" CACHE PATH
    "Optional directory containing staged ANGLE DLLs (libEGL.dll, libGLESv2.dll, d3dcompiler_47.dll) copied post-build next to qivplayer.exe and qiv_host_tests.exe; skipped when unset")

if(QIV_ENABLE_VK_WIRE_RECORDER)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        message(FATAL_ERROR "QIV_ENABLE_VK_WIRE_RECORDER must never be enabled in Release builds")
    endif()
endif()

if(QIV_IDENTITY_POLICY STREQUAL "PresetsOptIn")
    set(_qiv_identity_policy_def "QIV_IDENTITY_POLICY_PRESETS_OPT_IN=1")
elseif(QIV_IDENTITY_POLICY STREQUAL "NeutralOnly")
    set(_qiv_identity_policy_def "QIV_IDENTITY_POLICY_NEUTRAL_ONLY=1")
elseif(QIV_IDENTITY_POLICY STREQUAL "PresetsDefault")
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        message(FATAL_ERROR "QIV_IDENTITY_POLICY=PresetsDefault is prohibited in public Release builds; use PresetsOptIn or NeutralOnly")
    endif()
    set(_qiv_identity_policy_def "QIV_IDENTITY_POLICY_PRESETS_DEFAULT=1")
else()
    message(FATAL_ERROR "Invalid QIV_IDENTITY_POLICY='${QIV_IDENTITY_POLICY}' (expected PresetsOptIn, NeutralOnly, or PresetsDefault)")
endif()

if(QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        message(FATAL_ERROR "QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW must remain OFF in public Release builds until Play Store licensing review is complete")
    endif()
    set(_qiv_play_flow_def "QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW=1")
else()
    set(_qiv_play_flow_def "QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW=0")
endif()

if(QIV_ENABLE_TEST_HOOKS)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        message(FATAL_ERROR "QIV_ENABLE_TEST_HOOKS must remain OFF in Release builds")
    endif()
endif()

if(QIV_DEV_ANGLE_FALLBACK)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        message(FATAL_ERROR "QIV_DEV_ANGLE_FALLBACK must remain OFF in Release builds")
    endif()
endif()

add_library(qiv_compile_options INTERFACE)
target_compile_definitions(qiv_compile_options INTERFACE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    ${_qiv_identity_policy_def}
    ${_qiv_play_flow_def}
    QIV_IS_PUBLIC_RELEASE_BUILD=${_qiv_is_public_release}
)
target_compile_options(qiv_compile_options INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /Zc:__cplusplus /EHsc /utf-8>
    $<$<COMPILE_LANGUAGE:C>:/W4 /utf-8>
)
if(QIV_WARNINGS_AS_ERRORS)
    target_compile_options(qiv_compile_options INTERFACE /WX)
endif()
if(QIV_ENABLE_VK_WIRE_RECORDER)
    target_compile_definitions(qiv_compile_options INTERFACE QIV_ENABLE_VK_WIRE_RECORDER=1)
endif()
if(QIV_ENABLE_TEST_HOOKS)
    target_compile_definitions(qiv_compile_options INTERFACE QIV_ENABLE_TEST_HOOKS=1)
endif()
if(QIV_DEV_ANGLE_FALLBACK)
    target_compile_definitions(qiv_compile_options INTERFACE QIV_DEV_ANGLE_FALLBACK=1)
endif()
if(QIV_ENABLE_ASAN)
    # Disable MSVC-only stl_asan.lib pragma so clang-cl's own ASan runtime links cleanly
    # on VS Build Tools and GitHub-hosted windows-latest runners.
    target_compile_definitions(qiv_compile_options INTERFACE
        _DISABLE_VECTOR_ANNOTATION
        _DISABLE_STRING_ANNOTATION
    )
    target_compile_options(qiv_compile_options INTERFACE
        -fsanitize=address
        /Oy-
    )
    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" --print-resource-dir
        OUTPUT_VARIABLE QIV_CLANG_RESOURCE_DIR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE QIV_CLANG_RES_RC
    )
    if(NOT QIV_CLANG_RES_RC EQUAL 0 OR NOT EXISTS "${QIV_CLANG_RESOURCE_DIR}/lib/windows")
        message(FATAL_ERROR "QIV_ENABLE_ASAN requires clang-cl resource dir with lib/windows")
    endif()
    set(QIV_ASAN_LIB_DIR "${QIV_CLANG_RESOURCE_DIR}/lib/windows")
    set(QIV_ASAN_DLL "${QIV_ASAN_LIB_DIR}/clang_rt.asan_dynamic-x86_64.dll")
    target_link_options(qiv_compile_options INTERFACE
        "/LIBPATH:${QIV_ASAN_LIB_DIR}"
        /INCREMENTAL:NO
    )
    target_link_libraries(qiv_compile_options INTERFACE
        clang_rt.asan_dynamic-x86_64.lib
        clang_rt.asan_dynamic_runtime_thunk-x86_64.lib
    )
endif()

include(FetchContent)

enable_testing()

FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG fa43b77429ba76c462b1898d6cd2f2d7a9416b14 # v3.7.1
)
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG dbb5eeaadffb6a3ba6a60de1290312e5802dba5a # v1.91.8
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

find_package(Vulkan QUIET)
if(NOT Vulkan_FOUND)
    FetchContent_Declare(
        VulkanHeaders
        GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
        GIT_TAG 952f776f6573aafbb62ea717d871cd1d6816c387 # v1.4.309
    )
    FetchContent_MakeAvailable(VulkanHeaders)
    set(Vulkan_INCLUDE_DIRS "${vulkanheaders_SOURCE_DIR}/include")
endif()

# Pinned Apache-2.0 Khronos SPIRV-Headers + SPIRV-Tools for host-side SPIR-V validation
# (matching Vulkan-Headers 1.4.309, built cleanly under clang-cl across all presets including ASan).
set(SPIRV_SKIP_TESTS ON CACHE BOOL "" FORCE)
set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL "" FORCE)
set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(SKIP_SPIRV_TOOLS_INSTALL ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    SPIRV-Headers
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Headers.git
    GIT_TAG 09913f088a1197aba4aefd300a876b2ebbaa3391 # vulkan-sdk-1.4.309.0
)
FetchContent_MakeAvailable(SPIRV-Headers)
set(SPIRV-Headers_SOURCE_DIR "${spirv-headers_SOURCE_DIR}" CACHE PATH "" FORCE)

FetchContent_Declare(
    SPIRV-Tools
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Tools.git
    GIT_TAG f289d047f49fb60488301ec62bafab85573668cc # vulkan-sdk-1.4.309.0
)
FetchContent_MakeAvailable(SPIRV-Tools)
if(TARGET SPIRV-Tools-static)
    target_compile_options(SPIRV-Tools-static PRIVATE /W0)
    if(QIV_ENABLE_ASAN)
        target_compile_definitions(SPIRV-Tools-static PRIVATE
            _DISABLE_VECTOR_ANNOTATION
            _DISABLE_STRING_ANNOTATION
        )
    endif()
endif()

add_subdirectory(common)
add_subdirectory(host/shell)
add_subdirectory(host/gfx)
add_subdirectory(host/gpu_worker)
add_subdirectory(host/vmm)
add_subdirectory(host/devices)
add_subdirectory(host/input)
add_subdirectory(host/app)
add_subdirectory(host/tests)
