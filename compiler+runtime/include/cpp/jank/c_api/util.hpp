#pragma once

#include <exception>

#include <cpptrace/from_current.hpp>

#include <jank/error.hpp>
#include <jank/runtime/object.hpp>

/* Internal helpers which turn C++ exceptions into the thread-local error exposed by c_api.h.
 * The record functions must be called from within a catch block run by cpptrace, since they
 * capture the stack trace of the exception being handled. */
namespace jank::c_api
{
  void record_error(error_ref const e) noexcept;
  void record_error(runtime::object_ref const o) noexcept;
  void record_error(std::exception const &e) noexcept;
  void record_unknown_error() noexcept;

  /* Runs f, returning its result. If f throws, the exception is recorded and `fail` is returned.
   * Nothing escapes, so this is safe to use in an extern "C" function. */
  template <typename F, typename R>
  auto guard(F const &f, R const fail) noexcept
  {
    decltype(f()) ret{ fail };
    cpptrace::try_catch([&] { ret = f(); },
                        [](error_ref const &e) { record_error(e); },
                        [](runtime::object_ref const o) { record_error(o); },
                        [](std::exception const &e) { record_error(e); },
                        []() { record_unknown_error(); });
    return ret;
  }

  template <typename F>
  void guard_void(F const &f) noexcept
  {
    guard(
      [&] {
        f();
        return 0;
      },
      0);
  }

  template <typename Is>
  struct make_function_arity;

  template <usize I>
  struct make_function_arity_arg
  {
    using type = runtime::object_ref;
  };

  template <size_t... Is>
  struct make_function_arity<std::index_sequence<Is...>>
  {
    using type
      = runtime::object_ref (*)(runtime::object_ref, typename make_function_arity_arg<Is>::type...);
  };

  template <>
  struct make_function_arity<std::index_sequence<>>
  {
    using type = runtime::object_ref (*)(runtime::object_ref);
  };

  template <usize N>
  using function_arity = typename make_function_arity<std::make_index_sequence<N>>::type;

}
