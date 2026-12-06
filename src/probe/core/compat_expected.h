// Copyright (c) 2024 qtPilot Contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <exception>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#if __has_include(<expected>)
#include <expected>
#endif

/// qtPilot::expected / qtPilot::unexpected
///
/// Code uses these names instead of std::expected directly. Where the standard
/// library provides the monadic <expected> (__cpp_lib_expected >= 202211L:
/// MSVC 2022, GCC 13, recent libc++) they are the std types. Elsewhere --
/// notably GCC 10 on Debian 11, the oldest Linux target the probe is built for
/// -- they are the C++20 stand-in below, which implements the subset of the
/// std::expected interface the probe uses with the same semantics.
namespace qtPilot {
namespace expected_fallback {

template <class E>
class unexpected;

template <class E>
class bad_expected_access;

template <>
class bad_expected_access<void> : public std::exception {
 public:
  const char* what() const noexcept override { return "bad expected access"; }

 protected:
  bad_expected_access() noexcept = default;
  bad_expected_access(const bad_expected_access&) = default;
  bad_expected_access(bad_expected_access&&) = default;
  bad_expected_access& operator=(const bad_expected_access&) = default;
  bad_expected_access& operator=(bad_expected_access&&) = default;
  ~bad_expected_access() override = default;
};

template <class E>
class bad_expected_access : public bad_expected_access<void> {
 public:
  explicit bad_expected_access(E error) : m_error(std::move(error)) {}

  const E& error() const& noexcept { return m_error; }
  E& error() & noexcept { return m_error; }
  const E&& error() const&& noexcept { return std::move(m_error); }
  E&& error() && noexcept { return std::move(m_error); }

 private:
  E m_error;
};

struct unexpect_t {
  explicit unexpect_t() = default;
};
inline constexpr unexpect_t unexpect{};

template <class T, class E>
class expected;

namespace detail {

template <class T>
struct is_unexpected : std::false_type {};
template <class E>
struct is_unexpected<unexpected<E>> : std::true_type {};

template <class T>
struct is_expected : std::false_type {};
template <class T, class E>
struct is_expected<expected<T, E>> : std::true_type {};

template <class U, class Self>
inline constexpr bool is_value_argument_v =
    !std::is_same_v<std::remove_cvref_t<U>, std::in_place_t> &&
    !std::is_same_v<std::remove_cvref_t<U>, unexpect_t> &&
    !std::is_same_v<std::remove_cvref_t<U>, Self> && !is_expected<std::remove_cvref_t<U>>::value &&
    !is_unexpected<std::remove_cvref_t<U>>::value;

}  // namespace detail

template <class E>
class unexpected {
 public:
  constexpr unexpected(const unexpected&) = default;
  constexpr unexpected(unexpected&&) = default;

  template <class Err = E,
            std::enable_if_t<!std::is_same_v<std::remove_cvref_t<Err>, unexpected> &&
                                 !std::is_same_v<std::remove_cvref_t<Err>, std::in_place_t> &&
                                 std::is_constructible_v<E, Err>,
                             int> = 0>
  constexpr explicit unexpected(Err&& error) : m_error(std::forward<Err>(error)) {}

  template <class... Args, std::enable_if_t<std::is_constructible_v<E, Args...>, int> = 0>
  constexpr explicit unexpected(std::in_place_t, Args&&... args)
      : m_error(std::forward<Args>(args)...) {}

  constexpr unexpected& operator=(const unexpected&) = default;
  constexpr unexpected& operator=(unexpected&&) = default;

  constexpr const E& error() const& noexcept { return m_error; }
  constexpr E& error() & noexcept { return m_error; }
  constexpr const E&& error() const&& noexcept { return std::move(m_error); }
  constexpr E&& error() && noexcept { return std::move(m_error); }

  template <class E2>
  friend constexpr bool operator==(const unexpected& x, const unexpected<E2>& y) {
    return x.error() == y.error();
  }

 private:
  E m_error;
};

template <class E>
unexpected(E) -> unexpected<E>;

template <class T, class E>
class expected {
  using storage_type = std::variant<T, unexpected<E>>;

 public:
  using value_type = T;
  using error_type = E;
  using unexpected_type = unexpected<E>;

  template <class U>
  using rebind = expected<U, error_type>;

  template <class U = T, std::enable_if_t<std::is_default_constructible_v<U>, int> = 0>
  constexpr expected() : m_storage(std::in_place_index<0>) {}

