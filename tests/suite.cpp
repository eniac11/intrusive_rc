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
#include "rc/rc.h"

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

struct SelfAwareBase : rc::enable_rc_from_this<SelfAwareBase> {
    int base_tag = 7;
    virtual ~SelfAwareBase() noexcept = default;
};

struct SelfAwareDerived : SelfAwareBase {
    int derived_tag = 14;
};

struct PrivateSelfAware : private rc::enable_rc_from_this<PrivateSelfAware> {
    int x = 1;
};

struct LeftSelfAware : rc::enable_rc_from_this<LeftSelfAware> {
    int left_val = 10;
};

struct RightSelfAware : rc::enable_rc_from_this<RightSelfAware> {
    int right_val = 20;
};

struct AmbiguousSelfAware : LeftSelfAware, RightSelfAware {
    int y = 2;
};


struct LifecycleSelfAware : rc::enable_rc_from_this<LifecycleSelfAware> {
    bool ctor_threw = false;
    bool ctor_weak_expired = false;
    bool* dtor_threw_out = nullptr;
    bool* dtor_weak_expired_out = nullptr;

    explicit LifecycleSelfAware(bool* dtor_threw = nullptr,
                                bool* dtor_weak_expired = nullptr) noexcept
        : dtor_threw_out(dtor_threw), dtor_weak_expired_out(dtor_weak_expired) {
        ctor_weak_expired = weak_from_this().expired();
        try {
            (void)rc_from_this();
        } catch (const rc::bad_weak_rc&) {
            ctor_threw = true;
        }
    }

    ~LifecycleSelfAware() noexcept {
        if (dtor_weak_expired_out != nullptr) {
            *dtor_weak_expired_out = weak_from_this().expired();
        }
        if (dtor_threw_out != nullptr) {
            try {
                (void)rc_from_this();
                *dtor_threw_out = false;
            } catch (const rc::bad_weak_rc&) {
                *dtor_threw_out = true;
            }
        }
    }
};

struct CompositeOwner {
    LifetimeCounter member{314};
};

struct IncompleteType;

template <class T, class Ptr>
concept can_adopt_rc = requires(rc::registry& r, Ptr p) {
    r.adopt_rc<T>(p);
};

