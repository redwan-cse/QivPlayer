add_library(qiv_shell STATIC
    telemetry.cpp
)

target_include_directories(qiv_shell PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_shell
    PUBLIC
        qiv_abi
    PRIVATE
        qiv_compile_options
        psapi
)
