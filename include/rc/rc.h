// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/**
 * @file rc/rc.h
 * @brief Generic intrusive reference-counted smart handles (`rc::rc<T>`,
 *        `rc::locked_rc<T>`, `rc::weak_rc<T>`, `rc::synchronized_rc<T>`, and
 *        `rc::enable_rc_from_this<T>`) coordinated by a central non-blocking
 *        `rc::registry`.
 *
 * @details
 * Provides smart-pointer ergonomics mirroring standard C++ (`std::shared_ptr`
 * and `std::weak_ptr`) while enabling a central `rc::registry` to coordinate
 * deterministic, strictly non-blocking shutdown. Unlike `rc::weak_rc<T>` (which
 * is non-owning), `rc::locked_rc<T>` participates in `strong_count` during
 * normal operation and acts as a pre-access validity gate via `.lock()`.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <compare>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

/**
 * @namespace rc
 * @brief Root namespace for intrusive registry-coordinated reference-counted
 *        handles and synchronization utilities.
 */
namespace rc {

/**
 * @brief Configures runtime behavior when dereferencing an invalidated handle
 *        or creating resources on a shut-down registry.
 */
enum struct policy : uint8_t {
    no_exceptions = 0, ///< Dereferencing invalid handle is UB (debug assert);
                       ///< post-shutdown factory calls return empty handles.
    exceptions = 1     ///< Dereferencing invalid handle throws
                       ///< `rc::invalid_resource_access`; post-shutdown factory
                       ///< calls throw `rc::registry_shutdown_error`.
};

/**
 * @brief Exception thrown when dereferencing or indexing an invalidated `rc<T>`
 *        configured with `rc::policy::exceptions`.
 */
class invalid_resource_access : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

/**
 * @brief Exception thrown by `registry::make_rc` or `registry::adopt_rc` when
 *        invoked during or after registry shutdown under `rc::policy::exceptions`.
 */
class registry_shutdown_error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief Exception thrown when `rc_from_this()` is called on an object not
 *        currently owned by a valid control block.
 */
class bad_weak_rc : public std::runtime_error {
public:
    bad_weak_rc()
        : std::runtime_error("rc::enable_rc_from_this::rc_from_this failed") {}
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

/**
 * @namespace rc::details
 * @brief Internal implementation details including C++20/23 pointer-compatibility
 *        concepts and lock-free type-erased control blocks.
 */
namespace details {

/**
 * @brief Pointer-compatibility concept mirroring C++20 `std::shared_ptr`
 *        `[util.smartptr.shared]` conversion rules.
 *
 * @tparam U Source managed type.
 * @tparam T Target managed type.
 *
 * @details
 * - If @p T is (cv) `void` and @p U is not a function: `std::remove_extent_t<U>*`
 *   must convert to `T*` (enables `rc<U>`, `rc<U[]>`, and `rc<U[N]>` to
 *   convert to `rc<void>` / `rc<const void>`).
 * - If neither @p U nor @p T is an array: `U*` must convert to `T*`.
 * - If either @p U or @p T is an array: `U(*)` must convert to `T(*)`
 *   (enables `T[] -> const T[]`, `T[N] -> const T[N]`, and `T[N] -> T[]`,
 *   while rejecting unsafe `Derived[] -> Base[]` and `T[] -> T`).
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
 * @brief Constrains handle types eligible for `rc::*_pointer_cast`.
 */
template <class T, class U>
concept castable_handle_types =
    (!std::is_reference_v<T>) && (!std::is_reference_v<U>) &&
    (!std::is_function_v<T>) && (!std::is_function_v<U>);

/**
 * @brief Non-templated marker base enabling fast compile-time filtering for
 *        `enable_rc_from_this<T>` detection inside `registry::register_block`.
 */
struct enable_rc_from_this_base {};

/**
 * @brief Friend helper deducing unambiguous, public `enable_rc_from_this<U>`
 *        base subobjects (including polymorphic `Derived -> Base` hierarchies)
 *        with a SFINAE ellipsis fallback for private or ambiguous inheritance.
 */
struct enable_rc_from_this_access {
    template <class T, class Source>
        requires requires(Source* s) {
            static_cast<const enable_rc_from_this<
                typename Source::rc_from_this_type>*>(s);
        }
    static void bind(const rc<T>& handle, Source* ptr) noexcept {
        using base_type =
            enable_rc_from_this<typename Source::rc_from_this_type>;
        const auto* base = static_cast<const base_type*>(ptr);
        if (base != nullptr && base->m_weak_this.expired()) {
            // Strip top-level cv from T when binding m_weak_this so
            // make_rc<const Derived>() / adopt_rc<const Derived>() can bind
            // mutable weak_rc<Base> m_weak_this while keeping external handles
            // const-qualified.
            base->m_weak_this = const_pointer_cast<std::remove_cv_t<T>>(handle);
        }
    }

    static void bind(...) noexcept {}
};

/**
 * @brief Type-erased, lock-free control block managing both resource lifetime
 *        (`strong_count`) and control-block allocation lifetime (`m_cb_refs`).
 */
class control_block {
public:
    /// @brief Bit mask extracting the `rc::policy` bit (bit 0) from `m_state`.
    static constexpr uint64_t policy_mask = 1ULL;

    /// @brief Bit shift separating the 63-bit `strong_count` from bit 0.
    static constexpr uint64_t strong_shift = 1ULL;

    /// @brief Increment unit corresponding to one strong handle reference.
    static constexpr uint64_t strong_one = (1ULL << strong_shift);

    /// @brief Sentinel index indicating this block is not currently stored in
    ///        `registry::m_blocks`.
    static constexpr std::size_t invalid_index = static_cast<std::size_t>(-1);

    /**
     * @brief Initializes a control block with `strong_count = 1` and
     *        `m_cb_refs = 2` (one for `registry::m_blocks`, one for the initial
     *        `rc<T>` handle).
     *
     * @param reg Owning registry pointer.
     * @param p   Invalid-access policy inherited from @p reg.
     */
    control_block(registry* reg, policy p) noexcept
        : m_state(strong_one | static_cast<uint64_t>(p)),
          m_cb_refs(2),
          m_registry(reg) {}

    /// @brief Virtual destructor for polymorphic control-block cleanup.
    virtual ~control_block() = default;

    /**
     * @brief Destroys the managed resource (`T::~T()`, `delete`, or `delete[]`).
     * @note Strictly decoupled from `operator delete(this)` to prevent
     *       double-destruction during shutdown races.
     */
    virtual void destroy_resource() noexcept = 0;

    /**
     * @brief Queries whether the managed resource is still valid (`strong_count > 0`).
     * @return `true` if `strong_count > 0` with acquire ordering; `false` otherwise.
     */
    [[nodiscard]] bool is_valid() const noexcept {
        return (m_state.load(std::memory_order_acquire) >> strong_shift) > 0;
    }

    /**
     * @brief Returns the current `strong_count` (0 if expired or shut down).
     */
    [[nodiscard]] std::size_t strong_count() const noexcept {
        return static_cast<std::size_t>(
            m_state.load(std::memory_order_acquire) >> strong_shift);
    }

    /**
     * @brief Atomically increments `m_cb_refs` for `weak_rc<T>` observers.
     */
    void add_cb_ref() noexcept {
        m_cb_refs.fetch_add(1, std::memory_order_relaxed);
    }