  constexpr expected(const expected&) = default;
  constexpr expected(expected&&) = default;

  template <class U = T,
            std::enable_if_t<
                detail::is_value_argument_v<U, expected> && std::is_constructible_v<T, U>, int> = 0>
  constexpr explicit(!std::is_convertible_v<U, T>) expected(U&& value)
      : m_storage(std::in_place_index<0>, std::forward<U>(value)) {}

  template <class U, class G,
            std::enable_if_t<!std::is_void_v<U> && std::is_constructible_v<T, const U&> &&
                                 std::is_constructible_v<E, const G&>,
                             int> = 0>
  constexpr explicit(!std::is_convertible_v<const U&, T> || !std::is_convertible_v<const G&, E>)
      expected(const expected<U, G>& other)
      : m_storage(other.has_value()
                      ? storage_type(std::in_place_index<0>, *other)
                      : storage_type(std::in_place_index<1>, std::in_place, other.error())) {}

  template <class U, class G,
            std::enable_if_t<!std::is_void_v<U> && std::is_constructible_v<T, U> &&
                                 std::is_constructible_v<E, G>,
                             int> = 0>
  constexpr explicit(!std::is_convertible_v<U, T> || !std::is_convertible_v<G, E>)
      expected(expected<U, G>&& other)
      : m_storage(other.has_value() ? storage_type(std::in_place_index<0>, *std::move(other))
                                    : storage_type(std::in_place_index<1>, std::in_place,
                                                   std::move(other).error())) {}

  template <class G, std::enable_if_t<std::is_constructible_v<E, const G&>, int> = 0>
  constexpr explicit(!std::is_convertible_v<const G&, E>) expected(const unexpected<G>& error)
      : m_storage(std::in_place_index<1>, std::in_place, error.error()) {}

  template <class G, std::enable_if_t<std::is_constructible_v<E, G>, int> = 0>
  constexpr explicit(!std::is_convertible_v<G, E>) expected(unexpected<G>&& error)
      : m_storage(std::in_place_index<1>, std::in_place, std::move(error).error()) {}

  template <class... Args, std::enable_if_t<std::is_constructible_v<T, Args...>, int> = 0>
  constexpr explicit expected(std::in_place_t, Args&&... args)
      : m_storage(std::in_place_index<0>, std::forward<Args>(args)...) {}

  template <class... Args, std::enable_if_t<std::is_constructible_v<E, Args...>, int> = 0>
  constexpr explicit expected(unexpect_t, Args&&... args)
      : m_storage(std::in_place_index<1>, std::in_place, std::forward<Args>(args)...) {}

  constexpr expected& operator=(const expected&) = default;
  constexpr expected& operator=(expected&&) = default;

  template <class U = T,
            std::enable_if_t<detail::is_value_argument_v<U, expected> &&
                                 std::is_constructible_v<T, U> && std::is_assignable_v<T&, U>,
                             int> = 0>
  constexpr expected& operator=(U&& value) {
    if (has_value()) {
      **this = std::forward<U>(value);
    } else {
      m_storage.template emplace<0>(std::forward<U>(value));
    }
    return *this;
  }

  template <class G>
  constexpr expected& operator=(const unexpected<G>& error) {
    m_storage.template emplace<1>(std::in_place, error.error());
    return *this;
  }

  template <class G>
  constexpr expected& operator=(unexpected<G>&& error) {
    m_storage.template emplace<1>(std::in_place, std::move(error).error());
    return *this;
  }

  template <class... Args>
  constexpr T& emplace(Args&&... args) {
    return m_storage.template emplace<0>(std::forward<Args>(args)...);
  }

  constexpr bool has_value() const noexcept { return m_storage.index() == 0; }
  constexpr explicit operator bool() const noexcept { return has_value(); }

  constexpr const T* operator->() const noexcept { return std::addressof(**this); }
  constexpr T* operator->() noexcept { return std::addressof(**this); }

  constexpr const T& operator*() const& noexcept { return *std::get_if<0>(&m_storage); }
  constexpr T& operator*() & noexcept { return *std::get_if<0>(&m_storage); }
  constexpr const T&& operator*() const&& noexcept {
    return std::move(*std::get_if<0>(&m_storage));
  }
  constexpr T&& operator*() && noexcept { return std::move(*std::get_if<0>(&m_storage)); }

