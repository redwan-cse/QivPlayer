add_library(qiv_input STATIC
    keymap_profile.cpp
    input_mapper.cpp
    raw_input_bridge.cpp
)

target_include_directories(qiv_input PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_input
    PUBLIC
        qiv_abi
        qiv_devices
    PRIVATE
        qiv_compile_options
        user32
)