    /**
     * @brief Atomically increments `strong_count` (if non-zero) and `m_cb_refs`.
     * @return `true` if `strong_count` was non-zero and incremented; `false` if
     *         the block has already been invalidated.
     */
    [[nodiscard]] bool try_add_strong() noexcept {
        uint64_t cur = m_state.load(std::memory_order_relaxed);
        while ((cur >> strong_shift) > 0) {
            if (m_state.compare_exchange_weak(
                    cur, cur + strong_one,
                    std::memory_order_acq_rel,
                    std::memory_order_relaxed)) {
                m_cb_refs.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        return false;
    }

    /**
     * @brief Atomically decrements `strong_count` without underflowing `0`.
     * @details If this call transitions `strong_count` from `1 -> 0`, the calling
     *          thread unregisters the block from `m_registry` (signaling
     *          `~registry()` if shutdown already detached the block), destroys
     *          the managed resource, and finally drops its own `m_cb_ref`.
     */
    void release_strong() noexcept;

    /**
     * @brief Decrements `m_cb_refs` and deletes this control block when the
     *        count reaches zero.
     */
    void release_cb_ref() noexcept {
        if (m_cb_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }

    /// @brief Packed 64-bit atomic state: bits `[63..1]` = `strong_count`, bit `0` = `policy`.
    std::atomic<uint64_t> m_state;

    /// @brief Reference count keeping the `control_block` allocation itself alive.
    std::atomic<uint32_t> m_cb_refs;

    /// @brief Intrusive slot index inside `registry::m_blocks` for O(1) swap-and-pop removal.
    std::size_t m_registry_index = invalid_index;

    /// @brief Set under `registry::m_mutex` when `~registry()` detaches this block
    ///        so `unregister()` decrements `m_pending_unregisters` once for this block.
    bool m_detached_by_shutdown = false;

    /// @brief Non-owning back-pointer to the coordinating `rc::registry`.
    registry* m_registry;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "64-bit packed m_state must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "32-bit m_cb_refs must be lock-free");

/**
 * @brief Single-allocation control block storing an object of type @p T in-place.
 * @tparam T Managed object type (must be nothrow-destructible).
 */
template <class T>
class in_place_control_block final : public control_block {
    static_assert(std::is_nothrow_destructible_v<T>,
                  "Managed type must be nothrow-destructible");

public:
    using mutable_type = std::remove_cv_t<T>;

    /**
     * @brief Constructs @p T in-place inside aligned internal storage.
     * @tparam Args Constructor argument types forwarded to `T::T(Args...)`.
     * @param reg   Owning registry pointer.
     * @param p     Invalid-access policy.
     * @param args  Arguments forwarded to `T`'s constructor.
     */
    template <class... Args>
    in_place_control_block(registry* reg, policy p, Args&&... args)
        : control_block(reg, p) {
        std::construct_at(ptr(), std::forward<Args>(args)...);
    }

    /**
     * @brief Returns a pointer to the in-place constructed object.
     * @return Laundered pointer to the storage buffer.
     */
    [[nodiscard]] mutable_type* ptr() noexcept {
        return std::launder(reinterpret_cast<mutable_type*>(m_storage));
    }

    /**
     * @brief Invokes `std::destroy_at(ptr())` without freeing the control block.
     */
    void destroy_resource() noexcept override {
        std::destroy_at(ptr());
    }

private:
    alignas(T) std::byte m_storage[sizeof(T)];
};

/**
 * @brief Control block adopting an externally allocated raw pointer `T*`
 *        destroyed via `delete`.
 * @tparam T Managed object type (must be nothrow-destructible).
 */
template <class T>
class pointer_control_block final : public control_block {
    static_assert(std::is_nothrow_destructible_v<T>,
                  "Managed type must be nothrow-destructible");

public:
    /**
     * @brief Adopts @p ptr into a new control block.
     * @param reg Owning registry pointer.
     * @param p   Invalid-access policy.
     * @param ptr Raw pointer allocated via `new`.
     */
    pointer_control_block(registry* reg, policy p, T* ptr) noexcept
        : control_block(reg, p), m_ptr(ptr) {}

    /**
     * @brief Deletes the adopted object via `delete m_ptr`.
     */
    void destroy_resource() noexcept override {
        delete m_ptr;
        m_ptr = nullptr;
    }

private:
    T* m_ptr;
};

/**
 * @brief Single-allocation control block storing a contiguous array of
 *        `Element[count]` immediately following the control block header.
 * @tparam Element Array element type (must be nothrow-destructible).
 */
template <class Element>
class array_in_place_control_block final : public control_block {
    static_assert(std::is_nothrow_destructible_v<Element>,
                  "Array element type must be nothrow-destructible");

public:
    using mutable_element = std::remove_cv_t<Element>;

    /// @brief Over-aligned allocation alignment satisfying both header and `Element`.
    static constexpr std::size_t block_alignment =
        std::max(alignof(array_in_place_control_block<Element>),
                 alignof(Element));

    /**
     * @brief Computes the padded header byte offset so trailing elements are
     *        aligned to `alignof(Element)`.
     * @return Byte offset of element `0` relative to `this`.
     */
    static constexpr std::size_t header_bytes() noexcept {
        constexpr std::size_t raw = sizeof(array_in_place_control_block<Element>);
        constexpr std::size_t align = alignof(Element);
        return (raw + align - 1) & ~(align - 1);
    }

    /**
     * @brief Allocates and default-constructs @p count elements in-place with
     *        full strong exception rollback if any element constructor throws.
     *
     * @param reg   Owning registry pointer.
     * @param p     Invalid-access policy.
     * @param count Number of elements to construct.
     * @return Pointer to the initialized control block.
     */
    [[nodiscard]] static array_in_place_control_block*
    create_default(registry* reg, policy p, std::size_t count) {
        const std::size_t total = header_bytes() + sizeof(Element) * count;
        void* mem = ::operator new(total, std::align_val_t{block_alignment});
        array_in_place_control_block* cb = nullptr;
        std::size_t constructed = 0;
        try {
            cb = ::new (mem) array_in_place_control_block(reg, p, count);
            mutable_element* arr = cb->data();
            for (; constructed < count; ++constructed) {
                std::construct_at(arr + constructed);
            }
            return cb;
        } catch (...) {
            if (cb != nullptr) {
                mutable_element* arr = cb->data();
                while (constructed > 0) {
                    --constructed;
                    std::destroy_at(arr + constructed);
                }
                cb->~array_in_place_control_block();
            }
            ::operator delete(mem, std::align_val_t{block_alignment});
            throw;
        }
    }

    /**
     * @brief Allocates and copy-constructs @p count elements from @p value in-place
     *        with full strong exception rollback if any element constructor throws.
     *
     * @param reg   Owning registry pointer.
     * @param p     Invalid-access policy.
     * @param count Number of elements to construct.
     * @param value Exemplar value copied into each element.
     * @return Pointer to the initialized control block.
     */
    [[nodiscard]] static array_in_place_control_block*
    create_fill(registry* reg, policy p, std::size_t count,
                const Element& value) {
        const std::size_t total = header_bytes() + sizeof(Element) * count;
        void* mem = ::operator new(total, std::align_val_t{block_alignment});
        array_in_place_control_block* cb = nullptr;
        std::size_t constructed = 0;
        try {
            cb = ::new (mem) array_in_place_control_block(reg, p, count);
            mutable_element* arr = cb->data();
            for (; constructed < count; ++constructed) {
                std::construct_at(arr + constructed, value);
            }
            return cb;
        } catch (...) {
            if (cb != nullptr) {
                mutable_element* arr = cb->data();
                while (constructed > 0) {
                    --constructed;
                    std::destroy_at(arr + constructed);
                }
                cb->~array_in_place_control_block();
            }
            ::operator delete(mem, std::align_val_t{block_alignment});
            throw;
        }
    }

    /**
     * @brief Sized/aligned deallocation matching `block_alignment`.
     * @param ptr Pointer to the control block to free.
     */
    static void operator delete(void* ptr) noexcept {
        ::operator delete(ptr, std::align_val_t{block_alignment});
    }

    /**
     * @brief Returns a pointer to element `0` of the trailing array storage.
     * @return Laundered pointer to the first array element.
     */
    [[nodiscard]] mutable_element* data() noexcept {
        auto* base = reinterpret_cast<std::byte*>(this) + header_bytes();
        return std::launder(reinterpret_cast<mutable_element*>(base));
    }

    /**
     * @brief Destroys all `m_count` elements in reverse construction order.
     */
    void destroy_resource() noexcept override {
        mutable_element* arr = data();
        for (std::size_t i = m_count; i > 0; --i) {
            std::destroy_at(arr + (i - 1));
        }
    }

private:
    array_in_place_control_block(registry* reg, policy p,
                                 std::size_t count) noexcept
        : control_block(reg, p), m_count(count) {}

    std::size_t m_count;
};

/**
 * @brief Control block adopting an externally allocated raw array `Element[]`
 *        destroyed via `delete[]`.
 * @tparam Element Array element type (must be nothrow-destructible).
 */
template <class Element>
class array_pointer_control_block final : public control_block {
    static_assert(std::is_nothrow_destructible_v<Element>,
                  "Array element type must be nothrow-destructible");

public:
    /**
     * @brief Adopts @p ptr into a new array control block.
     * @param reg Owning registry pointer.
     * @param p   Invalid-access policy.
     * @param ptr Raw array pointer allocated via `new[]`.
     */
    array_pointer_control_block(registry* reg, policy p, Element* ptr) noexcept
        : control_block(reg, p), m_ptr(ptr) {}

    /**
     * @brief Deletes the adopted array via `delete[] m_ptr`.
     */
    void destroy_resource() noexcept override {
        delete[] m_ptr;
        m_ptr = nullptr;
    }

private:
    Element* m_ptr;
};

} // namespace details

/**
 * @brief Primary intrusive reference-counted smart handle.
 *
 * @tparam T Managed type: single object `U`, unbounded array `U[]`, bounded
 *           array `U[N]`, or type-erased `void` / `const void`.
 *
 * @details
 * Contributes to `strong_count` while the owning `rc::registry` is active,
 * **never blocks registry shutdown**, and becomes immediately invalidated
 * (with `strong_count` zeroed and the underlying resource destroyed) when
 * `~registry()` runs.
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
    /// @brief Underlying element type (`T` for single objects, `U` for `U[]`/`U[N]`).
    using element_type = std::remove_extent_t<T>;

    /// @brief Constructs an empty `rc<T>` handle.
    constexpr rc() noexcept = default;

    /// @brief Constructs an empty `rc<T>` handle from `nullptr`.
    constexpr rc(std::nullptr_t) noexcept {}

    /**
     * @brief Aliasing copy constructor: shares ownership with @p r while
     *        storing @p ptr as the managed element pointer.
     */
    template <class U>
    rc(const rc<U>& r, element_type* ptr) noexcept : m_policy(r.m_policy) {
        if (r.m_cb != nullptr && r.m_cb->try_add_strong()) {
            m_cb = r.m_cb;
            m_ptr = ptr;
        }
    }

    /**
     * @brief Aliasing move constructor: transfers ownership from @p r with zero
     *        atomic reference-count traffic while storing @p ptr.
     */
    template <class U>
    rc(rc<U>&& r, element_type* ptr) noexcept
        : m_cb(std::exchange(r.m_cb, nullptr)),
          m_ptr(ptr),
          m_policy(r.m_policy) {
        r.m_ptr = nullptr;
        if (m_cb != nullptr && !m_cb->is_valid()) {
            std::exchange(m_cb, nullptr)->release_cb_ref();
            m_ptr = nullptr;
        }
    }

    /**
     * @brief Copy-constructs a handle, atomically incrementing `strong_count`
     *        if @p other is still valid.
     * @param other Source handle to copy from.
     */
    rc(const rc& other) noexcept : m_policy(other.m_policy) {
        if (other.m_cb != nullptr && other.m_cb->try_add_strong()) {
            m_cb = other.m_cb;
            m_ptr = other.m_ptr;
        }
    }

    /**
     * @brief Move-constructs a handle, leaving @p other empty.
     * @param other Source handle to transfer ownership from.
     */
    rc(rc&& other) noexcept
        : m_cb(std::exchange(other.m_cb, nullptr)),
          m_ptr(std::exchange(other.m_ptr, nullptr)),
          m_policy(other.m_policy) {}

    /**
     * @brief Converting copy constructor for pointer-compatible handle types.
     * @tparam U Source type satisfying `details::compatible_pointer<U, T>`.
     * @param other Source handle to convert and copy from.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    rc(const rc<U>& other) noexcept : m_policy(other.m_policy) {
        if (other.m_cb != nullptr && other.m_cb->try_add_strong()) {
            m_cb = other.m_cb;
            m_ptr = other.m_ptr;
        }
    }

    /**
     * @brief Converting move constructor for pointer-compatible handle types.
     * @tparam U Source type satisfying `details::compatible_pointer<U, T>`.
     * @param other Source handle to convert and move from.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    rc(rc<U>&& other) noexcept
        : m_cb(std::exchange(other.m_cb, nullptr)),
          m_ptr(std::exchange(other.m_ptr, nullptr)),
          m_policy(other.m_policy) {}

    /// @brief Releases this handle's reference.
    constexpr ~rc() noexcept {
        reset();
    }

    /// @brief Copy-assigns from @p rhs.
    rc& operator=(const rc& rhs) noexcept {
        rc(rhs).swap(*this);
        return *this;
    }

    /// @brief Move-assigns from @p rhs.
    rc& operator=(rc&& rhs) noexcept {
        rc(std::move(rhs)).swap(*this);
        return *this;
    }

    /// @brief Resets this handle to empty.
    rc& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    /// @brief Converting copy assignment from a pointer-compatible handle.
    template <class U>
        requires details::compatible_pointer<U, T>
    rc& operator=(const rc<U>& rhs) noexcept {
        rc(rhs).swap(*this);
        return *this;
    }

    /// @brief Converting move assignment from a pointer-compatible handle.
    template <class U>
        requires details::compatible_pointer<U, T>
    rc& operator=(rc<U>&& rhs) noexcept {
        rc(std::move(rhs)).swap(*this);
        return *this;
    }

    /// @brief Releases ownership and resets this handle to empty.
    constexpr void reset() noexcept {
        m_ptr = nullptr;
        if (auto* cb = std::exchange(m_cb, nullptr)) {
            cb->release_strong();
        }
    }

    /// @brief Exchanges the state of `*this` and @p other.
    void swap(rc& other) noexcept {
        std::swap(m_cb, other.m_cb);
        std::swap(m_ptr, other.m_ptr);
        std::swap(m_policy, other.m_policy);
    }

    /**
     * @brief Returns the invalid-access policy associated with this handle.
     */
    [[nodiscard]] policy get_policy() const noexcept {
        return m_policy;
    }

    /**
     * @brief Checks whether this handle refers to a currently valid, non-null
     *        resource.
     * @return `true` if `get() != nullptr`; `false` otherwise.
     */
    [[nodiscard]] explicit operator bool() const noexcept {
        return m_ptr != nullptr && m_cb != nullptr && m_cb->is_valid();
    }

    /**
     * @brief Returns the managed raw pointer, or `nullptr` if empty,
     *        null-aliased, or invalidated by registry shutdown.
     * @return Pointer to `element_type`, preserving pointee cv-qualification.
     */
    [[nodiscard]] element_type* get() const noexcept {
        return (m_cb != nullptr && m_cb->is_valid()) ? m_ptr : nullptr;
    }

    /**
     * @brief Member access operator for single-object handles.
     * @return Raw pointer to the managed object.
     * @throws invalid_resource_access If null or invalid under `policy::exceptions`.
     * @warning Undefined Behavior if null or invalid under `policy::no_exceptions`.
     */
    [[nodiscard]] element_type* operator->() const
        requires(!std::is_array_v<T> && !std::is_void_v<T>)
    {
        if (m_policy == policy::exceptions) {
            if (m_ptr == nullptr || m_cb == nullptr || !m_cb->is_valid()) {
                throw invalid_resource_access(
                    "Attempted to dereference a null, invalid, or shut-down rc<T>");
            }
            return m_ptr;
        }
        assert(m_ptr != nullptr && m_cb != nullptr && m_cb->is_valid() &&
               "Dereferencing null or invalid rc<T>");
        return m_ptr;
    }

    /**
     * @brief Indirection operator for single-object handles.
     * @return Reference to the managed object.
     * @throws invalid_resource_access If null or invalid under `policy::exceptions`.
     * @warning Undefined Behavior if null or invalid under `policy::no_exceptions`.
     */
    [[nodiscard]] std::add_lvalue_reference_t<element_type> operator*() const
        requires(!std::is_array_v<T> && !std::is_void_v<T>)
    {
        return *operator->();
    }

    /**
     * @brief Subscript operator for bounded (`T[N]`) and unbounded (`T[]`)
     *        array handles.
     * @param idx Zero-based element index.
     * @return Reference to the element at index @p idx.
     * @throws invalid_resource_access If null or invalid under `policy::exceptions`.
     * @warning Undefined Behavior if null or invalid under `policy::no_exceptions`.
     */
    [[nodiscard]] std::add_lvalue_reference_t<element_type>
    operator[](std::ptrdiff_t idx) const
        requires std::is_array_v<T>
    {
        if (m_policy == policy::exceptions) {
            if (m_ptr == nullptr || m_cb == nullptr || !m_cb->is_valid()) {
                throw invalid_resource_access(
                    "Attempted to index a null, invalid, or shut-down rc<T[]>");
            }
            return m_ptr[idx];
        }
        assert(m_ptr != nullptr && m_cb != nullptr && m_cb->is_valid() &&
               "Indexing null or invalid rc<T[]>");
        return m_ptr[idx];
    }

    /**
     * @brief Creates a `.lock()`-guarded `locked_rc<T>` sharing strong
     *        ownership of the managed resource.
     * @return `locked_rc<T>` referencing the same resource.
     */
    [[nodiscard]] locked_rc<T> locked() const noexcept;

    /**
     * @brief Creates a non-owning `weak_rc<T>` observing the managed resource.
     * @return `weak_rc<T>` observing the same resource.
     */
    [[nodiscard]] weak_rc<T> weak() const noexcept;

    /// @brief Pointer-based equality comparison with another compatible `rc<U>`.
    template <class U>
        requires requires {
            typename std::common_type_t<element_type*,
                                        typename rc<U>::element_type*>;
        }
    [[nodiscard]] bool operator==(const rc<U>& rhs) const noexcept {
        using common_ptr =
            std::common_type_t<element_type*, typename rc<U>::element_type*>;
        return static_cast<common_ptr>(get()) ==
               static_cast<common_ptr>(rhs.get());
    }

    /// @brief Pointer-based three-way comparison with another compatible `rc<U>`.
    template <class U>
        requires std::three_way_comparable_with<
            element_type*, typename rc<U>::element_type*>
    [[nodiscard]] auto operator<=>(const rc<U>& rhs) const noexcept {
        return std::compare_three_way{}(get(), rhs.get());
    }

    /// @brief Compares whether `get() == nullptr`.
    [[nodiscard]] bool operator==(std::nullptr_t) const noexcept {
        return get() == nullptr;
    }

    /// @brief Three-way comparison against `nullptr`.
    [[nodiscard]] auto operator<=>(std::nullptr_t) const noexcept {
        return std::compare_three_way{}(
            get(), static_cast<element_type*>(nullptr));
    }

    /**
     * @brief Owner-based ordering comparison against another `weak_rc<U>`.
     */
    template <class U>
    [[nodiscard]] bool owner_before(const weak_rc<U>& other) const noexcept {
        return std::less<details::control_block*>{}(m_cb, other.m_cb);
    }

    /**
     * @brief Owner-based ordering comparison against an `rc<U>`.
     */
    template <class U>
    [[nodiscard]] bool owner_before(const rc<U>& other) const noexcept {
        return std::less<details::control_block*>{}(m_cb, other.m_cb);
    }

    /**
     * @brief Owner-based ordering comparison against a `locked_rc<U>`.
     */
    template <class U>
    [[nodiscard]] bool owner_before(const locked_rc<U>& other) const noexcept {
        return std::less<details::control_block*>{}(m_cb, other.m_cb);
    }

private:
    rc(details::control_block* cb, element_type* ptr, policy p) noexcept
        : m_cb(cb), m_ptr(ptr), m_policy(p) {}

    details::control_block* m_cb = nullptr;
    element_type* m_ptr = nullptr;
    policy m_policy = policy::no_exceptions;
};

/**
 * @brief Pre-access validity-gated handle extension of `rc<T>`.
 *
 * @tparam T Managed type: single object `U`, unbounded array `U[]`, bounded
 *           array `U[N]`, or type-erased `void` / `const void`.
 *
 * @details
 * Like `rc<T>`, `locked_rc<T>` increments `strong_count` during normal
 * operation and never blocks `~registry()`. Unlike `rc<T>`, it exposes no
 * direct dereference operators and requires calling `.lock()` to atomically
 * verify validity and obtain a temporary `rc<T>` prior to access.
 *
 * @note For cross-thread shutdown serialization, compose `locked_rc<T>` inside
 *       `rc::synchronized_rc<T, Mutex>`.
 */
template <class T>
class locked_rc {
    static_assert(!std::is_reference_v<T>,
                  "locked_rc<T> cannot hold a reference type");
    static_assert(!std::is_function_v<T>,
                  "locked_rc<T> cannot hold a function type");

    template <class U>
    friend class rc;

    template <class U>
    friend class locked_rc;

    template <class U>
    friend class weak_rc;

    friend struct std::hash<locked_rc<T>>;

public:
    /// @brief Underlying element type (`T` for single objects, `U` for `U[]`/`U[N]`).
    using element_type = std::remove_extent_t<T>;

    /// @brief Constructs an empty `locked_rc<T>`.
    constexpr locked_rc() noexcept = default;

    /// @brief Constructs an empty `locked_rc<T>` from `nullptr`.
    constexpr locked_rc(std::nullptr_t) noexcept {}

    /**
     * @brief Implicitly converts a pointer-compatible `rc<U>` into a
     *        `.lock()`-guarded `locked_rc<T>`.
     * @tparam U Source type satisfying `details::compatible_pointer<U, T>`.
     * @param other Source `rc<U>` handle.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc(const rc<U>& other) noexcept : m_policy(other.m_policy) {
        if (other.m_cb != nullptr && other.m_cb->try_add_strong()) {
            m_cb = other.m_cb;
            m_ptr = other.m_ptr;
        }
    }

    /// @brief Copy constructor.
    locked_rc(const locked_rc& other) noexcept : m_policy(other.m_policy) {
        if (other.m_cb != nullptr && other.m_cb->try_add_strong()) {
            m_cb = other.m_cb;
            m_ptr = other.m_ptr;
        }
    }

    /// @brief Move constructor, leaving @p other empty.
    locked_rc(locked_rc&& other) noexcept
        : m_cb(std::exchange(other.m_cb, nullptr)),
          m_ptr(std::exchange(other.m_ptr, nullptr)),
          m_policy(other.m_policy) {}

    /// @brief Converting copy constructor from `locked_rc<U>`.
    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc(const locked_rc<U>& other) noexcept : m_policy(other.m_policy) {
        if (other.m_cb != nullptr && other.m_cb->try_add_strong()) {
            m_cb = other.m_cb;
            m_ptr = other.m_ptr;
        }
    }

    /// @brief Converting move constructor from `locked_rc<U>`.
    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc(locked_rc<U>&& other) noexcept
        : m_cb(std::exchange(other.m_cb, nullptr)),
          m_ptr(std::exchange(other.m_ptr, nullptr)),
          m_policy(other.m_policy) {}

    /// @brief Releases this handle's reference.
    constexpr ~locked_rc() noexcept {
        reset();
    }

    /// @brief Copy assignment operator.
    locked_rc& operator=(const locked_rc& rhs) noexcept {
        locked_rc(rhs).swap(*this);
        return *this;
    }

    /// @brief Move assignment operator.
    locked_rc& operator=(locked_rc&& rhs) noexcept {
        locked_rc(std::move(rhs)).swap(*this);
        return *this;
    }

    /// @brief Resets this handle to empty.
    locked_rc& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    /// @brief Converting assignment from `rc<U>`.
    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc& operator=(const rc<U>& rhs) noexcept {
        locked_rc(rhs).swap(*this);
        return *this;
    }

    /// @brief Converting copy assignment from `locked_rc<U>`.
    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc& operator=(const locked_rc<U>& rhs) noexcept {
        locked_rc(rhs).swap(*this);
        return *this;
    }

    /// @brief Converting move assignment from `locked_rc<U>`.
    template <class U>
        requires details::compatible_pointer<U, T>
    locked_rc& operator=(locked_rc<U>&& rhs) noexcept {
        locked_rc(std::move(rhs)).swap(*this);
        return *this;
    }

    /// @brief Releases ownership and resets this handle to empty.
    constexpr void reset() noexcept {
        m_ptr = nullptr;
        if (auto* cb = std::exchange(m_cb, nullptr)) {
            cb->release_strong();
        }
    }

    /// @brief Exchanges the state of `*this` and @p other.
    void swap(locked_rc& other) noexcept {
        std::swap(m_cb, other.m_cb);
        std::swap(m_ptr, other.m_ptr);
        std::swap(m_policy, other.m_policy);
    }

    /**
     * @brief Returns the invalid-access policy associated with this handle.
     */
    [[nodiscard]] policy get_policy() const noexcept {
        return m_policy;
    }

    /**
     * @brief Checks whether the underlying resource is currently valid.
     * @warning Subject to TOCTOU races if another thread concurrently destroys
     *          the registry; prefer `if (auto h = handle.lock())` for access.
     */
    [[nodiscard]] explicit operator bool() const noexcept {
        return m_cb != nullptr && m_cb->is_valid();
    }

    /**
     * @brief Atomically checks validity and obtains a temporary `rc<T>`.
     * @return Valid `rc<T>` if `strong_count > 0`; otherwise an empty `rc<T>`
     *         preserving `m_policy`.
     */
    [[nodiscard]] rc<T> lock() const noexcept {
        rc<T> result;
        result.m_policy = m_policy;
        if (m_cb != nullptr && m_cb->try_add_strong()) {
            result.m_cb = m_cb;
            result.m_ptr = m_ptr;
        }
        return result;
    }

    /**
     * @brief Creates a non-owning `weak_rc<T>` observing the managed resource.
     */
    [[nodiscard]] weak_rc<T> weak() const noexcept;

    /// @brief Pointer-based equality comparison across compatible `locked_rc<U>`.
    template <class U>
        requires requires {
            typename std::common_type_t<
                element_type*, typename locked_rc<U>::element_type*>;
        }
    [[nodiscard]] bool operator==(const locked_rc<U>& rhs) const noexcept {
        using common_ptr = std::common_type_t<
            element_type*, typename locked_rc<U>::element_type*>;
        return static_cast<common_ptr>(valid_ptr()) ==
               static_cast<common_ptr>(rhs.valid_ptr());
    }

    /// @brief Pointer-based three-way comparison across compatible `locked_rc<U>`.
    template <class U>
        requires std::three_way_comparable_with<
            element_type*, typename locked_rc<U>::element_type*>
    [[nodiscard]] auto operator<=>(const locked_rc<U>& rhs) const noexcept {
        return std::compare_three_way{}(valid_ptr(), rhs.valid_ptr());
    }

    /// @brief Compares whether the underlying resource is empty or invalidated.
    [[nodiscard]] bool operator==(std::nullptr_t) const noexcept {
        return valid_ptr() == nullptr;
    }

    /// @brief Three-way comparison against `nullptr`.
    [[nodiscard]] auto operator<=>(std::nullptr_t) const noexcept {
        return std::compare_three_way{}(
            valid_ptr(), static_cast<element_type*>(nullptr));
    }

private:
    [[nodiscard]] element_type* valid_ptr() const noexcept {
        return (m_cb != nullptr && m_cb->is_valid()) ? m_ptr : nullptr;
    }

    details::control_block* m_cb = nullptr;
    element_type* m_ptr = nullptr;
    policy m_policy = policy::no_exceptions;
};

template <class T>
[[nodiscard]] locked_rc<T> rc<T>::locked() const noexcept {
    return locked_rc<T>(*this);
}

/**
 * @brief Non-owning observer handle for registry-managed resources.
 *
 * @tparam T Managed type: single object `U`, unbounded array `U[]`, bounded
 *           array `U[N]`, or type-erased `void` / `const void`.
 *
 * @details
 * Holds a control-block reference (`m_cb_refs`) without contributing to
 * `strong_count`. Does not keep the managed object alive when all `rc<T>` and
 * `locked_rc<T>` handles expire or when `~registry()` shuts down.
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
    constexpr weak_rc(std::nullptr_t) noexcept {}

    /**
     * @brief Constructs a `weak_rc<T>` observing the resource managed by @p r.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc(const rc<U>& r) noexcept : m_policy(r.m_policy) {
        if (r.m_cb != nullptr && r.m_cb->is_valid()) {
            r.m_cb->add_cb_ref();
            m_cb = r.m_cb;
            m_ptr = r.m_ptr;
        }
    }

    /**
     * @brief Constructs a `weak_rc<T>` observing the resource held by @p lr.
     */
    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc(const locked_rc<U>& lr) noexcept : m_policy(lr.m_policy) {
        if (lr.m_cb != nullptr && lr.m_cb->is_valid()) {
            lr.m_cb->add_cb_ref();
            m_cb = lr.m_cb;
            m_ptr = lr.m_ptr;
        }
    }

    weak_rc(const weak_rc& other) noexcept : m_policy(other.m_policy) {
        if (other.m_cb != nullptr) {
            other.m_cb->add_cb_ref();
            m_cb = other.m_cb;
            m_ptr = other.m_ptr;
        }
    }

    weak_rc(weak_rc&& other) noexcept
        : m_cb(std::exchange(other.m_cb, nullptr)),
          m_ptr(std::exchange(other.m_ptr, nullptr)),
          m_policy(other.m_policy) {}

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc(const weak_rc<U>& other) noexcept : m_policy(other.m_policy) {
        if (other.m_cb != nullptr) {
            other.m_cb->add_cb_ref();
            m_cb = other.m_cb;
            m_ptr = other.m_ptr;
        }
    }

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc(weak_rc<U>&& other) noexcept
        : m_cb(std::exchange(other.m_cb, nullptr)),
          m_ptr(std::exchange(other.m_ptr, nullptr)),
          m_policy(other.m_policy) {}

    constexpr ~weak_rc() noexcept {
        reset();
    }

    weak_rc& operator=(const weak_rc& rhs) noexcept {
        weak_rc(rhs).swap(*this);
        return *this;
    }

    weak_rc& operator=(weak_rc&& rhs) noexcept {
        weak_rc(std::move(rhs)).swap(*this);
        return *this;
    }

    weak_rc& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc& operator=(const rc<U>& rhs) noexcept {
        weak_rc(rhs).swap(*this);
        return *this;
    }

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc& operator=(const locked_rc<U>& rhs) noexcept {
        weak_rc(rhs).swap(*this);
        return *this;
    }

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc& operator=(const weak_rc<U>& rhs) noexcept {
        weak_rc(rhs).swap(*this);
        return *this;
    }

    template <class U>
        requires details::compatible_pointer<U, T>
    weak_rc& operator=(weak_rc<U>&& rhs) noexcept {
        weak_rc(std::move(rhs)).swap(*this);
        return *this;
    }

    /**
     * @brief Releases this observer's control-block reference.
     */
    constexpr void reset() noexcept {
        m_ptr = nullptr;
        if (auto* cb = std::exchange(m_cb, nullptr)) {
            cb->release_cb_ref();
        }
    }

    void swap(weak_rc& other) noexcept {
        std::swap(m_cb, other.m_cb);
        std::swap(m_ptr, other.m_ptr);
        std::swap(m_policy, other.m_policy);
    }

    /**
     * @brief Returns the invalid-access policy propagated when locking.
     */
    [[nodiscard]] policy get_policy() const noexcept {
        return m_policy;
    }

    /**
     * @brief Returns the current number of strong handles (`rc<T>` and
     *        `locked_rc<T>`) managing the resource, or `0` if expired/shut down.
     */
    [[nodiscard]] std::size_t use_count() const noexcept {
        return m_cb != nullptr ? m_cb->strong_count() : 0;
    }

    /**
     * @brief Returns `true` if the observed resource has expired or been
     *        invalidated by registry shutdown.
     */
    [[nodiscard]] bool expired() const noexcept {
        return m_cb == nullptr || !m_cb->is_valid();
    }

    /**
     * @brief Atomically promotes this observer to a strong `rc<T>` if the
     *        resource is still valid (`strong_count > 0`).
     * @return Valid `rc<T>` if alive; otherwise an empty `rc<T>` preserving `m_policy`.
     */
    [[nodiscard]] rc<T> lock() const noexcept {
        rc<T> result;
        result.m_policy = m_policy;
        if (m_cb != nullptr && m_cb->try_add_strong()) {
            result.m_cb = m_cb;
            result.m_ptr = m_ptr;
        }
        return result;
    }

    /**
     * @brief Owner-based ordering comparison against another `weak_rc<U>`.
     */
    template <class U>
    [[nodiscard]] bool owner_before(const weak_rc<U>& other) const noexcept {
        return std::less<details::control_block*>{}(m_cb, other.m_cb);
    }

    /**
     * @brief Owner-based ordering comparison against an `rc<U>`.
     */
    template <class U>
    [[nodiscard]] bool owner_before(const rc<U>& other) const noexcept {
        return std::less<details::control_block*>{}(m_cb, other.m_cb);
    }

    /**
     * @brief Owner-based ordering comparison against a `locked_rc<U>`.
     */
    template <class U>
    [[nodiscard]] bool owner_before(const locked_rc<U>& other) const noexcept {
        return std::less<details::control_block*>{}(m_cb, other.m_cb);
    }

private:
    details::control_block* m_cb = nullptr;
    element_type* m_ptr = nullptr;
    policy m_policy = policy::no_exceptions;
};

template <class T>
[[nodiscard]] weak_rc<T> rc<T>::weak() const noexcept {
    return weak_rc<T>(*this);
}

template <class T>
[[nodiscard]] weak_rc<T> locked_rc<T>::weak() const noexcept {
    return weak_rc<T>(*this);
}

/**
 * @brief Mixin base class allowing an object managed by `rc::registry` to
 *        obtain `rc<T>` and `weak_rc<T>` handles to itself.
 *
 * @tparam T Derived or base class type (CRTP), which must inherit publicly and
 *           unambiguously from `enable_rc_from_this<T>`.
 */
template <class T>
class enable_rc_from_this : private details::enable_rc_from_this_base {
public:
    using rc_from_this_type = T;

protected:
    constexpr enable_rc_from_this() noexcept = default;
    constexpr enable_rc_from_this(const enable_rc_from_this&) noexcept {}
    constexpr enable_rc_from_this(enable_rc_from_this&&) noexcept {}
    constexpr enable_rc_from_this&
    operator=(const enable_rc_from_this&) noexcept {
        return *this;
    }
    constexpr enable_rc_from_this&
    operator=(enable_rc_from_this&&) noexcept {
        return *this;
    }
    ~enable_rc_from_this() = default;

public:
    /**
     * @brief Returns a strong `rc<T>` sharing ownership of `*this`.
     * @throws bad_weak_rc Unconditionally if `*this` is not managed by an
     *                     active `rc<T>` (e.g., stack-allocated, inside `T::T()`
     *                     before `register_block` runs, inside `T::~T()`, or
     *                     after `~registry()` shutdown).
     *
     * @note `rc_from_this()` MUST NOT branch on `m_weak_this.get_policy()`.
     *       Before `registry::register_block` binds `m_weak_this`, a default-
     *       constructed `weak_rc<T>` defaults to `policy::no_exceptions`, which
     *       would wrongly suppress `bad_weak_rc` inside `T::T(...)` even when
     *       the owning `rc::registry` was configured with `policy::exceptions`.
     *       Moreover, `bad_weak_rc` is an unconditional contract violation
     *       exception matching `std::enable_shared_from_this` (`[util.smartptr.enab]`);
     *       callers wanting a `noexcept` non-throwing check should call
     *       `weak_from_this().lock()`.
     */
    [[nodiscard]] rc<T> rc_from_this() {
        if (auto locked = m_weak_this.lock()) {
            return locked;
        }
        throw bad_weak_rc{};
    }