  constexpr const T& value() const& {
    if (!has_value())
      throw bad_expected_access<std::decay_t<E>>(std::as_const(error()));
    return **this;
  }
  constexpr T& value() & {
    if (!has_value())
      throw bad_expected_access<std::decay_t<E>>(std::as_const(error()));
    return **this;
  }
  constexpr const T&& value() const&& {
    if (!has_value())
      throw bad_expected_access<std::decay_t<E>>(std::move(error()));
    return std::move(**this);
  }
  constexpr T&& value() && {
    if (!has_value())
      throw bad_expected_access<std::decay_t<E>>(std::move(error()));
    return std::move(**this);
  }

  constexpr const E& error() const& noexcept { return std::get_if<1>(&m_storage)->error(); }
  constexpr E& error() & noexcept { return std::get_if<1>(&m_storage)->error(); }
  constexpr const E&& error() const&& noexcept {
    return std::move(std::get_if<1>(&m_storage)->error());
  }
  constexpr E&& error() && noexcept { return std::move(std::get_if<1>(&m_storage)->error()); }

  template <class U>
  constexpr T value_or(U&& fallbackValue) const& {
    return has_value() ? **this : static_cast<T>(std::forward<U>(fallbackValue));
  }
  template <class U>
  constexpr T value_or(U&& fallbackValue) && {
    return has_value() ? std::move(**this) : static_cast<T>(std::forward<U>(fallbackValue));
  }

