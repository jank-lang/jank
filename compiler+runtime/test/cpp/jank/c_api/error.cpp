#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

#include <unistd.h>

#include <jank/c_api.h>
#include <jank/c_api/util.hpp>

/* This must go last; doctest and glog both define CHECK and family. */
#include <doctest/doctest.h>

namespace jank::c_api
{
  namespace
  {
    /* Reports go to stderr, except for ex-info, which goes to stdout. We point both at a file
     * while reporting. */
    std::string report(jank_error const * const e)
    {
      char path[]{ "/tmp/jank-c-api-error-XXXXXX" };
      auto const fd{ mkstemp(path) };
      REQUIRE(fd >= 0);

      std::fflush(stdout);
      std::fflush(stderr);
      auto const saved_out{ dup(STDOUT_FILENO) };
      auto const saved_err{ dup(STDERR_FILENO) };
      dup2(fd, STDOUT_FILENO);
      dup2(fd, STDERR_FILENO);
      jank_error_report(e);
      std::fflush(stdout);
      std::fflush(stderr);
      dup2(saved_out, STDOUT_FILENO);
      dup2(saved_err, STDERR_FILENO);
      close(saved_out);
      close(saved_err);
      close(fd);

      std::ifstream in{ path };
      std::stringstream ss;
      ss << in.rdbuf();
      unlink(path);
      return ss.str();
    }
  }

  TEST_SUITE("c_api error handling")
  {
    TEST_CASE("compile error")
    {
      jank_error_clear();
      CHECK(jank_read_string_c("(foo") == nullptr);
      REQUIRE(jank_error_occurred());

      auto const out{ report(jank_error_borrow()) };
      CHECK(out.find("parse/unterminated-list") != std::string::npos);

      jank_error_clear();
      CHECK_FALSE(jank_error_occurred());
      CHECK(jank_error_borrow() == nullptr);
    }

    TEST_CASE("thrown object")
    {
      jank_error_clear();
      auto const form{ jank_read_string_c("(throw (ex-info \"boom\" {}))") };
      REQUIRE(form != nullptr);
      CHECK(jank_eval(form) == nullptr);

      auto const e{ jank_error_take() };
      REQUIRE(e != nullptr);
      CHECK_FALSE(jank_error_occurred());
      CHECK(report(e).find("boom") != std::string::npos);
      jank_error_free(e);
    }

    TEST_CASE("std exception")
    {
      jank_error_clear();
      CHECK(guard([]() -> int { throw std::runtime_error{ "boom" }; }, -1) == -1);
      REQUIRE(jank_error_occurred());
      CHECK(report(jank_error_borrow()).find("boom") != std::string::npos);
      jank_error_clear();
    }

    TEST_CASE("unknown exception")
    {
      jank_error_clear();
      guard_void([] { throw 5; });
      REQUIRE(jank_error_occurred());
      CHECK(report(jank_error_borrow()).find("native exception") != std::string::npos);
      jank_error_clear();
    }

    TEST_CASE("null")
    {
      jank_error_free(nullptr);
      jank_error_report(nullptr);
    }

    TEST_CASE("errors are thread local")
    {
      jank_error_clear();
      guard_void([] { throw std::runtime_error{ "main" }; });
      std::thread{
        [] {
          CHECK_FALSE(jank_error_occurred());
          guard_void([] { throw std::runtime_error{ "other" }; });
          CHECK(jank_error_occurred());
        }
      }.join();
      CHECK(report(jank_error_borrow()).find("main") != std::string::npos);
      jank_error_clear();
    }

    TEST_CASE("success does not clear")
    {
      guard_void([] { throw std::runtime_error{ "stale" }; });
      CHECK(jank_const_nil() != nullptr);
      CHECK(jank_error_occurred());
      jank_error_clear();
    }
  }
}
