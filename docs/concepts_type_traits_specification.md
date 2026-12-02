# Formalizing `rc::rc<T>` and `rc::locked_rc<T>` with C++20/23 Concepts & Type Traits

This document identifies where standard C++20/23 `<concepts>` and `<type_traits>` can replace informal prose requirements in `design_review.md` with compile-time contracts, SFINAE-friendly overloads, and `static_assert` invariants—including full support for single objects (`T`), unbounded arrays (`T[]`), and bounded arrays (`T[N]`), as well as type-erased `void` / `const void` handles.

## 1. Handle Conversion Constraints (`U` $\rightarrow$ `T` for Objects, Arrays, & `void`)

### Design Doc Reference

* **Sections 5.1, 5.2, 6.2, 7:** Converting constructors and assignment operators between `rc<U>` / `rc<T>` and `locked_rc<U>` / `locked_rc<T>`, supporting:

  * Single objects: `derived*` $\rightarrow$ `base*` (including multiple/virtual inheritance), `T*` $\rightarrow$ `const T*`, and `T*` $\rightarrow$ `void*` / `const void*`.

  * Arrays: `T[]` $\rightarrow$ `const T[]`, `T[N]` $\rightarrow$ `const T[N]`, bounded-to-unbounded `T[N]` $\rightarrow$ `T[]`, and type-erased array retention `T[]` / `T[N]` $\rightarrow$ `void` / `const void` (while rejecting unsafe `Derived[]` $\rightarrow$ `Base[]` pointer-stride conversions and rejecting array-to-single-object decay `T[]` $\rightarrow$ `T`).

### Formalization (`compatible_pointer<U, T>`)

Matching C++20 `std::shared_ptr`'s exact `[util.smartptr.shared]` pointer-compatibility rule:

* When `T` is `void` (or `const void`), `std::remove_extent_t<U>*` must be convertible to `T*` (so `rc<int[]>` $\rightarrow$ `rc<void>` and `rc<const int[]>` $\rightarrow$ `rc<const void>` succeed while `rc<const int[]>` $\rightarrow$ `rc<void>` is properly rejected).

* When neither `U` nor `T` is an array, `U*` must be implicitly convertible to `T*`.

* When either `U` or `T` is an array (and `T` is not `void`), `U(*)` must be implicitly convertible to `T(*)`.

```c++
namespace rc::details {

    // Mirrors C++20 std::shared_ptr's [util.smartptr.shared] pointer-compatibility rule:
    // - If T is (cv) void and U is not a function: std::remove_extent_t<U>* -> T*
    //   (allows rc<U> and rc<U[]> / rc<U[N]> -> rc<void> / rc<const void>).
    // - If neither U nor T is an array: U* -> T*.
    // - If either U or T is an array:   U(*) -> T(*)
    //   (allows T[] -> const T[], T[N] -> const T[N], T[N] -> T[],
    //    and rejects Derived[] -> Base[] and T[] -> T).
    template<class U, class T>
    concept compatible_pointer =
        (std::is_void_v<T> && !std::is_function_v<U> &&
         std::convertible_to<std::remove_extent_t<U>*, T*>) ||
        (!std::is_array_v<U> && !std::is_array_v<T> && std::convertible_to<U*, T*>) ||
        ((std::is_array_v<U> || std::is_array_v<T>) && std::convertible_to<U(*), T(*)>);

}

```

#### Application on `rc<T>` and `locked_rc<T>`

```c++
template<class U>
    requires details::compatible_pointer<U, T>
rc(const rc<U>& other) noexcept;

template<class U>
    requires details::compatible_pointer<U, T>
rc(rc<U>&& other) noexcept;

template<class U>
    requires details::compatible_pointer<U, T>
rc& operator=(const rc<U>& rhs) noexcept;

template<class U>
    requires details::compatible_pointer<U, T>
rc& operator=(rc<U>&& rhs) noexcept;

// Implicit converting constructor on locked_rc<T>
template<class U>
    requires details::compatible_pointer<U, T>
locked_rc(const rc<U>& other) noexcept;

template<class U>
    requires details::compatible_pointer<U, T>
locked_rc(const locked_rc<U>& other) noexcept;

template<class U>
    requires details::compatible_pointer<U, T>
locked_rc(locked_rc<U>&& other) noexcept;

```

