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
 * @file thread_suite.cpp
 * @brief Dedicated multi-threaded stress and concurrency GoogleTest suite for
 *        rc::registry, rc::rc<T>, rc::locked_rc<T>, rc::weak_rc<T>,
 *        rc::synchronized_rc<T>, rc::enable_rc_from_this<T>, and
 *        rc::*_pointer_cast.
 *
 * Designed to run cleanly under ThreadSanitizer (-fsanitize=thread),
 * AddressSanitizer (-fsanitize=address), and Valgrind (using parameterized
 * ContentionBackoffTest / thread_backoff rather than raw std::thread::yield
 * so cooperative/instrumented schedulers make deterministic progress) while
 * stressing:
 *   1. High-contention strong_count & m_cb_refs CAS loops (copy, move, reset,
 *      locked::lock, weak::lock, dynamic_pointer_cast, enable_rc_from_this).
 *   2. Concurrent handle expiration (1 -> 0) vs. ~registry() (Case A & Case B).
 *   3. Concurrent make_rc / adopt_rc factory registration vs. ~registry().
 *   4. Re-entrant factory calls inside user constructors across threads.
 *   5. Many-reader / exclusive-writer shutdown serialization via synchronized_rc.
 *   6. Multi-consumer pipeline handoffs, weak_rc expiration, and self-handles.
 */

#include <gtest/gtest.h>
#include "backofftest.h"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <rc/rc.h>

namespace {

// ============================================================================
// Thread-Safe Test Fixtures & Tracking Objects
// ============================================================================

struct ThreadTrackedResource {
    inline static std::atomic<int> alive{0};
    inline static std::atomic<int> constructed{0};
    inline static std::atomic<int> destroyed{0};
    inline static std::atomic<int> double_destroy_detected{0};

    static void reset_counters() noexcept {
        alive.store(0, std::memory_order_relaxed);
        constructed.store(0, std::memory_order_relaxed);
        destroyed.store(0, std::memory_order_relaxed);
        double_destroy_detected.store(0, std::memory_order_relaxed);
    }

    int id = 0;
    std::atomic<uint64_t> access_count{0};
    std::atomic<bool> is_destroyed{false};

    explicit ThreadTrackedResource(int resource_id = 0) noexcept
        : id(resource_id) {
        alive.fetch_add(1, std::memory_order_relaxed);
        constructed.fetch_add(1, std::memory_order_relaxed);
    }

    ~ThreadTrackedResource() noexcept {
        bool already_destroyed =
            is_destroyed.exchange(true, std::memory_order_acq_rel);
        if (already_destroyed) {
            double_destroy_detected.fetch_add(1, std::memory_order_relaxed);
        }
        alive.fetch_sub(1, std::memory_order_relaxed);
        destroyed.fetch_add(1, std::memory_order_relaxed);
    }

