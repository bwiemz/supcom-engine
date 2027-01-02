#include <catch2/catch_test_macros.hpp>

#include "support/dual_scenes.hpp"

#include <string>

using namespace osc::test;

TEST_CASE("The dual-test lint finds a function using a loop variable, which Lua 5.0 shares",
          "[dual-test]") {
    const auto in_pairs = dual::lint_source("a.lua", "for _, each in {1, 2} do\n"
                                                     "  f(function() return each end)\n"
                                                     "end\n");
    REQUIRE(in_pairs.size() == 1);
    CHECK(in_pairs[0].rfind("a.lua:2: ", 0) == 0);
    CHECK(dual::lint_source("a.lua", "for i = 1, 3 do\n"
                                     "  g[i] = function() return i end\n"
                                     "end\n")
              .size() == 1);
    CHECK(dual::lint_source("a.lua", "for _, each in t do\n"
                                     "  local mine = each\n"
                                     "  f(function() return mine end)\n"
                                     "end\n")
              .empty());
    CHECK(dual::lint_source("a.lua", "for _, each in t do\n"
                                     "  f({each = 1}, each, function() return 'each' end)\n"
                                     "  -- function() return each end\n"
                                     "end\n")
              .empty());
    CHECK(dual::lint_source("a.lua", "for _, each in t do\n"
                                     "  if each then f(each) end\n"
                                     "end\n"
                                     "f(function() return each end)\n")
              .empty());
}