    /**
     * @brief Returns a strong `rc<const T>` sharing ownership of `*this`.
     * @throws bad_weak_rc Unconditionally if `*this` is not managed by an
     *                     active `rc<T>` (see non-const `rc_from_this()` note).
     */
    [[nodiscard]] rc<const T> rc_from_this() const {
        if (auto locked = m_weak_this.lock()) {
            return locked;
        }
        throw bad_weak_rc{};
    }

    /**
     * @brief Returns a non-owning `weak_rc<T>` observing `*this`.
     */
    [[nodiscard]] weak_rc<T> weak_from_this() noexcept {
        return m_weak_this;
    }

    /**
     * @brief Returns a non-owning `weak_rc<const T>` observing `*this`.
     */
    [[nodiscard]] weak_rc<const T> weak_from_this() const noexcept {
        return m_weak_this;
    }

private:
    friend struct details::enable_rc_from_this_access;
    friend class registry;

    mutable weak_rc<T> m_weak_this{};
};

// ============================================================================
// Pointer Cast Family (`rc::*_pointer_cast`)
// ============================================================================

/**
 * @brief Performs a `static_cast` on the managed pointer of a `const rc<U>&`.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 static_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> static_pointer_cast(const rc<U>& r) noexcept {
    if (auto* raw = r.get()) {
        return rc<T>(r, static_cast<typename rc<T>::element_type*>(raw));
    }
    return rc<T>(r, nullptr);
}

/**
 * @brief Move-enabled `static_pointer_cast` transferring ownership without
 *        atomic reference-count churn.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 static_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> static_pointer_cast(rc<U>&& r) noexcept {
    if (auto* raw = r.get()) {
        return rc<T>(std::move(r),
                     static_cast<typename rc<T>::element_type*>(raw));
    }
    rc<T> empty(r, nullptr);
    r.reset();
    return empty;
}

/**
 * @brief Performs a polymorphic `dynamic_cast` on a single-object `rc<U>` handle.
 */
template <class T, class U>
    requires (!std::is_array_v<T>) && (!std::is_array_v<U>) &&
             (!std::is_void_v<T>) && (!std::is_void_v<U>) &&
             (!std::is_reference_v<T>) && (!std::is_reference_v<U>) &&
             std::is_polymorphic_v<U> &&
             requires(typename rc<U>::element_type* p) {
                 dynamic_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> dynamic_pointer_cast(const rc<U>& r) noexcept {
    if (auto* raw = r.get()) {
        if (auto* casted = dynamic_cast<typename rc<T>::element_type*>(raw)) {
            return rc<T>(r, casted);
        }
    }
    return rc<T>(r, nullptr);
}

/**
 * @brief Move-enabled polymorphic `dynamic_cast` on a single-object `rc<U>` handle.
 *        Leaves @p r untouched if @p r is valid and `dynamic_cast` fails.
 */
template <class T, class U>
    requires (!std::is_array_v<T>) && (!std::is_array_v<U>) &&
             (!std::is_void_v<T>) && (!std::is_void_v<U>) &&
             (!std::is_reference_v<T>) && (!std::is_reference_v<U>) &&
             std::is_polymorphic_v<U> &&
             requires(typename rc<U>::element_type* p) {
                 dynamic_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> dynamic_pointer_cast(rc<U>&& r) noexcept {
    if (auto* raw = r.get()) {
        if (auto* casted = dynamic_cast<typename rc<T>::element_type*>(raw)) {
            return rc<T>(std::move(r), casted);
        }
        return rc<T>(r, nullptr);
    }
    rc<T> empty(r, nullptr);
    r.reset();
    return empty;
}

/**
 * @brief Performs a `const_cast` on the managed pointer of a `const rc<U>&`.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 const_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> const_pointer_cast(const rc<U>& r) noexcept {
    if (auto* raw = r.get()) {
        return rc<T>(r, const_cast<typename rc<T>::element_type*>(raw));
    }
    return rc<T>(r, nullptr);
}

/**
 * @brief Move-enabled `const_pointer_cast` transferring ownership without
 *        atomic reference-count churn.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 const_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> const_pointer_cast(rc<U>&& r) noexcept {
    if (auto* raw = r.get()) {
        return rc<T>(std::move(r),
                     const_cast<typename rc<T>::element_type*>(raw));
    }
    rc<T> empty(r, nullptr);
    r.reset();
    return empty;
}

/**
 * @brief Performs a `reinterpret_cast` on the managed pointer of a `const rc<U>&`.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 reinterpret_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> reinterpret_pointer_cast(const rc<U>& r) noexcept {
    if (auto* raw = r.get()) {
        return rc<T>(r, reinterpret_cast<typename rc<T>::element_type*>(raw));
    }
    return rc<T>(r, nullptr);
}

/**
 * @brief Move-enabled `reinterpret_pointer_cast` transferring ownership without
 *        atomic reference-count churn.
 */
template <class T, class U>
    requires details::castable_handle_types<T, U> &&
             requires(typename rc<U>::element_type* p) {
                 reinterpret_cast<typename rc<T>::element_type*>(p);
             }
[[nodiscard]] rc<T> reinterpret_pointer_cast(rc<U>&& r) noexcept {
    if (auto* raw = r.get()) {
        return rc<T>(std::move(r),
                     reinterpret_cast<typename rc<T>::element_type*>(raw));
    }
    rc<T> empty(r, nullptr);
    r.reset();
    return empty;
}

/**
 * @brief Orthogonal synchronized wrapper composing `locked_rc<T>` with an
 *        external reader/writer shutdown mutex (`std::shared_mutex` by default).
 *
 * @tparam T     Managed resource type.
 * @tparam Mutex Shared-mutex type supporting `std::shared_lock` (readers) and
 *               `std::unique_lock` (shutdown coordinator).
 *
 * @details
 * Worker threads call `with(fn)` to acquire a `std::shared_lock` and execute
 * `fn(*active)` concurrently with other readers, while the registry owner
 * acquires a `std::unique_lock` on the same mutex before invoking `~registry()`.
 */
template <class T, class Mutex>
class synchronized_rc {
public:
    /// @brief Underlying element type (`std::remove_extent_t<T>`).
    using element_type = std::remove_extent_t<T>;

    /// @brief Constructs an unbound `synchronized_rc`.
    synchronized_rc() noexcept = default;

    /**
     * @brief Binds a guarded handle to an external shutdown mutex.
     * @param handle Guarded handle (implicitly accepts `rc<U>` or `locked_rc<U>`).
     * @param mtx    Reference to the subsystem's shutdown mutex (must outlive
     *               calls to `with()`).
     */
    synchronized_rc(locked_rc<T> handle, Mutex& mtx) noexcept
        : m_handle(std::move(handle)), m_mutex(&mtx) {}

    /**
     * @brief Acquires a shared reader lock on `*m_mutex`, locks `m_handle`,
     *        and invokes `fn(*active)` if the resource is still valid.
     *
     * @tparam Fn Callable invocable with `element_type&`.
     * @param fn  Callback executed while holding the shared lock.
     * @return `true` if the resource was valid and @p fn ran; `false` if empty,
     *         unbound, or already shut down.
     */
    template <class Fn>
        requires(!std::is_void_v<T>) && std::invocable<Fn, element_type&>
    bool with(Fn&& fn) const {
        if (m_mutex == nullptr) {
            return false;
        }
        std::shared_lock lock(*m_mutex);
        if (auto active = m_handle.lock()) {
            std::invoke(std::forward<Fn>(fn), *active);
            return true;
        }
        return false;
    }

    /**
     * @brief Returns a const reference to the underlying `locked_rc<T>`.
     */
    [[nodiscard]] const locked_rc<T>& underlying() const noexcept {
        return m_handle;
    }

    /**
     * @brief Returns a non-owning `weak_rc<T>` observing the underlying resource.
     */
    [[nodiscard]] weak_rc<T> weak() const noexcept {
        return m_handle.weak();
    }

private:
    locked_rc<T> m_handle{};
    Mutex* m_mutex = nullptr;
};

/**
 * @brief Central coordinator for intrusive reference-counted resources.
 *
 * @details
 * Tracks active control blocks in a contiguous `std::vector` with O(1)
 * swap-and-pop removal (`m_registry_index`). Upon destruction (`~registry()`),
 * immediately zeroes `strong_count` across all tracked blocks and destroys all
 * remaining resources without waiting for outstanding handles.
 */
class registry {
public:
    /**
     * @brief Constructs a registry with the specified invalid-access policy.
     * @param p Policy inherited by all handles created from this registry.
     */
    explicit registry(policy p = policy::no_exceptions) noexcept
        : m_policy(p) {}

    /**
     * @brief Immediately invalidates all active handles and destroys remaining
     *        managed resources without blocking.
     *
     * @note Callers must ensure no concurrent `make_rc()` or `adopt_rc()` calls
     *       are in flight when `~registry()` runs (e.g., via thread join or
     *       an external `std::shared_mutex`).
     */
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
                // Case A: registry won invalidation (N -> 0); account for this
                // block's reserved pending-unregister slot and destroy
                // immediately without blocking.
                {
                    std::lock_guard lock(m_mutex);
                    cb->m_detached_by_shutdown = false;
                    --m_pending_unregisters;
                }
                cb->destroy_resource();
            }
            // Case B: if (prev >> strong_shift) == 0, a handle thread already
            // transitioned 1 -> 0 before snapshot.swap() and will clear
            // cb->m_detached_by_shutdown and decrement m_pending_unregisters
            // inside unregister(cb) under m_mutex.
            cb->release_cb_ref();
        }

        std::unique_lock lock(m_mutex);
        m_unregister_cv.wait(lock, [this] {
            return m_pending_unregisters == 0;
        });
    }

