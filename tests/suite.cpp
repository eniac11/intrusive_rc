// Intrusive reference counting smartptr with explicit lifetime invalidation for all managed references
// Copyright (C) 2026  Hadley Epstein
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Lesser General Public License as published by
// the Free Software Foundation, either version 3 of the License, or any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Lesser General Public License for more details.
//
// You should have received a copy of the GNU Lesser General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

/**
 * @file suite.cpp
 * @brief Comprehensive GoogleTest suite validating the public API and
 *        concurrency contracts of rc::registry, rc::rc<T>, rc::locked_rc<T>,
 *        and rc::synchronized_rc<T>.
 */

#include <gtest/gtest.h>
#include "backofftest.h"
#include <array>
#include <atomic>
#include <barrier>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

// Assumed public header for the rc library
#include "rc.h"

namespace {

// ============================================================================
// Test Fixtures & Helper Types
// ============================================================================

struct LifetimeCounter {
    inline static std::atomic<int> alive{0};
    inline static std::atomic<int> constructed{0};
    inline static std::atomic<int> destroyed{0};

    static void reset_counts() noexcept {
        alive.store(0, std::memory_order_relaxed);
        constructed.store(0, std::memory_order_relaxed);
        destroyed.store(0, std::memory_order_relaxed);
    }

    int value = 0;

    LifetimeCounter() noexcept {
        ++alive;
        ++constructed;
    }

    explicit LifetimeCounter(int v) noexcept : value(v) {
        ++alive;
        ++constructed;
    }

    LifetimeCounter(const LifetimeCounter& other) noexcept : value(other.value) {
        ++alive;
        ++constructed;
    }

    ~LifetimeCounter() noexcept {
        --alive;
        ++destroyed;
    }
};

struct ThrowingElement {
    inline static std::atomic<int> live_count{0};
    inline static int throw_on_index = -1;

    int id = 0;

    ThrowingElement() {
        int current = live_count.load(std::memory_order_relaxed);
        if (current == throw_on_index) {
            throw std::runtime_error("element construction failed");
        }
        id = current;
        ++live_count;
    }

