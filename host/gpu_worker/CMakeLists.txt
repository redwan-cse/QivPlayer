add_library(qiv_gpu_worker_ipc STATIC
    gpu_worker_ipc.cpp
)

target_include_directories(qiv_gpu_worker_ipc PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_gpu_worker_ipc
    PUBLIC
        qiv_abi
    PRIVATE
        qiv_compile_options
        Advapi32
)
