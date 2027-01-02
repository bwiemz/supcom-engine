#include <catch2/catch_test_macros.hpp>

#include "support/dual_scenes.hpp"
#include "support/temp_path.hpp"

#include <fstream>
#include <string>
#include <vector>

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

TEST_CASE("The dual-test lint reads the scenes in the folders under lua/dualtest", "[dual-test]") {
    const TempDir dir("dual_lint");
    std::filesystem::create_directories(dir.path() / "lua" / "dualtest" / "theme");
    std::ofstream(dir.path() / "lua" / "dualtest" / "theme" / "group.lua")
        << "for _, each in t do\n  f(function() return each end)\nend\n";
    const auto found = dual::lint_dir(dir.path().string());
    REQUIRE(found.size() == 1);
    CHECK(found[0].rfind("lua/dualtest/theme/group.lua:2: ", 0) == 0);
}

TEST_CASE("A dual scene's expected script error counts only if a logged line holds it",
          "[dual-test]") {
    const std::vector<dual::ExpectedError> expected = {{"a", "no class Nope"}, {"b", "boom"}};
    const auto unseen = dual::unseen_errors(
        expected, {"Thread error: /lua/sim/ScriptTask.lua:9: no class Nope [forked at ?]"});
    REQUIRE(unseen.size() == 1);
    CHECK(unseen[0].scene == "b");
    CHECK(dual::unseen_errors(expected, {}).size() == 2);
    CHECK(dual::unseen_errors({}, {"boom"}).empty());
}
