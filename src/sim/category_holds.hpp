#pragma once

#include "core/types.hpp"
#include "sim/category_expr.hpp"

#include <vector>

namespace osc::sim {

/// The answers of a category's operands that wait for their operator, the last
/// on top.
class CategoryAnswers {
public:
    void push(bool answer) {
        if (count_ == 64) {
            full_.push_back(bits_);
            bits_ = 0;
            count_ = 0;
        }
        bits_ = (bits_ << 1) | (answer ? 1u : 0u);
        ++count_;
    }
    bool pop() {
        if (count_ == 0) {
            bits_ = full_.back();
            full_.pop_back();
            count_ = 64;
        }
        const bool answer = (bits_ & 1u) != 0;
        bits_ >>= 1;
        --count_;
        return answer;
    }

private:
    u64 bits_ = 0;
    u32 count_ = 0;         ///< answers in bits_
    std::vector<u64> full_; ///< 64 each, under those in bits_
};

/// Whether the category `terms` spell (in CategoryExpr::terms' order; each has
/// an `op`) holds something: `has` says whether a Name or All term does. No
/// terms hold nothing.
template <typename Terms, typename Has> bool category_holds(const Terms& terms, const Has& has) {
    using Op = CategoryExpr::Op;
    const size_t count = terms.size();
    if (count == 0) return false;
    const auto holds = [&](const auto& term) { return term.op != Op::None && has(term); };
    bool answer = holds(terms[0]); // of the terms since the last operand that waits
    CategoryAnswers waiting;
    for (size_t i = 1; i < count; ++i) {
        const auto& term = terms[i];
        if (term.op == Op::Union) {
            answer = waiting.pop() || answer;
        } else if (term.op == Op::Intersection) {
            answer = waiting.pop() && answer;
        } else if (term.op == Op::Difference) {
            answer = waiting.pop() && !answer;
        } else if (const Op next = i + 1 < count ? terms[i + 1].op : Op::None;
                   CategoryExpr::combines(next)) {
            // One term joined to what is before it, as a script's sum is made
            // of: looked up only where it can change the answer
            if (answer != (next == Op::Union)) answer = holds(term) != (next == Op::Difference);
            ++i;
        } else {
            waiting.push(answer);
            answer = holds(term);
        }
    }
    return answer;
}

} // namespace osc::sim
