---
title: "Intrusive Reference-Counted Handles (`rc::rc<T>`, `rc::locked_rc<T>`, & `rc::weak_rc<T>`)"
numbersections: true
...

# Overview {#sec-overview}

The library provides generic intrusive reference-counted handles—`rc::rc<T>`,
`rc::locked_rc<T>`, and `rc::weak_rc<T>`—along with `rc::enable_rc_from_this<T>`
and standard pointer-cast utilities (`rc::*_pointer_cast`), for managing the
lifetime of resources owned by a central registry (`rc::registry`).

The API mirrors standard C++ smart pointers (`std::shared_ptr` and
`std::weak_ptr`) for handle ergonomics, while allowing a central registry to
coordinate resource lifetime and deterministic, non-blocking shutdown. Unlike
`rc::weak_rc<T>` (which is a true non-owning observer), `rc::locked_rc<T>`
**contributes to the resource's strong lifetime (`strong_count`)** during
normal operation and differs from `rc::rc<T>` by requiring `.lock()` before
access. The reference-counting infrastructure is external to the managed type:
a resource does not need to inherit from a special base class or embed
reference-counting members (unless opting into `rc::enable_rc_from_this<T>`).

The design prioritizes **ergonomic everyday usage**, **strictly non-blocking
shutdown**, **deterministic immediate teardown**, and **compile-time C++20/23
concept enforcement**:

* `rc::rc<T>` — the primary ergonomic, dereferenceable handle (`operator->`,
  `operator*`, or `operator[]` for array specializations; `get()` for
  type-erased `rc<void>` / `rc<const void>` and aliasing handles). It
  contributes to the resource's reference count (`strong_count`) during normal
  operation, **never blocks registry shutdown**, and becomes invalidated (with
  `strong_count` zeroed and `T` destroyed immediately) when the registry shuts
  down.