**Invariants Enforced:**

* `std::convertible_to<rc<Derived>, rc<Base>>` evaluates to `true`.

* `std::convertible_to<rc<Base>, rc<Derived>>` cleanly evaluates to `false` without instantiating the body.

* `std::convertible_to<rc<int[4]>, rc<int[]>>`, `std::convertible_to<rc<int[4]>, rc<const int[]>>`, and `std::convertible_to<rc<int[]>, rc<void>>` evaluate to `true`.

* `std::convertible_to<rc<const int[]>, rc<void>>`, `std::convertible_to<rc<Derived[]>, rc<Base[]>>`, and `std::convertible_to<rc<int[]>, rc<int>>` evaluate to `false`.

## 2. Element Access & Subscript Constraints (`std::is_array_v<T>`)

### Design Doc Reference

* **Sections 5.1 & 6.1:** Single-object handles expose `operator->` and `operator*`, whereas array handles (`rc<T[]>` and `rc<T[N]>`) expose `operator[](std::ptrdiff_t idx)` and omit `operator->` and `operator*`.

### Formalization (`std::remove_extent_t<T>` & `requires std::is_array_v<T>`)

```c++
template<class T>
class rc {
public:
    using element_type = std::remove_extent_t<T>;

    // Single-object dereference (constrained out for arrays and void)
    [[nodiscard]] element_type* operator->() const
        requires (!std::is_array_v<T> && !std::is_void_v<T>);

    [[nodiscard]] element_type& operator*() const
        requires (!std::is_array_v<T> && !std::is_void_v<T>);

    // Array subscript access (enabled only for T[] and T[N])
    [[nodiscard]] element_type& operator[](std::ptrdiff_t idx) const
        requires std::is_array_v<T>;

    [[nodiscard]] element_type* get() const noexcept;
};

```

**Invariants Enforced:**

* Calling `arr->foo()` or `*arr` on `rc<int[]>` or `rc<int[4]>` fails cleanly at overload resolution instead of producing a confusing error inside the member body.

* Calling `obj[0]` on a single-object `rc<Texture>` is rejected at compile time.

* `rc<void>` (formed via type-erased conversion) cleanly disables `operator*`, `operator->`, and `operator[]` while keeping `get()` valid.

## 3. Heterogeneous Comparison & Hashing Constraints

### Design Doc Reference

* **Sections 5.1, 5.2, & 5.3:** Pointer-based `operator==` and `operator<=>` across `rc<T>` / `rc<U>` and `locked_rc<T>` / `locked_rc<U>` (comparing `element_type*`), `nullptr` comparisons, and `std::hash` specialization.

### Formalization (`std::common_type_t` & `std::three_way_comparable_with`)

Using `element_type*` (i.e., `std::remove_extent_t<T>*`) ensures comparisons work uniformly across single objects (`rc<Derived> == rc<Base>`), type-erased handles (`rc<void> == rc<int>`), and arrays (`rc<int[4]> == rc<int[]>`, `rc<int[]> == rc<const int[]>`). The exact same constraints apply to both `rc<T>` and `locked_rc<T>`:

```c++
template<class U>
    requires requires {
        typename std::common_type_t<element_type*, typename rc<U>::element_type*>;
    }
[[nodiscard]] bool operator==(const rc<U>& rhs) const noexcept {
    using common_ptr = std::common_type_t<element_type*, typename rc<U>::element_type*>;
    return static_cast<common_ptr>(m_ptr) == static_cast<common_ptr>(rhs.m_ptr);
}

template<class U>
    requires std::three_way_comparable_with<element_type*, typename rc<U>::element_type*>
[[nodiscard]] auto operator<=>(const rc<U>& rhs) const noexcept {
    return std::compare_three_way{}(m_ptr, rhs.m_ptr);
}

// Identical constraints apply to locked_rc<T>:
template<class U>
    requires requires {
        typename std::common_type_t<element_type*, typename locked_rc<U>::element_type*>;
    }
[[nodiscard]] bool operator==(const locked_rc<U>& rhs) const noexcept;

template<class U>
    requires std::three_way_comparable_with<element_type*, typename locked_rc<U>::element_type*>
[[nodiscard]] auto operator<=>(const locked_rc<U>& rhs) const noexcept;

```

