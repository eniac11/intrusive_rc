# Technical Review v3: `design_review.md` & `rc/rc.hpp` Shutdown Synchronization

## 1. Executive Summary

**Overall Assessment: Critical Concurrency Bug Identified in Recent `rc/rc.hpp` Change + Documentation Drift
in `design_review.md`**

Replacing C++20 `std::atomic<bool>::wait()` / `notify_all()` with `std::condition_variable` (`m_unregister_cv`) on
`rc::registry` is the right architectural direction: it avoids Valgrind's `FUTEX_WAIT_BITSET` deadlock and eliminates
the `m_unregistered` notification lifetime race on `control_block`.

However, reviewing the current `rc/rc.hpp` implementation reveals **two critical issues**:

1. **A subtle `m_pending_unregisters` accounting race in `~registry()`** that causes `~registry()` to deadlock in
   `m_unregister_cv.wait(...)` under concurrent handle release (`MultiThreadHandleReleaseRacingWithRegistryDestruction`
   and `ConcurrentHandleReleaseRacingWithShutdown`).

2. **Documentation drift in `design_review.md`**, which still documents the removed `std::atomic<bool> m_unregistered`
   field and `cb->m_unregistered.wait(false)` protocol across Sections 4.1, 4.2, 8.1, 8.2, 8.3, 9.4, 11, and 12.

## 2. Critical Concurrency Findings in `rc/rc.hpp`

### Finding 1: `m_pending_unregisters` Accounting Race in `~registry()` (Deadlock)

**Severity: Critical (Reproducible Hang in `RcTestSuite` & `RcThreadingSuite`)**

Look closely at lines 771–804 of `rc/rc.hpp`:

```c++
~registry() noexcept {
    std::vector<details::control_block*> snapshot;
    {
        std::lock_guard lock(m_mutex);
        m_shutting_down = true;
        snapshot.swap(m_blocks);
        for (auto* cb : snapshot) {
            cb->m_registry_index = details::control_block::invalid_index;
            if (cb->is_valid()) {          // <--- BUG: TOCTOU race with release_strong()!
                ++m_pending_unregisters;
            }
        }
    }
```

#### How the Deadlock Occurs

1. **Worker Thread (`release_strong()`):**
    * Atomically executes `m_state.compare_exchange_weak(cur, cur - strong_one)` transitioning `strong_count` from
      `1 -> 0` (so `cb->is_valid()` is now `false`!).
    * Before calling `m_registry->unregister(this)`, the worker thread is preempted (or paused by Valgrind/TSan).
    * Note that `cb` is **still inside `m_blocks`** because `unregister()` has not acquired `m_mutex` yet.

2. **Shutdown Thread (`~registry()`):**
    * Acquires `m_mutex`, sets `m_shutting_down = true`, and swaps `m_blocks` into `snapshot`. `cb` is in `snapshot`.
    * Evaluates `if (cb->is_valid())`—which returns **`false`** because step 1 already decremented `strong_count` to
      `0`! Consequently, `m_pending_unregisters` is **not** incremented for `cb` (`m_pending_unregisters == 0`).
    * Meanwhile, suppose another block `cb2` in `snapshot` *was* valid (`cb2->is_valid() == true`), so
      `m_pending_unregisters` becomes `1`.
    * If `cb` (from step 1) wakes up first and enters `unregister(cb)`:
      ```c++
      } else if (m_shutting_down && m_pending_unregisters > 0) {
          --m_pending_unregisters; // <--- cb steals cb2's decrement!
      ```
      `cb` decrements `m_pending_unregisters` from `1 -> 0` and calls `notify_one()`, allowing `~registry()` to wake up
      prematurely and destroy `reg` (and `reg->m_mutex` / `reg->m_unregister_cv`) **while `cb2` is still
      inside `release_strong()` calling `cb2->m_registry->unregister(cb2)`**.
    * Under **AddressSanitizer / ThreadSanitizer** or **Valgrind**, `cb2->m_registry->unregister(cb2)` accesses freed
      `reg->m_mutex` (`pthread_mutex_lock` on a destroyed/freed mutex $\rightarrow$ **futex hang / UB**).

#### Evaluation of Alternative Mutex Primitives (`std::recursive_mutex` vs. `std::shared_mutex` vs. `std::mutex`)

