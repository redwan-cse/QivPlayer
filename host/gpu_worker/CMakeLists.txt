add_library(qiv_gpu_worker_ipc STATIC
    gpu_worker_ipc.cpp
    dxgi_frame_receiver.cpp
)

target_include_directories(qiv_gpu_worker_ipc PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_gpu_worker_ipc
    PUBLIC
        qiv_abi
        qiv_gfx_probe
    PRIVATE
        qiv_compile_options
        Advapi32
        d3d11
        dxgi
)

add_library(qiv_gpu_worker_supervisor STATIC
    gpu_sandbox.cpp
    gpu_worker_supervisor.cpp
)

target_include_directories(qiv_gpu_worker_supervisor PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_gpu_worker_supervisor
    PUBLIC
        qiv_gpu_worker_ipc
        qiv_devices
        qiv_gfx_probe
    PRIVATE
        qiv_compile_options
        Advapi32
        Bcrypt
        d3d11
        dxgi
)

add_executable(qiv_gpu_worker
    main.cpp
    worker_runtime.cpp
)

target_link_libraries(qiv_gpu_worker PRIVATE
    qiv_gpu_worker_ipc
    qiv_gfx_probe
    qiv_devices
    qiv_vmm
    qiv_abi
    qiv_compile_options
    Advapi32
    Ole32
    Shell32
    d3d11
    dxgi
)

if(NOT QIV_ENABLE_ASAN)
    target_compile_options(qiv_gpu_worker PRIVATE /guard:cf /GS)
    target_link_options(qiv_gpu_worker PRIVATE /GUARD:CF)
endif()
target_link_options(qiv_gpu_worker PRIVATE /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /CETCOMPAT)

if(QIV_ENABLE_ASAN AND EXISTS "${QIV_ASAN_DLL}")
    add_custom_command(TARGET qiv_gpu_worker POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${QIV_ASAN_DLL}"
            "$<TARGET_FILE_DIR:qiv_gpu_worker>"
    )
endif()

if(NOT "${QIV_ANGLE_STAGE_BIN}" STREQUAL ""
   AND EXISTS "${QIV_ANGLE_STAGE_BIN}/libEGL.dll"
   AND EXISTS "${QIV_ANGLE_STAGE_BIN}/libGLESv2.dll")
    set(_qiv_worker_angle_dlls
        "${QIV_ANGLE_STAGE_BIN}/libEGL.dll"
        "${QIV_ANGLE_STAGE_BIN}/libGLESv2.dll")
    if(EXISTS "${QIV_ANGLE_STAGE_BIN}/d3dcompiler_47.dll")
        list(APPEND _qiv_worker_angle_dlls "${QIV_ANGLE_STAGE_BIN}/d3dcompiler_47.dll")
    endif()
    add_custom_command(TARGET qiv_gpu_worker POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${_qiv_worker_angle_dlls}
            "$<TARGET_FILE_DIR:qiv_gpu_worker>"
    )
endif()