**Invariants Enforced:**

* Prevents comparing unrelated handle types (e.g., `rc<Texture> == rc<AudioBuffer>` or `rc<int[]> == rc<float[]>`) at overload resolution time.

* Allows comparing `rc<Derived>` with `rc<Base>` (under multiple inheritance), `rc<void>` with `rc<int>`, and `rc<int[4]>` with `rc<int[]>`.

## 4. Factory Construction (`registry::make_rc`) for Objects & Arrays

### Design Doc Reference

* **Section 5.4 & Section 6.3 (`make_rc`):**

  * Single-object `make_rc<T>(Args&&...)` constructs `T` in-place inside `in_place_control_block<T>`.

  * Unbounded array `make_rc<T[]>(count)` / `make_rc<T[]>(count, value)` and bounded array `make_rc<T[N]>()` / `make_rc<T[N]>(value)` construct elements in-place inside `array_in_place_control_block<element_type>`.

* **Section 2.3, 6.4, & 11:** User destructors execute inside `destroy_resource() noexcept`.

### Formalization (`std::is_unbounded_array_v`, `std::is_bounded_array_v`, `std::constructible_from`, `std::destructible`)

Note that in C++20 `<concepts>`, `std::destructible<T>` is defined directly as `std::is_nothrow_destructible_v<T>`. Requiring `std::destructible<T>` on `make_rc` rejects both throwing destructors (`~T() noexcept(false)`) and incomplete types (`class ForwardDeclared;`) cleanly during overload resolution (SFINAE) before any template body is instantiated:

```c++
// 1. Single-object in-place construction
template<class T, class... Args>
    requires (!std::is_array_v<T>)
          && (!std::is_reference_v<T>)
          && (!std::is_void_v<T>)
          && std::constructible_from<T, Args...>
          && std::destructible<T> // Equivalent to std::is_nothrow_destructible_v<T>; also rejects incomplete types
[[nodiscard]] rc<T> make_rc(Args&&... args);

// 2. Unbounded array default/value-initialized construction: make_rc<U[]>(count)
template<class T>
    requires std::is_unbounded_array_v<T>
          && std::default_initializable<std::remove_extent_t<T>>
          && std::destructible<std::remove_extent_t<T>>
[[nodiscard]] rc<T> make_rc(std::size_t count);

// 3. Unbounded array fill construction: make_rc<U[]>(count, value)
template<class T>
    requires std::is_unbounded_array_v<T>
          && std::copy_constructible<std::remove_extent_t<T>>
          && std::destructible<std::remove_extent_t<T>>
[[nodiscard]] rc<T> make_rc(std::size_t count, const std::remove_extent_t<T>& value);

// 4. Bounded array default/value-initialized construction: make_rc<U[N]>()
template<class T>
    requires std::is_bounded_array_v<T>
          && std::default_initializable<std::remove_extent_t<T>>
          && std::destructible<std::remove_extent_t<T>>
[[nodiscard]] rc<T> make_rc();

// 5. Bounded array fill construction: make_rc<U[N]>(value)
template<class T>
    requires std::is_bounded_array_v<T>
          && std::copy_constructible<std::remove_extent_t<T>>
          && std::destructible<std::remove_extent_t<T>>
[[nodiscard]] rc<T> make_rc(const std::remove_extent_t<T>& value);

```

#### Destructor `noexcept` Invariant (`static_assert`)

As defense-in-depth alongside the `std::destructible` constraint, all four control-block templates (`in_place_control_block<T>`, `pointer_control_block<T>`, `array_in_place_control_block<Element>`, and `array_pointer_control_block<Element>`) enforce:

```c++
static_assert(std::is_nothrow_destructible_v<Element>,
    "Managed type must be nothrow-destructible (destroy_resource is noexcept)");

```

#### In-Place Storage Alignment & Layout Traits

* **Single object (`in_place_control_block<T>`):**

  ```c++
  alignas(T) std::byte m_storage[sizeof(T)];
  
  ```

