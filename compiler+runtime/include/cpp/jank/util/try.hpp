#pragma once

#include <cpptrace/from_current.hpp>

#include <jank/runtime/object.hpp>

namespace jank
{
  namespace error
  {
    struct base;
  }

  using error_ref = jtl::ref<error::base>;
}

namespace jank::util
{
  void print_exception(std::exception const &e);
  void print_exception(runtime::object_ref const e);
  void print_exception(error_ref e);
  void print_current_exception();

  /* These are for exceptions which were caught earlier, outside of the current catch block.
   * The trace is the one which was captured when the exception was thrown. */
  void print_exception(std::exception const &e, cpptrace::stacktrace const &trace);
  void print_exception(runtime::object_ref const e, cpptrace::stacktrace const &trace);
  void print_current_exception(cpptrace::stacktrace const &trace);

  cpptrace::stacktrace resolve(cpptrace::raw_trace const &trace);
}
