#pragma once

// A single value that one thread changes while another one looks at it, as a member of a struct that is still moved
// around while it is set up (elements of a std::vector). std::atomic itself can be neither copied nor moved.
//
// Each value is on its own: two of them that only mean something together belong under one lock instead.

#include <algorithm>
#include <atomic>

namespace ce {

template <typename T>
class CrossThreadValue {
public:
    CrossThreadValue(T value = T{}) : value_(value) {}  // NOLINT(google-explicit-constructor) - stands for the value
    // Only while no other thread knows the struct.
    CrossThreadValue(const CrossThreadValue& other) : value_(other.load()) {}
    CrossThreadValue& operator=(const CrossThreadValue& other) {
        return *this = other.load();
    }

    CrossThreadValue& operator=(T value) {
        value_.store(value, std::memory_order_release);
        return *this;
    }
    T load() const {
        return value_.load(std::memory_order_acquire);
    }
    operator T() const {  // NOLINT(google-explicit-constructor) - stands for the value
        return load();
    }

    CrossThreadValue& operator+=(T amount) {
        value_.fetch_add(amount, std::memory_order_acq_rel);
        return *this;
    }
    // Lowers the value by `amount`, but not below zero.
    void LowerBy(T amount) {
        T seen = value_.load(std::memory_order_relaxed);
        while (!value_.compare_exchange_weak(seen, seen - std::min(seen, amount), std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
        }
    }

private:
    std::atomic<T> value_;
};

}  // namespace ce