* **Array (`array_in_place_control_block<Element>`):**

  * Trailing element storage offset must respect `alignof(Element)` (via `std::align` or over-aligned `::operator new(total_bytes, std::align_val_t{std::max(alignof(array_in_place_control_block<Element>), alignof(Element))})`), and `const_cast<std::remove_cv_t<Element>*>` is used during construction so `make_rc<const int[]>(count)` and `make_rc<const Texture>(args...)` work cleanly.

## 5. Raw Pointer Adoption (`registry::adopt_rc`)

### Design Doc Reference

* **Section 5.4 & Section 6.3 (`adopt_rc`):**

  * Single-object `adopt_rc<T>(T* ptr)` adopts `ptr` and destroys it via `delete ptr`.

  * Unbounded array `adopt_rc<T[]>(element_type* ptr)` adopts `ptr` and destroys it via `delete[] ptr`.

  * Bounded array `adopt_rc<T[N]>(...)` is disallowed (because raw `new T[N]` decays to `T*` without compile-time extent verification).

### Formalization (`std::is_unbounded_array_v`, `std::is_polymorphic_v`, `std::has_virtual_destructor_v`, `std::is_final_v`)

For polymorphic types, `adopt_rc<T>(T*)` requires either `std::has_virtual_destructor_v<T>` or `std::is_final_v<T>` (since a `final` leaf class cannot be further derived, guaranteeing `T` is the most-derived dynamic type even if an ancestor omitted a virtual destructor):

```c++
// 1. Single-object adoption
template<class T>
    requires (!std::is_array_v<T>)
          && (!std::is_void_v<T>)
          && (!std::is_function_v<T>)
          && (!std::is_polymorphic_v<T> || std::has_virtual_destructor_v<T> || std::is_final_v<T>)
          && std::destructible<T> // Rejects throwing destructors & incomplete types at SFINAE time
[[nodiscard]] rc<T> adopt_rc(T* ptr);

// 2. Unbounded array adoption (T is U[])
template<class T>
    requires std::is_unbounded_array_v<T>
          && std::destructible<std::remove_extent_t<T>>
[[nodiscard]] rc<T> adopt_rc(std::remove_extent_t<T>* ptr);

// Note: std::is_bounded_array_v<T> (e.g., adopt_rc<int[4]>(ptr)) has no matching overload
// and is rejected at compile time.

```

**Invariants Enforced:**

* Non-`final` polymorphic base classes (`struct IRenderable { virtual void draw() = 0; };`) are **rejected at compile time** in `adopt_rc<IRenderable>(ptr)` unless `std::has_virtual_destructor_v<IRenderable>` is `true`, while `final` leaf classes (`struct FinalRenderer final : IRenderable { ... };`) are safely permitted.

* `adopt_rc<int[]>(new int[10])` resolves cleanly to the `delete[]` overload, while `adopt_rc<int[10]>(new int[10])` is rejected at compile time.

## 6. Class Template & Incomplete Type Support (`rc<T>` / `locked_rc<T>`)

### Design Doc Reference

* **Sections 5.1, 5.2, 6.1, 7.2:** `rc<T>` and `locked_rc<T>` mirror `std::shared_ptr<T>` and `std::weak_ptr<T>` ergonomics, including forward-declared incomplete types (`rc<class Texture>`) and array types (`rc<Texture[]>`, `rc<Texture[4]>`).

### Formalization (Incomplete Type Safety & `static_assert` Guards)

* **At class scope (`class rc<T>`, `class locked_rc<T>`):**

  * Avoid `static_assert(sizeof(T) > 0)` at class scope so forward-declared types (`rc<class Texture>`) remain valid until `make_rc<T>` or `adopt_rc<T>` is instantiated.

  * Reject non-pointable types at class instantiation time:

    ```c++
    static_assert(!std::is_reference_v<T>, "rc<T> cannot hold a reference type");
    static_assert(!std::is_function_v<T>,  "rc<T> cannot hold a function type");
    
    ```

## 7. Atomic & Layout Invariants (`control_block` & Handle Types)

### Design Doc Reference

* **Sections 7.2, 8.1, & 9.3:** `control_block` uses lock-free `std::atomic<uint64_t>` / `std::atomic<uint32_t>` / `std::atomic<bool>`, and handles are `constexpr` default-constructible and `noexcept`-movable.

### Formalization (`static_assert` Compile-Time Contract Checks)