    void touch() noexcept {
        // Under TSan, reading is_destroyed while ~ThreadTrackedResource() runs
        // would immediately flag a data race if lifetime synchronization failed.
        EXPECT_FALSE(is_destroyed.load(std::memory_order_acquire));
        access_count.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ReentrantChild {
    int tag = 0;
    explicit ReentrantChild(int t) noexcept : tag(t) {}
};

struct ReentrantParent {
    rc::rc<ReentrantChild> child;

    ReentrantParent(rc::registry& reg, int t)
        : child(reg.make_rc<ReentrantChild>(t)) {}
};

struct ThreadedSelfAwareBase : rc::enable_rc_from_this<ThreadedSelfAwareBase> {
    virtual ~ThreadedSelfAwareBase() noexcept = default;
    virtual void work() noexcept = 0;
};

struct ThreadedSelfAware final : ThreadedSelfAwareBase {
    ThreadTrackedResource tracker;

    explicit ThreadedSelfAware(int id) noexcept : tracker(id) {}

    void work() noexcept override {
        tracker.touch();
    }
};

class RcThreadingSuite : public ::testing::Test {
protected:
    void SetUp() override {
        ThreadTrackedResource::reset_counters();
    }

    void TearDown() override {
        EXPECT_EQ(ThreadTrackedResource::alive.load(std::memory_order_acquire), 0);
        EXPECT_EQ(
            ThreadTrackedResource::double_destroy_detected.load(std::memory_order_acquire),
            0);
    }
};

// ============================================================================
// 1. High-Contention Lock-Free Reference Count Churn (`rc`, `locked_rc`,
//    `weak_rc`, `*_pointer_cast`, `enable_rc_from_this`, & `rc<void>`)
// ============================================================================

TEST_F(RcThreadingSuite, HighContentionCopyMoveAndLockChurn) {
    rc::registry reg{rc::policy::no_exceptions};
    auto root = reg.make_rc<ThreadTrackedResource>(101);
    auto poly_root = reg.make_rc<ThreadedSelfAware>(202);
    rc::rc<ThreadedSelfAwareBase> base_root = poly_root;
    rc::locked_rc<ThreadTrackedResource> locked_root = root.locked();
    rc::weak_rc<ThreadTrackedResource> weak_root = root.weak();
    rc::weak_rc<ThreadedSelfAwareBase> weak_poly_root = base_root.weak();

    constexpr int kNumThreads = 8;
    constexpr int kIterations = 4000;
    std::barrier start_barrier{kNumThreads};

    std::vector<std::thread> workers;
    workers.reserve(kNumThreads);

    for (int t = 0; t < kNumThreads; ++t) {
        workers.emplace_back([&, t] {
            std::mt19937 rng(static_cast<uint32_t>(0x9E3779B9u + t));
            std::vector<rc::rc<ThreadTrackedResource>> local_handles(8);
            std::vector<rc::locked_rc<ThreadTrackedResource>> local_locked(8);
            std::vector<rc::weak_rc<ThreadTrackedResource>> local_weak(8);

            start_barrier.arrive_and_wait();

            for (int i = 0; i < kIterations; ++i) {
                const std::size_t slot = static_cast<std::size_t>(rng() % 8);
                switch (rng() % 7) {
                case 0: {
                    // Copy from root rc<T>
                    local_handles[slot] = root;
                    if (local_handles[slot]) {
                        local_handles[slot]->touch();
                    }
                    break;
                }
                case 1: {
                    // Lock from locked_rc<T>
                    if (auto pinned = locked_root.lock()) {
                        pinned->touch();
                        local_handles[slot] = std::move(pinned);
                    }
                    break;
                }
                case 2: {
                    // Convert rc<T> -> locked_rc<T> and copy locked_rc<T>
                    local_locked[slot] = local_handles[slot];
                    rc::locked_rc<ThreadTrackedResource> copy_locked = local_locked[slot];
                    if (auto pinned = copy_locked.lock()) {
                        pinned->touch();
                    }
                    break;
                }
                case 3: {
                    // Reset & swap handles
                    rc::rc<ThreadTrackedResource> tmp;
                    local_handles[slot].swap(tmp);
                    tmp.reset();
                    break;
                }
                case 4: {
                    // Type-erased void conversion round-trip
                    rc::rc<void> erased = local_handles[slot];
                    EXPECT_EQ(erased.get(), local_handles[slot].get());
                    break;
                }
                case 5: {
                    // Non-owning weak_rc<T> copy & lock promotion
                    local_weak[slot] = weak_root;
                    if (auto promoted = local_weak[slot].lock()) {
                        promoted->touch();
                        local_handles[slot] = std::move(promoted);
                    }
                    break;
                }
                case 6: {
                    // Polymorphic dynamic_pointer_cast & enable_rc_from_this
                    if (auto derived =
                            rc::dynamic_pointer_cast<ThreadedSelfAware>(base_root)) {
                        derived->work();
                        if (auto self = derived->rc_from_this()) {
                            self->work();
                        }
                    }
                    if (auto poly_promoted = weak_poly_root.lock()) {
                        poly_promoted->work();
                    }
                    break;
                }
                }
            }
        });
    }

    for (auto& w : workers) {
        w.join();
    }

    EXPECT_EQ(ThreadTrackedResource::alive.load(), 2);
    EXPECT_GT(root->access_count.load(), 0u);
    EXPECT_GT(poly_root->tracker.access_count.load(), 0u);

    root.reset();
    locked_root.reset();
    EXPECT_TRUE(weak_root.expired());
    EXPECT_FALSE(weak_root.lock());

    poly_root.reset();
    base_root.reset();
    EXPECT_TRUE(weak_poly_root.expired());
    EXPECT_FALSE(weak_poly_root.lock());

    EXPECT_EQ(ThreadTrackedResource::alive.load(), 0);
    EXPECT_EQ(ThreadTrackedResource::destroyed.load(), 2);
}

// ============================================================================
// 2. Concurrent Factory Creation & Adoption Across Worker Threads
// ============================================================================

TEST_F(RcThreadingSuite, ConcurrentMakeRcAndAdoptRcStress) {
    rc::registry reg{rc::policy::exceptions};

    constexpr int kNumThreads = 8;
    constexpr int kPerThreadOps = 250;
    std::barrier start_barrier{kNumThreads};

    std::vector<std::thread> workers;
    workers.reserve(kNumThreads);

    for (int t = 0; t < kNumThreads; ++t) {
        workers.emplace_back([&, t] {
            start_barrier.arrive_and_wait();
            for (int i = 0; i < kPerThreadOps; ++i) {
                const int id = t * kPerThreadOps + i;
                if (i % 3 == 0) {
                    auto h = reg.make_rc<ThreadTrackedResource>(id);
                    ASSERT_TRUE(h);
                    h->touch();
                } else if (i % 3 == 1) {
                    auto* raw = new ThreadTrackedResource(id);
                    auto h = reg.adopt_rc<ThreadTrackedResource>(raw);
                    ASSERT_TRUE(h);
                    h->touch();
                } else {
                    auto arr = reg.make_rc<ThreadTrackedResource[]>(2);
                    ASSERT_TRUE(arr);
                    arr[0].touch();
                    arr[1].touch();
                }
            }
        });
    }

    for (auto& w : workers) {
        w.join();
    }

    // All temporary handles went out of scope -> every resource destroyed cleanly
    EXPECT_EQ(ThreadTrackedResource::alive.load(), 0);
    EXPECT_GT(ThreadTrackedResource::constructed.load(), kNumThreads * kPerThreadOps);
    EXPECT_EQ(ThreadTrackedResource::constructed.load(),
              ThreadTrackedResource::destroyed.load());
}

TEST_F(RcThreadingSuite, ConcurrentReentrantConstructorRegistration) {
    rc::registry reg{rc::policy::no_exceptions};

    constexpr int kNumThreads = 6;
    constexpr int kIterations = 200;
    std::barrier start_barrier{kNumThreads};

    std::vector<std::thread> workers;
    workers.reserve(kNumThreads);

    for (int t = 0; t < kNumThreads; ++t) {
        workers.emplace_back([&, t] {
            start_barrier.arrive_and_wait();
            for (int i = 0; i < kIterations; ++i) {
                auto parent = reg.make_rc<ReentrantParent>(reg, t * 1000 + i);
                ASSERT_TRUE(parent);
                ASSERT_TRUE(parent->child);
                EXPECT_EQ(parent->child->tag, t * 1000 + i);
            }
        });
    }

    for (auto& w : workers) {
        w.join();
    }
}

// ============================================================================
// 3. Shutdown Races: Case A (~registry Wins) & Case B (1 -> 0 Handle Wins)
// ============================================================================

TEST_F(RcThreadingSuite, MultiThreadHandleReleaseRacingWithRegistryDestruction) {
    constexpr int kRounds = 100;
    constexpr int kReleaserThreads = 4;
    constexpr int kHandlesPerThread = 16;
    constexpr int kArraysPerThread = 4;

    for (int round = 0; round < kRounds; ++round) {
        auto reg = std::make_unique<rc::registry>(rc::policy::no_exceptions);

        // Create buckets of independent single and array resources so some hit
        // Case A (registry destroys) and others hit Case B (handle transitions
        // 1 -> 0 right as ~registry() snapshots m_blocks).
        std::vector<std::vector<rc::rc<ThreadTrackedResource>>> buckets(kReleaserThreads);
        std::vector<std::vector<rc::rc<ThreadTrackedResource[]>>> arr_buckets(kReleaserThreads);
        for (int t = 0; t < kReleaserThreads; ++t) {
            buckets[t].reserve(kHandlesPerThread);
            arr_buckets[t].reserve(kArraysPerThread);
            for (int i = 0; i < kHandlesPerThread; ++i) {
                buckets[t].push_back(
                    reg->make_rc<ThreadTrackedResource>(t * 100 + i));
            }
            for (int a = 0; a < kArraysPerThread; ++a) {
                arr_buckets[t].push_back(
                    reg->make_rc<ThreadTrackedResource[]>(2));
            }
        }

        std::barrier race_barrier{kReleaserThreads + 1};
        std::vector<std::thread> releasers;
        releasers.reserve(kReleaserThreads);

        for (int t = 0; t < kReleaserThreads; ++t) {
            releasers.emplace_back([&, t] {
                race_barrier.arrive_and_wait();
                for (auto& h : buckets[t]) {
                    h.reset();
                }
                for (auto& ah : arr_buckets[t]) {
                    ah.reset();
                }
            });
        }

        race_barrier.arrive_and_wait();
        reg.reset(); // ~registry() races concurrently against all releaser threads

        for (auto& r : releasers) {
            r.join();
        }

        EXPECT_EQ(ThreadTrackedResource::alive.load(), 0);
        EXPECT_EQ(ThreadTrackedResource::double_destroy_detected.load(), 0);
    }
}

TEST_P(ContentionBackoffTest, ConcurrentFactoryCallsRacingWithRegistryShutdown) {
    BackoffMode backoff_mode = GetParam();
    constexpr int kRounds = 60;
    constexpr int kCreators = 4;

    for (int round = 0; round < kRounds; ++round) {
        const rc::policy pol =
            (round % 2 == 0) ? rc::policy::no_exceptions : rc::policy::exceptions;
        std::shared_mutex reg_lifecycle_mtx;
        auto reg = std::make_unique<rc::registry>(pol);

        std::atomic<bool> stop{false};
        std::atomic<uint64_t> created_count{0};
        std::barrier start_barrier{kCreators + 1};
        std::vector<std::thread> creators;
        creators.reserve(kCreators);

        // Keep one external handle outliving reg to verify invalidation after shutdown
        rc::rc<ThreadTrackedResource> survivor = reg->make_rc<ThreadTrackedResource>(999);

        for (int t = 0; t < kCreators; ++t) {
            creators.emplace_back([&, t] {
                start_barrier.arrive_and_wait();
                int iter = 0;
                while (!stop.load(std::memory_order_acquire)) {
                    {
                        std::shared_lock read_lock(reg_lifecycle_mtx);
                        if (!reg) {
                            break;
                        }
                        if (pol == rc::policy::exceptions) {
                            try {
                                auto h = reg->make_rc<ThreadTrackedResource>(t * 1000 + iter);
                                if (h) {
                                    h->touch();
                                    created_count.fetch_add(1, std::memory_order_relaxed);
                                }
                            } catch (const rc::registry_shutdown_error&) {
                                break;
                            }
                        } else {
                            auto h = reg->make_rc<ThreadTrackedResource>(t * 1000 + iter);
                            if (!h) {
                                break;
                            }
                            h->touch();
                            created_count.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    if ((++iter & 7) == 0) {
                        thread_backoff(backoff_mode);
                    }
                }
            });
        }

        start_barrier.arrive_and_wait();
        while (created_count.load(std::memory_order_acquire) < kCreators) {
            thread_backoff(backoff_mode);
        }

        {
            std::unique_lock write_lock(reg_lifecycle_mtx);
            reg.reset();
        }
        stop.store(true, std::memory_order_release);

        for (auto& c : creators) {
            c.join();
        }

        EXPECT_FALSE(survivor);
        EXPECT_EQ(ThreadTrackedResource::alive.load(), 0);
        EXPECT_EQ(ThreadTrackedResource::double_destroy_detected.load(), 0);
    }
}

// ============================================================================
// 4. Orthogonal Locking Strategy (rc::synchronized_rc<T, Mutex>) Stress
// ============================================================================

TEST_P(ContentionBackoffTest, SynchronizedRcManyReadersExclusiveShutdownStress) {
    BackoffMode backoff_mode = GetParam();
    constexpr int kRounds = 40;
    constexpr int kReaderThreads = 6;

    for (int round = 0; round < kRounds; ++round) {
        std::shared_mutex subsystem_mtx;
        auto reg = std::make_unique<rc::registry>(rc::policy::exceptions);

        constexpr int kPoolSize = 4;
        std::vector<rc::synchronized_rc<ThreadTrackedResource>> pool;
        std::vector<rc::weak_rc<ThreadTrackedResource>> observers;
        pool.reserve(kPoolSize);
        observers.reserve(kPoolSize);
        for (int i = 0; i < kPoolSize; ++i) {
            pool.emplace_back(
                reg->make_rc<ThreadTrackedResource>(i), subsystem_mtx);
            observers.push_back(pool.back().weak());
            ASSERT_FALSE(observers.back().expired());
        }

        std::atomic<bool> shutdown_done{false};
        std::atomic<uint64_t> total_reads{0};
        std::barrier start_barrier{kReaderThreads + 1};

        std::vector<std::thread> readers;
        readers.reserve(kReaderThreads);
        for (int t = 0; t < kReaderThreads; ++t) {
            readers.emplace_back([&, t] {
                start_barrier.arrive_and_wait();
                int step = 0;
                while (!shutdown_done.load(std::memory_order_acquire)) {
                    const auto& item = pool[static_cast<std::size_t>((t + step) % kPoolSize)];
                    const bool ran = item.with([&](ThreadTrackedResource& res) {
                        res.touch();
                        total_reads.fetch_add(1, std::memory_order_relaxed);
                    });
                    if (!ran) {
                        break;
                    }
                    if ((++step & 7) == 0) {
                        thread_backoff(backoff_mode);
                    }
                }
            });
        }

        start_barrier.arrive_and_wait();
        while (total_reads.load(std::memory_order_acquire) < kReaderThreads) {
            thread_backoff(backoff_mode);
        }

        // Exclusive shutdown lock guarantees no reader is inside with() when
        // ~registry() destroys all ThreadTrackedResource instances.
        {
            std::unique_lock exclusive_shutdown(subsystem_mtx);
            reg.reset();
            EXPECT_EQ(ThreadTrackedResource::alive.load(), 0);
        }
        shutdown_done.store(true, std::memory_order_release);

        for (auto& r : readers) {
            r.join();
        }

        for (const auto& obs : observers) {
            EXPECT_TRUE(obs.expired());
            EXPECT_FALSE(obs.lock());
        }
        EXPECT_GT(total_reads.load(), 0u);
        EXPECT_EQ(ThreadTrackedResource::alive.load(), 0);
        EXPECT_EQ(ThreadTrackedResource::double_destroy_detected.load(), 0);
    }
}

// ============================================================================
// 5. Producer-Consumer Queue Passing rc<T> and locked_rc<T> Across Threads
// ============================================================================

TEST_P(ContentionBackoffTest, CrossThreadPipelineHandoffWithAsyncShutdown) {
    BackoffMode backoff_mode = GetParam();
    std::shared_mutex pipeline_mtx;
    auto reg = std::make_unique<rc::registry>(rc::policy::exceptions);

    std::mutex queue_mtx;
    std::vector<rc::locked_rc<ThreadTrackedResource>> work_queue;
    std::atomic<bool> producer_done{false};
    std::atomic<int> processed_items{0};

    // Producer creates resources and pushes locked_rc<T> handles into shared queue
    std::thread producer([&] {
        for (int i = 0; i < 300; ++i) {
            rc::rc<ThreadTrackedResource> item;
            {
                std::shared_lock read_guard(pipeline_mtx);
                if (!reg) {
                    break;
                }
                try {
                    item = reg->make_rc<ThreadTrackedResource>(i);
                } catch (const rc::registry_shutdown_error&) {
                    break;
                }
            }
            if (!item) {
                break;
            }
            {
                std::lock_guard q_lock(queue_mtx);
                work_queue.emplace_back(item.locked());
            }
        }
        producer_done.store(true, std::memory_order_release);
    });

    // Consumers pop locked_rc<T> handles and access them via synchronized_rc
    constexpr int kConsumers = 3;
    std::vector<std::thread> consumers;
    consumers.reserve(kConsumers);
    for (int c = 0; c < kConsumers; ++c) {
        consumers.emplace_back([&] {
            while (true) {
                rc::locked_rc<ThreadTrackedResource> next_item;
                {
                    std::lock_guard q_lock(queue_mtx);
                    if (!work_queue.empty()) {
                        next_item = std::move(work_queue.back());
                        work_queue.pop_back();
                    } else if (producer_done.load(std::memory_order_acquire)) {
                        break;
                    }
                }
                if (next_item) {
                    rc::synchronized_rc<ThreadTrackedResource> guarded{
                        std::move(next_item), pipeline_mtx};
                    guarded.with([&](ThreadTrackedResource& res) {
                        res.touch();
                        processed_items.fetch_add(1, std::memory_order_release);
                    });
                } else {
                    thread_backoff(backoff_mode);
                }
            }
        });
    }

    // Wait deterministically until consumers have processed at least 1 item
    // before triggering mid-flight asynchronous subsystem shutdown (avoids
    // fixed sleep_for races under Valgrind/TSan/ASan).
    while (processed_items.load(std::memory_order_acquire) < 1) {
        thread_backoff(backoff_mode);
    }
    {
        std::unique_lock shutdown_guard(pipeline_mtx);
        reg.reset();
    }

    producer.join();
    for (auto& c : consumers) {
        c.join();
    }

    // Drain any remaining handles left in queue after shutdown
    work_queue.clear();
    EXPECT_EQ(ThreadTrackedResource::alive.load(), 0);
    EXPECT_EQ(ThreadTrackedResource::double_destroy_detected.load(), 0);
}

// ============================================================================
// 6. Concurrent `weak_rc<T>::lock()`, `dynamic_pointer_cast`, &
//    `enable_rc_from_this<T>` Racing Against Expiration & Shutdown
// ============================================================================

TEST_P(ContentionBackoffTest, WeakRcLockAndEnableRcFromThisRaceWithShutdown) {
    BackoffMode backoff_mode = GetParam();
    constexpr int kRounds = 48;
    constexpr int kObserverThreads = 4;

    for (int round = 0; round < kRounds; ++round) {
        std::shared_mutex shutdown_mtx;
        auto reg = std::make_unique<rc::registry>(rc::policy::no_exceptions);

        rc::rc<ThreadedSelfAwareBase> obj1 =
            reg->make_rc<ThreadedSelfAware>(round);
        ASSERT_TRUE(obj1);

        rc::weak_rc<ThreadedSelfAwareBase> observer = obj1->weak_from_this();
        ASSERT_FALSE(observer.expired());

        std::barrier phase1_barrier{kObserverThreads + 1};
        std::barrier phase2_barrier{kObserverThreads + 1};
        std::vector<std::thread> observers;
        observers.reserve(kObserverThreads);

        for (int t = 0; t < kObserverThreads; ++t) {
            observers.emplace_back([&] {
                // Phase 1: Race observer.lock(), dynamic_pointer_cast, and
                // rc_from_this() against obj1.reset() while shutdown_mtx
                // prevents uncoordinated ~registry() invalidation mid-deref.
                phase1_barrier.arrive_and_wait();
                for (int i = 0; i < 64; ++i) {
                    std::shared_lock lock(shutdown_mtx);
                    if (auto pinned = observer.lock()) {
                        pinned->work();
                        if (auto derived =
                                rc::dynamic_pointer_cast<ThreadedSelfAware>(
                                    pinned)) {
                            derived->tracker.touch();
                        }
                        if (auto self = pinned->rc_from_this()) {
                            self->work();
                        }
                    } else {
                        break;
                    }
                    if ((i & 7) == 0) {
                        thread_backoff(backoff_mode);
                    }
                }

                // Phase 2: Race lock-free observer.lock() promotions and
                // handle drops directly against uncoordinated ~registry()
                // teardown (verifying zero 0->1 resurrections or cb races).
                phase2_barrier.arrive_and_wait();
                for (int i = 0; i < 64; ++i) {
                    auto pinned = observer.lock();
                    if (!pinned) {
                        break;
                    }
                    if ((i & 7) == 0) {
                        thread_backoff(backoff_mode);
                    }
                }
            });
        }

        // Phase 1: Drop strong handle while observers promote & call rc_from_this
        phase1_barrier.arrive_and_wait();
        obj1.reset();

        // Phase 2: Create a second resource and destroy registry mid-flight
        rc::rc<ThreadedSelfAwareBase> obj2;
        {
            std::unique_lock lock(shutdown_mtx);
            obj2 = reg->make_rc<ThreadedSelfAware>(round + 1000);
            ASSERT_TRUE(obj2);
            observer = obj2->weak_from_this();
        }
        phase2_barrier.arrive_and_wait();
        obj2.reset();
        reg.reset();

        for (auto& th : observers) {
            th.join();
        }

        EXPECT_TRUE(observer.expired());
        EXPECT_FALSE(observer.lock());
        EXPECT_EQ(ThreadTrackedResource::alive.load(), 0);
        EXPECT_EQ(ThreadTrackedResource::double_destroy_detected.load(), 0);
    }
}


} // namespace