#include <catch2/catch_test_macros.hpp>

TEST_CASE("parse handles empty and long input") {
    REQUIRE(parse("") == 0);
    REQUIRE(parse(std::string(2048, 'x')) == -1);
    REQUIRE(parse("abc") == 3);
}