template <class To, class From>
concept can_dynamic_pointer_cast = requires(const rc::rc<From>& r) {
    rc::dynamic_pointer_cast<To>(r);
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

    static_assert(std::is_nothrow_default_constructible_v<rc::weak_rc<int>>);
    static_assert(std::is_nothrow_copy_constructible_v<rc::weak_rc<int>>);
    static_assert(std::is_nothrow_move_constructible_v<rc::weak_rc<int>>);
    static_assert(std::is_nothrow_copy_assignable_v<rc::weak_rc<int>>);
    static_assert(std::is_nothrow_move_assignable_v<rc::weak_rc<int>>);
    static_assert(std::is_nothrow_destructible_v<rc::weak_rc<int>>);

    // Element type aliases
    static_assert(std::same_as<rc::rc<int>::element_type, int>);
    static_assert(std::same_as<rc::rc<const int>::element_type, const int>);
    static_assert(std::same_as<rc::rc<int[]>::element_type, int>);
    static_assert(std::same_as<rc::rc<const int[4]>::element_type, const int>);
    static_assert(std::same_as<rc::rc<void>::element_type, void>);
    static_assert(std::same_as<rc::rc<const void>::element_type, const void>);

    static_assert(std::same_as<rc::weak_rc<int[]>::element_type, int>);
    static_assert(std::same_as<rc::weak_rc<const int[4]>::element_type, const int>);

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

    static_assert(std::convertible_to<rc::rc<Derived>, rc::weak_rc<Base>>);
    static_assert(std::convertible_to<rc::locked_rc<Derived>, rc::weak_rc<Base>>);
    static_assert(std::convertible_to<rc::weak_rc<Derived>, rc::weak_rc<Base>>);

    // Rejected unsafe or invalid conversions
    static_assert(!std::convertible_to<rc::rc<Base>, rc::rc<Derived>>);
    static_assert(!std::convertible_to<rc::rc<const int>, rc::rc<int>>);
    static_assert(!std::convertible_to<rc::rc<const int[]>, rc::rc<int[]>>);
    static_assert(!std::convertible_to<rc::rc<const int[]>, rc::rc<void>>);
    static_assert(!std::convertible_to<rc::rc<Derived[]>, rc::rc<Base[]>>);
    static_assert(!std::convertible_to<rc::rc<int[]>, rc::rc<int>>);

    static_assert(!std::convertible_to<rc::weak_rc<Base>, rc::weak_rc<Derived>>);
    static_assert(!std::convertible_to<rc::weak_rc<int[]>, rc::weak_rc<int>>);

    // SFINAE check on dynamic_pointer_cast const-correctness
    static_assert(can_dynamic_pointer_cast<Derived, Base>);
    static_assert(can_dynamic_pointer_cast<const Derived, const Base>);
    static_assert(!can_dynamic_pointer_cast<Derived, const Base>);

    // Incomplete type handle declarations
    rc::rc<IncompleteType> incomplete_rc{};
    rc::locked_rc<IncompleteType> incomplete_locked{};
    rc::weak_rc<IncompleteType> incomplete_weak{};
    EXPECT_FALSE(incomplete_rc);
    EXPECT_FALSE(incomplete_locked);
    EXPECT_TRUE(incomplete_weak.expired());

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

// ============================================================================
// 11. Aliasing Constructors & Pointer Cast Family (`rc::*_pointer_cast`)
// ============================================================================

TEST_F(RcTestSuite, AliasingConstructorsShareControlBlockLifetime) {
    rc::registry reg{rc::policy::exceptions};

    auto owner = reg.make_rc<CompositeOwner>();
    ASSERT_TRUE(owner);
    EXPECT_EQ(LifetimeCounter::alive.load(), 1);

    // Aliasing copy constructor pointing at member subobject
    rc::rc<LifetimeCounter> member_alias(owner, &owner->member);
    ASSERT_TRUE(member_alias);
    EXPECT_EQ(member_alias.get(), &owner->member);
    EXPECT_EQ(member_alias->value, 314);

    owner.reset();
    // CompositeOwner (and its member) must remain alive while alias exists
    EXPECT_EQ(LifetimeCounter::alive.load(), 1);
    EXPECT_EQ(member_alias->value, 314);

    // Aliasing move constructor transfers ownership without dropping resource
    rc::rc<const LifetimeCounter> const_alias(std::move(member_alias),
                                              member_alias.get());
    EXPECT_FALSE(member_alias);
    ASSERT_TRUE(const_alias);
    EXPECT_EQ(const_alias->value, 314);
    EXPECT_EQ(LifetimeCounter::alive.load(), 1);

    const_alias.reset();
    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
}

TEST_F(RcTestSuite, NullAliasedHandleAndFailedDynamicCastGuardMemberAccess) {
    struct UnrelatedPolymorphic {
        virtual ~UnrelatedPolymorphic() noexcept = default;
        int ping() const { return 1; }
    };

    // 1. policy::exceptions: null-aliased handle keeps control block alive
    //    without segfaulting on operator-> / operator* / operator[]
    {
        rc::registry reg{rc::policy::exceptions};
        auto owner = reg.make_rc<LifetimeCounter>(42);
        auto arr_owner = reg.make_rc<int[]>(2, 9);
        auto base = reg.make_rc<Base>();

        rc::rc<LifetimeCounter> null_alias(owner, nullptr);
        EXPECT_FALSE(null_alias);
        EXPECT_EQ(null_alias.get(), nullptr);
        EXPECT_EQ(null_alias, nullptr);
        EXPECT_THROW((void)null_alias->value, rc::invalid_resource_access);
        EXPECT_THROW((void)(*null_alias), rc::invalid_resource_access);

        rc::rc<int[]> null_arr_alias(arr_owner, nullptr);
        EXPECT_FALSE(null_arr_alias);
        EXPECT_EQ(null_arr_alias.get(), nullptr);
        EXPECT_THROW((void)null_arr_alias[0], rc::invalid_resource_access);

        // Failed dynamic_pointer_cast (both lvalue and rvalue) under policy::exceptions
        auto failed_lval = rc::dynamic_pointer_cast<UnrelatedPolymorphic>(base);
        EXPECT_FALSE(failed_lval);
        EXPECT_EQ(failed_lval.get(), nullptr);
        EXPECT_EQ(failed_lval, nullptr);
        EXPECT_THROW((void)failed_lval->ping(), rc::invalid_resource_access);
        EXPECT_THROW((void)(*failed_lval), rc::invalid_resource_access);

        auto failed_rval =
            rc::dynamic_pointer_cast<UnrelatedPolymorphic>(std::move(base));
        EXPECT_FALSE(failed_rval);
        EXPECT_EQ(failed_rval.get(), nullptr);
        EXPECT_TRUE(base);
        EXPECT_THROW((void)failed_rval->ping(), rc::invalid_resource_access);

        // Dropping primary handles leaves control block alive via null_alias
        owner.reset();
        arr_owner.reset();
        base.reset();
        EXPECT_EQ(LifetimeCounter::alive.load(), 1);
        EXPECT_FALSE(null_alias);
        EXPECT_THROW((void)null_alias->value, rc::invalid_resource_access);

        null_alias.reset();
        null_arr_alias.reset();
        EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    }

    // 2. policy::no_exceptions: null-aliased handle & failed dynamic_pointer_cast
    //    report false / nullptr cleanly and isolate dereferences in death tests
    {
        rc::registry reg{rc::policy::no_exceptions};
        auto base = reg.make_rc<Base>();
        ASSERT_TRUE(base);

        auto failed_cast = rc::dynamic_pointer_cast<UnrelatedPolymorphic>(base);
        EXPECT_FALSE(failed_cast);
        EXPECT_EQ(failed_cast.get(), nullptr);
        EXPECT_EQ(failed_cast, nullptr);

        rc::rc<Base> null_alias(base, nullptr);
        EXPECT_FALSE(null_alias);
        EXPECT_EQ(null_alias.get(), nullptr);
        EXPECT_EQ(null_alias, nullptr);

        EXPECT_DEATH_IF_SUPPORTED((void)failed_cast->ping(), "");
        EXPECT_DEATH_IF_SUPPORTED((void)null_alias->base_val, "");
    }
}

TEST_F(RcTestSuite, PointerCastFamilyLvalueAndRvalueOverloads) {
    rc::registry reg{rc::policy::exceptions};

    auto derived = reg.make_rc<Derived>();
    rc::rc<Base> base = derived;
    derived.reset();
    ASSERT_TRUE(base);

    // 1. static_pointer_cast (lvalue & rvalue)
    auto static_down = rc::static_pointer_cast<Derived>(base);
    ASSERT_TRUE(static_down);
    EXPECT_EQ(static_down->compute(), 30);

    rc::rc<void> erased = static_down;
    auto from_void = rc::static_pointer_cast<Derived>(std::move(erased));
    EXPECT_FALSE(erased);
    ASSERT_TRUE(from_void);
    EXPECT_EQ(from_void.get(), static_down.get());
    static_down.reset();
    from_void.reset();

    // 2. dynamic_pointer_cast (succeeds on Derived, fails cleanly on unrelated)
    struct UnrelatedPolymorphic {
        virtual ~UnrelatedPolymorphic() noexcept = default;
        [[nodiscard]] int ping() const noexcept { return 1; }
    };

    auto dyn_ok = rc::dynamic_pointer_cast<Derived>(base);
    ASSERT_TRUE(dyn_ok);
    EXPECT_EQ(dyn_ok->derived_val, 20);
    dyn_ok.reset();

    auto dyn_fail_lval = rc::dynamic_pointer_cast<UnrelatedPolymorphic>(base);
    EXPECT_FALSE(dyn_fail_lval);
    EXPECT_EQ(dyn_fail_lval.get(), nullptr);
    EXPECT_THROW((void)dyn_fail_lval->ping(), rc::invalid_resource_access);

    // Failed rvalue dynamic_pointer_cast MUST leave valid source untouched
    auto dyn_fail_rval =
        rc::dynamic_pointer_cast<UnrelatedPolymorphic>(std::move(base));
    EXPECT_FALSE(dyn_fail_rval);
    EXPECT_EQ(dyn_fail_rval.get(), nullptr);
    ASSERT_TRUE(base);
    EXPECT_EQ(base->compute(), 30);
    EXPECT_THROW((void)dyn_fail_rval->ping(), rc::invalid_resource_access);

    // Successful rvalue dynamic_pointer_cast transfers ownership and nulls source
    auto dyn_moved = rc::dynamic_pointer_cast<Derived>(std::move(base));
    EXPECT_FALSE(base);
    ASSERT_TRUE(dyn_moved);
    EXPECT_EQ(dyn_moved->compute(), 30);

    // 3. const_pointer_cast
    rc::rc<const Derived> const_derived = dyn_moved;
    dyn_moved.reset();
    auto mutable_again = rc::const_pointer_cast<Derived>(const_derived);
    ASSERT_TRUE(mutable_again);
    mutable_again->derived_val = 50;
    EXPECT_EQ(const_derived->compute(), 60);
    const_derived.reset();

    // 4. reinterpret_pointer_cast
    auto as_bytes = rc::reinterpret_pointer_cast<std::byte>(std::move(mutable_again));
    EXPECT_FALSE(mutable_again);
    ASSERT_TRUE(as_bytes);
    EXPECT_NE(as_bytes.get(), nullptr);
    as_bytes.reset();
}

// ============================================================================
// 12. Non-Owning Observer Handle (`rc::weak_rc<T>`)
// ============================================================================

TEST_F(RcTestSuite, WeakRcNonOwningExpirationAndRegistryShutdown) {
    rc::registry reg{rc::policy::exceptions};

    // 1. Normal expiration when strong handles drop to zero
    rc::weak_rc<LifetimeCounter> w1;
    EXPECT_TRUE(w1.expired());
    EXPECT_EQ(w1.use_count(), 0u);
    EXPECT_FALSE(w1.lock());

    {
        auto s1 = reg.make_rc<LifetimeCounter>(77);
        auto l1 = s1.locked();
        w1 = s1.weak();
        rc::weak_rc<const LifetimeCounter> w_const = l1;

        EXPECT_FALSE(w1.expired());
        EXPECT_EQ(w1.use_count(), 2u); // s1 + l1
        EXPECT_FALSE(w_const.expired());

        if (auto promoted = w1.lock()) {
            EXPECT_EQ(promoted->value, 77);
            EXPECT_EQ(w1.use_count(), 3u);
        } else {
            ADD_FAILURE() << "Expected weak_rc::lock() to succeed while alive";
        }
        EXPECT_EQ(w1.use_count(), 2u);
    }

    // All strong handles dropped: weak_rc did NOT keep LifetimeCounter alive
    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    EXPECT_TRUE(w1.expired());
    EXPECT_EQ(w1.use_count(), 0u);
    auto expired_lock = w1.lock();
    EXPECT_FALSE(expired_lock);
    EXPECT_THROW((void)expired_lock->value, rc::invalid_resource_access);

    // 2. Immediate invalidation upon ~registry() even when strong handle exists
    rc::weak_rc<LifetimeCounter> w_shutdown;
    {
        rc::registry temp_reg{rc::policy::exceptions};
        auto strong = temp_reg.make_rc<LifetimeCounter>(99);
        w_shutdown = strong;
        EXPECT_FALSE(w_shutdown.expired());
        EXPECT_EQ(w_shutdown.use_count(), 1u);
    }
    EXPECT_EQ(LifetimeCounter::alive.load(), 0);
    EXPECT_TRUE(w_shutdown.expired());
    EXPECT_EQ(w_shutdown.use_count(), 0u);
    EXPECT_FALSE(w_shutdown.lock());
}

// ============================================================================
// 13. Intrusive Self-Handle Mixin (`rc::enable_rc_from_this<T>`)
// ============================================================================

TEST_F(RcTestSuite, EnableRcFromThisBaseDerivedCopyMoveAndShutdown) {
    // Stack-allocated object throws bad_weak_rc on rc_from_this()
    SelfAwareDerived stack_obj;
    EXPECT_TRUE(stack_obj.weak_from_this().expired());
    EXPECT_THROW((void)stack_obj.rc_from_this(), rc::bad_weak_rc);

    rc::weak_rc<SelfAwareBase> post_shutdown_weak;
    {
        rc::registry reg{rc::policy::exceptions};

        // Base-class mixin works when constructing Derived via make_rc<Derived>()
        auto d1 = reg.make_rc<SelfAwareDerived>();
        ASSERT_TRUE(d1);
        EXPECT_FALSE(d1->weak_from_this().expired());

        rc::rc<SelfAwareBase> self_base = d1->rc_from_this();
        ASSERT_TRUE(self_base);
        EXPECT_EQ(self_base.get(), static_cast<SelfAwareBase*>(d1.get()));

        const SelfAwareDerived& const_ref = *d1;
        rc::rc<const SelfAwareBase> const_self = const_ref.rc_from_this();
        EXPECT_EQ(const_self.get(), self_base.get());

        // adopt_rc and make_rc<const T> also bind enable_rc_from_this
        auto adopted = reg.adopt_rc(new SelfAwareDerived());
        ASSERT_TRUE(adopted);
        EXPECT_EQ(adopted->rc_from_this().get(),
                  static_cast<SelfAwareBase*>(adopted.get()));

        auto const_obj = reg.make_rc<const SelfAwareDerived>();
        ASSERT_TRUE(const_obj);
        EXPECT_EQ(const_obj->rc_from_this().get(),
                  static_cast<const SelfAwareBase*>(const_obj.get()));

        // Calling rc_from_this() inside constructor or destructor throws bad_weak_rc
        bool dtor_threw = false;
        bool dtor_weak_expired = false;
        {
            auto lifecycle =
                reg.make_rc<LifecycleSelfAware>(&dtor_threw, &dtor_weak_expired);
            ASSERT_TRUE(lifecycle);
            EXPECT_TRUE(lifecycle->ctor_threw);
            EXPECT_TRUE(lifecycle->ctor_weak_expired);
            EXPECT_FALSE(lifecycle->weak_from_this().expired());
            EXPECT_EQ(lifecycle->rc_from_this().get(), lifecycle.get());
        }
        EXPECT_TRUE(dtor_threw);
        EXPECT_TRUE(dtor_weak_expired);

        // Copy and move assignment must NOT overwrite destination's m_weak_this
        auto d2 = reg.make_rc<SelfAwareDerived>();
        d2->derived_tag = 999;
        *d2 = *d1;
        EXPECT_EQ(d2->rc_from_this().get(), static_cast<SelfAwareBase*>(d2.get()));

        *d2 = std::move(*d1);
        EXPECT_EQ(d2->rc_from_this().get(), static_cast<SelfAwareBase*>(d2.get()));

        // Private or ambiguous enable_rc_from_this inheritance degrades safely
        auto priv = reg.make_rc<PrivateSelfAware>();
        ASSERT_TRUE(priv);
        auto ambig = reg.make_rc<AmbiguousSelfAware>();
        ASSERT_TRUE(ambig);
        EXPECT_THROW((void)ambig->LeftSelfAware::rc_from_this(), rc::bad_weak_rc);
        EXPECT_THROW((void)ambig->RightSelfAware::rc_from_this(), rc::bad_weak_rc);

        post_shutdown_weak = d1->weak_from_this();
    }

    // After ~registry(), weak_from_this() is expired and lock() fails cleanly
    EXPECT_TRUE(post_shutdown_weak.expired());
    EXPECT_FALSE(post_shutdown_weak.lock());
}


} // namespace
