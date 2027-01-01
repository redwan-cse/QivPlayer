add_executable(qiv_host_tests
    catch_thread_guard.cpp
    camera_media_test_helpers.cpp
    test_smoke.cpp
    test_abi_c11.c
    test_spsc_ring.cpp
    test_telemetry.cpp
    test_swapchain.cpp
    test_interop_probe.cpp
    test_whpx_partition.cpp
    test_vmm_topology.cpp
    test_slab_allocator.cpp
    test_uart_and_acpi.cpp
    test_qiv_bus.cpp
    test_qiv_blk.cpp
    test_qiv_adb.cpp
    test_qiv_asg.cpp
    test_qiv_balloon.cpp
    test_qiv_touch.cpp
    test_input_mapper.cpp
    test_qiv_audio_and_net.cpp
    test_qiv_net.cpp
    test_aosp_kernel_readiness.cpp
    test_gfx_codecs.cpp
    test_android_hal_logic.cpp
    test_angle_backend.cpp
    test_shader_disk_cache.cpp
    test_texture_transcoder.cpp
    test_vulkan_backend.cpp
    test_vulkan_hardening.cpp
    test_vulkan_wire_codec.cpp
    test_vulkan_dispatch_nonwin32.cpp
    test_phase1_boot.cpp
    test_phase2_io_and_adb.cpp
    test_phase3_angle_triangle.cpp
    test_phase4_aosp_boot.cpp
    test_phase5_gaming_stack.cpp
    test_phase6a_consumer_android.cpp
    test_phase6b_reliability.cpp
    test_phase6d_soak.cpp
    test_phase6e_consumer_polish.cpp
    test_phase6f_unit.cpp
    test_phase6f_hw.cpp
    test_phase6g_unit.cpp
    test_phase6g_hw.cpp
    test_phase6h_camera.cpp
    test_phase6h_hw.cpp
    test_phase6i_unit.cpp
    test_phase7a_hw.cpp
    test_phase7a5_hw.cpp
    test_phase7b_gnss.cpp
    test_phase7b_hal_realism.cpp
    test_phase7b_hw.cpp
    test_phase7b_qivroot_hw.cpp
    test_qiv_video.cpp
    test_gpu_worker_ipc.cpp
    test_gpu_worker_hw.cpp
    test_image_manifest.cpp
    test_instance_manager.cpp
    test_private_adb_supervisor.cpp
    test_root_workspace.cpp
    test_root_catalog.cpp
    test_root_controller.cpp
    test_gms_installer.cpp
    test_map_geo_client.cpp
    test_apk_bundle.cpp
    test_fluent_shell.cpp
    "${CMAKE_SOURCE_DIR}/guest/libs/qiv_gfx/gl_client_state.cpp"
    "${CMAKE_SOURCE_DIR}/guest/android/hardware/qiv/vulkan/vk_cmd_recorder.cpp"
)

target_include_directories(qiv_host_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/guest/libs"
    "${CMAKE_SOURCE_DIR}/guest/android"
    ${Vulkan_INCLUDE_DIRS}
)

target_compile_definitions(qiv_host_tests PRIVATE
    QIV_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

target_link_libraries(qiv_host_tests PRIVATE
    qiv_app_core
    qiv_abi
    qiv_gfx_codecs
    qiv_gfx_encoders_test
    qiv_shell
    qiv_gfx_probe
    qiv_gpu_worker_supervisor
    qiv_gpu_worker_ipc
    qiv_vmm
    qiv_devices
    qiv_input
    Ws2_32
    Iphlpapi
    Bcrypt
    Ole32
    windowscodecs
    mfuuid
    d3dcompiler
    qiv_compile_options
    Catch2::Catch2WithMain
)

include(Catch)
add_dependencies(qiv_host_tests qiv_gpu_worker)
add_custom_command(TARGET qiv_host_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:qiv_gpu_worker>"
        "$<TARGET_FILE_DIR:qiv_host_tests>"
)
if(QIV_ENABLE_ASAN AND EXISTS "${QIV_ASAN_DLL}")
    add_custom_command(TARGET qiv_host_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${QIV_ASAN_DLL}"
            "$<TARGET_FILE_DIR:qiv_host_tests>"
    )
endif()
if(NOT "${QIV_ANGLE_STAGE_BIN}" STREQUAL ""
   AND EXISTS "${QIV_ANGLE_STAGE_BIN}/libEGL.dll"
   AND EXISTS "${QIV_ANGLE_STAGE_BIN}/libGLESv2.dll")
    set(_qiv_test_angle_dlls
        "${QIV_ANGLE_STAGE_BIN}/libEGL.dll"
        "${QIV_ANGLE_STAGE_BIN}/libGLESv2.dll")
    if(EXISTS "${QIV_ANGLE_STAGE_BIN}/d3dcompiler_47.dll")
        list(APPEND _qiv_test_angle_dlls "${QIV_ANGLE_STAGE_BIN}/d3dcompiler_47.dll")
    endif()
    add_custom_command(TARGET qiv_host_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${_qiv_test_angle_dlls}
            "$<TARGET_FILE_DIR:qiv_host_tests>"
    )
endif()
catch_discover_tests(qiv_host_tests DISCOVERY_MODE PRE_TEST)
