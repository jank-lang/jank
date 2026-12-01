#include <cstdio>
#include <exception>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>

#include <gc.h>

#include <jank/c_api.h>
#include <jank/c_api/util.hpp>
#include <jtl/option.hpp>
#include <jank/error.hpp>
#include <jank/util/try.hpp>

enum class jank_error_category : jank::u8
{
  unknown,
  compile,
  runtime,
  std_exception,
};

struct jank_error
{
  jank_error_category cat{ jank_error_category::unknown };
  /* Compile errors carry their own stack trace. Everything else keeps the trace from where it
   * was thrown, since it's gone once the catch block which recorded it exits. */
  jtl::option<jank::error_ref> compile;
  jank::runtime::object_ref object;
  std::string message;
  cpptrace::raw_trace trace;
};

namespace jank::c_api
{
  /* Errors are allocated as uncollectable GC memory, since they hold GC references which
   * must be scanned, and the Boehm GC doesn't scan the malloc heap. */
  static jank_error *make_error()
  {
    auto const mem{ GC_malloc_uncollectable(sizeof(jank_error)) };
    if(!mem)
    {
      throw std::bad_alloc{};
    }
    return new(mem) jank_error{};
  }

  static void destroy_error(jank_error * const e)
  {
    if(e)
    {
      e->~jank_error();
      GC_free(e);
    }
  }

  /* Each thread keeps its own error, which is released along with the thread. */
  struct error_slot
  {
    ~error_slot()
    {
      destroy_error(err);
    }

    jank_error *err{};
  };

  /* NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) */
  thread_local error_slot current_error;

  /* Recording must never throw, even when out of memory, since it's called from catch
   * blocks in noexcept functions. */
  template <typename F>
  static void record(F const &f) noexcept
  {
    try
    {
      auto const e{ make_error() };
      try
      {
        f(*e);
      }
      catch(...)
      {
        e->cat = jank_error_category::std_exception;
        e->message = "An error occurred, but its details could not be captured.";
      }
      destroy_error(current_error.err);
      current_error.err = e;
    }
    /* NOLINTNEXTLINE(bugprone-empty-catch) */
    catch(...)
    {
      /* We're probably out of memory. Keep whatever error we had, rather than crashing. */
    }
  }

  void record_error(error_ref const e) noexcept
  {
    record([&](jank_error &out) {
      out.cat = jank_error_category::compile;
      out.compile = e;
    });
  }

  void record_error(runtime::object_ref const o) noexcept
  {
    record([&](jank_error &out) {
      out.cat = jank_error_category::runtime;
      out.object = o;
      out.trace = cpptrace::raw_trace_from_current_exception();
    });
  }

  void record_error(std::exception const &e) noexcept
  {
    record([&](jank_error &out) {
      out.cat = jank_error_category::std_exception;
      out.message = e.what();
      out.trace = cpptrace::raw_trace_from_current_exception();
    });
  }

  void record_unknown_error() noexcept
  {
    record([](jank_error &out) {
      out.cat = jank_error_category::unknown;
      out.trace = cpptrace::raw_trace_from_current_exception();
    });
  }
}

extern "C"
{
  jank_bool jank_error_occurred()
  {
    return jank::c_api::current_error.err != nullptr;
  }

  jank_error const *jank_error_borrow()
  {
    return jank::c_api::current_error.err;
  }

  void jank_error_clear()
  {
    jank::c_api::destroy_error(jank::c_api::current_error.err);
    jank::c_api::current_error.err = nullptr;
  }

  jank_error *jank_error_take()
  {
    return std::exchange(jank::c_api::current_error.err, nullptr);
  }

  void jank_error_free(jank_error * const e)
  {
    jank::c_api::destroy_error(e);
  }

  void jank_error_report(jank_error const * const e)
  {
    if(!e)
    {
      return;
    }

    try
    {
      switch(e->cat)
      {
        case jank_error_category::compile:
          jank::util::print_exception(e->compile.unwrap());
          break;
        case jank_error_category::runtime:
          jank::util::print_exception(e->object, e->trace.resolve());
          break;
        case jank_error_category::std_exception:
          jank::util::print_exception(std::runtime_error{ e->message }, e->trace.resolve());
          break;
        case jank_error_category::unknown:
          jank::util::print_current_exception(e->trace.resolve());
          break;
      }
    }
    catch(...)
    {
      std::fputs("error: A jank error occurred, but it could not be reported.\n", stderr);
    }
  }
}