    registry(const registry&) = delete;
    registry& operator=(const registry&) = delete;
    registry(registry&&) = delete;
    registry& operator=(registry&&) = delete;

    /**
     * @brief Returns the invalid-access policy configured for this registry.
     */
    [[nodiscard]] policy get_policy() const noexcept {
        return m_policy;
    }

    /**
     * @brief Constructs a single object of type @p T in-place alongside its
     *        control block in a single heap allocation.
     *
     * @tparam T    Non-array, non-void, non-reference, nothrow-destructible type.
     * @tparam Args Constructor argument types forwarded to `T::T(Args...)`.
     * @param args  Arguments forwarded to `T`'s constructor.
     * @return Valid `rc<T>`, or empty `rc<T>` if shutting down under
     *         `policy::no_exceptions`.
     * @throws registry_shutdown_error If shutting down under `policy::exceptions`.
     */
    template <class T, class... Args>
        requires(!std::is_array_v<T>) && (!std::is_reference_v<T>) &&
                (!std::is_void_v<T>) && std::constructible_from<T, Args...> &&
                std::destructible<T>
    [[nodiscard]] rc<T> make_rc(Args&&... args) {
        auto* cb = new details::in_place_control_block<T>(
            this, m_policy, std::forward<Args>(args)...);
        return register_block<T>(cb, cb->ptr());
    }

