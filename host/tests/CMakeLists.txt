add_executable(qiv_host_tests
    test_smoke.cpp
    test_abi_c11.c
    test_spsc_ring.cpp
    test_telemetry.cpp
    test_swapchain.cpp
    test_interop_probe.cpp
    test_whpx_partition.cpp
    test_slab_allocator.cpp
    test_uart_and_acpi.cpp
)

target_link_libraries(qiv_host_tests PRIVATE
    qiv_abi
    qiv_shell
    qiv_gfx_probe
    qiv_vmm
    qiv_compile_options
    Catch2::Catch2WithMain
)

include(Catch)
catch_discover_tests(qiv_host_tests)