Before applying the fix, we evaluate whether changing the synchronization primitive on `rc::registry` (`m_mutex`) to
`std::recursive_mutex` or `std::shared_mutex` solves or simplifies this race:

1. **Can `std::recursive_mutex` be used?**
    * **What problem it solves (Re-entrant Destruction):** In the current design, `~registry()` releases `m_mutex`
      *before* calling `cb->destroy_resource()` (Case A) specifically so a user destructor `T::~T()` that drops another
      `rc<U>` (triggering `release_strong()` $\rightarrow$ `unregister()`) does not self-deadlock on `m_mutex`. If
      `m_mutex` were a `std::recursive_mutex`, `~registry()` could hold `m_mutex` across `destroy_resource()` without
      self-deadlocking on same-thread `unregister()` re-entry.
    * **Why it does NOT solve the cross-thread `m_pending_unregisters` race (and introduces major downsides):**
        * **Condition variable incompatibility:** `std::condition_variable` only works with
          `std::unique_lock<std::mutex>`. Waiting on a `std::recursive_mutex` requires `std::condition_variable_any`,
          which allocates an internal `std::shared_ptr<std::mutex>` on the heap (breaking `noexcept` guarantees on
          `~registry()` and adding heap overhead).
        * **Cross-thread Case B still exists:** A worker thread that already transitioned `1 -> 0` before `~registry()`
          acquired `m_mutex` is on a **different** thread; `std::recursive_mutex` only allows re-entry from the *same*
          thread and provides no help synchronizing with a concurrent Case B worker thread.
        * **Masks lock-ordering bugs & hurts throughput:** `std::recursive_mutex` is slower than `std::mutex` and hides
          accidental re-entrancy into `m_blocks` mid-mutation (e.g., if `T::~T()` triggered `unregister()` while
          `~registry()` was iterating `m_blocks`).
    * **Verdict:** **Reject.** Keep `std::mutex` as a strict leaf lock (never held across `T::T(...)` or `T::~T()`).

2. **Can `std::shared_mutex` be used?**
    * **Where `std::shared_mutex` fits (External Lifecycle Coordination):** As already designed in
      `rc::synchronized_rc<T, Mutex>` (Section 9 of `design_review.md`), a `std::shared_mutex` owned *externally* by the
      subsystem works well when many worker threads hold shared reader locks (`std::shared_lock`) during `make_rc()` /
      `adopt_rc()` / `with()` and a single shutdown coordinator acquires an exclusive writer lock (`std::unique_lock`)
      before destroying `registry`.
    * **Why `std::shared_mutex` is the WRONG primitive for `registry::m_mutex` internally:**
        * **All internal `registry` operations mutate `m_blocks`:** `insert_or_destroy()` (`push_back`),
          `unregister()` (swap-and-pop + index update), and `~registry()` (
          `m_shutting_down = true; snapshot.swap(m_blocks)`) are all **exclusive writers**. None of `registry`'s
          internal critical sections are read-only, so `std::shared_lock` cannot be used inside `registry`.
        * **Condition variable & Valgrind/TSan overhead:** Like `std::recursive_mutex`, `std::shared_mutex` cannot be
          used with `std::condition_variable` directly (requiring `std::condition_variable_any` with dynamic memory
          allocation), has a larger memory footprint, and exhibits reader-starvation / scheduling pathologies under
          Valgrind and TSan's `pthread_rwlock` interceptors.
        * **Hot path is already lock-free:** `rc<T>` copy, move, destruction (`count > 1`), `locked_rc<T>::lock()`, and
          dereferencing perform **zero** lock acquisitions—so `registry::m_mutex` is never contended on the read path
          anyway.
    * **Verdict:** **Reject for `registry::m_mutex` internals**; retain `std::shared_mutex` solely as the optional
      external coordinator in `rc::synchronized_rc<T, Mutex>`.

#### Exact Fix: `std::mutex` + Per-Block Tracking Flag (`m_detached_by_shutdown`)