    /**
     * @brief Constructs an unbounded array `T[]` of @p count default-initialized
     *        elements in a single over-aligned allocation.
     *
     * @tparam T    Unbounded array type `Element[]`.
     * @param count Number of elements to construct.
     * @return Valid `rc<T>`, or empty `rc<T>` if shutting down under
     *         `policy::no_exceptions`.
     * @throws registry_shutdown_error If shutting down under `policy::exceptions`.
     */
    template <class T>
        requires std::is_unbounded_array_v<T> &&
                 std::default_initializable<std::remove_extent_t<T>> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> make_rc(std::size_t count) {
        using element = std::remove_extent_t<T>;
        auto* cb = details::array_in_place_control_block<element>::create_default(
            this, m_policy, count);
        return register_block<T>(cb, cb->data());
    }

    /**
     * @brief Constructs an unbounded array `T[]` of @p count elements copy-
     *        initialized from @p value in a single over-aligned allocation.
     *
     * @tparam T    Unbounded array type `Element[]`.
     * @param count Number of elements to construct.
     * @param value Value copied into each element.
     * @return Valid `rc<T>`, or empty `rc<T>` if shutting down under
     *         `policy::no_exceptions`.
     * @throws registry_shutdown_error If shutting down under `policy::exceptions`.
     */
    template <class T>
        requires std::is_unbounded_array_v<T> &&
                 std::copy_constructible<std::remove_extent_t<T>> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> make_rc(std::size_t count,
                                const std::remove_extent_t<T>& value) {
        using element = std::remove_extent_t<T>;
        auto* cb = details::array_in_place_control_block<element>::create_fill(
            this, m_policy, count, value);
        return register_block<T>(cb, cb->data());
    }

