add_library(qiv_vmm STATIC
    whpx_partition.cpp
    cpu_affinity.cpp
    cpuid_topology.cpp
    slab_allocator.cpp
    asg_aperture.cpp
    serial_uart.cpp
    ioapic.cpp
    qiv_bus.cpp
    io_bus.cpp
    acpi_tables.cpp
    adb_key_cpio.cpp
    linux_boot_loader.cpp
    vcpu.cpp
    vm.cpp
)

target_include_directories(qiv_vmm PUBLIC
    "${CMAKE_SOURCE_DIR}/host"
)

target_link_libraries(qiv_vmm
    PUBLIC
        qiv_abi
    PRIVATE
        qiv_compile_options
        WinHvPlatform
        WinHvEmulation
)
