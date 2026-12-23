#pragma once

// A queue whose elements stay where they are while others come and go, and
// which holds no memory while it is empty. For the thousands of queues that
// are empty most of the time (every unit's orders): an empty std::deque
// allocates a node and a map, half a kilobyte and more for a large element.
// The front, which a tick asks after most, is one step away.

#include "core/prefetch.hpp"

#include <compare>
#include <cstddef>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace osc {

template <typename T> class StableQueue {
    using Slots = std::vector<std::unique_ptr<T>>;

    template <bool Const> class Iter {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = std::conditional_t<Const, const T*, T*>;
        using reference = std::conditional_t<Const, const T&, T&>;

        Iter() = default;
        /// A const iterator from a mutable one.
        template <bool Other>
            requires(Const && !Other)
        Iter(const Iter<Other>& other) : at_(other.at_) {} // NOLINT(google-explicit-constructor)

        reference operator*() const { return **at_; }
        pointer operator->() const { return at_->get(); }
        reference operator[](difference_type n) const { return *at_[n]; }
        Iter& operator++() {
            ++at_;
            return *this;
        }
        Iter operator++(int) { return Iter(at_++); }
        Iter& operator--() {
            --at_;
            return *this;
        }
        Iter operator--(int) { return Iter(at_--); }
        Iter& operator+=(difference_type n) {
            at_ += n;
            return *this;
        }
        Iter& operator-=(difference_type n) {
            at_ -= n;
            return *this;
        }
        friend Iter operator+(Iter it, difference_type n) { return it += n; }
        friend Iter operator+(difference_type n, Iter it) { return it += n; }
        friend Iter operator-(Iter it, difference_type n) { return it -= n; }
        friend difference_type operator-(const Iter& a, const Iter& b) { return a.at_ - b.at_; }
        friend bool operator==(const Iter&, const Iter&) = default;
        friend auto operator<=>(const Iter&, const Iter&) = default;

    private:
        friend class StableQueue;
        template <bool> friend class Iter;
        explicit Iter(const std::unique_ptr<T>* at) : at_(at) {}

        const std::unique_ptr<T>* at_ = nullptr;
    };

public:
    using value_type = T;
    using size_type = std::size_t;
    using reference = T&;
    using const_reference = const T&;
    using iterator = Iter<false>;
    using const_iterator = Iter<true>;

    StableQueue() = default;
    StableQueue(const StableQueue& other) { *this = other; }
    StableQueue(StableQueue&& other) noexcept { *this = std::move(other); }
    StableQueue& operator=(const StableQueue& other) {
        if (this == &other) return *this;
        Slots copy;
        copy.reserve(other.slots_.size());
        for (const T& item : other) copy.push_back(std::make_unique<T>(item));
        slots_ = std::move(copy);
        note_front();
        return *this;
    }
    StableQueue& operator=(StableQueue&& other) noexcept {
        if (this == &other) return *this;
        slots_ = std::move(other.slots_);
        note_front();
        other.clear();
        return *this;
    }
    ~StableQueue() = default;

    bool empty() const { return !front_; }
    size_type size() const { return slots_.size(); }
    reference front() { return *front_; }
    const_reference front() const { return *front_; }
    reference back() { return *slots_.back(); }
    const_reference back() const { return *slots_.back(); }
    reference operator[](size_type i) { return *slots_[i]; }
    const_reference operator[](size_type i) const { return *slots_[i]; }
    iterator begin() { return iterator(slots_.data()); }
    iterator end() { return iterator(slots_.data() + slots_.size()); }
    const_iterator begin() const { return const_iterator(slots_.data()); }
    const_iterator end() const { return const_iterator(slots_.data() + slots_.size()); }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }

    /// Any change to which elements it holds invalidates its iterators;
    /// references to the elements that stay hold good.
    template <typename U> void push_back(U&& item) {
        slots_.push_back(std::make_unique<T>(std::forward<U>(item)));
        note_front();
    }
    template <typename U> void push_front(U&& item) {
        slots_.insert(slots_.begin(), std::make_unique<T>(std::forward<U>(item)));
        note_front();
    }
    template <typename U> iterator insert(const const_iterator& pos, U&& item) {
        const difference at = pos - cbegin();
        slots_.insert(slots_.begin() + at, std::make_unique<T>(std::forward<U>(item)));
        note_front();
        return begin() + at;
    }
    iterator erase(const const_iterator& pos) {
        const difference at = pos - cbegin();
        slots_.erase(slots_.begin() + at);
        removed();
        return begin() + at;
    }
    void pop_front() {
        slots_.erase(slots_.begin());
        removed();
    }
    void pop_back() {
        slots_.pop_back();
        removed();
    }
    void clear() {
        front_ = nullptr;
        Slots().swap(slots_);
    }
    /// Ask for the front element's first `lines` cache lines, ahead of reading them.
    void prefetch_front(size_type lines) const noexcept {
        if (front_) prefetch(front_, lines);
    }
    void resize(size_type n) {
        if (n < slots_.size()) slots_.resize(n);
        slots_.reserve(n);
        while (slots_.size() < n) {
            slots_.push_back(std::make_unique<T>());
            note_front();
        }
        removed();
    }

private:
    using difference = std::ptrdiff_t;

    void note_front() { front_ = slots_.empty() ? nullptr : slots_.front().get(); }

    /// An emptied queue keeps its few slots: a unit's next order needs them.
    /// Only one that grew long gives them back.
    void removed() {
        note_front();
        if (slots_.empty() && slots_.capacity() > 8) clear();
    }

    T* front_ = nullptr; ///< the first slot's element, reached without reading the slots
    Slots slots_;
};

} // namespace osc
