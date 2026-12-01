#include <cstdarg>
#include <utility>

#ifdef JANK_WINDOWS_LIKE
  // NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
  #define WIN32_LEAN_AND_MEAN 1
  #include <windows.h>
#endif

#include <jank/c_api.h>
#include <jank/c_api/util.hpp>
#include <jank/codegen/api.hpp>
#include <jank/gc.hpp>
#include <jank/runtime/visit.hpp>
#include <jank/runtime/context.hpp>
#include <jank/runtime/core.hpp>
#include <jank/runtime/core/meta.hpp>
#include <jank/runtime/core/call.hpp>
#include <jank/aot/resource.hpp>
#include <jank/error/runtime.hpp>
#include <jank/profile/time.hpp>
#include <jank/util/scope_exit.hpp>
#include <jank/util/try.hpp>
#include <jank/util/fmt/print.hpp>

using namespace jank;
using namespace jank::runtime;
using jank::c_api::guard;
using jank::c_api::guard_void;
using jank::c_api::function_arity;

extern "C"
{
  jank_object_ref jank_read_string(jank_object_ref const s)
  {
    return guard(
      [&]() -> jank_object_ref {
        auto const s_obj(try_object<obj::persistent_string>(reinterpret_cast<object *>(s)));
        return __rt_ctx->read_string(s_obj->data).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_read_string_c(char const * const s)
  {
    return guard([&]() -> jank_object_ref { return __rt_ctx->read_string(s).erase().raw(); },
                 jank_object_ref{});
  }

  jank_object_ref jank_eval(jank_object_ref const o)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return __rt_ctx->eval(o_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_eval_file(jank_object_ref const path)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const path_obj(reinterpret_cast<object *>(path));
        return __rt_ctx->eval_file(path_obj.to_string()).unwrap_or(jank_nil).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_eval_file_c(char const * const path)
  {
    return guard(
      [&]() -> jank_object_ref {
        return __rt_ctx->eval_file(path).unwrap_or(jank_nil).erase().raw();
      },
      jank_object_ref{});
  }

  void jank_require_c(char const * const ns)
  {
    guard_void([&]() { __rt_ctx->load_module(ns, module::origin::latest).expect_ok(); });
  }

  jank_object_ref jank_ns_intern(jank_object_ref const sym)
  {
    return guard(
      [&]() -> jank_object_ref {
        auto const sym_obj(try_object<obj::symbol>(reinterpret_cast<object *>(sym)));
        return __rt_ctx->intern_ns(sym_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_ns_intern_c(char const * const sym)
  {
    return guard([&]() -> jank_object_ref { return __rt_ctx->intern_ns(sym).erase().raw(); },
                 jank_object_ref{});
  }

  jank_object_ref jank_var_intern(jank_object_ref const ns, jank_object_ref const name)
  {
    return guard(
      [&]() -> jank_object_ref {
        auto const ns_obj(try_object<obj::persistent_string>(reinterpret_cast<object *>(ns)));
        __rt_ctx->intern_ns(ns_obj->data);

        auto const name_obj(try_object<obj::persistent_string>(reinterpret_cast<object *>(name)));
        return __rt_ctx->intern_var(ns_obj->data, name_obj->data).expect_ok().erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_var_intern_c(char const * const ns, char const * const name)
  {
    return guard(
      [&]() -> jank_object_ref {
        __rt_ctx->intern_ns(ns);
        return __rt_ctx->intern_var(ns, name).expect_ok().erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_var_bind_root(jank_object_ref const var, jank_object_ref const val)
  {
    return guard(
      [&]() -> jank_object_ref {
        auto const var_obj(try_object<runtime::var>(reinterpret_cast<object *>(var)));
        object_ref const val_obj(reinterpret_cast<object *>(val));
        return var_obj->bind_root(val_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_var_set_dynamic(jank_object_ref const var, jank_object_ref const dynamic)
  {
    return guard(
      [&]() -> jank_object_ref {
        auto const var_obj(try_object<runtime::var>(reinterpret_cast<object *>(var)));
        object_ref const dynamic_obj(reinterpret_cast<object *>(dynamic));
        return var_obj->set_dynamic(truthy(dynamic_obj)).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_keyword_intern(jank_object_ref const ns, jank_object_ref const name)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const ns_obj(reinterpret_cast<object *>(ns));
        object_ref const name_obj(reinterpret_cast<object *>(name));
        return __rt_ctx->intern_keyword(ns_obj.to_string(), name_obj.to_string())
          .expect_ok()
          .erase()
          .raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_deref(jank_object_ref const o)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return deref(o_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call0(jank_object_ref const f)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        return f_obj.call().erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call1(jank_object_ref const f, jank_object_ref const a1)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        return f_obj.call(a1_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref
  jank_call2(jank_object_ref const f, jank_object_ref const a1, jank_object_ref const a2)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        jank_object_ref ret{ jank_const_nil() };
        cpptrace::try_catch(
          [&] { ret = f_obj.call(a1_obj, a2_obj).erase().raw(); },
          [](std::exception const &e) { jank::util::print_exception(e); },
          [](jank::runtime::object_ref const e) { jank::util::print_exception(e); },
          [](jank::error_ref const e) { jank::util::print_exception(e); },
          []() { jank::util::print_current_exception(); });
        return ret;
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call3(jank_object_ref const f,
                             jank_object_ref const a1,
                             jank_object_ref const a2,
                             jank_object_ref const a3)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        return f_obj.call(a1_obj, a2_obj, a3_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call4(jank_object_ref const f,
                             jank_object_ref const a1,
                             jank_object_ref const a2,
                             jank_object_ref const a3,
                             jank_object_ref const a4)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        object_ref const a4_obj(reinterpret_cast<object *>(a4));
        return f_obj.call(a1_obj, a2_obj, a3_obj, a4_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call5(jank_object_ref const f,
                             jank_object_ref const a1,
                             jank_object_ref const a2,
                             jank_object_ref const a3,
                             jank_object_ref const a4,
                             jank_object_ref const a5)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        object_ref const a4_obj(reinterpret_cast<object *>(a4));
        object_ref const a5_obj(reinterpret_cast<object *>(a5));
        return f_obj.call(a1_obj, a2_obj, a3_obj, a4_obj, a5_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call6(jank_object_ref const f,
                             jank_object_ref const a1,
                             jank_object_ref const a2,
                             jank_object_ref const a3,
                             jank_object_ref const a4,
                             jank_object_ref const a5,
                             jank_object_ref const a6)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        object_ref const a4_obj(reinterpret_cast<object *>(a4));
        object_ref const a5_obj(reinterpret_cast<object *>(a5));
        object_ref const a6_obj(reinterpret_cast<object *>(a6));
        return f_obj.call(a1_obj, a2_obj, a3_obj, a4_obj, a5_obj, a6_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call7(jank_object_ref const f,
                             jank_object_ref const a1,
                             jank_object_ref const a2,
                             jank_object_ref const a3,
                             jank_object_ref const a4,
                             jank_object_ref const a5,
                             jank_object_ref const a6,
                             jank_object_ref const a7)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        object_ref const a4_obj(reinterpret_cast<object *>(a4));
        object_ref const a5_obj(reinterpret_cast<object *>(a5));
        object_ref const a6_obj(reinterpret_cast<object *>(a6));
        object_ref const a7_obj(reinterpret_cast<object *>(a7));
        return f_obj.call(a1_obj, a2_obj, a3_obj, a4_obj, a5_obj, a6_obj, a7_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call8(jank_object_ref const f,
                             jank_object_ref const a1,
                             jank_object_ref const a2,
                             jank_object_ref const a3,
                             jank_object_ref const a4,
                             jank_object_ref const a5,
                             jank_object_ref const a6,
                             jank_object_ref const a7,
                             jank_object_ref const a8)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        object_ref const a4_obj(reinterpret_cast<object *>(a4));
        object_ref const a5_obj(reinterpret_cast<object *>(a5));
        object_ref const a6_obj(reinterpret_cast<object *>(a6));
        object_ref const a7_obj(reinterpret_cast<object *>(a7));
        object_ref const a8_obj(reinterpret_cast<object *>(a8));
        return f_obj.call(a1_obj, a2_obj, a3_obj, a4_obj, a5_obj, a6_obj, a7_obj, a8_obj)
          .erase()
          .raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call9(jank_object_ref const f,
                             jank_object_ref const a1,
                             jank_object_ref const a2,
                             jank_object_ref const a3,
                             jank_object_ref const a4,
                             jank_object_ref const a5,
                             jank_object_ref const a6,
                             jank_object_ref const a7,
                             jank_object_ref const a8,
                             jank_object_ref const a9)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        object_ref const a4_obj(reinterpret_cast<object *>(a4));
        object_ref const a5_obj(reinterpret_cast<object *>(a5));
        object_ref const a6_obj(reinterpret_cast<object *>(a6));
        object_ref const a7_obj(reinterpret_cast<object *>(a7));
        object_ref const a8_obj(reinterpret_cast<object *>(a8));
        object_ref const a9_obj(reinterpret_cast<object *>(a9));
        return f_obj.call(a1_obj, a2_obj, a3_obj, a4_obj, a5_obj, a6_obj, a7_obj, a8_obj, a9_obj)
          .erase()
          .raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call10(jank_object_ref const f,
                              jank_object_ref const a1,
                              jank_object_ref const a2,
                              jank_object_ref const a3,
                              jank_object_ref const a4,
                              jank_object_ref const a5,
                              jank_object_ref const a6,
                              jank_object_ref const a7,
                              jank_object_ref const a8,
                              jank_object_ref const a9,
                              jank_object_ref const a10)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        object_ref const a4_obj(reinterpret_cast<object *>(a4));
        object_ref const a5_obj(reinterpret_cast<object *>(a5));
        object_ref const a6_obj(reinterpret_cast<object *>(a6));
        object_ref const a7_obj(reinterpret_cast<object *>(a7));
        object_ref const a8_obj(reinterpret_cast<object *>(a8));
        object_ref const a9_obj(reinterpret_cast<object *>(a9));
        object_ref const a10_obj(reinterpret_cast<object *>(a10));
        return f_obj
          .call(a1_obj, a2_obj, a3_obj, a4_obj, a5_obj, a6_obj, a7_obj, a8_obj, a9_obj, a10_obj)
          .erase()
          .raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_call11(jank_object_ref const f,
                              jank_object_ref const a1,
                              jank_object_ref const a2,
                              jank_object_ref const a3,
                              jank_object_ref const a4,
                              jank_object_ref const a5,
                              jank_object_ref const a6,
                              jank_object_ref const a7,
                              jank_object_ref const a8,
                              jank_object_ref const a9,
                              jank_object_ref const a10,
                              jank_object_ref const rest)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const f_obj(reinterpret_cast<object *>(f));
        object_ref const a1_obj(reinterpret_cast<object *>(a1));
        object_ref const a2_obj(reinterpret_cast<object *>(a2));
        object_ref const a3_obj(reinterpret_cast<object *>(a3));
        object_ref const a4_obj(reinterpret_cast<object *>(a4));
        object_ref const a5_obj(reinterpret_cast<object *>(a5));
        object_ref const a6_obj(reinterpret_cast<object *>(a6));
        object_ref const a7_obj(reinterpret_cast<object *>(a7));
        object_ref const a8_obj(reinterpret_cast<object *>(a8));
        object_ref const a9_obj(reinterpret_cast<object *>(a9));
        object_ref const a10_obj(reinterpret_cast<object *>(a10));
        object_ref const rest_obj(reinterpret_cast<object *>(rest));
        return f_obj
          .call(a1_obj,
                a2_obj,
                a3_obj,
                a4_obj,
                a5_obj,
                a6_obj,
                a7_obj,
                a8_obj,
                a9_obj,
                a10_obj,
                try_object<obj::persistent_list>(rest_obj))
          .erase()
          .raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_const_nil()
  {
    return jank_nil.erase().raw();
  }

  jank_object_ref jank_const_true()
  {
    return jank_true.erase().raw();
  }

  jank_object_ref jank_const_false()
  {
    return jank_false.erase().raw();
  }

  jank_object_ref jank_integer_create(jank_i64 const i)
  {
    return guard([&]() -> jank_object_ref { return make_box(i).erase().raw(); }, jank_object_ref{});
  }

  jank_object_ref jank_big_integer_create(char const * const s)
  {
    return guard(
      [&]() -> jank_object_ref {
        jank_assert(s);
        return make_box<runtime::obj::big_integer>(s).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_big_decimal_create(char const * const s)
  {
    return guard(
      [&]() -> jank_object_ref {
        jank_assert(s);
        return make_box<runtime::obj::big_decimal>(s).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_real_create(jank_f64 const r)
  {
    return guard([&]() -> jank_object_ref { return make_box(r).erase().raw(); }, jank_object_ref{});
  }

  jank_object_ref
  jank_ratio_create(jank_object_ref const numerator, jank_object_ref const denominator)
  {
    return guard(
      [&]() -> jank_object_ref {
        return make_box(runtime::obj::ratio_data(reinterpret_cast<object *>(numerator),
                                                 reinterpret_cast<object *>(denominator)))
          .erase()
          .raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_string_create(char const *s)
  {
    return guard(
      [&]() -> jank_object_ref {
        jank_debug_assert(s);
        return make_box(s).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_symbol_create(jank_object_ref const ns, jank_object_ref const name)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const ns_obj(reinterpret_cast<object *>(ns));
        object_ref const name_obj(reinterpret_cast<object *>(name));
        return make_box<obj::symbol>(ns_obj, name_obj).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_character_create(char const *s)
  {
    return guard(
      [&]() -> jank_object_ref {
        jank_debug_assert(s);
        return make_box<obj::character>(read::parse::get_char_from_literal(s).unwrap())
          .erase()
          .raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_regex_create(char const *s)
  {
    return guard(
      [&]() -> jank_object_ref {
        jank_debug_assert(s);
        return make_box<obj::re_pattern>(s).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_uuid_create(char const *s)
  {
    return guard(
      [&]() -> jank_object_ref {
        jank_debug_assert(s);
        return make_box<obj::uuid>(s).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_inst_create(char const *s)
  {
    return guard(
      [&]() -> jank_object_ref {
        jank_debug_assert(s);
        return make_box<obj::inst>(s).erase().raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_list_create(jank_u64 const size, ...)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    va_list args{};
    va_start(args, size);
    auto const ret{ guard(
      [&]() -> jank_object_ref {
        native_vector<object_ref> v;

        for(u64 i{}; i < size; ++i)
        {
          /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
          v.emplace_back(reinterpret_cast<object *>(va_arg(args, jank_object_ref)));
        }

        runtime::detail::native_persistent_list const npl{ v.rbegin(), v.rend() };
        return make_box<obj::persistent_list>(std::move(npl)).erase().raw();
      },
      jank_object_ref{}) };
    va_end(args);
    return ret;
  }

  jank_object_ref jank_vector_create(jank_u64 const size, ...)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    va_list args{};
    va_start(args, size);
    auto const ret{ guard(
      [&]() -> jank_object_ref {
        obj::transient_vector trans;

        for(u64 i{}; i < size; ++i)
        {
          /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
          trans.conj_in_place(reinterpret_cast<object *>(va_arg(args, jank_object_ref)));
        }
        return trans.to_persistent().erase().raw();
      },
      jank_object_ref{}) };
    va_end(args);
    return ret;
  }

  /* TODO: Meta for maps, vectors, sets, symbols, and fns. */
  jank_object_ref jank_map_create(jank_u64 const pairs, ...)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    va_list args{};
    va_start(args, pairs);
    auto const ret{ guard(
      [&]() -> jank_object_ref {
        /* TODO: Could optimize to build an array map, if it's small enough. */
        obj::transient_hash_map trans;

        for(u64 i{}; i < pairs; ++i)
        {
          /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
          trans.assoc_in_place(reinterpret_cast<object *>(va_arg(args, jank_object_ref)),
                               /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
                               reinterpret_cast<object *>(va_arg(args, jank_object_ref)));
        }
        return trans.to_persistent().erase().raw();
      },
      jank_object_ref{}) };
    va_end(args);
    return ret;
  }

  jank_object_ref jank_set_create(jank_u64 const size, ...)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    va_list args{};
    va_start(args, size);
    auto const ret{ guard(
      [&]() -> jank_object_ref {
        obj::transient_hash_set trans;

        for(u64 i{}; i < size; ++i)
        {
          /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
          trans.conj_in_place(reinterpret_cast<object *>(va_arg(args, jank_object_ref)));
        }
        return trans.to_persistent().erase().raw();
      },
      jank_object_ref{}) };
    va_end(args);
    return ret;
  }

  jank_object_ref jank_box(char const * const type, void const * const o)
  {
    return guard(
      [&]() -> jank_object_ref { return make_box<obj::opaque_box>(o, type).erase().raw(); },
      jank_object_ref{});
  }

  char const *jank_box_type(jank_object_ref const o)
  {
    return guard(
      [&]() -> char const * {
        object_ref const box_obj(reinterpret_cast<object *>(o));
        auto const op_box{ try_object<obj::opaque_box>(box_obj) };
        return op_box->canonical_type.c_str();
      },
      nullptr);
  }

  void *jank_unbox(char const * const type, jank_object_ref const o)
  {
    return guard(
      [&]() -> void * {
        object_ref const box_obj(reinterpret_cast<object *>(o));
        auto const op_box{ try_object<obj::opaque_box>(box_obj) };
        if(!op_box->canonical_type.empty() && op_box->canonical_type != type)
        {
          throw error::runtime_invalid_unbox(
            util::format("This opaque box holds a `{}`, but it was unboxed as a `{}`.",
                         op_box->canonical_type,
                         type),
            object_source(op_box));
        }

        return op_box->data;
      },
      nullptr);
  }

  void *jank_unbox_with_source(char const * const type,
                               jank_object_ref const o,
                               jank_object_ref const source)
  {
    return guard(
      [&]() -> void * {
        return _jank_unbox_with_source(type,
                                       object_ref{ reinterpret_cast<object *>(o) },
                                       object_ref{ reinterpret_cast<object *>(source) });
      },
      nullptr);
  }

  void *jank_unbox_with_source_c(char const * const type,
                                 jank_object_ref const o,
                                 char const * const source)
  {
    return guard(
      [&]() -> void * {
        return _jank_unbox_with_source(type, object_ref{ reinterpret_cast<object *>(o) }, source);
      },
      nullptr);
  }

  jank_arity_flags jank_function_build_arity_flags(jank_u8 const highest_fixed_arity,
                                                   jank_bool const is_variadic,
                                                   jank_bool const is_variadic_ambiguous)
  {
    return guard(
      [&]() -> jank_arity_flags {
        return build_arity_flags(highest_fixed_arity, is_variadic, is_variadic_ambiguous);
      },
      jank_arity_flags{});
  }

  jank_object_ref jank_function_create(jank_arity_flags const arity_flags)
  {
    return guard(
      [&]() -> jank_object_ref { return make_box<obj::jit_function>(arity_flags).erase().raw(); },
      jank_object_ref{});
  }

  void
  jank_function_set_arity0(jank_object_ref const fn, jank_object_ref (* const f)(jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_0 = reinterpret_cast<function_arity<0>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity1(jank_object_ref const fn,
                                jank_object_ref (* const f)(jank_object_ref, jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_1 = reinterpret_cast<function_arity<1>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity2(jank_object_ref const fn,
                                jank_object_ref (* const f)(jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_2 = reinterpret_cast<function_arity<2>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity3(
    jank_object_ref const fn,
    jank_object_ref (* const f)(jank_object_ref, jank_object_ref, jank_object_ref, jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_3 = reinterpret_cast<function_arity<3>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity4(jank_object_ref fn,
                                jank_object_ref (* const f)(jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_4 = reinterpret_cast<function_arity<4>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity5(jank_object_ref fn,
                                jank_object_ref (* const f)(jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_5 = reinterpret_cast<function_arity<5>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity6(jank_object_ref fn,
                                jank_object_ref (* const f)(jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_6 = reinterpret_cast<function_arity<6>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity7(jank_object_ref fn,
                                jank_object_ref (* const f)(jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_7 = reinterpret_cast<function_arity<7>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity8(jank_object_ref fn,
                                jank_object_ref (* const f)(jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_8 = reinterpret_cast<function_arity<8>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity9(jank_object_ref fn,
                                jank_object_ref (* const f)(jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_9 = reinterpret_cast<function_arity<9>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_function_set_arity10(jank_object_ref fn,
                                 jank_object_ref (* const f)(jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref,
                                                             jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_function>(fn_obj)->arity_10 = reinterpret_cast<function_arity<10>>(f);
#pragma clang diagnostic pop
    });
  }

  jank_object_ref jank_closure_create(jank_arity_flags const arity_flags, void * const context)
  {
    return guard(
      [&]() -> jank_object_ref {
        return make_box<obj::jit_closure>(arity_flags, context).erase().raw();
      },
      jank_object_ref{});
  }

  void
  jank_closure_set_arity0(jank_object_ref const fn, jank_object_ref (* const f)(jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_0 = reinterpret_cast<function_arity<0>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity1(jank_object_ref const fn,
                               jank_object_ref (* const f)(jank_object_ref, jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_1 = reinterpret_cast<function_arity<1>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity2(jank_object_ref const fn,
                               jank_object_ref (* const f)(jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_2 = reinterpret_cast<function_arity<2>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity3(
    jank_object_ref const fn,
    jank_object_ref (* const f)(jank_object_ref, jank_object_ref, jank_object_ref, jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_3 = reinterpret_cast<function_arity<3>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity4(jank_object_ref fn,
                               jank_object_ref (* const f)(jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_4 = reinterpret_cast<function_arity<4>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity5(jank_object_ref fn,
                               jank_object_ref (* const f)(jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_5 = reinterpret_cast<function_arity<5>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity6(jank_object_ref fn,
                               jank_object_ref (* const f)(jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_6 = reinterpret_cast<function_arity<6>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity7(jank_object_ref fn,
                               jank_object_ref (* const f)(jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_7 = reinterpret_cast<function_arity<7>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity8(jank_object_ref fn,
                               jank_object_ref (* const f)(jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_8 = reinterpret_cast<function_arity<8>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity9(jank_object_ref fn,
                               jank_object_ref (* const f)(jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref,
                                                           jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_9 = reinterpret_cast<function_arity<9>>(f);
#pragma clang diagnostic pop
    });
  }

  void jank_closure_set_arity10(jank_object_ref fn,
                                jank_object_ref (* const f)(jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref,
                                                            jank_object_ref))
  {
    guard_void([&]() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
      object_ref const fn_obj(reinterpret_cast<object *>(fn));
      try_object<obj::jit_closure>(fn_obj)->arity_10 = reinterpret_cast<function_arity<10>>(f);
#pragma clang diagnostic pop
    });
  }

  jank_bool jank_truthy(jank_object_ref const o)
  {
    return guard(
      [&]() -> jank_bool {
        object_ref const o_ref{ reinterpret_cast<object *>(o) };
        return static_cast<jank_bool>(truthy(o_ref));
      },
      jank_bool{});
  }

  jank_bool jank_equal(jank_object_ref const l, jank_object_ref const r)
  {
    return guard(
      [&]() -> jank_bool {
        object_ref const l_obj(reinterpret_cast<object *>(l));
        object_ref const r_obj(reinterpret_cast<object *>(r));
        return static_cast<jank_bool>(equal(l_obj, r_obj));
      },
      jank_bool{});
  }

  jank_uhash jank_to_hash(jank_object_ref const o)
  {
    return guard(
      [&]() -> jank_uhash {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return to_hash(o_obj);
      },
      jank_uhash{});
  }

  char const *jank_to_string(jank_object_ref const o)
  {
    return guard(
      [&]() -> char const * {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return strdup(o_obj.to_string().c_str());
      },
      nullptr);
  }

  char const *jank_to_code_string(jank_object_ref const o)
  {
    return guard(
      [&]() -> char const * {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return strdup(o_obj.to_code_string().c_str());
      },
      nullptr);
  }

  static i64 to_integer_or_hash(object_ref const o)
  {
    if(is_integer(o))
    {
      return to_i64(o);
    }

    return to_hash(o);
  }

  static i64 to_case_integer_or_hash(object_ref const o)
  {
    if(is_integer(o))
    {
      auto const integer{ to_i64(o) };
      return integer >= std::numeric_limits<i32>::min()
          && integer <= std::numeric_limits<i32>::max()
        ? integer
        : hash::integer(integer);
    }

    if(is_big_integer(o))
    {
      auto const big_integer{ to_big_integer(o) };
      if(big_integer->data >= std::numeric_limits<i32>::min()
         && big_integer->data <= std::numeric_limits<i32>::max())
      {
        return big_integer->to_integer();
      }
    }

    return to_hash(o);
  }

  jank_i64 jank_to_integer(jank_object_ref const o)
  {
    return guard(
      [&]() -> jank_i64 {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return to_integer_or_hash(o_obj);
      },
      jank_i64{});
  }

  jank_f64 jank_to_real(jank_object_ref const o)
  {
    return guard(
      [&]() -> jank_f64 {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return to_real(o_obj);
      },
      jank_f64{});
  }

  jank_i64
  jank_shift_mask_case_integer(jank_object_ref const o, jank_i64 const shift, jank_i64 const mask)
  {
    return guard(
      [&]() -> jank_i64 {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        auto integer{ to_case_integer_or_hash(o_obj) };
        if(mask != 0)
        {
          integer = (integer >> shift) & mask;
        }
        return integer;
      },
      jank_i64{});
  }

  jank_object_ref jank_first(jank_object_ref o)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return runtime::first(o_obj).raw();
      },
      jank_object_ref{});
  }

  jank_object_ref jank_second(jank_object_ref o)
  {
    return guard(
      [&]() -> jank_object_ref {
        object_ref const o_obj(reinterpret_cast<object *>(o));
        return runtime::second(o_obj).raw();
      },
      jank_object_ref{});
  }

  void jank_set_meta(jank_object_ref const o, jank_object_ref const meta)
  {
    guard_void([&]() {
      object_ref const o_obj(reinterpret_cast<object *>(o));
      object_ref const meta_obj(reinterpret_cast<object *>(meta));
      runtime::reset_meta(o_obj, meta_obj);
    });
  }

  jank_object_ref jank_tag_pointer(void * const ptr)
  {
    return guard(
      [&]() -> jank_object_ref {
        return runtime::object_ref{ runtime::detail::untagged(ptr) }.raw();
      },
      jank_object_ref{});
  }

  void jank_throw(jank_object_ref const o)
  {
    guard_void([&]() { throw runtime::object_ref{ reinterpret_cast<object *>(o) }; });
  }

  void jank_profile_enter(char const * const label)
  {
    guard_void([&]() { profile::enter(label); });
  }

  void jank_profile_exit(char const * const label)
  {
    guard_void([&]() { profile::exit(label); });
  }

  void jank_profile_report(char const * const label)
  {
    guard_void([&]() { profile::report(label); });
  }

  void
  jank_resource_register(char const * const name, char const * const data, jank_usize const size)
  {
    guard_void([&]() { aot::register_resource(name, { data, size }); });
  }

  void jank_module_register(char const *module, void (* const fn)())
  {
    guard_void([&]() { __rt_ctx->module_loader.add_load_fn(module, fn); });
  }

  void jank_module_set_loaded(char const * const module)
  {
    guard_void([&]() { runtime::__rt_ctx->module_loader.set_is_loaded(module); });
  }

  void jank_init_base()
  {
    guard_void([&]() {
#ifdef JANK_WINDOWS_LIKE
      std::setlocale(LC_CTYPE, ".UTF8");
      std::locale::global(std::locale(".UTF-8"));
      SetConsoleOutputCP(CP_UTF8);
      SetConsoleCP(CP_UTF8);
#else
      /* To handle UTF-8, we set the locale to the current environment locale.
     * Usage of the local locale allows better localization.
     * Notably, this might make text encoding become more platform dependent. */
      std::locale::global(std::locale(""));
#endif

      /* Number parsing needs to remain as the US default of decimal separators so that folks
     * in other locales can have their numbers parsed properly. Otherwise, someone with a
     * locale which uses comma as the decimal point might input 3.14 in some jank source
     * and not have it parse properly. */
      std::setlocale(LC_NUMERIC, "C");

      /* The GC needs to initialized even before arg parsing, since our native types,
     * like strings, use the GC for allocations. It can still be configured later. */
      GC_set_all_interior_pointers(1);
      GC_init();
      GC_allow_register_threads();

      {
        GC_word bm[GC_BITMAP_SIZE(jank::runtime::obj::persistent_string)]{ 0 };
        GC_set_bit(bm, GC_OFFSETOF_IN_PTRS(jank::runtime::obj::persistent_string, data));
        jank::runtime::obj::persistent_string::gc_descriptor
          = GC_make_descriptor(bm, GC_SIZEOF_IN_PTRS(jank::runtime::obj::persistent_string));
      }
    });
  }

  int jank_init_static(int const argc,
                       char const ** const argv,
                       jank_bool const init_default_ctx,
                       int (*fn)(int const, char const ** const))
  {
    return guard(
      [&]() -> int {
        int ret{};

        cpptrace::try_catch(
          [&] {
            jank_init_base();

            if(init_default_ctx)
            {
              runtime::__rt_ctx = new(UseGC) runtime::context{};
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

  jank_object_ref jank_parse_command_line_args(int const argc, char const * const * const argv)
  {
    return guard(
      [&]() -> jank_object_ref {
        obj::transient_vector trans;
        auto const args{ util::cli::parse_into_vector(argc, argv) };

        for(auto const &arg : args)
        {
          trans.conj_in_place(make_box(arg));
        }

        return trans.to_persistent().erase().raw();
      },
      jank_object_ref{});
  }
}
