add_executable(qiv_host_tests
    test_smoke.cpp
)

target_link_libraries(qiv_host_tests PRIVATE
    qiv_abi
    qiv_compile_options
    Catch2::Catch2WithMain
)

include(Catch)
catch_discover_tests(qiv_host_tests)