    /**
     * @brief Constructs a bounded array `T[N]` of `N` default-initialized
     *        elements in a single over-aligned allocation.
     *
     * @tparam T Bounded array type `Element[N]`.
     * @return Valid `rc<T>`, or empty `rc<T>` if shutting down under
     *         `policy::no_exceptions`.
     * @throws registry_shutdown_error If shutting down under `policy::exceptions`.
     */
    template <class T>
        requires std::is_bounded_array_v<T> &&
                 std::default_initializable<std::remove_extent_t<T>> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> make_rc() {
        using element = std::remove_extent_t<T>;
        constexpr std::size_t count = std::extent_v<T>;
        auto* cb = details::array_in_place_control_block<element>::create_default(
            this, m_policy, count);
        return register_block<T>(cb, cb->data());
    }

    /**
     * @brief Constructs a bounded array `T[N]` of `N` elements copy-initialized
     *        from @p value in a single over-aligned allocation.
     *
     * @tparam T    Bounded array type `Element[N]`.
     * @param value Value copied into each element.
     * @return Valid `rc<T>`, or empty `rc<T>` if shutting down under
     *         `policy::no_exceptions`.
     * @throws registry_shutdown_error If shutting down under `policy::exceptions`.
     */
    template <class T>
        requires std::is_bounded_array_v<T> &&
                 std::copy_constructible<std::remove_extent_t<T>> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> make_rc(const std::remove_extent_t<T>& value) {
        using element = std::remove_extent_t<T>;
        constexpr std::size_t count = std::extent_v<T>;
        auto* cb = details::array_in_place_control_block<element>::create_fill(
            this, m_policy, count, value);
        return register_block<T>(cb, cb->data());
    }

