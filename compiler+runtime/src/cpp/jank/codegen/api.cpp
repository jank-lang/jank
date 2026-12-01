#include <cstdarg>

#include <jank/codegen/api.hpp>
#include <jank/runtime/context.hpp>
#include <jank/runtime/core.hpp>
#include <jank/runtime/core/meta.hpp>
#include <jank/runtime/core/call.hpp>
#include <jank/runtime/obj/opaque_box.hpp>
#include <jank/error/runtime.hpp>
#include <jank/util/cli.hpp>
#include <jank/util/fmt.hpp>
#include <jank/runtime/obj/transient_hash_map.hpp>
#include <jank/runtime/obj/transient_array_map.hpp>
#include <jank/runtime/obj/persistent_array_map.hpp>
#include <jank/runtime/obj/transient_vector.hpp>
#include <jank/runtime/obj/transient_hash_set.hpp>

jank::runtime::var_ref _jank_var(char const * const sym)
{
  return jank::runtime::__rt_ctx->intern_var(sym).expect_ok();
}

jank::runtime::var_ref _jank_var_owned(char const * const sym)
{
  return jank::runtime::__rt_ctx->intern_owned_var(sym).expect_ok();
}

jank::runtime::obj::keyword_ref _jank_keyword(char const * const ns, char const * const name)
{
  return jank::runtime::__rt_ctx->intern_keyword(ns, name, true).expect_ok();
}

jank::runtime::obj::symbol_ref _jank_symbol(char const * const ns, char const * const name)
{
  return jank::runtime::make_box<jank::runtime::obj::symbol>(ns, name);
}

jank::runtime::obj::symbol_ref
_jank_symbol(char const * const meta, char const * const ns, char const * const name)
{
  return jank::runtime::make_box<jank::runtime::obj::symbol>(meta, ns, name);
}

jank::runtime::obj::integer_ref _jank_int(jtl::i64 const i)
{
  return jank::runtime::make_box<jank::runtime::obj::integer>(i);
}

jank::runtime::obj::small_integer_ref _jank_small_int(jtl::i32 const i)
{
  return i;
}

jank::runtime::obj::real_ref _jank_real(jtl::f64 const r)
{
  return jank::runtime::make_box<jank::runtime::obj::real>(r);
}

jank::runtime::obj::small_real_ref _jank_small_real(jtl::f64 const r)
{
  return r;
}

jank::runtime::obj::persistent_string_ref _jank_string()
{
  return jank::runtime::obj::persistent_string::empty();
}

jank::runtime::obj::persistent_string_ref _jank_string(char const * const s)
{
  return jank::runtime::make_box<jank::runtime::obj::persistent_string>(s);
}

static jank::runtime::obj::persistent_list_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_list_impl(char const * const meta, jank::u64 const elems, va_list args)
{
  jank::native_vector<jank::runtime::object_ref> trans;
  trans.reserve(elems);

  for(jank::u64 i{}; i < elems; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.emplace_back(va_arg(args, jank::runtime::object *));
  }

  jank::runtime::detail::native_persistent_list list{ trans.rbegin(), trans.rend() };
  if(meta)
  {
    return jank::runtime::make_box<jank::runtime::obj::persistent_list>(
      jank::runtime::lazy_meta{ meta },
      jtl::move(list));
  }
  return jank::runtime::make_box<jank::runtime::obj::persistent_list>(jtl::move(list));
}

/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
jank::runtime::obj::persistent_list_ref _jank_list(jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_list_impl(nullptr, elems, args) };
  va_end(args);
  return ret;
}

