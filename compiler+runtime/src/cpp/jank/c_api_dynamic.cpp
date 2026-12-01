#include <llvm-c/Target.h>
#include <llvm/ExecutionEngine/Orc/AbsoluteSymbols.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/ManagedStatic.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/ExecutionEngine/Orc/Mangling.h>

#include <jank/c_api.h>
#include <jank/c_api/util.hpp>
#include <jank/util/try.hpp>
#include <jank/runtime/context.hpp>
#include <jank/aot/resource.hpp>
#include <jank/util/environment.hpp>
#include <jank/util/fmt/print.hpp>
#include <jank/environment/check_health.hpp>

#include <jank/compiler_native.hpp>
#include <clojure/string_native.hpp>

using jank::c_api::guard;
using jank::c_api::guard_void;

extern "C"
{
  void jank_override_resource_dir(char const * const jank_resource_dir)
  {
    guard_void([&]() { jank::util::resource_dir_override = jank_resource_dir; });
  }

  void jank_set_eagerness(bool const eager)
  {
    guard_void([&]() {
      jank::util::cli::opts.eagerness = eager ? jank::util::cli::compilation_eagerness::eager
                                              : jank::util::cli::compilation_eagerness::lazy;
    });
  }

  void jank_add_include_path(char const * const path)
  {
    guard_void([&]() { jank::util::cli::opts.include_dirs.emplace_back(path); });
  }

  int jank_init_dynamic_embedded(jank_bool const init_default_ctx,
                                 char const * const pch_data,
                                 jank_usize pch_size)
  {
    return guard(
      [&]() -> int {
        jank_init_base();

        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmParser();
        llvm::InitializeNativeTargetAsmPrinter();

        int ret{};

        /* This try needs to come AFTER we initialize LLVM. If we have it before, we'll be
     * unable to catch some exceptions thrown by JIT-compiled frames. */
        cpptrace::try_catch(
          [&] {
            if(pch_data)
            {
              jank::aot::register_resource("incremental.pch", { pch_data, pch_size });
            }
            if(init_default_ctx)
            {
              jank::runtime::__rt_ctx = new(UseGC) jank::runtime::context{};
            }
          },
          [&](std::exception const &e) {
            ret = 1;
            jank::util::print_exception(e);
          },
          [&](jank::runtime::object_ref const e) {
            ret = 1;
            jank::util::print_exception(e);
          },
          [&](jank::error_ref const e) {
            ret = 1;
            jank::util::print_exception(e);
          },
          [&]() {
            ret = 1;
            jank::util::print_current_exception();
          });

        return ret;
      },
      1);
  }

  void jank_shutdown_dynamic_embedded()
  {
    guard_void([&]() {
      llvm::llvm_shutdown_obj const Y{};
      /* TODO: Tear down RT context. Stop all background threads. */
    });
  }

  int jank_init_dynamic(int const argc,
                        char const ** const argv,
                        jank_bool const init_default_ctx,
                        char const * const pch_data,
                        jank_usize const pch_size,
                        int (*fn)(int const, char const ** const))
  {
    return guard(
      [&]() -> int {
        jank_init_base();

        llvm::llvm_shutdown_obj const Y{};

        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmParser();
        llvm::InitializeNativeTargetAsmPrinter();

        int ret{};

        /* This try needs to come AFTER we initialize LLVM. If we have it before, we'll be
     * unable to catch some exceptions thrown by JIT-compiled frames. */
        cpptrace::try_catch(
          [&] {
            if(pch_data)
            {
              jank::aot::register_resource("incremental.pch", { pch_data, pch_size });
            }
            if(init_default_ctx)
            {
              jank::runtime::__rt_ctx = new(UseGC) jank::runtime::context{};
            }

            ret = fn(argc, argv);
          },
          [&](std::exception const &e) {
            ret = 1;
            jank::util::print_exception(e);
          },
          [&](jank::runtime::object_ref const e) {
            ret = 1;
            jank::util::print_exception(e);
          },
          [&](jank::error_ref const e) {
            ret = 1;
            jank::util::print_exception(e);
          },
          [&]() {
            ret = 1;
            jank::util::print_current_exception();
          });

        return ret;
      },
      1);
  }

  bool jank_check_health()
  {
    return guard([&]() -> bool { return jank::environment::check_health(); }, bool{});
  }
}