    /**
     * @brief Adopts ownership of an existing heap object allocated via `new`.
     *
     * @tparam T  Object type (must have a virtual destructor or be `final` if
     *            polymorphic).
     * @param ptr Raw pointer to adopt (if `nullptr`, returns an empty `rc<T>`
     *            preserving `m_policy`).
     * @return Valid `rc<T>`, or empty `rc<T>` if @p ptr is `nullptr` or if
     *         shutting down under `policy::no_exceptions`.
     * @throws registry_shutdown_error If shutting down under `policy::exceptions`.
     */
    template <class T>
        requires(!std::is_array_v<T>) && (!std::is_void_v<T>) &&
                (!std::is_function_v<T>) &&
                (!std::is_polymorphic_v<T> ||
                 std::has_virtual_destructor_v<T> || std::is_final_v<T>) &&
                std::destructible<T>
    [[nodiscard]] rc<T> adopt_rc(T* ptr) {
        if (ptr == nullptr) {
            rc<T> empty;
            empty.m_policy = m_policy;
            return empty;
        }
        details::pointer_control_block<T>* cb = nullptr;
        try {
            cb = new details::pointer_control_block<T>(this, m_policy, ptr);
        } catch (...) {
            delete ptr;
            throw;
        }
        return register_block<T>(cb, ptr);
    }