    ~ThrowingElement() noexcept {
        --live_count;
    }
};

struct Base {
    int base_val = 10;
    virtual ~Base() noexcept = default;
    [[nodiscard]] virtual int compute() const { return base_val; }
};

struct Derived : Base {
    int derived_val = 20;
    [[nodiscard]] int compute() const override { return base_val + derived_val; }
};

struct NonVirtualBase {
    virtual void ping() {}
};

struct NonVirtualDerived : NonVirtualBase {};

struct FinalLeaf final : NonVirtualBase {
    void ping() override {}
};

struct IncompleteType;

template <class T, class Ptr>
concept can_adopt_rc = requires(rc::registry& r, Ptr p) {
    r.adopt_rc<T>(p);
};

class RcTestSuite : public ::testing::Test {
protected:
    void SetUp() override {
        LifetimeCounter::reset_counts();
        ThrowingElement::live_count.store(0, std::memory_order_relaxed);
        ThrowingElement::throw_on_index = -1;
    }
};

// ============================================================================
// 1. Compile-Time Type Traits, Concepts & Static Invariants
// ============================================================================

TEST_F(RcTestSuite, CompileTimeInvariantsAndTraits) {
    // Default construction & special member noexcept guarantees
    static_assert(std::is_nothrow_default_constructible_v<rc::rc<int>>);
    static_assert(std::is_nothrow_copy_constructible_v<rc::rc<int>>);
    static_assert(std::is_nothrow_move_constructible_v<rc::rc<int>>);
    static_assert(std::is_nothrow_copy_assignable_v<rc::rc<int>>);
    static_assert(std::is_nothrow_move_assignable_v<rc::rc<int>>);
    static_assert(std::is_nothrow_destructible_v<rc::rc<int>>);

    static_assert(std::is_nothrow_default_constructible_v<rc::locked_rc<int>>);
    static_assert(std::is_nothrow_copy_constructible_v<rc::locked_rc<int>>);
    static_assert(std::is_nothrow_move_constructible_v<rc::locked_rc<int>>);
    static_assert(std::is_nothrow_copy_assignable_v<rc::locked_rc<int>>);
    static_assert(std::is_nothrow_move_assignable_v<rc::locked_rc<int>>);
    static_assert(std::is_nothrow_destructible_v<rc::locked_rc<int>>);

    // Element type aliases
    static_assert(std::same_as<rc::rc<int>::element_type, int>);
    static_assert(std::same_as<rc::rc<const int>::element_type, const int>);
    static_assert(std::same_as<rc::rc<int[]>::element_type, int>);
    static_assert(std::same_as<rc::rc<const int[4]>::element_type, const int>);
    static_assert(std::same_as<rc::rc<void>::element_type, void>);
    static_assert(std::same_as<rc::rc<const void>::element_type, const void>);

    // Valid pointer-compatible conversions
    static_assert(std::convertible_to<rc::rc<Derived>, rc::rc<Base>>);
    static_assert(std::convertible_to<rc::rc<int>, rc::rc<const int>>);
    static_assert(std::convertible_to<rc::rc<int[]>, rc::rc<const int[]>>);
    static_assert(std::convertible_to<rc::rc<int[4]>, rc::rc<const int[4]>>);
    static_assert(std::convertible_to<rc::rc<int[4]>, rc::rc<int[]>>);
    static_assert(std::convertible_to<rc::rc<int[4]>, rc::rc<const int[]>>);
    static_assert(std::convertible_to<rc::rc<int>, rc::rc<void>>);
    static_assert(std::convertible_to<rc::rc<int[]>, rc::rc<void>>);
    static_assert(std::convertible_to<rc::rc<int[4]>, rc::rc<const void>>);
    static_assert(std::convertible_to<rc::rc<Derived>, rc::locked_rc<Base>>);
    static_assert(std::convertible_to<rc::locked_rc<Derived>, rc::locked_rc<Base>>);

    // Rejected unsafe or invalid conversions
    static_assert(!std::convertible_to<rc::rc<Base>, rc::rc<Derived>>);
    static_assert(!std::convertible_to<rc::rc<const int>, rc::rc<int>>);
    static_assert(!std::convertible_to<rc::rc<const int[]>, rc::rc<int[]>>);
    static_assert(!std::convertible_to<rc::rc<const int[]>, rc::rc<void>>);
    static_assert(!std::convertible_to<rc::rc<Derived[]>, rc::rc<Base[]>>);
    static_assert(!std::convertible_to<rc::rc<int[]>, rc::rc<int>>);

    // Incomplete type handle declarations
    rc::rc<IncompleteType> incomplete_rc{};
    rc::locked_rc<IncompleteType> incomplete_locked{};
    EXPECT_FALSE(incomplete_rc);
    EXPECT_FALSE(incomplete_locked);

    // SFINAE checks on adopt_rc polymorphic and array constraints
    static_assert(can_adopt_rc<Base, Base*>);
    static_assert(can_adopt_rc<FinalLeaf, FinalLeaf*>);
    static_assert(!can_adopt_rc<NonVirtualBase, NonVirtualBase*>);
    static_assert(!can_adopt_rc<int[4], int*>);
}

// ============================================================================
// 2. Empty & Null Handle Semantics
// ============================================================================

TEST_F(RcTestSuite, DefaultAndNullConstruction) {
    constexpr rc::rc<int> empty_default{};
    constexpr rc::rc<int> empty_null{nullptr};
    constexpr rc::locked_rc<int> locked_default{};
    constexpr rc::locked_rc<int> locked_null{nullptr};

    EXPECT_FALSE(empty_default);
    EXPECT_EQ(empty_default.get(), nullptr);
    EXPECT_EQ(empty_default, nullptr);
    EXPECT_EQ(nullptr, empty_default);

    EXPECT_FALSE(empty_null);
    EXPECT_EQ(empty_null.get(), nullptr);
    EXPECT_EQ(empty_default, empty_null);

    EXPECT_FALSE(locked_default);
    EXPECT_FALSE(locked_null);
    EXPECT_EQ(locked_default, nullptr);
    EXPECT_EQ((locked_default <=> nullptr), std::strong_ordering::equal);
    EXPECT_FALSE(locked_default.lock());

    // Adopting nullptr yields empty handles preserving registry policy
    rc::registry reg{rc::policy::exceptions};
    auto null_adopted_obj = reg.adopt_rc<LifetimeCounter>(nullptr);
    auto null_adopted_arr = reg.adopt_rc<LifetimeCounter[]>(nullptr);
    EXPECT_FALSE(null_adopted_obj);
    EXPECT_FALSE(null_adopted_arr);
    EXPECT_THROW((void)null_adopted_obj->value, rc::invalid_resource_access);
    EXPECT_THROW((void)null_adopted_arr[0], rc::invalid_resource_access);
}

// ============================================================================
// 3. Single-Object Lifecycle: make_rc, Copy, Move, Reset, Swap
// ============================================================================

TEST_F(RcTestSuite, SingleObjectMakeRcAndReferenceCounting) {
    rc::registry reg{rc::policy::exceptions};
    EXPECT_EQ(reg.get_policy(), rc::policy::exceptions);

    {
        auto h1 = reg.make_rc<LifetimeCounter>(42);
        ASSERT_TRUE(h1);
        EXPECT_NE(h1.get(), nullptr);
        EXPECT_EQ(h1->value, 42);
        EXPECT_EQ((*h1).value, 42);
        EXPECT_EQ(LifetimeCounter::alive.load(), 1);

        // Copy increments strong_count
        rc::rc<LifetimeCounter> h2 = h1;
        EXPECT_EQ(h1.get(), h2.get());
        EXPECT_EQ(LifetimeCounter::alive.load(), 1);

        // Move transfers ownership and leaves source empty
        rc::rc<LifetimeCounter> h3 = std::move(h2);
        EXPECT_FALSE(h2);
        EXPECT_EQ(h2.get(), nullptr);
        EXPECT_TRUE(h3);
        EXPECT_EQ(h3->value, 42);

        // Reset releases one reference without destroying live resource
        h1.reset();
        EXPECT_FALSE(h1);
        EXPECT_EQ(LifetimeCounter::alive.load(), 1);

        // Swap exchanges handle states
        rc::rc<LifetimeCounter> empty;
        h3.swap(empty);
        EXPECT_FALSE(h3);
        EXPECT_TRUE(empty);
        EXPECT_EQ(empty->value, 42);

        // Copy assignment, move assignment, and nullptr assignment
        rc::rc<LifetimeCounter> assigned;
        assigned = empty;
        assigned = assigned; // self copy-assign
        EXPECT_EQ(assigned->value, 42);

        rc::rc<LifetimeCounter> move_assigned;
        move_assigned = std::move(assigned);
        move_assigned = std::move(move_assigned); // self move-assign
        EXPECT_FALSE(assigned);
        EXPECT_EQ(move_assigned->value, 42);

        move_assigned = nullptr;
        EXPECT_FALSE(move_assigned);
    }

    // Last strong reference exited scope -> resource destroyed immediately
    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    EXPECT_EQ(LifetimeCounter::destroyed.load(), 1);
}

TEST_F(RcTestSuite, PolymorphicConversionAndConstCorrectness) {
    rc::registry reg{rc::policy::exceptions};

    auto derived = reg.make_rc<Derived>();
    ASSERT_TRUE(derived);
    EXPECT_EQ(derived->compute(), 30);

    // Derived -> Base conversion
    rc::rc<Base> base = derived;
    ASSERT_TRUE(base);
    EXPECT_EQ(base->compute(), 30);

    // Const handle (const rc<Derived>) still permits mutating pointee
    const rc::rc<Derived> const_handle = derived;
    const_handle->derived_val = 90;
    EXPECT_EQ(base->compute(), 100);

    // Pointee const (rc<const Base>) enforces read-only pointee type
    rc::rc<const Base> const_pointee = base;
    static_assert(std::is_const_v<std::remove_pointer_t<decltype(const_pointee.get())>>);
    EXPECT_EQ(const_pointee->compute(), 100);

    // Type-erased void & const void retention
    rc::rc<void> erased = derived;
    rc::rc<const void> const_erased = const_pointee;
    EXPECT_TRUE(erased);
    EXPECT_EQ(erased.get(), derived.get());
    EXPECT_EQ(const_erased.get(), const_pointee.get());

    derived.reset();
    base.reset();
    const_pointee.reset();
    // Resource remains alive while rc<void> / rc<const void> exist
    EXPECT_TRUE(erased);
    erased.reset();
    const_erased.reset();
    EXPECT_FALSE(erased);
}

// ============================================================================
// 4. Raw Pointer Adoption (adopt_rc)
// ============================================================================

TEST_F(RcTestSuite, AdoptSingleObjectAndArray) {
    rc::registry reg{rc::policy::exceptions};

    {
        auto* raw_obj = new LifetimeCounter(77);
        rc::rc<LifetimeCounter> adopted = reg.adopt_rc<LifetimeCounter>(raw_obj);
        ASSERT_TRUE(adopted);
        EXPECT_EQ(adopted.get(), raw_obj);
        EXPECT_EQ(adopted->value, 77);
        EXPECT_EQ(LifetimeCounter::alive.load(), 1);
    }
    EXPECT_EQ(LifetimeCounter::alive.load(), 0);

    {
        auto* raw_arr = new LifetimeCounter[3]{LifetimeCounter(1), LifetimeCounter(2), LifetimeCounter(3)};
        EXPECT_EQ(LifetimeCounter::alive.load(), 3);

        rc::rc<LifetimeCounter[]> adopted_arr = reg.adopt_rc<LifetimeCounter[]>(raw_arr);
        ASSERT_TRUE(adopted_arr);
        EXPECT_EQ(adopted_arr[0].value, 1);
        EXPECT_EQ(adopted_arr[1].value, 2);
        EXPECT_EQ(adopted_arr[2].value, 3);
    }
    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    EXPECT_EQ(LifetimeCounter::destroyed.load(), 4);
}

// ============================================================================
// 5. Array Specializations (rc<T[]> and rc<T[N]>) & Rollback Safety
// ============================================================================

TEST_F(RcTestSuite, UnboundedAndBoundedArrays) {
    rc::registry reg{rc::policy::exceptions};

    // Unbounded default-initialized array
    auto arr_default = reg.make_rc<LifetimeCounter[]>(4);
    ASSERT_TRUE(arr_default);
    EXPECT_EQ(LifetimeCounter::alive.load(), 4);
    for (std::ptrdiff_t i = 0; i < 4; ++i) {
        arr_default[i].value = static_cast<int>(i * 10);
    }
    EXPECT_EQ(arr_default[3].value, 30);

    // Unbounded fill-initialized array
    auto arr_fill = reg.make_rc<int[]>(5, 99);
    ASSERT_TRUE(arr_fill);
    for (std::ptrdiff_t i = 0; i < 5; ++i) {
        EXPECT_EQ(arr_fill[i], 99);
    }

    // Bounded array T[N] -> T[] -> const T[] -> void
    auto bounded_default = reg.make_rc<LifetimeCounter[2]>();
    ASSERT_TRUE(bounded_default);
    EXPECT_EQ(LifetimeCounter::alive.load(), 6);
    bounded_default.reset();
    EXPECT_EQ(LifetimeCounter::alive.load(), 4);

    auto bounded = reg.make_rc<int[3]>(7);
    ASSERT_TRUE(bounded);
    EXPECT_EQ(bounded[0], 7);
    EXPECT_EQ(bounded[2], 7);

    rc::rc<int[]> as_unbounded = bounded;
    rc::rc<const int[]> as_const_unbounded = as_unbounded;
    rc::rc<void> as_void = as_unbounded;
    rc::rc<const void> as_const_void = as_const_unbounded;

    EXPECT_EQ(as_unbounded.get(), bounded.get());
    EXPECT_EQ(as_const_unbounded[1], 7);
    EXPECT_EQ(as_void.get(), bounded.get());
    EXPECT_EQ(as_const_void.get(), bounded.get());

    arr_default.reset();
    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
}

TEST_F(RcTestSuite, ArrayConstructionExceptionRollback) {
    rc::registry reg{rc::policy::exceptions};
    ThrowingElement::throw_on_index = 3;

    EXPECT_THROW((void)reg.make_rc<ThrowingElement[]>(6), std::runtime_error);
    // Elements 0, 1, 2 must have been destroyed in reverse order with zero leaks
    EXPECT_EQ(ThrowingElement::live_count.load(), 0);
}

// ============================================================================
// 6. Comparisons & std::hash
// ============================================================================

TEST_F(RcTestSuite, PointerComparisonsAndHashing) {
    rc::registry reg{rc::policy::exceptions};

    auto d1 = reg.make_rc<Derived>();
    auto d2 = reg.make_rc<Derived>();
    rc::rc<Base> b1 = d1;
    rc::rc<void> v1 = d1;

    EXPECT_EQ(d1, b1);
    EXPECT_EQ(d1, v1);
    EXPECT_NE(d1, d2);
    EXPECT_EQ((d1 <=> b1), std::strong_ordering::equal);

    // std::hash consistency across compatible handles
    EXPECT_EQ(std::hash<rc::rc<Derived>>{}(d1), std::hash<rc::rc<Base>>{}(b1));
    EXPECT_EQ(std::hash<rc::rc<Derived>>{}(d1), std::hash<rc::rc<void>>{}(v1));

    rc::locked_rc<Derived> l1 = d1.locked();
    rc::locked_rc<Derived> l2 = l1;
    rc::locked_rc<Base> lb1 = l1;
    rc::locked_rc<Base> lb2;
    lb2 = l2;
    lb2 = std::move(l2);
    lb2 = nullptr;
    EXPECT_FALSE(lb2);

    EXPECT_EQ(l1, lb1);
    EXPECT_EQ((l1 <=> lb1), std::strong_ordering::equal);
    EXPECT_EQ(std::hash<rc::locked_rc<Derived>>{}(l1), std::hash<rc::locked_rc<Base>>{}(lb1));
}

// ============================================================================
// 7. Policy Behavior (policy::exceptions vs. policy::no_exceptions)
// ============================================================================

TEST_F(RcTestSuite, ExceptionsPolicyThrowsOnInvalidDereference) {
    rc::rc<LifetimeCounter> dangling;
    rc::rc<int[]> dangling_arr;
    rc::locked_rc<LifetimeCounter> guarded;

    {
        rc::registry reg{rc::policy::exceptions};
        dangling = reg.make_rc<LifetimeCounter>(123);
        dangling_arr = reg.make_rc<int[]>(2, 5);
        guarded = dangling; // Implicit conversion rc<T> -> locked_rc<T>

        ASSERT_TRUE(dangling);
        ASSERT_TRUE(guarded);
        if (auto active = guarded.lock()) {
            EXPECT_EQ(active->value, 123);
        } else {
            ADD_FAILURE() << "Expected guarded.lock() to succeed before shutdown";
        }
    } // ~registry() runs here: immediate invalidation & destruction

    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    EXPECT_FALSE(dangling);
    EXPECT_EQ(dangling.get(), nullptr);
    EXPECT_FALSE(guarded);
    EXPECT_FALSE(guarded.lock());

    // Dereferencing invalidated handles under policy::exceptions must throw
    EXPECT_THROW((void)dangling->value, rc::invalid_resource_access);
    EXPECT_THROW((void)(*dangling), rc::invalid_resource_access);
    EXPECT_THROW((void)dangling_arr[0], rc::invalid_resource_access);

    // Handle returned from guarded.lock() after shutdown inherits policy::exceptions
    auto post_shutdown_lock = guarded.lock();
    EXPECT_FALSE(post_shutdown_lock);
    EXPECT_THROW((void)post_shutdown_lock->value, rc::invalid_resource_access);
}

TEST_F(RcTestSuite, NoExceptionsPolicyInvalidation) {
    rc::rc<LifetimeCounter> handle;
    rc::locked_rc<LifetimeCounter> guarded;

    {
        rc::registry reg{rc::policy::no_exceptions};
        handle = reg.make_rc<LifetimeCounter>(55);
        guarded = handle.locked();
        EXPECT_TRUE(handle);
        EXPECT_EQ(handle->value, 55);
    }

    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    EXPECT_FALSE(handle);
    EXPECT_EQ(handle.get(), nullptr);
    EXPECT_FALSE(guarded.lock());
}

// ============================================================================
// 8. Strictly Non-Blocking Shutdown & Single-Threaded Self-Deadlock Freedom
// ============================================================================

TEST_F(RcTestSuite, NonBlockingShutdownInsideLockedScopeDoesNotDeadlock) {
    auto reg = std::make_unique<rc::registry>(rc::policy::exceptions);
    auto primary = reg->make_rc<LifetimeCounter>(88);
    rc::locked_rc<LifetimeCounter> guarded = primary.locked();

    // Even with both primary and active lock on the stack, ~registry() must
    // immediately invalidate handles and destroy T without blocking.
    if (auto active = guarded.lock()) {
        EXPECT_EQ(active->value, 88);
        reg.reset(); // Must NOT deadlock!

        EXPECT_EQ(LifetimeCounter::alive.load(), 0);
        EXPECT_FALSE(active);
        EXPECT_FALSE(primary);
        EXPECT_FALSE(guarded.lock());
        EXPECT_THROW((void)active->value, rc::invalid_resource_access);
    }
}

// ============================================================================
// 9. Orthogonal Locking Strategy: rc::synchronized_rc<T, Mutex>
// ============================================================================

TEST_P(ContentionBackoffTest, SynchronizedRcSerializesConcurrentShutdown) {
    BackoffMode backoff_mode = GetParam();
    std::shared_mutex shutdown_mtx;
    auto reg = std::make_unique<rc::registry>(rc::policy::exceptions);

    auto shared_counter = reg->make_rc<std::atomic<int>>(0);
    rc::synchronized_rc<std::atomic<int>> sync_handle{shared_counter, shutdown_mtx};
    shared_counter.reset();

    constexpr int kWorkers = 3;
    std::atomic<bool> stop_requested{false};
    std::atomic<int> successful_ops{0};
    std::barrier start_barrier{kWorkers + 1};

    std::vector<std::thread> workers;
    workers.reserve(kWorkers);
    for (int t = 0; t < kWorkers; ++t) {
        workers.emplace_back([&] {
            start_barrier.arrive_and_wait();
            while (!stop_requested.load(std::memory_order_acquire)) {
                bool executed = sync_handle.with([&](std::atomic<int>& counter) {
                    counter.fetch_add(1, std::memory_order_relaxed);
                });
                if (executed) {
                    successful_ops.fetch_add(1, std::memory_order_relaxed);
                } else {
                    break;
                }
            }
        });
    }

    start_barrier.arrive_and_wait();
    while (successful_ops.load(std::memory_order_acquire) < kWorkers) {
        thread_backoff(backoff_mode);
    }

    // Exclusive shutdown lock drains all in-flight with() scopes before ~registry()
    {
        std::unique_lock shutdown_lock(shutdown_mtx);
        reg.reset();
    }
    stop_requested.store(true, std::memory_order_release);

    for (auto& w : workers) {
        w.join();
    }

    EXPECT_GT(successful_ops.load(), 0);
    // Subsequent with() calls cleanly return false without invoking callable
    bool post_shutdown_called = sync_handle.with([](std::atomic<int>&) {
        ADD_FAILURE() << "Callable must not run after registry shutdown";
    });
    EXPECT_FALSE(post_shutdown_called);

    // Default-constructed synchronized_rc without mutex returns false
    rc::synchronized_rc<std::atomic<int>> unbound_sync;
    EXPECT_FALSE(unbound_sync.with([](std::atomic<int>&) {}));
    EXPECT_FALSE(unbound_sync.underlying());
}

// ============================================================================
// 10. Multi-Threaded Handle Contention & Quiescent Teardown Stress Test
// ============================================================================

TEST_F(RcTestSuite, ConcurrentHandleCopyLockAndDestruction) {
    rc::registry reg{rc::policy::no_exceptions};
    auto root = reg.make_rc<LifetimeCounter>(999);
    rc::locked_rc<LifetimeCounter> locked_root = root.locked();

    constexpr int kThreads = 8;
    constexpr int kIterations = 2000;
    std::barrier sync_start{kThreads};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            sync_start.arrive_and_wait();
            for (int i = 0; i < kIterations; ++i) {
                rc::rc<LifetimeCounter> copy = root;
                EXPECT_EQ(copy->value, 999);

                if (auto locked_copy = locked_root.lock()) {
                    EXPECT_EQ(locked_copy->value, 999);
                }
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    EXPECT_EQ(LifetimeCounter::alive.load(), 1);
    root.reset();
    locked_root.reset();
    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    EXPECT_EQ(LifetimeCounter::destroyed.load(), 1);
}

TEST_F(RcTestSuite, ConcurrentHandleReleaseRacingWithShutdown) {
    // Exercises Case A and Case B shutdown paths in ~registry()
    for (int round = 0; round < 64; ++round) {
        auto reg = std::make_unique<rc::registry>(rc::policy::no_exceptions);
        std::vector<rc::rc<LifetimeCounter>> handles;
        handles.reserve(16);
        for (int i = 0; i < 16; ++i) {
            handles.push_back(reg->make_rc<LifetimeCounter>(i));
        }

        std::barrier race_start{2};
        std::thread releaser([&] {
            race_start.arrive_and_wait();
            handles.clear();
        });

        race_start.arrive_and_wait();
        reg.reset();
        releaser.join();
        EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    }
}

} // namespace