Place these `static_assert` checks alongside `control_block`, `rc<T>`, and `locked_rc<T>` definitions to lock in ABI and concurrency invariants:

```c++
// 1. Lock-free atomic guarantees on target platform
static_assert(std::atomic<uint64_t>::is_always_lock_free,
    "64-bit packed m_state must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free,
    "32-bit m_cb_refs must be lock-free");
static_assert(std::atomic<bool>::is_always_lock_free,
    "bool m_unregistered must be lock-free");

// 2. Handle special member noexcept guarantees (for single objects and arrays)
template<class T>
void verify_handle_invariants() {
    static_assert(std::is_nothrow_default_constructible_v<rc<T>>);
    static_assert(std::is_nothrow_copy_constructible_v<rc<T>>);
    static_assert(std::is_nothrow_move_constructible_v<rc<T>>);
    static_assert(std::is_nothrow_copy_assignable_v<rc<T>>);
    static_assert(std::is_nothrow_move_assignable_v<rc<T>>);
    static_assert(std::is_nothrow_destructible_v<rc<T>>);

    static_assert(std::is_nothrow_default_constructible_v<locked_rc<T>>);
    static_assert(std::is_nothrow_copy_constructible_v<locked_rc<T>>);
    static_assert(std::is_nothrow_move_constructible_v<locked_rc<T>>);
    static_assert(std::is_nothrow_copy_assignable_v<locked_rc<T>>);
    static_assert(std::is_nothrow_move_assignable_v<locked_rc<T>>);
    static_assert(std::is_nothrow_destructible_v<locked_rc<T>>);
}

```

## 8. Summary Mapping Table

| Design Area | Standard Concept / Trait | Purpose | 
| ----- | ----- | ----- | 
| **Handle Conversions (`U`** $\rightarrow$ **`T`)** | `std::convertible_to<std::remove_extent_t<U>*, T*>` (`void`), `std::convertible_to<U*, T*>` (objects), `std::convertible_to<U(*), T(*)>` (arrays) | Enables SFINAE-safe derived-to-base, `const`, `T[N]` $\rightarrow$ `T[]`, and `T[]` $\rightarrow$ `void` conversions while rejecting `Derived[]` $\rightarrow$ `Base[]`. | 
| **Element Access (`->` / `*` vs. `[]`)** | `std::is_array_v<T>`, `std::is_void_v<T>`, `std::remove_extent_t<T>` | Enables `operator[]` exclusively on `T[]` / `T[N]`, `operator->` / `operator*` exclusively on non-array non-`void` types. | 
| **Heterogeneous Equality** | `typename std::common_type_t<element_type*, typename Handle<U>::element_type*>` | Constrains `operator==` on both `rc<T>` and `locked_rc<T>` to compatible object, array, or `void` pointer types. | 
| **Three-Way Comparison** | `std::three_way_comparable_with<element_type*, typename Handle<U>::element_type*>` | Constrains `operator<=>` on both `rc<T>` and `locked_rc<T>` to valid pointer comparisons. | 
| **Factory (`make_rc`)** | `std::is_unbounded_array_v<T>`, `std::is_bounded_array_v<T>`, `std::constructible_from`, `std::default_initializable` | Dispatches single-object, `T[]`, and `T[N]` in-place construction cleanly. | 
| **Destructor Safety** | `std::destructible<Element>` (`std::is_nothrow_destructible_v<Element>`) | Rejects throwing destructors and incomplete types at SFINAE time; guarantees `destroy_resource() noexcept` cannot terminate. | 
| **Adoption (`adopt_rc`)** | `!std::is_polymorphic_v<T> &#124;&#124; std::has_virtual_destructor_v<T> &#124;&#124; std::is_final_v<T>` | Prevents UB from `delete base_ptr` without a virtual destructor while allowing `final` leaf classes and `T[]` (`delete[]`). | 
| **Lock-Free Atomics** | `std::atomic<T>::is_always_lock_free` | Enforces at compile time that `m_state`, `m_cb_refs`, and `m_unregistered` never fall back to internal spinlocks. | 
| **Handle Exception Safety** | `std::is_nothrow_*_v<rc<T>>` | Guarantees all handle copy, move, default-construct, and destroy operations are `noexcept`. | 
