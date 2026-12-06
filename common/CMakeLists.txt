add_library(qiv_abi INTERFACE)
target_include_directories(qiv_abi INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# Automated gfxstream_generic_apigen (emugen) generated wire codecs.
# Host decoders compile into qiv_gfx_codecs; encoders are also available for
# hardware-independent host loopback tests (and compiled into guest .so libraries in WSL2).
set(QIV_GFX_GEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated/gfx")
set(QIV_GFX_COMPAT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include/qiv/gfx/compat")

add_library(qiv_gfx_codecs STATIC
    "${QIV_GFX_GEN_DIR}/dec/renderControl_qiv_dec.cpp"
    "${QIV_GFX_GEN_DIR}/dec/renderControl_qiv_server_context.cpp"
    "${QIV_GFX_GEN_DIR}/dec/egl_qiv_dec.cpp"
    "${QIV_GFX_GEN_DIR}/dec/egl_qiv_server_context.cpp"
    "${QIV_GFX_GEN_DIR}/dec/gles2_qiv_dec.cpp"
    "${QIV_GFX_GEN_DIR}/dec/gles2_qiv_server_context.cpp"
)
target_include_directories(qiv_gfx_codecs PUBLIC
    "${QIV_GFX_GEN_DIR}"
    "${QIV_GFX_GEN_DIR}/dec"
    "${CMAKE_CURRENT_SOURCE_DIR}/generated/vk"
    "${QIV_GFX_COMPAT_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(qiv_gfx_codecs PUBLIC qiv_abi)
# Generated emugen code has intentional unused local variables/narrowing from template expansion.
target_compile_options(qiv_gfx_codecs PRIVATE
    /W3
    -Wno-unused-parameter
    -Wno-unused-variable
    -Wno-sign-compare
    -Wno-format
)

add_library(qiv_gfx_encoders_test STATIC
    "${QIV_GFX_GEN_DIR}/enc/renderControl_qiv_enc.cpp"
    "${QIV_GFX_GEN_DIR}/enc/renderControl_qiv_client_context.cpp"
    "${QIV_GFX_GEN_DIR}/enc/egl_qiv_enc.cpp"
    "${QIV_GFX_GEN_DIR}/enc/egl_qiv_client_context.cpp"
    "${QIV_GFX_GEN_DIR}/enc/gles2_qiv_enc.cpp"
    "${QIV_GFX_GEN_DIR}/enc/gles2_qiv_client_context.cpp"
)
target_include_directories(qiv_gfx_encoders_test PUBLIC
    "${QIV_GFX_GEN_DIR}"
    "${QIV_GFX_GEN_DIR}/enc"
    "${QIV_GFX_COMPAT_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(qiv_gfx_encoders_test PUBLIC qiv_abi)
target_compile_options(qiv_gfx_encoders_test PRIVATE
    /W3
    -Wno-unused-parameter
    -Wno-unused-variable
    -Wno-unused-function
    -Wno-sign-compare
    -Wno-format
)

# Optional manual/automated regeneration target when gfxstream_generic_apigen.exe is staged.
set(QIV_GFXSTREAM_APIGEN "J:/DevDrive/qiv-deps/stage/gfxstream/gfxstream_generic_apigen.exe"
    CACHE FILEPATH "Path to gfxstream_generic_apigen.exe (emugen)")
if(EXISTS "${QIV_GFXSTREAM_APIGEN}")
    add_custom_target(qiv_gfx_codegen
        COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_SOURCE_DIR}/tools/gen_gfx_codecs.ps1"
            -ApigenPath "${QIV_GFXSTREAM_APIGEN}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        COMMENT "Regenerating renderControl, EGL, and GLESv2 codecs with gfxstream_generic_apigen"
    )
endif()
