// The queue units keep their orders in: elements that stay put, and nothing
// allocated while it is empty.

#include "core/stable_queue.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

using osc::StableQueue;

namespace {

std::vector<std::string> items(const StableQueue<std::string>& q) {
    return {q.begin(), q.end()};
}
using Items = std::vector<std::string>;

} // namespace

TEST_CASE("StableQueue keeps the order of a deque's operations", "[stable_queue]") {
    StableQueue<std::string> q;
    CHECK(q.empty());
    CHECK(q.begin() == q.end());
    q.push_back("b");
    q.push_back("d");
    q.push_front("a");
    const auto it = q.insert(q.begin() + 2, "c");
    CHECK(*it == "c");
    CHECK(items(q) == Items{"a", "b", "c", "d"});
    CHECK(q.front() == "a");
    CHECK(q.back() == "d");
    CHECK(q[2] == "c");
    CHECK(*q.erase(q.begin() + 1) == "c");
    CHECK(items(q) == Items{"a", "c", "d"});
    q.pop_front();
    q.pop_back();
    CHECK(items(q) == Items{"c"});
    const auto after = q.erase(q.begin());
    CHECK(after == q.end());
    CHECK(q.empty());
    CHECK(*q.insert(q.end(), "z") == "z");
    q.resize(3);
    CHECK(items(q) == Items{"z", "", ""});
    q.resize(1);
    q.clear();
    CHECK(q.empty());
}

TEST_CASE("StableQueue's elements stay where they are", "[stable_queue]") {
    StableQueue<std::string> q;
    q.push_back("kept");
    std::string& kept = q.front();
    for (int i = 0; i < 100; ++i) q.push_back(std::to_string(i));
    q.push_front("first");
    q.insert(q.begin() + 1, "second");
    CHECK(&q[2] == &kept);
    q.pop_front();
    q.erase(q.begin());
    CHECK(&q.front() == &kept);
    CHECK(kept == "kept");
}

TEST_CASE("StableQueue copies deep, and its iterators work with the algorithms", "[stable_queue]") {
    StableQueue<std::string> q;
    for (const char* s : {"c", "a", "b"}) q.push_back(s);
    StableQueue<std::string> copy = q;
    copy.front() = "changed";
    CHECK(q.front() == "c");
    std::sort(q.begin(), q.end());
    CHECK(items(q) == Items{"a", "b", "c"});
    const StableQueue<std::string>& view = q;
    CHECK(std::find(view.begin(), view.end(), "b") - view.begin() == 1);
    StableQueue<std::string>::const_iterator from = q.begin();
    CHECK(from == view.begin());
    CHECK(from[2] == "c");
    copy = q;
    CHECK(items(copy) == items(q));
}

TEST_CASE("StableQueue's front is its first element after every change", "[stable_queue]") {
    StableQueue<std::string> q;
    const auto agrees = [](const StableQueue<std::string>& queue) {
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.Move): a moved-from queue is empty
        const bool any = queue.begin() != queue.end();
        return queue.empty() != any && (!any || &queue.front() == &*queue.begin());
    };
    q.push_back("b");
    CHECK(agrees(q));
    q.push_front("a");
    CHECK((agrees(q) && q.front() == "a"));
    q.insert(q.begin(), "0");
    CHECK((agrees(q) && q.front() == "0"));
    q.erase(q.begin());
    CHECK((agrees(q) && q.front() == "a"));
    q.pop_front();
    CHECK((agrees(q) && q.front() == "b"));

    StableQueue<std::string> copy(q);
    CHECK((agrees(copy) && copy.front() == "b" && &copy.front() != &q.front()));
    StableQueue<std::string> taken(std::move(q));
    CHECK((agrees(taken) && taken.front() == "b"));
    CHECK(agrees(q)); // NOLINT(bugprone-use-after-move): a moved-from queue is empty
    CHECK(q.empty());
    q = std::move(taken);
    CHECK((agrees(q) && q.front() == "b" && taken.empty())); // NOLINT(bugprone-use-after-move)
    copy = q;
    CHECK(agrees(copy));

    q.pop_back();
    CHECK((agrees(q) && q.empty()));
    q.resize(2);
    CHECK((agrees(q) && q.size() == 2));
    q.resize(0);
    CHECK((agrees(q) && q.empty()));
    q.push_back("again");
    q.clear();
    CHECK((agrees(q) && q.empty()));
}
