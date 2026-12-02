# Technical Review v2: `rc::rc<T>` and `rc::locked_rc<T>` Design Document

## 1. Executive Summary

**Overall Assessment: Complete & Ready for Implementation**

The updated design (`design_review.md`) is significantly simpler and faster than the previous pinning-wait model.
Removing `active_pins` and `m_state.wait()` eliminates all possibility of shutdown deadlocks (including single-threaded
shutdown), while preserving zero-overhead release dereferences under `rc::policy::no_exceptions` and `snake_case` naming
consistency.

All critical findings (**Findings 1–3**) and design/documentation polish items (**Section 3**) have been resolved and
incorporated into `design_review.md`.

## 2. Critical & High-Priority Findings

### Finding 1: `locked_rc<T>` Strong-Lifetime Semantics & Naming

**Severity: High (Semantic Mismatch with `std::weak_ptr`)** | **Status: Resolved (Option B Accepted — Renamed
to `locked_rc<T>`)**

* **Resolution:** Renamed `rc::weak_rc<T>` to `rc::locked_rc<T>` across `design_review.md`, added both an implicit
  converting constructor `locked_rc<T>(const rc<U>&)` and `rc<T>::locked()`, and explicitly documented in **Sections 1,
  4.3, 5.2, and 7.2** that `locked_rc<T>` intentionally participates in `strong_count` (keeping `T` alive until all
  `rc<T>` and `locked_rc<T>` handles are destroyed or `~registry()` runs) rather than following `std::weak_ptr`
  non-owning semantics.

### Finding 2: `rc::policy::locked_rc` Enforcement Mechanism

**Severity: Medium-High (API Contract Ambiguity)** | **Status: Resolved (Removed `rc::policy::locked_rc`)**

* **Resolution:** Removed `rc::policy::locked_rc` from `enum struct policy` so `rc::policy` strictly governs
  invalid-access behavior (`no_exceptions` vs. `exceptions`), while `rc::locked_rc<T>` is an orthogonal opt-in handle
  type (`rc<T>::locked()` / implicit conversion) whose returned `rc<T>` from `.lock()` cleanly inherits the registry's
  `no_exceptions` or `exceptions` policy.

### Finding 3: `adopt_rc<T>(T*)` Double-Delete Risk on Control-Block Construction Failure

**Severity: Medium (Exception Safety)** | **Status: Resolved (Accepted)**

* **Resolution:** Updated **Sections 5.4, 6.3, and 11** to specify that `~pointer_control_block<T>()` never deletes
  `ptr` (strictly decoupling `destroy_resource()` from control-block deallocation), ensuring shutdown cleanup (
  `cb->destroy_resource(); delete cb;`) destroys `ptr` **exactly once** with zero locks held, and documented the
  virtual-destructor precondition when adopting a derived object via a base pointer `adopt_rc<Base>(ptr)`.

## 3. Minor Design & Documentation Notes (Resolved)

### 3.1 `make_rc` Behavior on `m_shutting_down == true` — **Status: Resolved (Accepted)**

* Added `class invalid_resource_access` and `class registry_shutdown_error` to the `namespace rc` public declarations
  block in **Section 3**.

### 3.2 `m_registry` Back-Pointer Access During Shutdown Race — **Status: Resolved (Accepted)**

* Added the `m_unregistered` race-freedom invariant note to **Section 8.2 (Case B)** documenting why `cb` is either
  absent from `snapshot` (after `unregister()` has already completed) or present in `snapshot` with
  `strong_count == 0` (so `~registry()` safely waits on `m_unregistered`).

### 3.3 `rc<T>` Memory Layout & `constexpr` Compatibility — **Status: Resolved (Accepted)**

* Specified default member initializers (`control_block* m_cb = nullptr;`, `T* m_ptr = nullptr;`,
  `policy m_policy = policy::no_exceptions;`) on `rc<T>` and `locked_rc<T>` in **Section 6.2** to guarantee `constexpr`
  default construction.

## 4. Summary of Recommended Action Items

| Priority | Status                  | Area                                | Action                                                                                                                                                                                                                                                  | 
|----------|-------------------------|-------------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------| 
| **P0**   | **Resolved (Option B)** | `locked_rc<T>` Lifetime Semantics   | Renamed `weak_rc<T>` to `locked_rc<T>` (with implicit `locked_rc<T>(const rc<U>&)` and `rc<T>::locked()`) and explicitly documented in **Sections 1, 4.3, 5.2, and 7.2** that it keeps `T` alive until all handles are destroyed or `~registry()` runs. | 
| **P1**   | **Resolved (Removed)**  | `rc::policy::locked_rc` Spec        | Removed `rc::policy::locked_rc` from `enum struct policy`; `locked_rc<T>` is now an opt-in handle type orthogonal to `policy::no_exceptions` and `policy::exceptions`.                                                                                  | 
| **P1**   | **Resolved (Accepted)** | `adopt_rc` Safety & Preconditions   | Decoupled `destroy_resource()` from `~pointer_control_block()` so `cb->destroy_resource(); delete cb;` destroys `ptr` once on shutdown, and documented the virtual destructor requirement for polymorphic raw-pointer adoption.                         | 
| **P1**   | **Resolved (Accepted)** | Public Exception Declarations       | Added `class invalid_resource_access` and `class registry_shutdown_error` to the `namespace rc` public declaration block in **Section 3**.                                                                                                              | 
| **P2**   | **Resolved (Accepted)** | `constexpr` & Shutdown Proof Polish | Added default member initializers on `rc<T>` / `locked_rc<T>` in **Section 6.2** and added the `m_unregistered` race-freedom invariant note in **Section 8.2**.                                                                                         | 
