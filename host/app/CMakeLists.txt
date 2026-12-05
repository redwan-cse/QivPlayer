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
