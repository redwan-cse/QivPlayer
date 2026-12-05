add_executable(qivplayer
    main.cpp
)

target_link_libraries(qivplayer PRIVATE
    qiv_abi
    qiv_shell
    qiv_gfx_probe
    qiv_compile_options
)
