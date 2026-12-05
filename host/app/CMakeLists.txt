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
