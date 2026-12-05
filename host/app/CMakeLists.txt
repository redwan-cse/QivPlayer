add_executable(qivplayer
    main.cpp
    headless_runner.cpp
)

target_link_libraries(qivplayer PRIVATE
    qiv_abi
    qiv_shell
    qiv_gfx_probe
    qiv_vmm
    qiv_devices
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
    add_custom_command(TARGET qivplayer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${QIV_ANGLE_STAGE_BIN}/libEGL.dll"
            "${QIV_ANGLE_STAGE_BIN}/libGLESv2.dll"
            "$<TARGET_FILE_DIR:qivplayer>"
    )
endif()