Every block in `m_blocks` at the moment `~registry()` locks `m_mutex` is **100% guaranteed** to execute `unregister(cb)`
later (either via Case B's worker thread or via Case A inside `~registry()`), because `unregister()` removes blocks from
`m_blocks` under that very same `m_mutex`:

1. **Add `bool m_detached_by_shutdown = false;` to `details::control_block`:**
   ```c++
   std::size_t m_registry_index = invalid_index;
   bool m_detached_by_shutdown = false;
   registry* m_registry;
   ```

2. **In `~registry()`, count `snapshot.size()` unconditionally and clear `m_detached_by_shutdown` under `m_mutex` for
   Case A:**
   ```c++
   ~registry() noexcept {
       std::vector<details::control_block*> snapshot;
       {
           std::lock_guard lock(m_mutex);
           m_shutting_down = true;
           snapshot.swap(m_blocks);
           for (auto* cb : snapshot) {
               cb->m_registry_index = details::control_block::invalid_index;
               cb->m_detached_by_shutdown = true;
           }
           m_pending_unregisters = snapshot.size();
       }

       for (auto* cb : snapshot) {
           const uint64_t prev = cb->m_state.fetch_and(
               details::control_block::policy_mask,
               std::memory_order_acq_rel);
           if ((prev >> details::control_block::strong_shift) > 0) {
               // Case A: registry won invalidation (N -> 0).
               {
                   std::lock_guard lock(m_mutex);
                   cb->m_detached_by_shutdown = false;
                   --m_pending_unregisters;
               }
               cb->destroy_resource();
           }
           // Case B: (prev >> strong_shift) == 0 -> worker thread already
           // transitioned 1 -> 0 and will clear m_detached_by_shutdown and
           // decrement m_pending_unregisters inside unregister(cb).
           cb->release_cb_ref();
       }

       std::unique_lock lock(m_mutex);
       m_unregister_cv.wait(lock, [this] {
           return m_pending_unregisters == 0;
       });
   }
   ```

3. **In `registry::unregister(cb)`, check `cb->m_detached_by_shutdown` instead of `m_pending_unregisters > 0`:**
   ```c++
   void unregister(details::control_block* cb) noexcept {
       bool erased = false;
       {
           std::lock_guard lock(m_mutex);
           if (!m_shutting_down &&
               cb->m_registry_index != details::control_block::invalid_index) {
               const std::size_t idx = cb->m_registry_index;
               auto* back_cb = m_blocks.back();
               m_blocks[idx] = back_cb;
               back_cb->m_registry_index = idx;
               m_blocks.pop_back();
               cb->m_registry_index = details::control_block::invalid_index;
               erased = true;
           } else if (cb->m_detached_by_shutdown) {
               cb->m_detached_by_shutdown = false;
               --m_pending_unregisters;
               if (m_pending_unregisters == 0) {
                   m_unregister_cv.notify_one();
               }
           }
       }
       if (erased) {
           cb->release_cb_ref();
       }
   }
   ```

This establishes an **exact 1-to-1 bijection**: every block detached by `~registry()` increments `m_pending_unregisters`
by `1` and sets `cb->m_detached_by_shutdown = true`, and **that specific block** decrements `m_pending_unregisters` by
`1` exactly once (either in Case A of `~registry()` or in `unregister(cb)` for Case B).

---

### Finding 2: Case B Resource Destruction Ordering (`unregister` vs. `destroy_resource`)

**Severity: Medium (Subtle Post-Shutdown Destruction Guarantee)**

In `control_block::release_strong()` (lines 954–956 of `rc/rc.hpp`):

```c++
m_registry->unregister(this);
destroy_resource();
release_cb_ref();
```

* **Current behavior:** Because `m_registry->unregister(this)` runs *before* `destroy_resource()`, `~registry()` can
  wake up from `m_unregister_cv.wait(...)` and return to the caller **while a Case B worker thread is still
  executing `T::~T()` inside `destroy_resource()`**.
* **Design contract violation:** Section 2.1, Section 4.2, and Section 8.3 of `design_review.md` explicitly promise:
  > *"immediately destroys all remaining managed resources before `~registry()` returns, guaranteeing zero zombie
  hardware/subsystem resources"*
* **Fix:** Call `destroy_resource()` **before** `m_registry->unregister(this)` in `release_strong()`:
  ```c++
  destroy_resource();
  m_registry->unregister(this);
  release_cb_ref();
  ```
  Because `release_strong()` holds its own `m_cb_ref` until `release_cb_ref()` on the final line, `this` remains
  completely valid across `destroy_resource()` and `unregister(this)`. Calling `unregister(this)` *after*
  `destroy_resource()` guarantees that `~registry()` cannot return until **every** Case B destructor (`T::~T()`) has
  completely finished executing!

---

## 3. Design Document (`design_review.md`) Alignment Findings

`design_review.md` has not yet been updated to reflect the replacement of `control_block::m_unregistered` with
`registry::m_unregister_cv` and `registry::m_pending_unregisters`. The following sections in `design_review.md` should
be updated:

| Section                                              | Outdated Reference in `design_review.md`                                                                                                                                          | Required Update                                                                                                                                                                                                                                                                                   |
|:-----------------------------------------------------|:----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|:--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **Section 4.1 (`Component Roles`)**                  | Mentions *"an atomic `m_unregistered` flag for shutdown synchronization"* on `control_block` and *"a leaf `std::mutex m_mutex` protecting `bool m_shutting_down`"* on `registry`. | Update `registry` to document `std::condition_variable m_unregister_cv` and `std::size_t m_pending_unregisters` under `m_mutex`; replace `m_unregistered` on `control_block` with `bool m_detached_by_shutdown`.                                                                                  |
| **Section 4.2 (`Two Independent Reference Counts`)** | States `m_cb_refs` prevents freeing while `~registry()` inspects `m_unregistered`.                                                                                                | Clarify that `m_cb_refs` keeps `control_block` alive while `~registry()` clears `m_state`, invokes `destroy_resource()` (Case A), or while `release_strong()` completes `destroy_resource()` and `unregister(this)` (Case B).                                                                     |
| **Section 5.4 (`rc::registry` Specification)**       | Private member snippet omits `std::condition_variable m_unregister_cv` and `std::size_t m_pending_unregisters`.                                                                   | Add `m_unregister_cv` and `m_pending_unregisters` to the `registry` private member declaration block.                                                                                                                                                                                             |
| **Section 8.1 (`Control Block Base`)**               | Lists `std::atomic<bool> m_unregistered{false}` and `static_assert(std::atomic<bool>::is_always_lock_free, ...)`.                                                                 | Replace `m_unregistered` with `bool m_detached_by_shutdown = false` and remove the `std::atomic<bool>` static assertion.                                                                                                                                                                          |
| **Section 8.2 (`Normal Handle Release`)**            | Step 4(b) describes `m_unregistered.store(true)` and `m_unregistered.notify_all()`.                                                                                               | Update Step 4 to execute `destroy_resource()` first, then `m_registry->unregister(this)` (which clears `m_detached_by_shutdown`, decrements `m_pending_unregisters`, and calls `m_unregister_cv.notify_one()` under `m_mutex` when `m_pending_unregisters == 0`), and finally `release_cb_ref()`. |
| **Section 8.3 (`Immediate Shutdown`)**               | Case B states `~registry()` waits on `cb->m_unregistered.wait(false, std::memory_order_acquire)`.                                                                                 | Document the `m_detached_by_shutdown` + `m_pending_unregisters` counter and `m_unregister_cv.wait(lock, ...)` protocol (highlighting Valgrind and sanitizer compatibility).                                                                                                                       |
| **Section 9.4, 11, & 12**                            | References `control_block::m_unregistered` in the thread-safety contract, compile-time invariants, and resolved design questions.                                                 | Update references to `registry::m_unregister_cv` and `m_pending_unregisters`.                                                                                                                                                                                                                     |

---

## 4. Summary of Action Items

| Priority | Target             | Issue                                                                                | Action                                                                                                                                                                                                                                |
|:---------|:-------------------|:-------------------------------------------------------------------------------------|:--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **P0**   | `rc/rc.hpp`        | `m_pending_unregisters` accounting race causing premature wake / use-after-free hang | Keep `std::mutex` (rejecting `std::recursive_mutex` and `std::shared_mutex` internally), track detached blocks per-block via `bool m_detached_by_shutdown`, and initialize `m_pending_unregisters = snapshot.size()` under `m_mutex`. |
| **P1**   | `rc/rc.hpp`        | Case B `T::~T()` can run after `~registry()` returns                                 | Swap order in `control_block::release_strong()` so `destroy_resource()` executes *before* `m_registry->unregister(this)`.                                                                                                             |
| **P2**   | `design_review.md` | Stale `m_unregistered` atomic-wait documentation                                     | Update Sections 4.1, 4.2, 5.4, 8.1–8.3, 9.4, 11, and 12 to reflect `m_unregister_cv` and `m_detached_by_shutdown`.                                                                                                                    |