    /**
     * @brief Adopts ownership of an existing heap array allocated via `new[]`.
     *
     * @tparam T  Unbounded array type `Element[]`.
     * @param ptr Raw array pointer to adopt (if `nullptr`, returns an empty
     *            `rc<T>` preserving `m_policy`).
     * @return Valid `rc<T>`, or empty `rc<T>` if @p ptr is `nullptr` or if
     *         shutting down under `policy::no_exceptions`.
     * @throws registry_shutdown_error If shutting down under `policy::exceptions`.
     */
    template <class T>
        requires std::is_unbounded_array_v<T> &&
                 std::destructible<std::remove_extent_t<T>>
    [[nodiscard]] rc<T> adopt_rc(std::remove_extent_t<T>* ptr) {
        using element = std::remove_extent_t<T>;
        if (ptr == nullptr) {
            rc<T> empty;
            empty.m_policy = m_policy;
            return empty;
        }
        details::array_pointer_control_block<element>* cb = nullptr;
        try {
            cb = new details::array_pointer_control_block<element>(
                this, m_policy, ptr);
        } catch (...) {
            delete[] ptr;
            throw;
        }
        return register_block<T>(cb, ptr);
    }

private:
    friend class details::control_block;

    /**
     * @brief Atomically inserts @p cb into `m_blocks` if not shutting down, or
     *        destroys @p cb and reports shutdown otherwise.
     */
    [[nodiscard]] details::control_block*
    insert_or_destroy(details::control_block* cb) {
        bool inserted = false;
        {
            std::lock_guard lock(m_mutex);
            if (!m_shutting_down) {
                cb->m_registry_index = m_blocks.size();
                m_blocks.push_back(cb);
                inserted = true;
            }
        }
        if (inserted) {
            return cb;
        }
        cb->destroy_resource();
        delete cb;
        if (m_policy == policy::exceptions) {
            throw registry_shutdown_error(
                "Cannot create or adopt resource on shut-down registry");
        }
        return nullptr;
    }

    /**
     * @brief Registers @p cb with the registry, wraps it in an `rc<T>`, and
     *        binds `enable_rc_from_this` if @p T derives from it.
     */
    template <class T>
    [[nodiscard]] rc<T> register_block(details::control_block* cb,
                                       std::remove_extent_t<T>* ptr) {
        details::control_block* registered = insert_or_destroy(cb);
        rc<T> handle(registered, registered != nullptr ? ptr : nullptr,
                     m_policy);
        if constexpr (!std::is_array_v<T> && !std::is_void_v<T> &&
                      std::is_base_of_v<details::enable_rc_from_this_base,
                                        std::remove_cv_t<T>>) {
            if (handle) {
                details::enable_rc_from_this_access::bind(
                    handle, const_cast<std::remove_cv_t<T>*>(ptr));
            }
        }
        return handle;
    }

    /**
     * @brief Unregisters @p cb on normal `1 -> 0` expiration or notifies
     *        `~registry()` if shutdown already detached @p cb.
     */
    void unregister(details::control_block* cb) noexcept {
        bool release_reg_ref = false;
        {
            std::lock_guard lock(m_mutex);
            if (!m_shutting_down &&
                cb->m_registry_index != details::control_block::invalid_index) {
                const std::size_t idx = cb->m_registry_index;
                details::control_block* back = m_blocks.back();
                m_blocks[idx] = back;
                back->m_registry_index = idx;
                m_blocks.pop_back();
                cb->m_registry_index = details::control_block::invalid_index;
                release_reg_ref = true;
            } else if (cb->m_detached_by_shutdown) {
                cb->m_detached_by_shutdown = false;
                if (--m_pending_unregisters == 0) {
                    m_unregister_cv.notify_one();
                }
            }
        }
        if (release_reg_ref) {
            cb->release_cb_ref();
        }
    }

    policy m_policy;
    std::mutex m_mutex;
    std::condition_variable m_unregister_cv;
    std::vector<details::control_block*> m_blocks;
    std::size_t m_pending_unregisters = 0;
    bool m_shutting_down = false;
};

inline void details::control_block::release_strong() noexcept {
    uint64_t cur = m_state.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t count = (cur >> strong_shift);
        if (count == 0) {
            // Already invalidated by ~registry(); just release handle's cb_ref.
            release_cb_ref();
            return;
        }
        if (m_state.compare_exchange_weak(
                cur, cur - strong_one,
                std::memory_order_acq_rel,
                std::memory_order_relaxed)) {
            if (count == 1) {
                // Transitioned 1 -> 0: retain our m_cb_ref until after
                // unregister() and destroy_resource() finish so the control
                // block cannot be deallocated mid-teardown.
                m_registry->unregister(this);
                destroy_resource();
            }
            release_cb_ref();
            return;
        }
    }
}

} // namespace rc

/**
 * @brief `std::hash` specialization for `rc::rc<T>` hashing `handle.get()`.
 */
template <class T>
struct std::hash<rc::rc<T>> {
    [[nodiscard]] std::size_t operator()(const rc::rc<T>& handle) const noexcept {
        using ptr_type = typename rc::rc<T>::element_type*;
        return std::hash<ptr_type>{}(handle.get());
    }
};

/**
 * @brief `std::hash` specialization for `rc::locked_rc<T>` hashing `handle.valid_ptr()`.
 */
template <class T>
struct std::hash<rc::locked_rc<T>> {
    [[nodiscard]] std::size_t
    operator()(const rc::locked_rc<T>& handle) const noexcept {
        using ptr_type = typename rc::locked_rc<T>::element_type*;
        return std::hash<ptr_type>{}(handle.valid_ptr());
    }
};