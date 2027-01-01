# Compute LF-normalized SHA-256 of renderControl_qiv_opcodes.h at configure time so host
# preflight matches tools/write_image_manifest.py across Windows CRLF and Linux LF checkouts.
set(_qiv_rc_opcodes_hdr "${CMAKE_SOURCE_DIR}/common/generated/gfx/dec/renderControl_qiv_opcodes.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_qiv_rc_opcodes_hdr}")
file(READ "${_qiv_rc_opcodes_hdr}" _qiv_rc_opcodes_text)
string(REPLACE "\r\n" "\n" _qiv_rc_opcodes_lf "${_qiv_rc_opcodes_text}")
string(SHA256 QIV_RENDER_CONTROL_ABI_SHA256 "${_qiv_rc_opcodes_lf}")

add_library(qiv_app_core STATIC
    apk_bundle.cpp
    app_tab_bridge.cpp
    boot_worker.cpp
    cli_mode.cpp
    display_runtime.cpp
    image_manifest.cpp
    instance_ipc.cpp
    instance_manager.cpp
    private_adb_supervisor.cpp
    root_catalog.cpp
    root_controller.cpp
    root_status_contract.cpp
    root_workspace.cpp
    gms_installer.cpp
    map_geo_client.cpp
    ui_prefs.cpp
)

target_include_directories(qiv_app_core PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_include_directories(qiv_app_core PRIVATE
    "${CMAKE_SOURCE_DIR}/common/generated/vk"
    "${CMAKE_SOURCE_DIR}/guest/android/hardware/qiv/gralloc"
)

target_compile_definitions(qiv_app_core PRIVATE
    QIV_RENDER_CONTROL_ABI_SHA256="${QIV_RENDER_CONTROL_ABI_SHA256}"
)

target_link_libraries(qiv_app_core
    PUBLIC
        qiv_device_presets
        qiv_vmm
        qiv_devices
    PRIVATE
        qiv_compile_options
        Bcrypt
        Iphlpapi
        winhttp
        Ws2_32
)

add_executable(qivplayer
    main.cpp
    headless_runner.cpp
)

target_link_libraries(qivplayer PRIVATE
    qiv_app_core
    qiv_abi
    qiv_shell
    qiv_gfx_probe
    qiv_gpu_worker_supervisor
    qiv_gpu_worker_ipc
    qiv_vmm
    qiv_devices
    qiv_input
    qiv_compile_options
)

add_dependencies(qivplayer qiv_gpu_worker)
add_custom_command(TARGET qivplayer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:qiv_gpu_worker>"
        "$<TARGET_FILE_DIR:qivplayer>"
)

if(QIV_ENABLE_ASAN AND EXISTS "${QIV_ASAN_DLL}")
    add_custom_command(TARGET qivplayer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${QIV_ASAN_DLL}"
            "$<TARGET_FILE_DIR:qivplayer>"
    )
endif()

if(NOT "${QIV_ANGLE_STAGE_BIN}" STREQUAL ""
   AND EXISTS "${QIV_ANGLE_STAGE_BIN}/libEGL.dll"
   AND EXISTS "${QIV_ANGLE_STAGE_BIN}/libGLESv2.dll")
    set(_qiv_angle_dlls
        "${QIV_ANGLE_STAGE_BIN}/libEGL.dll"
        "${QIV_ANGLE_STAGE_BIN}/libGLESv2.dll")
    if(EXISTS "${QIV_ANGLE_STAGE_BIN}/d3dcompiler_47.dll")
        list(APPEND _qiv_angle_dlls "${QIV_ANGLE_STAGE_BIN}/d3dcompiler_47.dll")
    endif()
    add_custom_command(TARGET qivplayer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${_qiv_angle_dlls}
            "$<TARGET_FILE_DIR:qivplayer>"
    )
endif()