  template <class F>
  constexpr auto and_then(F&& f) & {
    return andThenImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto and_then(F&& f) const& {
    return andThenImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto and_then(F&& f) && {
    return andThenImpl(std::move(*this), std::forward<F>(f));
  }
  template <class F>
  constexpr auto and_then(F&& f) const&& {
    return andThenImpl(std::move(*this), std::forward<F>(f));
  }

  template <class F>
  constexpr auto transform(F&& f) & {
    return transformImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform(F&& f) const& {
    return transformImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform(F&& f) && {
    return transformImpl(std::move(*this), std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform(F&& f) const&& {
    return transformImpl(std::move(*this), std::forward<F>(f));
  }

  template <class F>
  constexpr auto transform_error(F&& f) & {
    return transformErrorImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform_error(F&& f) const& {
    return transformErrorImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform_error(F&& f) && {
    return transformErrorImpl(std::move(*this), std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform_error(F&& f) const&& {
    return transformErrorImpl(std::move(*this), std::forward<F>(f));
  }

  template <class F>
  constexpr auto or_else(F&& f) & {
    return orElseImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto or_else(F&& f) const& {
    return orElseImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto or_else(F&& f) && {
    return orElseImpl(std::move(*this), std::forward<F>(f));
  }
  template <class F>
  constexpr auto or_else(F&& f) const&& {
    return orElseImpl(std::move(*this), std::forward<F>(f));
  }

  template <class T2, class E2, std::enable_if_t<!std::is_void_v<T2>, int> = 0>
  friend constexpr bool operator==(const expected& x, const expected<T2, E2>& y) {
    if (x.has_value() != y.has_value())
      return false;
    return x.has_value() ? static_cast<bool>(*x == *y) : static_cast<bool>(x.error() == y.error());
  }

  template <class T2,
            std::enable_if_t<!detail::is_expected<T2>::value && !detail::is_unexpected<T2>::value,
                             int> = 0>
  friend constexpr bool operator==(const expected& x, const T2& value) {
    return x.has_value() && static_cast<bool>(*x == value);
  }

  template <class E2>
  friend constexpr bool operator==(const expected& x, const unexpected<E2>& error) {
    return !x.has_value() && static_cast<bool>(x.error() == error.error());
  }

 private:
  template <class Self, class F,
            class U = std::remove_cvref_t<std::invoke_result_t<F, decltype(*std::declval<Self>())>>>
  static constexpr U andThenImpl(Self&& self, F&& f) {
    if (self.has_value())
      return std::invoke(std::forward<F>(f), *std::forward<Self>(self));
    return U(unexpect, std::forward<Self>(self).error());
  }

  template <class Self, class F,
            class U = std::remove_cv_t<std::invoke_result_t<F, decltype(*std::declval<Self>())>>>
  static constexpr expected<U, E> transformImpl(Self&& self, F&& f) {
    if (!self.has_value())
      return expected<U, E>(unexpect, std::forward<Self>(self).error());
    if constexpr (std::is_void_v<U>) {
      std::invoke(std::forward<F>(f), *std::forward<Self>(self));
      return expected<U, E>();
    } else {
      return expected<U, E>(std::in_place,
                            std::invoke(std::forward<F>(f), *std::forward<Self>(self)));
    }
  }

  template <
      class Self, class F,
      class G = std::remove_cv_t<std::invoke_result_t<F, decltype(std::declval<Self>().error())>>>
  static constexpr expected<T, G> transformErrorImpl(Self&& self, F&& f) {
    if (self.has_value())
      return expected<T, G>(std::in_place, *std::forward<Self>(self));
    return expected<T, G>(unexpect,
                          std::invoke(std::forward<F>(f), std::forward<Self>(self).error()));
  }

  template <class Self, class F,
            class V = std::remove_cvref_t<
                std::invoke_result_t<F, decltype(std::declval<Self>().error())>>>
  static constexpr V orElseImpl(Self&& self, F&& f) {
    if (self.has_value())
      return V(std::in_place, *std::forward<Self>(self));
    return std::invoke(std::forward<F>(f), std::forward<Self>(self).error());
  }

  storage_type m_storage;
};

template <class E>
class expected<void, E> {
  using storage_type = std::variant<std::monostate, unexpected<E>>;

 public:
  using value_type = void;
  using error_type = E;
  using unexpected_type = unexpected<E>;

  template <class U>
  using rebind = expected<U, error_type>;

  constexpr expected() noexcept : m_storage(std::in_place_index<0>) {}
  constexpr expected(const expected&) = default;
  constexpr expected(expected&&) = default;

  template <class G, std::enable_if_t<std::is_constructible_v<E, const G&>, int> = 0>
  constexpr explicit(!std::is_convertible_v<const G&, E>) expected(const expected<void, G>& other)
      : m_storage(other.has_value()
                      ? storage_type(std::in_place_index<0>)
                      : storage_type(std::in_place_index<1>, std::in_place, other.error())) {}

  template <class G, std::enable_if_t<std::is_constructible_v<E, G>, int> = 0>
  constexpr explicit(!std::is_convertible_v<G, E>) expected(expected<void, G>&& other)
      : m_storage(other.has_value() ? storage_type(std::in_place_index<0>)
                                    : storage_type(std::in_place_index<1>, std::in_place,
                                                   std::move(other).error())) {}

  template <class G, std::enable_if_t<std::is_constructible_v<E, const G&>, int> = 0>
  constexpr explicit(!std::is_convertible_v<const G&, E>) expected(const unexpected<G>& error)
      : m_storage(std::in_place_index<1>, std::in_place, error.error()) {}

  template <class G, std::enable_if_t<std::is_constructible_v<E, G>, int> = 0>
  constexpr explicit(!std::is_convertible_v<G, E>) expected(unexpected<G>&& error)
      : m_storage(std::in_place_index<1>, std::in_place, std::move(error).error()) {}

  constexpr explicit expected(std::in_place_t) noexcept : m_storage(std::in_place_index<0>) {}

  template <class... Args, std::enable_if_t<std::is_constructible_v<E, Args...>, int> = 0>
  constexpr explicit expected(unexpect_t, Args&&... args)
      : m_storage(std::in_place_index<1>, std::in_place, std::forward<Args>(args)...) {}

  constexpr expected& operator=(const expected&) = default;
  constexpr expected& operator=(expected&&) = default;

  template <class G>
  constexpr expected& operator=(const unexpected<G>& error) {
    m_storage.template emplace<1>(std::in_place, error.error());
    return *this;
  }

  template <class G>
  constexpr expected& operator=(unexpected<G>&& error) {
    m_storage.template emplace<1>(std::in_place, std::move(error).error());
    return *this;
  }

  constexpr void emplace() noexcept { m_storage.template emplace<0>(); }

  constexpr bool has_value() const noexcept { return m_storage.index() == 0; }
  constexpr explicit operator bool() const noexcept { return has_value(); }

  constexpr void operator*() const noexcept {}

  constexpr void value() const& {
    if (!has_value())
      throw bad_expected_access<std::decay_t<E>>(std::as_const(error()));
  }
  constexpr void value() && {
    if (!has_value())
      throw bad_expected_access<std::decay_t<E>>(std::move(error()));
  }

  constexpr const E& error() const& noexcept { return std::get_if<1>(&m_storage)->error(); }
  constexpr E& error() & noexcept { return std::get_if<1>(&m_storage)->error(); }
  constexpr const E&& error() const&& noexcept {
    return std::move(std::get_if<1>(&m_storage)->error());
  }
  constexpr E&& error() && noexcept { return std::move(std::get_if<1>(&m_storage)->error()); }

  template <class F>
  constexpr auto and_then(F&& f) & {
    return andThenImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto and_then(F&& f) const& {
    return andThenImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto and_then(F&& f) && {
    return andThenImpl(std::move(*this), std::forward<F>(f));
  }
  template <class F>
  constexpr auto and_then(F&& f) const&& {
    return andThenImpl(std::move(*this), std::forward<F>(f));
  }

  template <class F>
  constexpr auto transform(F&& f) & {
    return transformImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform(F&& f) const& {
    return transformImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform(F&& f) && {
    return transformImpl(std::move(*this), std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform(F&& f) const&& {
    return transformImpl(std::move(*this), std::forward<F>(f));
  }

  template <class F>
  constexpr auto transform_error(F&& f) & {
    return transformErrorImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform_error(F&& f) const& {
    return transformErrorImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform_error(F&& f) && {
    return transformErrorImpl(std::move(*this), std::forward<F>(f));
  }
  template <class F>
  constexpr auto transform_error(F&& f) const&& {
    return transformErrorImpl(std::move(*this), std::forward<F>(f));
  }

  template <class F>
  constexpr auto or_else(F&& f) & {
    return orElseImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto or_else(F&& f) const& {
    return orElseImpl(*this, std::forward<F>(f));
  }
  template <class F>
  constexpr auto or_else(F&& f) && {
    return orElseImpl(std::move(*this), std::forward<F>(f));
  }
  template <class F>
  constexpr auto or_else(F&& f) const&& {
    return orElseImpl(std::move(*this), std::forward<F>(f));
  }

  template <class E2>
  friend constexpr bool operator==(const expected& x, const expected<void, E2>& y) {
    if (x.has_value() != y.has_value())
      return false;
    return x.has_value() || static_cast<bool>(x.error() == y.error());
  }

  template <class E2>
  friend constexpr bool operator==(const expected& x, const unexpected<E2>& error) {
    return !x.has_value() && static_cast<bool>(x.error() == error.error());
  }

 private:
  template <class Self, class F, class U = std::remove_cvref_t<std::invoke_result_t<F>>>
  static constexpr U andThenImpl(Self&& self, F&& f) {
    if (self.has_value())
      return std::invoke(std::forward<F>(f));
    return U(unexpect, std::forward<Self>(self).error());
  }

  template <class Self, class F, class U = std::remove_cv_t<std::invoke_result_t<F>>>
  static constexpr expected<U, E> transformImpl(Self&& self, F&& f) {
    if (!self.has_value())
      return expected<U, E>(unexpect, std::forward<Self>(self).error());
    if constexpr (std::is_void_v<U>) {
      std::invoke(std::forward<F>(f));
      return expected<U, E>();
    } else {
      return expected<U, E>(std::in_place, std::invoke(std::forward<F>(f)));
    }
  }

  template <
      class Self, class F,
      class G = std::remove_cv_t<std::invoke_result_t<F, decltype(std::declval<Self>().error())>>>
  static constexpr expected<void, G> transformErrorImpl(Self&& self, F&& f) {
    if (self.has_value())
      return expected<void, G>();
    return expected<void, G>(unexpect,
                             std::invoke(std::forward<F>(f), std::forward<Self>(self).error()));
  }

  template <class Self, class F,
            class V = std::remove_cvref_t<
                std::invoke_result_t<F, decltype(std::declval<Self>().error())>>>
  static constexpr V orElseImpl(Self&& self, F&& f) {
    if (self.has_value())
      return V();
    return std::invoke(std::forward<F>(f), std::forward<Self>(self).error());
  }

  storage_type m_storage;
};

}  // namespace expected_fallback

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202211L
using std::bad_expected_access;
using std::expected;
using std::unexpect;
using std::unexpect_t;
using std::unexpected;
#else
using expected_fallback::bad_expected_access;
using expected_fallback::expected;
using expected_fallback::unexpect;
using expected_fallback::unexpect_t;
using expected_fallback::unexpected;
#endif

}  // namespace qtPilot