jank::runtime::obj::persistent_list_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_list(char const * const meta, jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_list_impl(meta, elems, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_list_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_list_impl(jank::runtime::object_ref const meta, jank::u64 const elems, va_list args)
{
  jank::native_vector<jank::runtime::object_ref> trans;
  trans.reserve(elems);

  for(jank::u64 i{}; i < elems; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.emplace_back(va_arg(args, jank::runtime::object *));
  }

  jank::runtime::detail::native_persistent_list list{ trans.rbegin(), trans.rend() };
  return jank::runtime::make_box<jank::runtime::obj::persistent_list>(meta, jtl::move(list));
}

jank::runtime::obj::persistent_list_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_list(jank::runtime::object_ref const meta, jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_list_impl(meta, elems, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_vector_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_vec_impl(char const * const meta, jank::u64 const elems, va_list args)
{
  jank::runtime::obj::transient_vector trans;

  for(jank::u64 i{}; i < elems; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.conj_in_place(va_arg(args, jank::runtime::object *));
  }

  if(meta)
  {
    return trans.to_persistent(meta);
  }
  return trans.to_persistent();
}

/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
jank::runtime::obj::persistent_vector_ref _jank_vec(jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_vec_impl(nullptr, elems, args) };
  va_end(args);
  return ret;
}

jank::runtime::obj::persistent_vector_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_vec(char const * const meta, jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_vec_impl(meta, elems, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_vector_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_vec_impl(jank::runtime::object_ref const meta, jank::u64 const elems, va_list args)
{
  jank::runtime::obj::transient_vector trans;

  for(jank::u64 i{}; i < elems; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.conj_in_place(va_arg(args, jank::runtime::object *));
  }

  return trans.to_persistent()->with_meta(meta);
}

jank::runtime::obj::persistent_vector_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_vec(jank::runtime::object_ref const meta, jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_vec_impl(meta, elems, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_hash_set_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_hset_impl(char const * const meta, jank::u64 const elems, va_list args)
{
  jank::runtime::obj::transient_hash_set trans;

  for(jank::u64 i{}; i < elems; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.conj_in_place(va_arg(args, jank::runtime::object *));
  }

  if(meta)
  {
    return trans.to_persistent(meta);
  }
  return trans.to_persistent();
}

/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
jank::runtime::obj::persistent_hash_set_ref _jank_hset(jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_hset_impl(nullptr, elems, args) };
  va_end(args);
  return ret;
}

jank::runtime::obj::persistent_hash_set_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_hset(char const * const meta, jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_hset_impl(meta, elems, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_hash_set_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_hset_impl(jank::runtime::object_ref const meta, jank::u64 const elems, va_list args)
{
  jank::runtime::obj::transient_hash_set trans;

  for(jank::u64 i{}; i < elems; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.conj_in_place(va_arg(args, jank::runtime::object *));
  }

  return trans.to_persistent()->with_meta(meta);
}

jank::runtime::obj::persistent_hash_set_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_hset(jank::runtime::object_ref const meta, jank::u64 const elems, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, elems);
  auto const ret{ _jank_hset_impl(meta, elems, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_array_map_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_amap_impl(char const * const meta, jank::u64 const pairs, va_list args)
{
  jank::runtime::obj::transient_array_map trans;
  trans.data.reserve(pairs);

  for(jank::u64 i{}; i < pairs; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.assoc_in_place(va_arg(args, jank::runtime::object *),
                         /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
                         va_arg(args, jank::runtime::object *));
  }

  if(meta)
  {
    return trans.to_persistent(meta);
  }
  return trans.to_persistent();
}

/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
jank::runtime::obj::persistent_array_map_ref _jank_amap(jank::u64 const pairs, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, pairs);
  auto const ret{ _jank_amap_impl(nullptr, pairs, args) };
  va_end(args);
  return ret;
}

jank::runtime::obj::persistent_array_map_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_amap(char const * const meta, jank::u64 const pairs, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, pairs);
  auto const ret{ _jank_amap_impl(meta, pairs, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_array_map_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_amap_impl(jank::runtime::object_ref const meta, jank::u64 const pairs, va_list args)
{
  jank::runtime::obj::transient_array_map trans;
  trans.data.reserve(pairs);

  for(jank::u64 i{}; i < pairs; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.assoc_in_place(va_arg(args, jank::runtime::object *),
                         /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
                         va_arg(args, jank::runtime::object *));
  }

  return trans.to_persistent()->with_meta(meta);
}

jank::runtime::obj::persistent_array_map_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_amap(jank::runtime::object_ref const meta, jank::u64 const pairs, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, pairs);
  auto const ret{ _jank_amap_impl(meta, pairs, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_hash_map_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_hmap_impl(char const * const meta, jank::u64 const pairs, va_list args)
{
  jank::runtime::obj::transient_hash_map trans;

  for(jank::u64 i{}; i < pairs; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.assoc_in_place(va_arg(args, jank::runtime::object *),
                         /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
                         va_arg(args, jank::runtime::object *));
  }

  if(meta)
  {
    return trans.to_persistent(meta);
  }
  return trans.to_persistent();
}

/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
jank::runtime::obj::persistent_hash_map_ref _jank_hmap(jank::u64 const pairs, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, pairs);
  auto const ret{ _jank_hmap_impl(nullptr, pairs, args) };
  va_end(args);
  return ret;
}

jank::runtime::obj::persistent_hash_map_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_hmap(char const * const meta, jank::u64 const pairs, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, pairs);
  auto const ret{ _jank_hmap_impl(meta, pairs, args) };
  va_end(args);
  return ret;
}

static jank::runtime::obj::persistent_hash_map_ref
/* NOLINTNEXTLINE(readability-non-const-parameter) */
_jank_hmap_impl(jank::runtime::object_ref const meta, jank::u64 const pairs, va_list args)
{
  jank::runtime::obj::transient_hash_map trans;

  for(jank::u64 i{}; i < pairs; ++i)
  {
    /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
    trans.assoc_in_place(va_arg(args, jank::runtime::object *),
                         /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
                         va_arg(args, jank::runtime::object *));
  }

  return trans.to_persistent()->with_meta(meta);
}

jank::runtime::obj::persistent_hash_map_ref
/* NOLINTNEXTLINE(modernize-avoid-variadic-functions) */
_jank_hmap(jank::runtime::object_ref const meta, jank::u64 const pairs, ...)
{
  /* NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) */
  va_list args{};
  va_start(args, pairs);
  auto const ret{ _jank_hmap_impl(meta, pairs, args) };
  va_end(args);
  return ret;
}

jank::runtime::obj::jit_function_ref _jank_fn(jank::runtime::callable_arity_flags const flags)
{
  return jank::runtime::make_box<jank::runtime::obj::jit_function>(flags);
}

jank::runtime::obj::jit_variadic_function_ref
_jank_vfn(jank::runtime::callable_arity_flags const flags)
{
  return jank::runtime::make_box<jank::runtime::obj::jit_variadic_function>(flags);
}

jank::runtime::obj::jit_closure_ref
_jank_closure(jank::runtime::callable_arity_flags const flags, void * const ctx)
{
  return jank::runtime::make_box<jank::runtime::obj::jit_closure>(flags, ctx);
}

jank::runtime::obj::jit_variadic_closure_ref
_jank_vclosure(jank::runtime::callable_arity_flags const flags, void * const ctx)
{
  return jank::runtime::make_box<jank::runtime::obj::jit_variadic_closure>(flags, ctx);
}

namespace
{
  void *unbox(char const * const type,
              jank::runtime::object_ref const box,
              jank::runtime::object_ref const source)
  {
    using namespace jank;
    using namespace jank::runtime;

    auto const op_box{ try_object<obj::opaque_box>(box) };
    if(!op_box->canonical_type.empty() && op_box->canonical_type != type)
    {
      throw error::runtime_invalid_unbox(
        util::format("This opaque box holds a `{}`, but it was unboxed as a `{}`.",
                     op_box->canonical_type,
                     type),
        meta_source(source),
        object_source(op_box));
    }

    return op_box->data;
  }
}

void *_jank_unbox_with_source(char const * const type,
                              jank::runtime::object_ref const box,
                              jank::runtime::object_ref const source)
{
  return unbox(type, box, source);
}

void *_jank_unbox_with_source(char const * const type,
                              jank::runtime::object_ref const box,
                              char const * const source)
{
  /* The source is only read when we're about to report a failure. */
  auto const op_box{ jank::runtime::try_object<jank::runtime::obj::opaque_box>(box) };
  if(op_box->canonical_type.empty() || op_box->canonical_type == type)
  {
    return op_box->data;
  }
  return unbox(type, box, jank::runtime::__rt_ctx->read_string(source));
}

jank::runtime::object_ref _jank_ns_intern(char const * const ns)
{
  return jank::runtime::__rt_ctx->intern_ns(ns);
}

void _jank_ns_set_symbol_counter(char const * const ns, jank::u64 const count)
{
  jank::runtime::__rt_ctx->intern_ns(ns)->symbol_counter.store(count);
}

void _jank_module_register(char const * const module, void (* const fn)())
{
  jank::runtime::__rt_ctx->module_loader.add_load_fn(module, fn);
}

int _jank_run_main(char const * const module, int const argc, char const * const * const argv)
{
  using namespace jank;
  using namespace jank::runtime;

  __rt_ctx->intern_ns("clojure.core");
  auto const apply{ __rt_ctx->intern_var("clojure.core", "apply").expect_ok() };

  obj::transient_vector args;
  for(auto const &arg : util::cli::parse_into_vector(argc, argv))
  {
    args.conj_in_place(make_box(arg));
  }

  __rt_ctx->intern_ns(module);
  auto const fn{ __rt_ctx->intern_var(module, "-main").expect_ok() };

  deref(apply).call(deref(fn), args.to_persistent());
  return 0;
}
