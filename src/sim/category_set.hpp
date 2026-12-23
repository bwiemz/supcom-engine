#pragma once

#include "core/types.hpp"

#include <bit>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace osc::sim {

/// Category names ("LAND", "TECH2", ...) as small ids, so a unit's
/// categories are a bitset and a compiled category expression tests one in a
/// few instructions rather than hashing strings. Ids are given in the order
/// names are first seen, per process, and never reused. The sim only ever
/// asks whether a unit has a category, never an id's value, so ids can't
/// change a game's outcome.
class CategoryIds {
public:
    /// The id of `name`, giving it one if it has none yet.
    static u32 intern(std::string_view name);
    /// The id of `name` if some entity has had it, else nothing (a category
    /// nobody has matches no one).
    static std::optional<u32> find(std::string_view name);
    /// The interned name for `id` (empty view if out of range).
    static std::string_view name(u32 id);
    /// Number of interned category ids so far (monotonically non-decreasing).
    static u32 count() noexcept;
};

/// A category name interned once, for a test made often: a hot path keeps
/// one in a function-local static (`static const CategoryName kLand{"LAND"};`)
/// and asks `unit.has_category(kLand)`, a bit test rather than a string hash.
struct CategoryName {
    explicit CategoryName(std::string_view name) : id(CategoryIds::intern(name)) {}
    u32 id;
};

/// A set of category ids. Copies share their bits until one changes, so that a crowd of units of
/// one kind reads the same few cache lines at each test, not a copy apiece.
class CategoryBits {
public:
    void set(u32 id) {
        if (test(id)) return;
        if (!words_) {
            words_ = std::make_shared<Words>();
        } else if (words_.use_count() > 1) {
            words_ = std::make_shared<Words>(*words_);
        }
        const size_t word = id / 64;
        if (word >= words_->size()) words_->resize(word + 1, 0);
        (*words_)[word] |= u64{1} << (id % 64);
    }
    bool test(u32 id) const {
        const size_t word = id / 64;
        return words_ && word < words_->size() && (((*words_)[word] >> (id % 64)) & 1) != 0;
    }
    bool empty() const noexcept {
        if (!words_) return true;
        for (const u64 w : *words_) {
            if (w != 0) return false;
        }
        return true;
    }
    void clear() noexcept { words_.reset(); }
    /// Share the bits of an equal set that has been here before, if one of those is still about.
    void share();
    /// Whether the two read the same bits in memory.
    bool shares_with(const CategoryBits& other) const noexcept { return words_ == other.words_; }
    template <typename Fn> void for_each_id(Fn&& fn) const {
        if (!words_) return;
        for (size_t wi = 0; wi < words_->size(); ++wi) {
            u64 w = (*words_)[wi];
            while (w != 0) {
                const u32 bit = static_cast<u32>(std::countr_zero(w));
                fn(static_cast<u32>(wi * 64 + bit));
                w &= (w - 1);
            }
        }
    }

private:
    using Words = std::vector<u64>;
    std::shared_ptr<Words> words_; ///< none: no category
};

} // namespace osc::sim
