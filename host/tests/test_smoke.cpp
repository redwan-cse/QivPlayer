#include <catch2/catch_test_macros.hpp>

#include <expected>
#include <string>

TEST_CASE("QivPlayer toolchain compiles C++23 with clang-cl", "[toolchain]") {
#if !defined(__clang__) || !defined(_MSC_VER)
    FAIL("Expected clang-cl compiler");
#endif
    static_assert(__cplusplus >= 202302L);
    std::expected<int, std::string> ok = 42;
    REQUIRE(ok.has_value());
    REQUIRE(*ok == 42);
}
