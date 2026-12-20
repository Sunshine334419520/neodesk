#pragma once

#include <cassert>
#include <cstdlib>
#include <type_traits>
#include <utility>
#include <variant>

namespace neobase {

namespace detail {

[[noreturn]] inline void AbortResultAccess(const char* message) {
  (void)message;
  assert(false && "neobase::Result: invalid state access");
  std::abort();
}

}  // namespace detail

// Generic result type: holds either a value T or an error E.
//
// Usage:
//   Result<int, Error> Parse();
//   Result<int, Error> r1 = 42;                 // value
//   Result<int, Error> r2 = Error{...};         // error
//   if (r) { use(*r); } else { use(r.error()); }
//
// Preconditions:
//   - value(), *, -> require has_value()
//   - error() requires !has_value()
//   Violating these aborts (assert in debug, std::abort in release).
//   No exceptions are thrown by Result itself.
template <class T, class E>
class Result {
  static_assert(!std::is_void_v<T>, "use Result<void, E> specialization");
  static_assert(std::is_object_v<T> && !std::is_array_v<T>,
                "T must be a non-array object type");
  static_assert(std::is_object_v<E> && !std::is_array_v<E>,
                "E must be a non-array object type");
  static_assert(!std::is_same_v<T, E>,
                "T and E must be distinct types");

 public:
  using value_type = T;
  using error_type = E;

  template <class U>
    requires(!std::is_same_v<std::remove_cvref_t<U>, Result> &&
             !std::is_same_v<std::remove_cvref_t<U>, E> &&
             std::is_constructible_v<T, U>)
  Result(U&& value)  // NOLINT(google-explicit-constructor)
      : storage_(std::in_place_type<T>, std::forward<U>(value)) {}

  Result(const E& error)  // NOLINT(google-explicit-constructor)
      : storage_(std::in_place_type<E>, error) {}

  Result(E&& error)  // NOLINT(google-explicit-constructor)
      : storage_(std::in_place_type<E>, std::move(error)) {}

  Result(const Result&) = default;
  Result(Result&&) = default;
  Result& operator=(const Result&) = default;
  Result& operator=(Result&&) = default;
  ~Result() = default;

  bool has_value() const noexcept {
    return std::holds_alternative<T>(storage_);
  }

  explicit operator bool() const noexcept { return has_value(); }

  T& value() & {
    EnsureValue();
    return std::get<T>(storage_);
  }
  const T& value() const& {
    EnsureValue();
    return std::get<T>(storage_);
  }
  T&& value() && {
    EnsureValue();
    return std::get<T>(std::move(storage_));
  }
  const T&& value() const&& {
    EnsureValue();
    return std::get<T>(std::move(storage_));
  }

  E& error() & {
    EnsureError();
    return std::get<E>(storage_);
  }
  const E& error() const& {
    EnsureError();
    return std::get<E>(storage_);
  }
  E&& error() && {
    EnsureError();
    return std::get<E>(std::move(storage_));
  }
  const E&& error() const&& {
    EnsureError();
    return std::get<E>(std::move(storage_));
  }

  T& operator*() & { return value(); }
  const T& operator*() const& { return value(); }
  T&& operator*() && { return std::move(*this).value(); }
  const T&& operator*() const&& { return std::move(*this).value(); }

  T* operator->() { return &value(); }
  const T* operator->() const { return &value(); }

  template <class U>
  T value_or(U&& default_value) const& {
    if (has_value()) {
      return std::get<T>(storage_);
    }
    return static_cast<T>(std::forward<U>(default_value));
  }

  template <class U>
  T value_or(U&& default_value) && {
    if (has_value()) {
      return std::get<T>(std::move(storage_));
    }
    return static_cast<T>(std::forward<U>(default_value));
  }

 private:
  void EnsureValue() const {
    if (!has_value()) {
      detail::AbortResultAccess("value() called on an error Result");
    }
  }

  void EnsureError() const {
    if (has_value()) {
      detail::AbortResultAccess("error() called on a value Result");
    }
  }

  std::variant<T, E> storage_;
};

// Specialization for operations that do not produce a value.
template <class E>
class Result<void, E> {
  static_assert(std::is_object_v<E> && !std::is_array_v<E>,
                "E must be a non-array object type");

 public:
  using value_type = void;
  using error_type = E;

  Result() noexcept : storage_(std::in_place_index<0>) {}  // success

  template <class U>
    requires(!std::is_same_v<std::remove_cvref_t<U>, Result> &&
             std::is_constructible_v<E, U>)
  Result(U&& error)  // NOLINT(google-explicit-constructor)
      : storage_(std::in_place_index<1>, std::forward<U>(error)) {}

  Result(const Result&) = default;
  Result(Result&&) = default;
  Result& operator=(const Result&) = default;
  Result& operator=(Result&&) = default;
  ~Result() = default;

  bool has_value() const noexcept { return storage_.index() == 0; }

  explicit operator bool() const noexcept { return has_value(); }

  void value() const {
    if (!has_value()) {
      detail::AbortResultAccess("value() called on an error Result");
    }
  }
  void operator*() const { value(); }

  E& error() & {
    EnsureError();
    return std::get<E>(storage_);
  }
  const E& error() const& {
    EnsureError();
    return std::get<E>(storage_);
  }
  E&& error() && {
    EnsureError();
    return std::get<E>(std::move(storage_));
  }
  const E&& error() const&& {
    EnsureError();
    return std::get<E>(std::move(storage_));
  }

 private:
  void EnsureError() const {
    if (has_value()) {
      detail::AbortResultAccess("error() called on a value Result");
    }
  }

  std::variant<std::monostate, E> storage_;
};

}  // namespace neobase
