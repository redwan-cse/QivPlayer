add_library(qiv_devices STATIC
    qiv_blk.cpp
    qiv_adb.cpp
    qiv_asg.cpp
    qiv_balloon.cpp
    qiv_touch.cpp
    qiv_audio.cpp
    host_address_set.cpp
    qiv_net.cpp
    webcam_capture.cpp
    screen_camera_capture.cpp
    media_camera_capture.cpp
    qiv_camera.cpp
    qiv_gnss.cpp
    qiv_video.cpp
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
        Iphlpapi
        Bcrypt
        Ole32
        Avrt
        Gdi32
        User32
        windowscodecs
        mfuuid
)