* `rc::locked_rc<T>` — an opt-in **pre-access validity gate** extending `rc<T>`.
  Like `rc<T>`, it holds a strong reference (`strong_count`) and keeps `T`
  alive until all strong handles are released or the registry shuts down,
  **never blocking registry shutdown**. Instead of direct `operator->`/`operator[]`,
  it requires `.lock()` to atomically test validity and obtain a temporary
  `rc<T>` before access—eliminating unguarded access when a handle may already
  have been invalidated by shutdown. For subsystems that also require
  cross-thread synchronization against concurrent shutdown, an orthogonal
  locking wrapper (`rc::synchronized_rc<T>`) composes cleanly around
  `locked_rc<T>` (see [Section 9](#sec-synchronized-rc)).

* `rc::weak_rc<T>` — a **true non-owning observer** mirroring `std::weak_ptr<T>`.
  It increments only the control-block metadata reference count (`m_cb_refs`)
  without contributing to `strong_count`, never keeping `T` alive when all
  `rc<T>` and `locked_rc<T>` handles expire or when `~registry()` runs, and
  promotes to a strong `rc<T>` via `.lock()` if still valid (see
  [Section 5.3](#sec-weak-rc-spec)).

* `rc::enable_rc_from_this<T>` — a CRTP mixin base class mirroring
  `std::enable_shared_from_this<T>` that allows a registry-managed object to
  obtain `rc<T>` / `weak_rc<T>` handles to itself (see
  [Section 5.5](#sec-enable-rc-from-this)).

* `rc::registry` — manages resource construction/adoption, registration,
  lifetime coordination, and immediate, non-blocking shutdown teardown.

* `rc::details` — contains internal implementation details such as C++20
  concepts, lock-free atomic control blocks, and type-erased destruction
  machinery.

The registry is owned by a separate strong owner. Handles never extend the
registry's lifetime.

# Design Goals {#sec-design-goals}

## Functional Requirements {#sec-functional-requirements}

* Ergonomic `rc::rc<T>` handles supporting direct `resource->update()` and
  `*resource` syntax (and `arr[i]` for `rc<T[]>` / `rc<T[N]>`) without forcing
  `.lock()` boilerplate in everyday code (see
  [Section 5.1](#sec-rc-spec) and [Section 6](#sec-array-specializations)).

* Opt-in `rc::locked_rc<T>` handles (implicitly convertible from `rc<T>` and
  obtainable via `rc.locked()`) that share strong ownership (`strong_count`)
  and act as a **pre-access validity gate** via `.lock()` (see
  [Section 5.2](#sec-locked-rc-spec)).

* Non-owning `rc::weak_rc<T>` observers (obtainable from `rc<T>`,
  `locked_rc<T>`, `synchronized_rc<T>`, or `.weak()`) for breaking reference
  cycles and observing resource expiration without extending `T`'s lifetime
  (see [Section 5.3](#sec-weak-rc-spec)).

* Standard smart-pointer aliasing constructors (`rc(const rc<U>&, element_type*)`
  and `rc(rc<U>&&, element_type*)`), pointer-cast utilities
  (`rc::static_pointer_cast`, `rc::dynamic_pointer_cast`,
  `rc::const_pointer_cast`, `rc::reinterpret_pointer_cast`; see
  [Section 5.4](#sec-pointer-casts)), and `rc::enable_rc_from_this<T>` (see
  [Section 5.5](#sec-enable-rc-from-this)).

* Orthogonal, opt-in `rc::synchronized_rc<T>` composition (or subsystem
  shutdown barrier) for worker threads that must serialize resource access
  against registry/subsystem teardown without complicating core `rc<T>` or
  `locked_rc<T>` handles (see [Section 9](#sec-synchronized-rc)).

* Pointer-compatible conversions (`derived` $\rightarrow$ `base`, `T`
  $\rightarrow$ `const T`, `T[N]` $\rightarrow$ `T[]`, and `T` / `T[]` /
  `T[N]` $\rightarrow$ `void` / `const void`) constrained at compile time via
  C++20 concepts (`rc::details::compatible_pointer<U, T>`, see
  [Section 7](#sec-concepts-traits)).

* Full `const`-correctness (see [Section 4.3](#sec-const-correctness)):
  shallow handle `const` (`const rc<T>`) vs. deep pointee `const`
  (`rc<const T>`, `rc<const T[]>`, `rc<const T[N]>`, `rc<const void>`).

* Explicit invalid-access policy (`rc::policy`, see
  [Section 3](#sec-public-declarations)) configured on `rc::registry` at
  construction:

  * `rc::policy::no_exceptions` (default): dereferencing a null or invalidated
    handle is Undefined Behavior (zero runtime overhead in release builds; debug
    builds assert).

  * `rc::policy::exceptions`: dereferencing a null or invalidated handle throws
    `rc::invalid_resource_access`.

* Strictly non-blocking registry shutdown (`~registry()`, see
  [Section 8.3](#sec-shutdown)): shutdown **never** waits on active `rc<T>`,
  `locked_rc<T>`, or `weak_rc<T>` handles and **immediately destroys** all
  remaining managed resources before `~registry()` returns, guaranteeing zero
  zombie hardware/subsystem resources and zero single-threaded deadlock risk.

## Non-Functional & Concurrency Requirements {#sec-non-functional-requirements}

* **Zero Allocation Overhead for `make_rc`:** `registry::make_rc<T>(args...)`
  and `registry::make_rc<T[]>(count)` allocate the control block and `T` (or
  `T[count]`) in a **single** contiguous memory allocation
  (`in_place_control_block<T>` / `array_in_place_control_block<Element>`, see
  [Section 6.3](#sec-array-allocation) and [Section 10](#sec-factory-lifecycle)).

* **Separate Adoption Path (`adopt_rc`):** Adopting an existing raw pointer `T*`
  or `T[]` (`registry::adopt_rc<T>(ptr)` / `registry::adopt_rc<T[]>(ptr)`) uses
  `pointer_control_block<T>` / `array_pointer_control_block<Element>`.

* **Contiguous** $O(1)$ **Registry Tracking:** `registry` tracks active control
  blocks in a contiguous `std::vector<details::control_block*>` paired with an
  intrusive `m_registry_index` on `control_block`, achieving $O(1)$ swap-and-pop
  removal without per-registration heap node allocations and cache-contiguous
  traversal during `~registry()`.

* **Lock-Free Hot Path:** Copying, moving, destroying handles, calling
  `locked_rc<T>::lock()` / `weak_rc<T>::lock()`, and dereferencing `rc<T>`
  perform **zero mutex acquisitions** (see [Section 8](#sec-control-block)).

* **Valgrind & Sanitizer Cleanliness:** Shutdown synchronization uses
  standard `std::condition_variable` (`m_unregister_cv`) under `m_mutex`
  rather than C++20 `std::atomic::wait()`, avoiding Valgrind `FUTEX_WAIT_BITSET`
  deadlocks and lifetime races under ASan/TSan.

* **No User Constructor/Destructor Execution Under Locks:** `T::T(...)`
  executes before `m_mutex` is acquired; `T::~T()` executes after `m_mutex` is
  released (see [Section 10](#sec-factory-lifecycle)).

## Explicit Non-Goals {#sec-explicit-non-goals}

* Handles (`rc<T>`, `locked_rc<T>`, `weak_rc<T>`) do **not** keep
  `rc::registry` alive.

* Registry shutdown does **not** block waiting for in-flight handle accesses to
  finish, nor does it defer `T::~T()` past `~registry()` (preventing zombie
  objects whose underlying subsystem has already been torn down; see
  [Section 8.3](#sec-shutdown)).

* `rc::locked_rc<T>` is **not** a non-owning observer like `rc::weak_rc<T>`,
  and by itself does **not** hold a cross-thread mutex across `~registry()`;
  cross-thread shutdown serialization is provided orthogonally (see
  [Section 9](#sec-synchronized-rc)).

* `adopt_rc<T[N]>(ptr)` is intentionally omitted because raw `new T[N]` decays
  to `T*` without compile-time extent verification (see
  [Section 5.7](#sec-registry-spec)).

* `rc<T>`, `locked_rc<T>`, and `weak_rc<T>` do not support reference (`T&`) or
  function (`void()`) types.

# Public Namespace & Declarations {#sec-public-declarations}

```c++
namespace rc {

/**
 * @brief Configures behavior when dereferencing a null or invalidated handle.
 */
enum struct policy : uint8_t {
    no_exceptions = 0, ///< Dereferencing invalid handle is UB (debug assert).
    exceptions = 1     ///< Dereferencing invalid handle throws
                       ///< rc::invalid_resource_access.
};

/**
 * @brief Thrown when dereferencing a null or invalidated rc<T> under
 *        rc::policy::exceptions.
 */
class invalid_resource_access : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

/**
 * @brief Thrown by make_rc/adopt_rc during shutdown under
 *        rc::policy::exceptions.
 */
class registry_shutdown_error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief Thrown when rc_from_this() is called on an object not currently
 *        owned by a valid control_block (e.g., stack-allocated, inside
 *        constructor/destructor, or after registry shutdown).
 */
class bad_weak_rc : public std::runtime_error {
public:
    bad_weak_rc();
};

template <class T>
class rc;

template <class T>
class locked_rc;

template <class T>
class weak_rc;

template <class T>
class enable_rc_from_this;

template <class T, class Mutex = std::shared_mutex>
class synchronized_rc;

class registry;

} // namespace rc
```

# Architecture & Ownership Model {#sec-architecture}

## Component Roles & Relationships {#sec-component-roles}

The architecture is organized around five cooperating components with strict
unidirectional ownership:

* **`rc::registry` (Central Coordinator):** Holds the configured
  `policy m_policy`, a leaf `std::mutex m_mutex` protecting
  `bool m_shutting_down` and `std::size_t m_pending_unregisters`, a
  `std::condition_variable m_unregister_cv` for bounding in-flight Case B
  unregistrations at shutdown, and a contiguous
  `std::vector<details::control_block*> m_blocks` tracking every active
  control block (see [Section 5.7](#sec-registry-spec)). While a block remains
  registered in `m_blocks`, the registry holds one control-block reference
  (`m_cb_refs`) on it and records its slot in `cb->m_registry_index`.

* **`details::control_block` (Shared Lifetime State):** Allocated once per
  managed resource and shared by the registry and all live handles (see
  [Section 8.1](#sec-control-block-base)). It stores a 64-bit packed atomic
  `m_state` (encoding the 63-bit `strong_count` in bits `63..1` and the
  `policy` bit in bit `0`), a 32-bit atomic `m_cb_refs` tracking control-block
  memory lifetime, an intrusive `std::size_t m_registry_index` for $O(1)$
  swap-and-pop removal from `m_blocks`, a `bool m_detached_by_shutdown` flag
  (synchronized under `registry::m_mutex`) ensuring exact 1-to-1 shutdown
  accounting, a back-pointer `registry* m_registry`, and the pure virtual
  `destroy_resource() noexcept` hook that destroys the managed object or array.

* **`rc::rc<T>` (Direct Handle):** Stores `details::control_block* m_cb`,
  `element_type* m_ptr`, and `policy m_policy` (see
  [Section 5.1](#sec-rc-spec)). Each valid `rc<T>` increments both
  `strong_count` and `m_cb_refs`, providing direct access via `operator->`,
  `operator*`, `operator[]`, and `get()`, and becomes invalidated immediately
  if `strong_count` drops to `0`.

* **`rc::locked_rc<T>` (Pre-Access Validity Gate):** Stores the same
  `(m_cb, m_ptr, m_policy)` triplet and likewise increments both `strong_count`
  and `m_cb_refs` during normal operation, but exposes no direct dereference
  operators; callers must invoke `.lock()` to atomically validate
  `strong_count > 0` and obtain a temporary `rc<T>` before access (see
  [Section 5.2](#sec-locked-rc-spec)).

* **`rc::weak_rc<T>` (Non-Owning Observer):** Stores `(m_cb, m_ptr, m_policy)`
  and increments **only `m_cb_refs`** (never `strong_count`), observing the
  resource without keeping `T` alive and promoting to a temporary `rc<T>` via
  `.lock()` when `strong_count > 0` (see [Section 5.3](#sec-weak-rc-spec)).

## Two Independent Reference Counts {#sec-reference-counts}

Each `control_block` separates **resource lifetime** from **control-block
memory lifetime**:

1. **`strong_count` (63 bits in `m_state`):**

   * Counts all active `rc<T>` and `locked_rc<T>` instances referencing the
     resource (`weak_rc<T>` does **not** increment `strong_count`).

   * When `strong_count > 0`, the resource is valid and alive.

   * **Normal Expiration:** When the last `rc<T>` or `locked_rc<T>` is
     destroyed, `strong_count` transitions `1 -> 0` (see
     [Section 8.2](#sec-release-strong)). The winning thread unregisters the
     block from `m_registry` and invokes `destroy_resource()`.

   * **Immediate Registry Shutdown:** `~registry()` atomically zeroes
     `strong_count` (`N -> 0`) on every remaining control block, immediately
     invalidating all existing `rc<T>`, `locked_rc<T>`, and `weak_rc<T>`
     handles without waiting, and immediately calls `destroy_resource()` so
     every `T` is destroyed before `~registry()` returns (see
     [Section 8.3](#sec-shutdown)).

2. **`m_cb_refs` (`std::atomic<uint32_t>`):**

   * Counts pointers to the `control_block` itself (1 held by
     `registry::m_blocks` while registered, plus 1 for each live `rc<T>`,
     `locked_rc<T>`, and `weak_rc<T>` handle).

   * Ensures `control_block` memory is never freed while any handle or
     `~registry()` is clearing `m_state`, executing `unregister(cb)`, or
     invoking `destroy_resource()`. When `m_cb_refs` reaches `0`, `delete cb`
     runs.

## `const`-Correctness Semantics {#sec-const-correctness}

`rc<T>`, `locked_rc<T>`, and `weak_rc<T>` follow standard C++ smart pointer
`const` rules, distinguishing **handle `const`** from **pointee `const`**:

* **Shallow Handle `const` (`const rc<T>` / `const locked_rc<T>`):** A
  `const`-qualified handle cannot be reassigned or reset (`handle = other`
  fails to compile), but its `const`-qualified accessors (`operator->() const`,
  `operator*() const`, `operator[]() const`, `get() const`) still return
  `element_type*` / `element_type&`. If `T` is non-`const` (`const rc<texture>`),
  the pointee `texture` remains mutable through the handle.

* **Deep Pointee `const` (`rc<const T>`, `rc<const T[]>`, `rc<const T[N]>`,
  `rc<const void>`):** Encoding `const` inside `T` makes
  `element_type = std::remove_extent_t<T>` `const`-qualified (`const texture`,
  `const int`, `const void`), enforcing read-only access to the underlying
  resource.

* **Conversion Direction:** `compatible_pointer<U, T>` (see
  [Section 7](#sec-concepts-traits)) permits adding `const` (`rc<texture>`
  $\rightarrow$ `rc<const texture>`, `rc<int[]>` $\rightarrow$
  `rc<const int[]>`, `rc<int>` $\rightarrow$ `rc<const void>`) and rejects
  stripping `const` (`rc<const texture>` $\rightarrow$ `rc<texture>`,
  `rc<const int[]>` $\rightarrow$ `rc<void>`). Explicit `const` addition or
  removal is available via `rc::const_pointer_cast<T>` (see
  [Section 5.4](#sec-pointer-casts)).

## Summary of `rc<T>`, `locked_rc<T>`, & `weak_rc<T>` {#sec-handle-comparison}

| Property | `rc::rc<T>` | `rc::locked_rc<T>` | `rc::weak_rc<T>` |
| ----- | ----- | ----- | ----- |
| Contributes to `strong_count` | Yes | Yes | **No** (increments `m_cb_refs` only) |
| Keeps `T` alive while registry is active | Yes | Yes | **No** |
| Blocks `~registry()` shutdown | **No** | **No** | **No** |
| Invalidated immediately on `~registry()` | Yes (`strong_count` zeroed) | Yes (`strong_count` zeroed) | Yes (`expired() == true`) |
| Element access syntax | Direct `->`, `*`, `[]` (or `get()`) | Requires `.lock()` $\rightarrow$ `rc<T>` | Requires `.lock()` $\rightarrow$ `rc<T>` |
| Concurrency guarantee | Single-thread / externally synchronized | Lock-free pre-access validity gate (pair with [`synchronized_rc<T>`](#sec-synchronized-rc) for concurrent shutdown) | Lock-free non-owning promotion via `.lock()` |
| Implicit conversion | `rc<U>` $\rightarrow$ `rc<T>` (`compatible_pointer`) | `rc<U>` $\rightarrow$ `locked_rc<T>` & `locked_rc<U>` $\rightarrow$ `locked_rc<T>` | `rc<U>`, `locked_rc<U>`, `weak_rc<U>` $\rightarrow$ `weak_rc<T>` |

# Primary Handle Types, Pointer Casts, & Self-Handle Mixin {#sec-handle-types}

## `rc::rc<T>` Specification {#sec-rc-spec}

```c++
namespace rc {

/**
 * @brief Primary intrusive reference-counted smart handle.
 *
 * Contributes to strong_count during normal operation and becomes
 * invalidated immediately upon registry shutdown without blocking
 * ~registry().
 *
 * @tparam T Managed type: single object U, unbounded array U[], bounded
 *           array U[N], or type-erased void / const void.
 */
template <class T>
class rc {
    static_assert(!std::is_reference_v<T>,
                  "rc<T> cannot hold a reference type");
    static_assert(!std::is_function_v<T>,
                  "rc<T> cannot hold a function type");

    template <class U>
    friend class rc;

    template <class U>
    friend class locked_rc;

    template <class U>
    friend class weak_rc;

    friend class registry;

public:
    using element_type = std::remove_extent_t<T>;

    /**
     * @brief Constructs an empty handle.
     */
    constexpr rc() noexcept = default;

    /**
     * @brief Constructs an empty handle from nullptr.
     */
    constexpr rc(std::nullptr_t) noexcept;

    /**
     * @brief Aliasing copy constructor: shares ownership with @p r while
     *        storing @p ptr as the managed element pointer.
     */
    template <class U>
    rc(const rc<U>& r, element_type* ptr) noexcept;

    /**
     * @brief Aliasing move constructor: transfers ownership from @p r with zero
     *        atomic reference-count traffic while storing @p ptr.
     */
    template <class U>
    rc(rc<U>&& r, element_type* ptr) noexcept;

    /**
     * @brief Copy-constructs a handle, incrementing strong_count if valid.
     */
    rc(const rc& other) noexcept;

    /**
     * @brief Move-constructs a handle, leaving @p other empty.
     */
    rc(rc&& other) noexcept;

    /**
     * @brief Converting copy constructor for pointer-compatible types.
     * @tparam U Source type satisfying details::compatible_pointer<U, T>.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    rc(const rc<U>& other) noexcept;

    /**
     * @brief Converting move constructor for pointer-compatible types.
     * @tparam U Source type satisfying details::compatible_pointer<U, T>.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    rc(rc<U>&& other) noexcept;

    /**
     * @brief Releases this handle's reference.
     */
    constexpr ~rc() noexcept;

    rc& operator=(const rc& rhs) noexcept;
    rc& operator=(rc&& rhs) noexcept;
    rc& operator=(std::nullptr_t) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    rc& operator=(const rc<U>& rhs) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    rc& operator=(rc<U>&& rhs) noexcept;

    /**
     * @brief Releases ownership and resets this handle to empty.
     */
    constexpr void reset() noexcept;

    /**
     * @brief Swaps contents with @p other.
     */
    void swap(rc& other) noexcept;

    /**
     * @brief Returns the invalid-access policy associated with this handle.
     */
    [[nodiscard]] policy get_policy() const noexcept;

    /**
     * @brief Checks whether this handle refers to a currently valid, non-null
     *        resource.
     * @return True if m_ptr != nullptr and strong_count > 0.
     */
    [[nodiscard]] explicit operator bool() const noexcept;

    /**
     * @brief Returns the raw element pointer, or nullptr if empty,
     *        null-aliased, or invalidated by registry shutdown.
     * @note Preserves cv-qualification of element_type even when *this is
     *       const.
     */
    [[nodiscard]] element_type* get() const noexcept;

    /**
     * @brief Member access for single-object handles.
     * @throws invalid_resource_access If null or invalid under
     *         policy::exceptions.
     * @warning Undefined Behavior if null or invalid under
     *          policy::no_exceptions.
     */
    [[nodiscard]] element_type* operator->() const
        requires(!std::is_array_v<T> && !std::is_void_v<T>);

    /**
     * @brief Dereference access for single-object handles.
     * @throws invalid_resource_access If null or invalid under
     *         policy::exceptions.
     * @warning Undefined Behavior if null or invalid under
     *          policy::no_exceptions.
     */
    [[nodiscard]] std::add_lvalue_reference_t<element_type> operator*() const
        requires(!std::is_array_v<T> && !std::is_void_v<T>);

    /**
     * @brief Subscript element access for array handles (T[] and T[N]).
     * @param idx Zero-based element index.
     * @throws invalid_resource_access If null or invalid under
     *         policy::exceptions.
     * @warning Undefined Behavior if null or invalid under
     *          policy::no_exceptions.
     */
    [[nodiscard]] std::add_lvalue_reference_t<element_type>
    operator[](std::ptrdiff_t idx) const
        requires std::is_array_v<T>;

    /**
     * @brief Derives a .lock()-guarded locked_rc<T> sharing strong ownership.
     */
    [[nodiscard]] locked_rc<T> locked() const noexcept;

    /**
     * @brief Derives a non-owning weak_rc<T> observing the managed resource.
     */
    [[nodiscard]] weak_rc<T> weak() const noexcept;

    /**
     * @brief Pointer-based equality comparison across compatible handles.
     */
    template <class U>
        requires requires {
            typename std::common_type_t<element_type*,
                                        typename rc<U>::element_type*>;
        }
    [[nodiscard]] bool operator==(const rc<U>& rhs) const noexcept;

    /**
     * @brief Pointer-based three-way comparison across compatible handles.
     */
    template <class U>
        requires std::three_way_comparable_with<
            element_type*, typename rc<U>::element_type*>
    [[nodiscard]] auto operator<=>(const rc<U>& rhs) const noexcept;

    /**
     * @brief Compares whether get() == nullptr.
     */
    [[nodiscard]] bool operator==(std::nullptr_t) const noexcept;

    /**
     * @brief Three-way comparison against nullptr.
     */
    [[nodiscard]] auto operator<=>(std::nullptr_t) const noexcept;

private:
    rc(details::control_block* cb, element_type* ptr, policy p) noexcept;

    details::control_block* m_cb = nullptr;
    element_type* m_ptr = nullptr;
    policy m_policy = policy::no_exceptions;
};

} // namespace rc
```

### Behavioral Rules for `rc<T>` {#sec-rc-behavior}

* **`operator bool()` & `get()`:**

  * `get()` returns `m_ptr` if `m_cb != nullptr && m_cb->is_valid()`
    (`strong_count > 0` with acquire ordering; see
    [Section 8.1](#sec-control-block-base)), and `nullptr` otherwise.

  * `operator bool()` evaluates `m_ptr != nullptr && m_cb != nullptr && m_cb->is_valid()`,
    matching `get() != nullptr` even for null-aliased handles
    (`rc<T>(valid_handle, nullptr)`).

* **Copying / Converting / Aliasing `rc<U>`** $\rightarrow$ **`rc<T>`:**

  * Atomically increments `strong_count` only if `strong_count > 0` (`CAS` loop
    on `m_state`) and increments `m_cb_refs`.

  * If `strong_count == 0` (already invalidated by shutdown), the destination
    handle is initialized empty (`m_cb = nullptr`, `m_ptr = nullptr`,
    `m_policy = other.m_policy`). In the aliasing move constructor
    `rc(rc<U>&& r, element_type* ptr)`, if `r` was already invalidated by
    shutdown (`!m_cb->is_valid()`), `r`'s lingering `m_cb_ref` is released
    immediately so the destination starts cleanly empty.

* **`operator->()`, `operator*()`, and `operator[]()`:**

  * Under `policy::no_exceptions`: asserts
    `m_ptr != nullptr && m_cb != nullptr && m_cb->is_valid()` in debug builds
    and directly returns `m_ptr` / `*m_ptr` / `m_ptr[idx]` in release builds
    (zero atomic loads).

  * Under `policy::exceptions`: checks
    `m_ptr != nullptr && m_cb != nullptr && m_cb->is_valid()`; throws
    `rc::invalid_resource_access` if false (preventing null dereferences on
    both shut-down handles and null-aliased handles).

## `rc::locked_rc<T>` Specification {#sec-locked-rc-spec}

```c++
namespace rc {

/**
 * @brief Pre-access validity-gated handle extension of rc<T>.
 *
 * Participates in strong_count (keeping T alive during normal operation)
 * and never blocks registry shutdown. Calling .lock() atomically tests
 * validity and yields a temporary rc<T> if the registry has not shut down.
 *
 * @note locked_rc<T> is a lock-free pre-access validity gate; it does not
 *       serialize concurrent ~registry() execution on another thread. For
 *       cross-thread shutdown synchronization, compose with synchronized_rc<T>
 *       or a subsystem shutdown barrier.
 *
 * @tparam T Managed type: single object U, unbounded array U[], bounded
 *           array U[N], or type-erased void / const void.
 */
template <class T>
class locked_rc {
    static_assert(!std::is_reference_v<T>,
                  "locked_rc<T> cannot hold a reference type");
    static_assert(!std::is_function_v<T>,
                  "locked_rc<T> cannot hold a function type");

public:
    using element_type = std::remove_extent_t<T>;

    constexpr locked_rc() noexcept = default;
    constexpr locked_rc(std::nullptr_t) noexcept;

    /**
     * @brief Implicitly converts an rc<U> into a guarded locked_rc<T>.
     * @tparam U Source type satisfying details::compatible_pointer<U, T>.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc(const rc<U>& other) noexcept;

    locked_rc(const locked_rc& other) noexcept;
    locked_rc(locked_rc&& other) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc(const locked_rc<U>& other) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc(locked_rc<U>&& other) noexcept;

    constexpr ~locked_rc() noexcept;

    locked_rc& operator=(const locked_rc& rhs) noexcept;
    locked_rc& operator=(locked_rc&& rhs) noexcept;
    locked_rc& operator=(std::nullptr_t) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc& operator=(const rc<U>& rhs) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc& operator=(const locked_rc<U>& rhs) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc& operator=(locked_rc<U>&& rhs) noexcept;

    /**
     * @brief Releases ownership and resets this handle to empty.
     */
    constexpr void reset() noexcept;

    /**
     * @brief Swaps contents with @p other.
     */
    void swap(locked_rc& other) noexcept;

    /**
     * @brief Returns the invalid-access policy associated with this handle.
     */
    [[nodiscard]] policy get_policy() const noexcept;

    /**
     * @brief Checks whether the underlying resource is currently valid.
     * @warning Subject to TOCTOU races if another thread concurrently shuts
     *          down the registry; prefer `if (auto h = handle.lock())`.
     */
    [[nodiscard]] explicit operator bool() const noexcept;

    /**
     * @brief Obtains a temporary rc<T> if the resource is still valid.
     * @return Valid rc<T> if strong_count > 0; otherwise an empty rc<T>
     *         preserving m_policy.
     */
    [[nodiscard]] rc<T> lock() const noexcept;

    /**
     * @brief Derives a non-owning weak_rc<T> observing the managed resource.
     */
    [[nodiscard]] weak_rc<T> weak() const noexcept;

    /**
     * @brief Pointer-based equality comparison across compatible handles.
     */
    template <class U>
        requires requires {
            typename std::common_type_t<
                element_type*, typename locked_rc<U>::element_type*>;
        }
    [[nodiscard]] bool operator==(const locked_rc<U>& rhs) const noexcept;

    /**
     * @brief Pointer-based three-way comparison across compatible handles.
     */
    template <class U>
        requires std::three_way_comparable_with<
            element_type*, typename locked_rc<U>::element_type*>
    [[nodiscard]] auto operator<=>(const locked_rc<U>& rhs) const noexcept;

    /**
     * @brief Compares whether the underlying resource is empty or invalidated.
     */
    [[nodiscard]] bool operator==(std::nullptr_t) const noexcept;

    /**
     * @brief Three-way comparison against nullptr.
     */
    [[nodiscard]] auto operator<=>(std::nullptr_t) const noexcept;

private:
    details::control_block* m_cb = nullptr;
    element_type* m_ptr = nullptr;
    policy m_policy = policy::no_exceptions;
};

} // namespace rc
```

## Non-Owning Observer Handle (`rc::weak_rc<T>`) {#sec-weak-rc-spec}

`rc::weak_rc<T>` mirrors `std::weak_ptr<T>`:

* Increments **only `m_cb_refs`** (keeping the `control_block` metadata alive)
  and **never increments `strong_count`**.

* Does **not** prevent `T` from being destroyed when the last `rc<T>` /
  `locked_rc<T>` expires (`strong_count: 1 -> 0`) or when `~registry()` runs.

* Calling `.lock()` atomically executes `m_cb->try_add_strong()` (`CAS` loop
  requiring `strong_count > 0`), yielding a valid `rc<T>` if `T` is still alive
  or an empty `rc<T>` (preserving `m_policy`) if expired or shut down.

```c++
namespace rc {

/**
 * @brief Non-owning observer handle for registry-managed resources.
 *
 * Holds a control-block reference (m_cb_refs) without contributing to
 * strong_count. Does not keep the managed object alive when all rc<T> and
 * locked_rc<T> handles expire or when ~registry() shuts down.
 *
 * @tparam T Managed type: single object U, unbounded array U[], bounded
 *           array U[N], or type-erased void / const void.
 */
template <class T>
class weak_rc {
    static_assert(!std::is_reference_v<T>,
                  "weak_rc<T> cannot hold a reference type");
    static_assert(!std::is_function_v<T>,
                  "weak_rc<T> cannot hold a function type");

    template <class U>
    friend class weak_rc;

    template <class U>
    friend class rc;

    template <class U>
    friend class locked_rc;

public:
    using element_type = std::remove_extent_t<T>;

    constexpr weak_rc() noexcept = default;
    constexpr weak_rc(std::nullptr_t) noexcept;

    /**
     * @brief Constructs a weak_rc<T> observing the resource managed by @p r.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc(const rc<U>& r) noexcept;

    /**
     * @brief Constructs a weak_rc<T> observing the resource held by @p lr.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc(const locked_rc<U>& lr) noexcept;

    weak_rc(const weak_rc& other) noexcept;
    weak_rc(weak_rc&& other) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc(const weak_rc<U>& other) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc(weak_rc<U>&& other) noexcept;

    constexpr ~weak_rc() noexcept;

    weak_rc& operator=(const weak_rc& rhs) noexcept;
    weak_rc& operator=(weak_rc&& rhs) noexcept;
    weak_rc& operator=(std::nullptr_t) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc& operator=(const rc<U>& rhs) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc& operator=(const locked_rc<U>& rhs) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc& operator=(const weak_rc<U>& rhs) noexcept;

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc& operator=(weak_rc<U>&& rhs) noexcept;

    /**
     * @brief Releases this observer's control-block reference.
     */
    constexpr void reset() noexcept;

    /**
     * @brief Swaps contents with @p other.
     */
    void swap(weak_rc& other) noexcept;

    /**
     * @brief Returns the invalid-access policy propagated when locking.
     */
    [[nodiscard]] policy get_policy() const noexcept;

    /**
     * @brief Returns the current number of strong handles (rc<T> and
     *        locked_rc<T>) managing the resource, or 0 if expired/shut down.
     */
    [[nodiscard]] std::size_t use_count() const noexcept;

    /**
     * @brief Returns true if the observed resource has expired or been
     *        invalidated by registry shutdown.
     */
    [[nodiscard]] bool expired() const noexcept;

    /**
     * @brief Atomically promotes this observer to a strong rc<T> if the
     *        resource is still valid (strong_count > 0).
     * @return Valid rc<T> if alive; otherwise an empty rc<T> preserving m_policy.
     */
    [[nodiscard]] rc<T> lock() const noexcept;

    /**
     * @brief Owner-based ordering comparison against weak_rc<U>, rc<U>, or
     *        locked_rc<U> for associative container keys (std::owner_less).
     */
    template <class U>
    [[nodiscard]] bool owner_before(const weak_rc<U>& other) const noexcept;

    template <class U>
    [[nodiscard]] bool owner_before(const rc<U>& other) const noexcept;

    template <class U>
    [[nodiscard]] bool owner_before(const locked_rc<U>& other) const noexcept;

private:
    details::control_block* m_cb = nullptr;
    element_type* m_ptr = nullptr;
    policy m_policy = policy::no_exceptions;
};

} // namespace rc
```

## Pointer Cast Utilities (`rc::*_pointer_cast`) {#sec-pointer-casts}

Mirrors the standard C++ `std::shared_ptr` cast family
(`[util.smartptr.shared.cast]`) using `rc<T>`'s public aliasing constructors—with
**zero private member access** and **zero `friend` declarations** required:

* **`rc::static_pointer_cast<T>(r)`:** Performs
  `static_cast<typename rc<T>::element_type*>(r.get())` (supports downcast from
  base to derived, `void*` recovery, and array element casts when valid).

* **`rc::dynamic_pointer_cast<T>(r)`:** Performs a runtime
  `dynamic_cast<typename rc<T>::element_type*>(r.get())` on single-object
  handles where `U` is polymorphic and
  `dynamic_cast<typename rc<T>::element_type*>(p)` is well-formed
  (SFINAE-friendly).

* **`rc::const_pointer_cast<T>(r)`:** Performs
  `const_cast<typename rc<T>::element_type*>(r.get())` to add or remove
  `const`/`volatile` qualification on the element pointer.

* **`rc::reinterpret_pointer_cast<T>(r)`:** Performs
  `reinterpret_cast<typename rc<T>::element_type*>(r.get())` for low-level type
  reinterpretation while keeping the original `control_block` alive.

**Shared Ownership & Policy Rules across All Four Casts:**

* **Lvalue Overload (`const rc<U>&`):** Constructs `rc<T>(r, casted_ptr)` via
  the aliasing copy constructor, atomically incrementing `strong_count` (and
  `m_cb_refs`) and preserving `r`'s policy.

* **Rvalue Overload (`rc<U>&&`):** Constructs `rc<T>(std::move(r), casted_ptr)`
  via the aliasing move constructor, transferring `(m_cb, m_policy)` into
  `rc<T>` with **zero atomic reference-count traffic** and resetting `r` to
  empty.

* **On Empty / Shut-Down Source Handle or `dynamic_cast` Mismatch:** Returns
  `rc<T>(r, nullptr)` (constructing a truly empty `rc<T>` with `m_cb = nullptr`,
  `m_ptr = nullptr` while copying `r.m_policy` via the public aliasing
  constructor) without modifying `strong_count` or retaining an accidental
  reference to `r`'s control block. For `dynamic_pointer_cast(rc<U>&& r)` when
  `r` is valid (`r.get() != nullptr`) but `dynamic_cast` returns `nullptr`, `r`
  is left **unmodified** (retaining ownership).

```c++
namespace rc {

/**
 * @brief Performs a static_cast on the managed pointer of a const rc<U>&.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 static_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> static_pointer_cast(const rc<U>& r) noexcept;

/**
 * @brief Move-enabled static_pointer_cast transferring ownership without
 *        atomic reference-count churn.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 static_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> static_pointer_cast(rc<U>&& r) noexcept;

/**
 * @brief Performs a polymorphic dynamic_cast on a single-object rc<U> handle.
 */
template <class T, class U>
    requires (!std::is_array_v<T>) && (!std::is_array_v<U>) &&
             (!std::is_void_v<T>) && (!std::is_void_v<U>) &&
             (!std::is_reference_v<T>) && (!std::is_reference_v<U>) &&
             std::is_polymorphic_v<U> &&
             requires(typename rc<U>::element_type* p) {
                 dynamic_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> dynamic_pointer_cast(const rc<U>& r) noexcept;

/**
 * @brief Move-enabled polymorphic dynamic_cast on a single-object rc<U> handle.
 *        Leaves @p r untouched if @p r is valid and dynamic_cast fails.
 */
template <class T, class U>
    requires (!std::is_array_v<T>) && (!std::is_array_v<U>) &&
             (!std::is_void_v<T>) && (!std::is_void_v<U>) &&
             (!std::is_reference_v<T>) && (!std::is_reference_v<U>) &&
             std::is_polymorphic_v<U> &&
             requires(typename rc<U>::element_type* p) {
                 dynamic_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> dynamic_pointer_cast(rc<U>&& r) noexcept;

/**
 * @brief Performs a const_cast on the managed pointer of a const rc<U>&.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 const_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> const_pointer_cast(const rc<U>& r) noexcept;

/**
 * @brief Move-enabled const_pointer_cast transferring ownership without
 *        atomic reference-count churn.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 const_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> const_pointer_cast(rc<U>&& r) noexcept;

/**
 * @brief Performs a reinterpret_cast on the managed pointer of a const rc<U>&.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 reinterpret_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> reinterpret_pointer_cast(const rc<U>& r) noexcept;

/**
 * @brief Move-enabled reinterpret_pointer_cast transferring ownership without
 *        atomic reference-count churn.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 reinterpret_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> reinterpret_pointer_cast(rc<U>&& r) noexcept;

} // namespace rc
```

## Intrusive Self-Handle Mixin (`rc::enable_rc_from_this<T>`) {#sec-enable-rc-from-this}

Mirrors `std::enable_shared_from_this<T>` (`[util.smartptr.enab]`):

* Allows an object of type `T` (publicly and unambiguously inheriting from
  `rc::enable_rc_from_this<U>`, including when `T` is a `Derived` class and `U`
  is a polymorphic `Base` class) managed by `rc::registry` (via `make_rc<T>` or
  `adopt_rc<T>`) to safely obtain `rc<T>`, `rc<const T>`, `weak_rc<T>`, or
  `weak_rc<const T>` instances referencing `*this`.

* **Copy & Move Invariance:** Copy-constructing, move-constructing,
  copy-assigning, or move-assigning a user class `T` deriving from
  `enable_rc_from_this<T>` intentionally leaves `m_weak_this` untouched so each
  managed instance retains its own control-block binding.

* **`const`-Qualified Resource Binding (`make_rc<const T>` / `adopt_rc<const T>`):**
  When `T` is `const Derived` and `U` is `Base`, `base->m_weak_this` has type
  `weak_rc<Base>` (non-`const` `U`). Inside `enable_rc_from_this_access::bind`,
  `base->m_weak_this` is initialized via
  `const_pointer_cast<std::remove_cv_t<T>>(handle)` so `make_rc<const Derived>()`
  and `adopt_rc<const Derived>()` bind cleanly while external callers still
  only receive `rc<const Derived>` / `rc<const Base>`.

* **SFINAE-Safe Base-Class & Ambiguity Detection:** `registry::register_block<T>()`
  filters eligible types at compile time via a non-templated marker base
  (`details::enable_rc_from_this_base`) and dispatches through
  `details::enable_rc_from_this_access::bind(...)`. When inheritance is private,
  protected, or ambiguous (when a class inherits from two distinct
  `enable_rc_from_this<U>` subobjects, e.g. sibling bases
  `struct Ambiguous : LeftSelfAware, RightSelfAware`, making
  `Source::rc_from_this_type` ambiguous in C++ name lookup), the ellipsis
  overload `bind(...)` is selected via SFINAE as a safe no-op without a hard
  compile error.

* **Unregistered / Post-Shutdown Behavior:** Calling `weak_from_this()` before
  registration or after `~registry()` shutdown returns an empty/expired
  `weak_rc<T>`; calling `rc_from_this()` unconditionally throws `rc::bad_weak_rc`
  (matching `std::enable_shared_from_this::shared_from_this()`, because before
  `register_block` binds `m_weak_this`, `m_weak_this.get_policy()` defaults to
  `policy::no_exceptions` and could not reflect a `policy::exceptions` registry
  inside `T::T(...)`).

```c++
namespace rc {

namespace details {

/**
 * @brief Non-templated marker base enabling fast compile-time filtering for
 *        enable_rc_from_this<T> detection inside registry::register_block.
 */
struct enable_rc_from_this_base {};

/**
 * @brief Friend helper deducing unambiguous, public enable_rc_from_this<U>
 *        base subobjects with a SFINAE ellipsis fallback for private or
 *        ambiguous inheritance.
 */
struct enable_rc_from_this_access {
    template <class T, class Source>
        requires requires(Source* s) {
            static_cast<const enable_rc_from_this<
                typename Source::rc_from_this_type>*>(s);
        }
    static void bind(const rc<T>& handle, Source* ptr) noexcept;

    static void bind(...) noexcept;
};

} // namespace details

/**
 * @brief Mixin base class allowing an object managed by rc::registry to
 *        obtain rc<T> and weak_rc<T> handles to itself.
 *
 * @tparam T Derived or base class type (CRTP), which must inherit publicly and
 *           unambiguously from enable_rc_from_this<T>.
 */
template <class T>
class enable_rc_from_this : private details::enable_rc_from_this_base {
public:
    using rc_from_this_type = T;

protected:
    constexpr enable_rc_from_this() noexcept = default;
    constexpr enable_rc_from_this(const enable_rc_from_this&) noexcept;
    constexpr enable_rc_from_this(enable_rc_from_this&&) noexcept;
    constexpr enable_rc_from_this&
    operator=(const enable_rc_from_this&) noexcept;
    constexpr enable_rc_from_this&
    operator=(enable_rc_from_this&&) noexcept;
    ~enable_rc_from_this() = default;

public:
    /**
     * @brief Returns a strong rc<T> sharing ownership of *this.
     * @throws bad_weak_rc Unconditionally if *this is not managed by an
     *                     active rc<T> (e.g., stack-allocated, inside
     *                     constructor/destructor, or after ~registry()).
     */
    [[nodiscard]] rc<T> rc_from_this();

    /**
     * @brief Returns a strong rc<const T> sharing ownership of *this.
     * @throws bad_weak_rc Unconditionally if *this is not managed by an
     *                     active rc<T>.
     */
    [[nodiscard]] rc<const T> rc_from_this() const;

    /**
     * @brief Returns a non-owning weak_rc<T> observing *this.
     */
    [[nodiscard]] weak_rc<T> weak_from_this() noexcept;

    /**
     * @brief Returns a non-owning weak_rc<const T> observing *this.
     */
    [[nodiscard]] weak_rc<const T> weak_from_this() const noexcept;

private:
    friend struct details::enable_rc_from_this_access;
    friend class registry;

    mutable weak_rc<T> m_weak_this{};
};

} // namespace rc
```

**Control-Block Lifetime Invariant During Destruction:**
When `T` is destroyed inside `destroy_resource()` (either during normal
expiration `1 -> 0` or during `~registry()` shutdown), `T::~T()` invokes
`~enable_rc_from_this<U>()`, which calls `m_weak_this.reset()` $\rightarrow$
`cb->release_cb_ref()`. Because `release_strong()` and `~registry()` both
retain their own `m_cb_ref` until *after* `destroy_resource()` finishes, `cb` is
guaranteed to remain valid throughout `m_weak_this` destruction. Implementations
must never call `release_cb_ref()` before `destroy_resource()`.

## Comparisons & Hashing (`std::hash`) {#sec-comparisons-hashing}

* `operator==` and `operator<=>` on `rc<T>` and `locked_rc<T>` compare the
  underlying `element_type*` pointers (`get()`), matching `std::shared_ptr`
  semantics and allowing heterogeneous comparisons (e.g., `rc<derived> == rc<base>`,
  `rc<void> == rc<int>`, `rc<int[4]> == rc<int[]>`).

* `weak_rc<T>` omits `operator==` (avoiding expired handle equivalence pitfalls)
  and provides `owner_before` comparing `m_cb` pointers via
  `std::less<details::control_block*>{}` for associative containers.

* `std::hash<rc::rc<T>>` and `std::hash<rc::locked_rc<T>>` specialize
  `std::hash` by hashing `handle.get()` via
  `std::hash<typename Handle::element_type*>{}`.

## `rc::registry` Specification {#sec-registry-spec}

```c++
namespace rc {

/**
 * @brief Central coordinator for intrusive reference-counted resources.
 *
 * Tracks active control blocks in a contiguous vector with O(1) swap-and-pop
 * unregistration and performs immediate, strictly non-blocking invalidation
 * and resource destruction upon destruction (~registry()).
 */
class registry {
public:
    /**
     * @brief Constructs a registry with the specified invalid-access policy.
     */
    explicit registry(policy p = policy::no_exceptions) noexcept;

    /**
     * @brief Immediately invalidates all active handles and destroys
     *        remaining resources without blocking.
     */
    ~registry() noexcept;

    registry(const registry&) = delete;
    registry& operator=(const registry&) = delete;
    registry(registry&&) = delete;
    registry& operator=(registry&&) = delete;

    /**
     * @brief Returns the policy configured for this registry.
     */
    [[nodiscard]] policy get_policy() const noexcept;

    /**
     * @brief Constructs a single object T in-place alongside its control
     *        block.
     * @tparam T Non-array, non-void, non-reference type.
     * @param args Arguments forwarded to T::T(Args...).
     * @return Valid rc<T>, or empty rc<T> (or throws) if shutting down.
     */
    template <class T, class... Args>
        requires(!std::is_array_v<T>) && (!std::is_reference_v<T>) &&
                (!std::is_void_v<T>) && std::constructible_from<T, Args...> &&
                std::destructible<T>
    [[nodiscard]] rc<T> make_rc(Args&&... args);

    /**
     * @brief Constructs an unbounded array T[] of @p count default-initialized
     *        elements in a single allocation.
     */
    template <class T>
        requires std::is_unbounded_array_v<T> &&
                 std::default_initializable<std::remove_extent_t<T>> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> make_rc(std::size_t count);

    /**
     * @brief Constructs an unbounded array T[] of @p count elements copy-
     *        initialized from @p value in a single allocation.
     */
    template <class T>
        requires std::is_unbounded_array_v<T> &&
                 std::copy_constructible<std::remove_extent_t<T>> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> make_rc(std::size_t count,
                                const std::remove_extent_t<T>& value);

    /**
     * @brief Constructs a bounded array T[N] of N default-initialized
     *        elements in a single allocation.
     */
    template <class T>
        requires std::is_bounded_array_v<T> &&
                 std::default_initializable<std::remove_extent_t<T>> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> make_rc();

    /**
     * @brief Constructs a bounded array T[N] of N elements copy-initialized
     *        from @p value in a single allocation.
     */
    template <class T>
        requires std::is_bounded_array_v<T> &&
                 std::copy_constructible<std::remove_extent_t<T>> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> make_rc(const std::remove_extent_t<T>& value);

    /**
     * @brief Adopts ownership of an existing single object allocated via new.
     * @pre If T is polymorphic and non-final, T must have a virtual destructor.
     */
    template <class T>
        requires(!std::is_array_v<T>) && (!std::is_void_v<T>) &&
                (!std::is_function_v<T>) &&
                (!std::is_polymorphic_v<T> ||
                 std::has_virtual_destructor_v<T> || std::is_final_v<T>) &&
                std::destructible<T>
    [[nodiscard]] rc<T> adopt_rc(T* ptr);

    /**
     * @brief Adopts ownership of an existing array allocated via new[].
     */
    template <class T>
        requires std::is_unbounded_array_v<T> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> adopt_rc(std::remove_extent_t<T>* ptr);

private:
    friend class details::control_block;

    /**
     * @brief Atomically inserts @p cb into m_blocks if not shutting down, or
     *        destroys @p cb and reports shutdown otherwise.
     */
    [[nodiscard]] details::control_block*
    insert_or_destroy(details::control_block* cb);

    /**
     * @brief Registers @p cb with the registry, wraps it in an rc<T>, and
     *        binds enable_rc_from_this if @p T derives from it.
     */
    template <class T>
    [[nodiscard]] rc<T> register_block(details::control_block* cb,
                                       std::remove_extent_t<T>* ptr);

    /**
     * @brief Unregisters @p cb on normal 1 -> 0 expiration or notifies
     *        ~registry() if shutdown already detached @p cb.
     */
    void unregister(details::control_block* cb) noexcept;

    policy m_policy;
    std::mutex m_mutex;
    std::condition_variable m_unregister_cv;
    std::vector<details::control_block*> m_blocks;
    std::size_t m_pending_unregisters = 0;
    bool m_shutting_down = false;
};

} // namespace rc
```

# Array Specializations (`rc::rc<T[]>` and `rc::rc<T[N]>`) {#sec-array-specializations}

## Design Overview {#sec-array-overview}

Rather than defining separate partial class specializations for `rc<T[]>` and
`rc<T[N]>`, `rc<T>`, `locked_rc<T>`, and `weak_rc<T>` (see
[Section 5](#sec-handle-types)) use a single primary class template
parameterized by `using element_type = std::remove_extent_t<T>;` combined with
C++20 `requires` clauses:

* **Single Object (`rc<Texture>`):** `element_type` is `Texture`; exposes
  `operator->()` and `operator*()`.

* **Unbounded Array (`rc<Texture[]>`):** `element_type` is `Texture`; exposes
  `operator[](std::ptrdiff_t idx)` and omits `operator->()` / `operator*()`.

* **Bounded Array (`rc<Texture[4]>`):** `element_type` is `Texture`; exposes
  `operator[](std::ptrdiff_t idx)` and omits `operator->()` / `operator*()`.

* **Type-Erased Handle (`rc<void>` / `rc<const void>`):** `element_type` is
  `void` / `const void`; omits `operator->()`, `operator*()`, and
  `operator[]()`, exposing `get()`.

## Array Pointer-Compatibility Rules (`compatible_pointer<U, T>`) {#sec-array-conversions}

Matching C++20 `std::shared_ptr` (`[util.smartptr.shared]`, formalized in
[Section 7](#sec-concepts-traits)):

* `rc<T[]>` $\rightarrow$ `rc<const T[]>` (adds `const` qualification)

* `rc<T[N]>` $\rightarrow$ `rc<const T[N]>` (adds `const` qualification)

* `rc<T[N]>` $\rightarrow$ `rc<T[]>` and `rc<T[N]>` $\rightarrow$
  `rc<const T[]>` (bounded-to-unbounded array conversion)

* `rc<T[]>` / `rc<T[N]>` $\rightarrow$ `rc<void>` and `rc<const void>`
  (type-erased array retention)

* `rc<Derived[]>` $\rightarrow$ `rc<Base[]>` is **rejected at compile time**
  (`sizeof(Derived) != sizeof(Base)` would cause Undefined Behavior on pointer
  arithmetic).

* `rc<T[]>` $\rightarrow$ `rc<T>` is **rejected at compile time** (prevents
  accidental decay from array to single object).

## In-Place Array Allocation & Rollback Safety {#sec-array-allocation}

* **`array_in_place_control_block<Element>`:** Allocates the control block
  header and `count` elements in a single over-aligned allocation
  (`std::max(alignof(array_in_place_control_block<Element>), alignof(Element))`).

  * Constructs elements sequentially (`0 .. count - 1`) into
    `const_cast<std::remove_cv_t<Element>*>(m_data)` so
    `make_rc<const int[]>(count)` and `make_rc<const int[N]>()` work cleanly
    without Undefined Behavior.

  * If constructing element `i` throws an exception, elements `i - 1 .. 0` are
    immediately destroyed in reverse order and the raw storage is freed before
    rethrowing—leaving `m_registry` untouched.

  * On destruction (`destroy_resource() noexcept`), elements `count - 1 .. 0`
    are destroyed in reverse order via `std::destroy_n`.

* **`array_pointer_control_block<Element>`:** Used by `adopt_rc<T[]>(ptr)`
  (see [Section 5.7](#sec-registry-spec)); `destroy_resource() noexcept`
  invokes `delete[] m_ptr` while `~array_pointer_control_block()` is trivial
  (preventing double-deletion).

# C++20/23 Concepts & Type Traits {#sec-concepts-traits}

```c++
namespace rc::details {

/**
 * @brief Pointer-compatibility concept mirroring C++20 std::shared_ptr
 *        [util.smartptr.shared].
 *
 * - If T is (cv) void and U is not a function: std::remove_extent_t<U>* -> T*
 *   (enables rc<U> and rc<U[]> / rc<U[N]> -> rc<void> / rc<const void>).
 * - If neither U nor T is an array: U* -> T*.
 * - If either U or T is an array:   U(*) -> T(*)
 *   (enables T[] -> const T[], T[N] -> const T[N], T[N] -> T[],
 *    and rejects Derived[] -> Base[] and T[] -> T).
 */
template <class U, class T>
concept compatible_pointer =
    (std::is_void_v<T> && !std::is_function_v<U> &&
     std::convertible_to<std::remove_extent_t<U>*, T*>) ||
    (!std::is_array_v<U> && !std::is_array_v<T> &&
     std::convertible_to<U*, T*>) ||
    ((std::is_array_v<U> || std::is_array_v<T>) &&
     std::convertible_to<U(*), T(*)>);

/**
 * @brief Constrains handle types eligible for rc::*_pointer_cast.
 */
template <class T, class U>
concept castable_handle_types =
    (!std::is_reference_v<T>) && (!std::is_reference_v<U>) &&
    (!std::is_function_v<T>) && (!std::is_function_v<U>);

} // namespace rc::details
```

# Control Block Internals & Concurrency Protocol {#sec-control-block}

## Control Block Base (`rc::details::control_block`) {#sec-control-block-base}

```c++
namespace rc::details {

/**
 * @brief Type-erased, lock-free control block managing resource and block
 *        lifetimes.
 */
class control_block {
public:
    static constexpr uint64_t policy_mask = 1ULL;
    static constexpr uint64_t strong_shift = 1ULL;
    static constexpr uint64_t strong_one = (1ULL << strong_shift);
    static constexpr std::size_t invalid_index = static_cast<std::size_t>(-1);

    /**
     * @brief Constructs a control block with initial strong_count = 1 and
     *        m_cb_refs = 2 (1 for registry::m_blocks, 1 for initial rc<T>).
     */
    control_block(registry* reg, policy p) noexcept;

    virtual ~control_block() = default;

    /**
     * @brief Destroys the managed resource (T::~T() or delete / delete[]).
     * @note Strictly decoupled from operator delete(this) to prevent
     *       double-destruction.
     */
    virtual void destroy_resource() noexcept = 0;

    /**
     * @brief Returns true if strong_count > 0 (acquire ordering).
     */
    [[nodiscard]] bool is_valid() const noexcept;

    /**
     * @brief Returns the current strong_count (0 if expired or shut down).
     */
    [[nodiscard]] std::size_t strong_count() const noexcept;

    /**
     * @brief Atomically increments m_cb_refs for weak_rc<T> observers.
     */
    void add_cb_ref() noexcept;

    /**
     * @brief Atomically increments strong_count (if > 0) and m_cb_refs.
     * @return True if strong_count was non-zero and incremented; false if
     *         invalidated.
     */
    [[nodiscard]] bool try_add_strong() noexcept;

    /**
     * @brief Decrements strong_count via CAS (never underflowing 0); if this
     *        thread transitions 1 -> 0, unregisters from m_registry and calls
     *        destroy_resource().
     */
    void release_strong() noexcept;

    /**
     * @brief Decrements m_cb_refs and deletes this control_block when it
     *        reaches 0.
     */
    void release_cb_ref() noexcept;

    std::atomic<uint64_t> m_state;
    std::atomic<uint32_t> m_cb_refs;
    std::size_t m_registry_index = invalid_index;
    bool m_detached_by_shutdown = false;
    registry* m_registry;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "64-bit packed m_state must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "32-bit m_cb_refs must be lock-free");

} // namespace rc::details
```

## Normal Handle Release (`control_block::release_strong()`) {#sec-release-strong}

1. Atomically decrements `strong_count` by `1` using a `CAS` loop on `m_state`
   that exits immediately without modifying `m_state` if `(cur >> strong_shift) == 0` (preventing underflow when `~registry()` has already zeroed
   `strong_count`; see [Section 8.3](#sec-shutdown)).

2. **If `strong_count == 0` already (invalidated by `~registry()`):** Simply
   calls `release_cb_ref()` and returns.

3. **If previous `strong_count > 1`:** Another handle (or `~registry()`) still
   owns the resource; this thread simply calls `release_cb_ref()` and returns.

4. **If previous `strong_count == 1` (this thread transitioned `1 -> 0`):**

   * Retains its own `m_cb_refs` across steps (a)–(b) so `this` cannot be freed
     while `unregister()` or `destroy_resource()` executes (and while any
     `enable_rc_from_this` `m_weak_this` member destroys its `weak_rc`).

   * **(a)** Calls `m_registry->unregister(this)`:

     * Acquires `std::lock_guard lock(m_mutex)`.

     * If `!m_shutting_down && cb->m_registry_index != invalid_index`: performs
       an $O(1)$ swap-and-pop removal from `m_blocks` while updating the swapped
       tail block's `m_registry_index`, resets `cb->m_registry_index = invalid_index`,
       and drops the registry's `m_cb_ref` outside `m_mutex`.

     * Else if `cb->m_detached_by_shutdown`: clears `cb->m_detached_by_shutdown = false`,
       decrements `m_pending_unregisters`, and calls
       `m_unregister_cv.notify_one()` while holding `m_mutex` when
       `m_pending_unregisters == 0`.

   * **(b)** Calls `destroy_resource()` (outside `m_mutex`).

   * **(c)** Calls `release_cb_ref()` to drop the handle's own control-block
     reference.

## Strictly Non-Blocking Immediate Shutdown (`registry::~registry()`) {#sec-shutdown}

`~registry()` implements **immediate resource destruction** (Choice B): it
**never** waits on active handles and guarantees every remaining `T` is
destroyed before `~registry()` returns, preventing zombie resources whose
underlying subsystem is torn down immediately after `~registry()`:

1. **Snapshot & Reserve Pending Unregister Count (Under `m_mutex`):**

   * Acquires `std::lock_guard lock(m_mutex)`.

   * Sets `m_shutting_down = true`.

   * Swaps `m_blocks` into a local `snapshot` vector (`snapshot.swap(m_blocks)`).

   * Marks every `cb` in `snapshot` with `cb->m_registry_index = control_block::invalid_index`
     and `cb->m_detached_by_shutdown = true`, and sets
     `m_pending_unregisters = snapshot.size()`. Because `m_mutex` serializes
     `unregister()` with this critical section, every block present in
     `snapshot` is guaranteed to pass through `unregister()` (or Case A below)
     exactly once.

   * Releases `m_mutex`.

2. **Immediate Invalidation & Destruction (Outside `m_mutex`):**

   * Iterates sequentially over the contiguous `snapshot` vector; for each `cb`:

   * Atomically clears `strong_count` while preserving the policy bit:
     `uint64_t prev = cb->m_state.fetch_and(control_block::policy_mask, std::memory_order_acq_rel);`

   * **Case A (`(prev >> strong_shift) > 0`):** `~registry()` won invalidation
     (`N -> 0`). Every existing `rc<T>`, `locked_rc<T>`, and `weak_rc<T>` now
     sees `strong_count == 0` (invalidated/expired). `~registry()` clears
     `cb->m_detached_by_shutdown = false` and decrements
     `--m_pending_unregisters` under `m_mutex`, immediately calls
     `cb->destroy_resource()` (with zero locks held and zero waiting), and
     drops the registry's `cb->release_cb_ref()`.

   * **Case B (`(prev >> strong_shift) == 0`):** A handle thread already won
     `1 -> 0` just before `snapshot.swap(...)` and has not yet completed
     `unregister(cb)`. `~registry()` drops the registry's `cb->release_cb_ref()`
     (leaving `release_strong()`'s own `m_cb_ref` keeping `cb` alive) and
     continues processing the remaining blocks in `snapshot`.

3. **Bounded Condition-Variable Drain (`m_unregister_cv`):**

   * After processing all blocks in `snapshot`, `~registry()` acquires
     `std::unique_lock lock(m_mutex)` and waits via
     `m_unregister_cv.wait(lock, [this] { return m_pending_unregisters == 0; })`
     until every Case B worker thread has cleared its `m_detached_by_shutdown`
     flag and decremented `m_pending_unregisters`. Because `notify_one()` is
     invoked while holding `m_mutex` and `control_block` is never accessed after
     `unregister()` returns, this handshake is Valgrind-safe and free of
     notification lifetime races.

### Why `~registry()` Destroys Immediately (No `pin_count` Deferral) {#sec-immediate-destruction-rationale}

* **No Zombie Hardware/Subsystem Resources:** In GPU, audio, or OS-handle
  subsystems, destroying `rc::registry` immediately precedes tearing down the
  backing device/context. Deferring `T::~T()` until a worker handle leaves
  scope would leave `T` alive as a zombie referencing a dead device.

* **No Single-Threaded Self-Deadlock:** Because `~registry()` never blocks on
  live stack handles, patterns such as
  `if (auto active = guarded.lock()) { delete registry; }` execute cleanly
  without deadlocking the calling thread.

# Orthogonal Locking Strategy for Concurrent Shutdown (`rc::synchronized_rc<T>`) {#sec-synchronized-rc}

## Why Cross-Thread Synchronization Is Orthogonal {#sec-why-orthogonal}

Because `~registry()` destroys `T` immediately without blocking (see
[Section 8.3](#sec-shutdown)), `locked_rc<T>` acts as a **pre-access validity
gate**:

* It prevents dereferencing a handle that was **already invalidated** before
  `.lock()` was called.

* It does **not** hold a cross-thread lock preventing another thread from
  running `~registry()` *while* `if (auto active = guarded.lock())` is midway
  through executing `active->method()`.

Embedding a mutex inside every `control_block` or `rc<T>` would penalize all
single-threaded and externally-synchronized code paths. Instead, cross-thread
shutdown serialization is provided as an **opt-in, orthogonal composition layer**
(`rc::synchronized_rc<T>`) or subsystem-level shutdown gate.

## `rc::synchronized_rc<T, Mutex>` Specification {#sec-synchronized-rc-spec}

`rc::synchronized_rc<T, Mutex>` pairs a `locked_rc<T>` (see
[Section 5.2](#sec-locked-rc-spec)) with a shared reader/writer mutex
(`std::shared_mutex` by default) owned by the subsystem or registry
coordinator:

* **Worker Threads (Shared Reader Lock):** Acquire a `std::shared_lock` on the
  subsystem's shutdown mutex, call `guarded.lock()`, and execute `active->...`
  while holding the shared lock. Multiple worker threads run concurrently with
  zero contention.

* **Shutdown Coordinator (Exclusive Writer Lock):** Before destroying
  `rc::registry` (and its backing subsystem), the shutdown thread acquires a
  `std::unique_lock` on the same shutdown mutex, waiting for any in-flight
  `with()` scopes to finish, and then destroys `rc::registry` cleanly.

```c++
namespace rc {

/**
 * @brief Orthogonal synchronized handle composing locked_rc<T> with an
 *        external reader/writer shutdown mutex.
 *
 * Worker threads acquire a shared lock while executing a scoped callable on the
 * locked resource, while the registry owner acquires an exclusive lock before
 * invoking ~registry().
 *
 * @tparam T Managed resource type.
 * @tparam Mutex Shared-mutex type (defaults to std::shared_mutex).
 */
template <class T, class Mutex = std::shared_mutex>
class synchronized_rc {
public:
    using element_type = std::remove_extent_t<T>;

    synchronized_rc() noexcept = default;

    /**
     * @brief Binds a guarded handle to an external shutdown mutex.
     * @param handle Guarded handle (implicitly accepts rc<U> or locked_rc<U>).
     * @param mtx Reference to the subsystem's shutdown mutex (must outlive
     *            calls to with()).
     */
    synchronized_rc(locked_rc<T> handle, Mutex& mtx) noexcept;

    /**
     * @brief Executes @p fn(element_type&) under a shared lock if the
     *        resource is still valid.
     *
     * Serializes against exclusive shutdown locks on @p m_mutex while allowing
     * concurrent reader execution across worker threads.
     *
     * @tparam Fn Callable invocable with element_type& (for non-void T).
     * @return True if the resource was valid and @p fn was invoked; false if
     *         empty or already shut down.
     */
    template <class Fn>
        requires(!std::is_void_v<T>) && std::invocable<Fn, element_type&>
    bool with(Fn&& fn) const;

    /**
     * @brief Returns the underlying locked_rc<T> handle.
     */
    [[nodiscard]] const locked_rc<T>& underlying() const noexcept;

    /**
     * @brief Returns a non-owning weak_rc<T> observing the underlying resource.
     */
    [[nodiscard]] weak_rc<T> weak() const noexcept;

private:
    locked_rc<T> m_handle{};
    Mutex* m_mutex = nullptr;
};

} // namespace rc
```

## Two-Tier Concurrency Guidance {#sec-concurrency-guidance}

1. **Single-Threaded or Quiescent-Shutdown Subsystems:** Use `rc::rc<T>`,
   `rc::locked_rc<T>`, and `rc::weak_rc<T>` directly. Join worker threads (or
   stop task queues) before destroying `rc::registry`; `locked_rc<T>::lock()` and
   `weak_rc<T>::lock()` safely guard against handles lingering in data
   structures after shutdown.

2. **Asynchronous / Uncoordinated Multi-Threaded Shutdown:** Wrap worker
   handles in `rc::synchronized_rc<T>` sharing a subsystem `std::shared_mutex`,
   and acquire `std::unique_lock` around `registry` destruction:

   ```c++
   std::shared_mutex shutdown_mtx;
   auto reg = std::make_unique<rc::registry>(rc::policy::exceptions);
   rc::synchronized_rc<texture> worker_tex{reg->make_rc<texture>("albedo.png"),
                                           shutdown_mtx};

   // Worker thread: concurrent readers run without blocking each other
   worker_tex.with([](texture& tex) {
       tex.bind(0);
   });

   // Shutdown thread: drains in-flight with() scopes, then tears down
   // immediately
   {
       std::unique_lock shutdown_lock(shutdown_mtx);
       reg.reset(); // ~registry() invalidates & destroys all resources
                    // immediately
   }
   ```

## Thread-Safety Contract for `registry` Destruction (`~registry()`) {#sec-registry-destruction-contract}

* `~registry()` safely serializes against concurrent handle releases
  (`rc<T>::~rc()`, `locked_rc<T>::~locked_rc()`, `weak_rc<T>::~weak_rc()`,
  `reset()`, and `unregister()`) via `m_mutex`, `m_pending_unregisters`, and
  `m_unregister_cv`.

* Concurrent calls to `make_rc()` or `adopt_rc()` are safely serialized against
  `~registry()` **only while the caller guarantees that `~registry()` does not
  complete and destroy `m_mutex` out from under active factory callers**—for
  example, by joining worker threads prior to destroying `registry` or by
  coordinating registry lifetime under a shared reader/writer lock
  (`std::shared_lock` for `make_rc`/`adopt_rc`, `std::unique_lock` for
  `reg.reset()`).

# Factory & Adoption Lifecycle (`make_rc` / `adopt_rc`) {#sec-factory-lifecycle}

1. **Allocate & Construct Outside `m_mutex`:**

   * `make_rc` (see [Section 5.7](#sec-registry-spec)) allocates
     `in_place_control_block<T>` (or `array_in_place_control_block<Element>`,
     see [Section 6.3](#sec-array-allocation)) and constructs `T` (or
     `T[count]`) before acquiring `m_mutex`. User constructors can freely call
     back into `registry` without deadlocking.

   * `adopt_rc` wraps `ptr` in `pointer_control_block<T>` (or
     `array_pointer_control_block<Element>`). If `ptr == nullptr`, `adopt_rc`
     immediately returns an empty `rc<T>` preserving `m_policy` without
     allocating a control block. Otherwise, if allocating the control block
     throws `std::bad_alloc`, `adopt_rc` deletes `ptr` (`delete ptr` /
     `delete[] ptr`) before rethrowing so `ptr` is never leaked.

2. **Atomic Registration Check (`insert_or_destroy` / `register_block<T>`):**

   * Acquires `std::lock_guard lock(m_mutex)`.

   * If `m_shutting_down == false`, assigns `cb->m_registry_index = m_blocks.size()`,
     appends `cb` via `m_blocks.push_back(cb)`, and returns the valid `rc<T>`.
     If `std::remove_cv_t<T>` publicly and unambiguously derives from
     `enable_rc_from_this<U>`, `register_block<T>` binds `m_weak_this` on the
     newly created resource (see [Section 5.5](#sec-enable-rc-from-this)).

   * If `m_shutting_down == true` (or if `m_blocks.push_back` throws
     `std::bad_alloc`), releases `m_mutex`, calls
     `cb->destroy_resource(); delete cb;`, and either returns an empty `rc<T>`
     (under `policy::no_exceptions`) or throws `rc::registry_shutdown_error`
     (under `policy::exceptions`, or rethrows `std::bad_alloc`).

# Usage Examples {#sec-usage-examples}

## Ergonomic Everyday Usage (`rc::rc<T>`) {#sec-usage-ergonomic}

```c++
rc::registry reg{rc::policy::exceptions};

auto tex = reg.make_rc<texture>("albedo.png");
tex->bind(0); // Direct access—no .lock() boilerplate required

auto vertices = reg.make_rc<float[]>(1024, 0.0f);
vertices[0] = 1.0f; // Direct array subscript access

// Type-erased lifetime retention (e.g., frame command queue)
rc::rc<void> keep_alive = vertices;
```

## Pre-Access Validity Gate (`rc::locked_rc<T>`) & Non-Owning Observer (`rc::weak_rc<T>`) {#sec-usage-locked}

```c++
rc::locked_rc<texture> guarded = tex.locked(); // or implicit: guarded = tex;
rc::weak_rc<texture> observer = tex.weak();    // does NOT keep texture alive

if (auto active = guarded.lock()) {
    active->bind(0);
} // Releases temporary strong ref on scope exit

if (auto promoted = observer.lock()) {
    promoted->bind(1);
}
```

## Pointer Casts & `enable_rc_from_this<T>` {#sec-usage-casts-self}

```c++
struct Node : rc::enable_rc_from_this<Node> {
    virtual ~Node() noexcept = default;
    rc::rc<Node> clone_handle() { return rc_from_this(); }
};

struct MeshNode : Node {
    void render() {}
};

rc::rc<Node> node = reg.make_rc<MeshNode>();
if (auto mesh = rc::dynamic_pointer_cast<MeshNode>(node)) {
    mesh->render();
}
```

# Compile-Time Invariants & Exception Safety {#sec-invariants}

* **Lock-Free Atomics:** Enforced via
  `static_assert(std::atomic<...>::is_always_lock_free)` on `m_state` and
  `m_cb_refs` (see [Section 8.1](#sec-control-block-base)).

* **Nothrow Handle Operations:** All constructors, assignments, `swap()`,
  `reset()`, `lock()`, `get()`, `operator bool()`, `owner_before()`, and
  destructors on `rc<T>`, `locked_rc<T>`, and `weak_rc<T>` are `noexcept`
  (`std::is_nothrow_*_v`), as are `rc::*_pointer_cast`.

* **Nothrow Resource Destruction:** Enforced via `std::destructible<Element>`
  on `make_rc` / `adopt_rc` (see [Section 5.7](#sec-registry-spec)) and
  `static_assert(std::is_nothrow_destructible_v<Element>)` inside every
  concrete control block.

# Resolved Design Questions {#sec-priority-1-explore}

The architectural questions raised during initial review have been resolved and
verified in the implementation and test suites:

1. **Resolved `locked_rc` vs. `weak_rc` vs. Shutdown Lifetime Semantics:**
   `locked_rc<T>` shares strong ownership (`strong_count`) during normal
   registry operation so resources remain alive until all `rc<T>` and
   `locked_rc<T>` handles expire, `weak_rc<T>` provides a true non-owning
   observer (`m_cb_refs` only), and `~registry()` forcefully zeroes
   `strong_count` (`N -> 0`) across all active blocks so shutdown never blocks
   and leaves zero zombie resources.

2. **Defined Thread-Safety Contract for `~registry()` vs. Member Calls
   ([Section 9.4](#sec-registry-destruction-contract)):**
   `~registry()` is safe against concurrent handle drops (`unregister()`),
   while callers racing `make_rc()` / `adopt_rc()` against `~registry()` must
   coordinate registry lifetime (e.g., via thread join or `std::shared_mutex`)
   so `~registry()` does not destroy `m_mutex` while factory calls are active.

3. **Bounded Case B Shutdown Wait & Cache-Contiguous Teardown
   ([Section 8.3](#sec-shutdown)):**
   `~registry()` marks every detached block with `cb->m_detached_by_shutdown = true`
   and sets `m_pending_unregisters = snapshot.size()` under `m_mutex`, while
   Case A (in `~registry()`) and Case B (in `unregister()`) clear
   `m_detached_by_shutdown` and decrement `m_pending_unregisters` under
   `m_mutex`, waking `m_unregister_cv` cleanly when `m_pending_unregisters == 0`
   without C++20 `std::atomic::wait()` Valgrind issues or notification
   lifetime races.

# Design Review History, Accepted Fixes & Rejected Alternatives {#sec-review-history}

Across four formal technical reviews (`technical_review.md`,
`technical_review_v2.md`, `technical_review_v3.md`, `technical_review_v4.md`,
and `concepts_review.md`), the architecture was iteratively hardened and
simplified. Key accepted fixes and rejected alternatives are summarized below.

## Accepted Architectural & Concurrency Fixes {#sec-accepted-fixes}

* **Split Lifetime Counters (`strong_count` + `m_cb_refs`) & Control-Block Retention:**
  Separated 63-bit `strong_count` (packed with `policy` in `m_state`) from
  `m_cb_refs`, and required `release_strong()` to retain its own `m_cb_ref`
  until after `unregister()` and `destroy_resource()` complete so control blocks
  are never freed prematurely under concurrent teardown (including during
  `enable_rc_from_this` `m_weak_this` destruction).

* **Out-of-Lock Factory Construction (`make_rc` / `adopt_rc`):**
  Moved `T::T(...)` and array element construction completely outside
  `registry::m_mutex` so user constructors can re-entrantly invoke `make_rc()` /
  `adopt_rc()` without self-deadlocking, acquiring `m_mutex` solely for the
  atomic `m_shutting_down` check and `m_blocks` insertion.

* **Decoupled `destroy_resource()` from `~control_block()` & Added `adopt_rc` Safety:**
  Separated resource destruction (`T::~T()`, `delete`, `delete[]`) from
  control-block deallocation to prevent double-deletion when `insert_or_destroy()`
  rejects registration during shutdown, and added exception-safe raw-pointer
  cleanup if `pointer_control_block` allocation throws `std::bad_alloc`.

* **C++20/23 Concept Formalization (`compatible_pointer` & Polymorphic `adopt_rc`):**
  Formalized `compatible_pointer<U, T>` to support `rc<U>` / `rc<U[]>` /
  `rc<U[N]>` $\rightarrow$ `rc<void>` / `rc<const void>`, `T[N]` $\rightarrow$
  `T[]`, and `const` conversions while rejecting `Derived[]` $\rightarrow$
  `Base[]`; constrained `adopt_rc<T>(T*)` to permit `final` leaf classes
  alongside types with virtual destructors.

* **Per-Block Shutdown Accounting (`m_detached_by_shutdown` + `m_unregister_cv`):**
  Replaced C++20 `std::atomic<bool>::wait()` with `registry::m_unregister_cv`
  and `m_pending_unregisters = snapshot.size()`, paired with per-block
  `m_detached_by_shutdown` synchronized under `m_mutex` to guarantee an exact
  1-to-1 shutdown drain that passes cleanly under Valgrind, ASan, and TSan.

* **Full Smart-Pointer API Parity (`weak_rc<T>`, Aliasing Constructors, `*_pointer_cast`, & `enable_rc_from_this<T>`):**
  Added non-owning `rc::weak_rc<T>` (with `owner_before`), public aliasing
  copy/move constructors on `rc<T>`, null-pointer guards on `rc<T>::operator bool()` /
  `operator->()` / `operator[]()` (preventing null dereferences on null-aliased
  handles and failed `dynamic_pointer_cast` results), SFINAE-constrained
  `rc::*_pointer_cast` utilities delegating cleanly to `rc<T>(r, nullptr)` with
  zero private member accesses, and SFINAE-safe `rc::enable_rc_from_this<T>`
  supporting polymorphic base-class mixins and `const`-qualified resources.

## Rejected Ideas & Evaluated Alternatives {#sec-rejected-alternatives}

* **Blocking Pin-Count Shutdown (`active_pins` + `m_state.wait()`):**
  *Rejected.* Earlier drafts forced `~registry()` to block until active handle
  accesses completed. This risked single-threaded self-deadlock when destroying a
  registry inside an active handle scope and left zombie resources referencing
  already-destroyed hardware/subsystem contexts. Replaced with immediate
  `strong_count` zeroing (`N -> 0`) and immediate `destroy_resource()` on
  shutdown (see [Section 8.3](#sec-shutdown)).

* **Replacing `std::weak_ptr` Semantics with Only `locked_rc<T>` (`rc::policy::locked_rc`):**
  *Rejected.* `locked_rc<T>` intentionally contributes to `strong_count` during
  normal operation to act as a strong pre-access validity gate, whereas
  `rc::weak_rc<T>` is provided separately as a true non-owning observer (`m_cb_refs`
  only) to break reference cycles. Both exist as orthogonal handle types alongside
  `rc::synchronized_rc<T, Mutex>`.

* **Pointer Bit-Tagging for Empty Handle Policy:**
  *Rejected.* Packing the `rc::policy` flag into low alignment bits of `T*`
  failed for 1-byte aligned types (`rc<char>`, `rc<std::byte>`) and lost policy
  state on empty handles. Replaced with an explicit `policy m_policy` member on
  `rc<T>` / `locked_rc<T>` / `weak_rc<T>` and bit `0` of `control_block::m_state`.

* **C++20 `std::atomic<bool>::wait()` (`m_unregistered`) for Case B Drain:**
  *Rejected.* Waiting on a per-block `std::atomic<bool> m_unregistered` caused
  hangs under Valgrind's `FUTEX_WAIT_BITSET` emulation and risked a
  notification lifetime race if `notify_all()` ran concurrently with `control_block`
  deallocation. Replaced with `registry::m_unregister_cv` paired with
  `m_pending_unregisters` and per-block `m_detached_by_shutdown` under
  `m_mutex`.

* **Alternative Internal Registry Mutexes (`std::recursive_mutex` & `std::shared_mutex`):**
  *Rejected for `registry::m_mutex` internals.* `std::recursive_mutex` only
  permits same-thread re-entry (providing no help for concurrent Case B worker
  threads), masks lock-ordering bugs, and requires `std::condition_variable_any`
  (introducing heap allocations inside `noexcept` `~registry()`). Similarly,
  `std::shared_mutex` offers no benefit internally because all `registry`
  critical sections mutate `m_blocks` exclusively while handle hot paths are
  already lock-free, and it degrades under Valgrind/TSan `pthread_rwlock`
  interceptors. `std::mutex` is retained as a strict leaf lock, while
  `std::shared_mutex` is exposed externally via `rc::synchronized_rc<T, Mutex>`.

* **Raw Bounded Array Adoption (`adopt_rc<T[N]>(ptr)`):**
  *Rejected.* Raw `new T[N]` decays to `T*` at call sites without compile-time
  extent verification, risking array-size mismatches; only `adopt_rc<T>(T*)`
  (`delete`) and `adopt_rc<T[]>(T*)` (`delete[]`) are supported.
