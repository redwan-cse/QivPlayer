add_library(qiv_devices STATIC
    qiv_blk.cpp
    qiv_adb.cpp
    qiv_asg.cpp
    qiv_balloon.cpp
    qiv_touch.cpp
    qiv_audio.cpp
    qiv_net.cpp
    device_set.cpp
)

target_include_directories(qiv_devices PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_devices
    PUBLIC
        qiv_abi
        qiv_vmm
    PRIVATE
        qiv_compile_options
        Ws2_32
        Ole32
        Avrt
)
