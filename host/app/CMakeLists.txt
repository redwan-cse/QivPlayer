add_library(qiv_app_core STATIC
    app_tab_bridge.cpp
    boot_worker.cpp
    cli_mode.cpp
    instance_ipc.cpp
    instance_manager.cpp
    gms_installer.cpp
    ui_prefs.cpp
)

target_include_directories(qiv_app_core PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_app_core
    PUBLIC
        qiv_device_presets
        qiv_vmm
        qiv_devices
    PRIVATE
        qiv_compile_options
        Bcrypt
        winhttp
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
    qiv_vmm
    qiv_devices
    qiv_input
    qiv_compile_options
)

if(QIV_ENABLE_ASAN AND EXISTS "${QIV_ASAN_DLL}")
    add_custom_command(TARGET qivplayer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${QIV_ASAN_DLL}"
            "$<TARGET_FILE_DIR:qivplayer>"
    )
endif()

set(QIV_ANGLE_STAGE_BIN "J:/DevDrive/qiv-deps/stage/angle/bin"
    CACHE PATH "Directory containing staged ANGLE libEGL.dll and libGLESv2.dll")
if(EXISTS "${QIV_ANGLE_STAGE_BIN}/libEGL.dll" AND EXISTS "${QIV_ANGLE_STAGE_BIN}/libGLESv2.dll")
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
