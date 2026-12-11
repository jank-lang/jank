#include <llvm/ExecutionEngine/Orc/LLJIT.h>

#include <cpptrace/from_current.hpp>

#include <jank/runtime/context.hpp>
#include <jank/runtime/ns.hpp>
#include <jank/runtime/visit.hpp>
#include <jank/runtime/core.hpp>
#include <jank/runtime/core/meta.hpp>
#include <jank/runtime/core/call.hpp>
#include <jank/jit/processor.hpp>
#include <jank/evaluate.hpp>
#include <jank/profile/time.hpp>
#include <jank/util/scope_exit.hpp>
#include <jank/util/fmt/print.hpp>
#include <jank/util/clang_format.hpp>
#include <jank/analyze/visit.hpp>
#include <jank/analyze/cpp_util.hpp>
#include <jank/error/analyze.hpp>
#include <jank/ir/processor.hpp>
#include <jank/codegen/cpp_processor.hpp>

namespace jank::evaluate
{
  using namespace jank::runtime;
  using namespace jank::analyze;

  /* Forms are usually the result of a macro expansion, so errors should point at the
   * original macro call site instead of the macro's internals. */
  static read::source original_source(object_ref const form)
  {
    auto source{ object_source(form) };
    auto expansion{ source.macro_expansion };
    while(expansion.is_some())
    {
      auto const original{ runtime::second(expansion) };
      auto const expanded_from{ object_source(original) };
      if(expanded_from == read::source::unknown())
      {
        break;
      }
      source = expanded_from;
      expansion = expanded_from.macro_expansion;
    }
    /* We trim things down to just the start of the form, rather than underline the whole thing. */
    source.end = source.start;
    return source;
  }

  /* TODO: Move postwalk into the nodes. */
  template <typename T, typename F>
  requires std::is_base_of_v<expression, T>
  static void walk(T const &expr, F const &f)
  {
    if constexpr(std::same_as<T, expr::call>)
    {
      walk(expr.source_expr, f);
      for(auto const &form : expr.arg_exprs)
      {
        walk(form, f);
      }
    }
    else if constexpr(jtl::is_any_same<T, expr::def, expr::throw_>)
    {
      if(expr.value.is_some())
      {
        walk(expr.value.unwrap(), f);
      }
    }
    else if constexpr(std::same_as<T, expr::if_>)
    {
      walk(expr.condition, f);
      walk(expr.then, f);
      if(expr.else_.is_some())
      {
        walk(expr.else_.unwrap(), f);
      }
    }
    else if constexpr(std::same_as<T, expr::do_>)
    {
      for(auto const &form : expr.values)
      {
        walk(form, f);
      }
    }
    else if constexpr(std::same_as<T, expr::let> || std::same_as<T, expr::letfn>)
    {
      walk(expr.body, f);
    }
    else if constexpr(std::same_as<T, expr::try_>)
    {
      walk(expr.body, f);
      if(!expr.catch_bodies.empty())
      {
        for(auto const &catch_body : expr.catch_bodies)
        {
          walk(catch_body.body, f);
        }
      }
      if(expr.finally_body.is_some())
      {
        walk(expr.finally_body.unwrap(), f);
      }
    }
    else if constexpr(std::same_as<T, expr::list>)
    {
      for(auto const &form : expr.data_exprs)
      {
        walk(form, f);
      }
      if(expr.meta.is_some())
      {
        walk(expr.meta.unwrap(), f);
      }
    }
    else if constexpr(std::same_as<T, expr::vector>)
    {
      for(auto const &form : expr.data_exprs)
      {
        walk(form, f);
      }
      if(expr.meta.is_some())
      {
        walk(expr.meta.unwrap(), f);
      }
    }
    else if constexpr(std::same_as<T, expr::set>)
    {
      for(auto const &form : expr.data_exprs)
      {
        walk(form, f);
      }
      if(expr.meta.is_some())
      {
        walk(expr.meta.unwrap(), f);
      }
    }
    else if constexpr(std::same_as<T, expr::map>)
    {
      for(auto const &form : expr.data_exprs)
      {
        walk(form.first, f);
        walk(form.second, f);
      }
      if(expr.meta.is_some())
      {
        walk(expr.meta.unwrap(), f);
      }
    }
    /* TODO: function */

    f(expr);
  }

  template <typename F>
  static void walk(expression_ref const expr, F const &f)
  {
    visit_expr([&](auto const typed_expr) { walk(*typed_expr, f); }, expr);
  }

  template <typename F>
  static void walk(expr::function_arity const &arity, F const &f)
  {
    walk(arity.body, f);
  }

  /* Some expressions don't make sense to eval outright and aren't fns that can be JIT compiled.
   * For those, we wrap them in a fn expression and then JIT compile and call them. */
  template <typename E>
  static expr::function_ref
  wrap_expression(jtl::ref<E> const orig_expr, jtl::immutable_string const &name)
  {
    auto ret{ jtl::make_ref<expr::function>() };
    auto expr{ make_ref<E>(orig_expr) };
    ret->kind = analyze::expression_kind::function;
    ret->name = name;
    ret->unique_name = __rt_ctx->unique_namespaced_string(ret->name);
    ret->meta = obj::persistent_hash_map::empty();

    auto const frame{ jtl::make_ref<local_frame>(local_frame::frame_type::fn,
                                                 expr->frame->parent) };
    auto const fn_ctx{ jtl::make_ref<expr::function_context>() };
    expr::function_arity arity{
      {},
      jtl::make_ref<expr::do_>(expression_position::tail, frame, true, jank_nil),
      frame,
      fn_ctx
    };
    expr->frame->parent = arity.frame;
    ret->frame = arity.frame->parent.unwrap_or(arity.frame);
    fn_ctx->name = ret->name;
    fn_ctx->unique_name = ret->unique_name;
    fn_ctx->fn = ret;
    arity.frame->fn_ctx = fn_ctx;
    arity.fn_ctx = fn_ctx;

    arity.fn_ctx->param_count = arity.params.size();
    for(auto const &sym : arity.params)
    {
      arity.frame->locals[sym.name].emplace_back(sym.name, sym.name->name, none, arity.frame);
      arity.frame->locals[sym.name].back().type = sym.type;
    }

    auto const expr_type{ cpp_util::expression_type(expr) };
    expression_ref expr_to_add{ expr };
    if(!cpp_util::is_any_object(expr_type))
    {
      if(!cpp_util::is_trait_convertible(expr_type))
      {
        auto const source{ original_source(orig_expr->form) };
        throw error::analyze_invalid_cpp_type(
          util::format("This top-level form was wrapped in a function in order to be evaluated, "
                       "but it returns a '{}', which is not trait convertible. Either convert the "
                       "value or return something else.",
                       analyze::cpp_util::get_qualified_type_name(expr_type)),
          source,
          {});
      }
      expr_to_add = jtl::make_ref<expr::cpp_conversion>(expr->position,
                                                        expr->frame,
                                                        expr->needs_box,
                                                        expr->form,
                                                        cpp_util::untyped_object_ref_type(),
                                                        expr_type,
                                                        conversion_policy::into_object,
                                                        expr);
      expr->propagate_position(expression_position::value);
    }
    arity.body->values.push_back(expr_to_add);

    walk(arity, [&](auto const &form) {
      using T = std::decay_t<decltype(form)>;

      if constexpr(std::same_as<T, expr::local_reference>)
      {
        auto found_local(expr->frame->find_local_or_capture(form.name));
        if(found_local.is_some() && !found_local.unwrap().crossed_fns.empty())
        {
          arity.frame->captures.emplace(
            form.name,
            local_capture{ *found_local.unwrap().binding, found_local.unwrap().binding });
        }
      }
    });

    ret->arities.emplace_back(jtl::move(arity));

    /* We can't just assign the position here, since we need the position to propagate
     * downward. For example, if this expr is a let, setting its position to tail
     * wouldn't affect the last form of its body, which should also be in tail position.
     *
     * This is what propagation does. */
    ret->arities[0].body->propagate_position(expression_position::tail);

    return ret;
  }

  /* TODO: Expression wrapping makes sense in analyze, not eval. We use it all over the place. */
  expr::function_ref wrap_expressions(native_vector<expression_ref> const &exprs,
                                      processor const &an_prc,
                                      jtl::immutable_string const &name)
  {
    if(exprs.empty())
    {
      return wrap_expression(jtl::make_ref<expr::primitive_literal>(expression_position::tail,
                                                                    an_prc.root_frame,
                                                                    true,
                                                                    jank_nil,
                                                                    jank_nil),
                             name);
    }
    else
    {
      /* We'll cheat a little and build a fn using just the first expression. Then we can just
       * add the rest. I'd rather do this than duplicate all of the wrapping logic. */
      auto ret(wrap_expression(exprs[0], name));
      auto &body(ret->arities[0].body->values);
      /* We normally wrap one expression, which is a return statement, but we'll be potentially
       * adding more, so let's not make assumptions yet. */
      body[0]->propagate_position(expression_position::statement);

      /* We normally wrap one expression, which is a return statement, but we'll be potentially
       * adding more, so let's not make assumptions yet. */
      for(auto it{ exprs.begin() + 1 }; it != exprs.end(); ++it)
      {
        auto const expr{ *it };
        expr->propagate_position(expression_position::statement);
        body.emplace_back(expr);
      }

      /* Finally, mark the last body item as our return. */
      body.back()->propagate_position(expression_position::tail);

      return ret;
    }
  }

  expr::function_ref wrap_expression(expression_ref const expr, jtl::immutable_string const &name)
  {
    return visit_expr([&](auto const typed_expr) { return wrap_expression(typed_expr, name); },
                      expr);
  }

  object_ref eval(expression_ref const ex)
  {
    profile::timer const timer{ util::format("eval ast node {}",
                                             analyze::expression_kind_str(ex->kind)) };
    object_ref ret{};
    visit_expr(
      [&ret, ex](auto const typed_ex) {
        try
        {
          ret = eval(typed_ex);
        }
        catch(error_ref const e)
        {
          /* We keep the original form from the call expression so we can point
           * back to it if an exception is thrown during eval. */
          e->add_usage(original_source(ex->form));
          throw e;
        }
      },
      ex);
    return ret;
  }

  /* If we're directly evaluating the value for a def, this will be set to the var the
   * def has interned. This is used when creating deferred functions, since they need
   * to know the var which owns the function they're proxying. */
  /* NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) */
  thread_local var_ref current_def_var;

  object_ref eval(expr::def_ref const expr)
  {
    auto const var(__rt_ctx->intern_var(expr->name).expect_ok());
    auto const meta(__rt_ctx->eval(expr->name->get_meta()));
    var->set_meta(meta);

    auto const dynamic(get(meta, __rt_ctx->intern_keyword("dynamic").expect_ok()));
    var->set_dynamic(truthy(dynamic));

    if(expr->value.is_none())
    {
      return var;
    }

    auto const value{ expr->value.unwrap() };
    if(value->kind == analyze::expression_kind::function)
    {
      current_def_var = var;
      auto const evaluated_value(eval(value));
      var->bind_root(evaluated_value);
      current_def_var = jank_nil;
    }
    else
    {
      auto const evaluated_value(eval(value));
      var->bind_root(evaluated_value);
    }

    return var;
  }

  object_ref eval(expr::var_deref_ref const expr)
  {
    auto const var(__rt_ctx->find_var(expr->qualified_name));
    return var->deref();
  }

  object_ref eval(expr::var_ref_ref const expr)
  {
    auto const var(__rt_ctx->find_var(expr->qualified_name));
    return var;
  }

  object_ref eval(expr::call_ref const expr)
  {
    auto source(eval(expr->source_expr));
    while(source.get_type() == object_type::var)
    {
      source = deref(source);
    }

    if(expr->arg_exprs.empty())
    {
      return source.call();
    }
    else
    {
      native_vector<object_ref> arg_vals;
      arg_vals.reserve(expr->arg_exprs.size());
      for(auto const &arg_expr : expr->arg_exprs)
      {
        arg_vals.emplace_back(eval(arg_expr));
      }

      return apply_to(source, make_box<obj::native_vector_sequence>(jtl::move(arg_vals)), true);
    }
  }

  object_ref eval(expr::primitive_literal_ref const expr)
  {
    if(expr->data.get_type() == object_type::keyword)
    {
      auto const d(expect_object<obj::keyword>(expr->data));
      return __rt_ctx->intern_keyword(d->sym->ns, d->sym->name).expect_ok();
    }
    return expr->data;
  }

  object_ref eval(expr::list_ref const expr)
  {
    native_vector<object_ref> ret;
    for(auto const &e : expr->data_exprs)
    {
      ret.emplace_back(eval(e));
    }

    runtime::detail::native_persistent_list const npl{ ret.rbegin(), ret.rend() };
    if(expr->meta.is_some())
    {
      return make_box<obj::persistent_list>(eval(expr->meta.unwrap()), jtl::move(npl));
    }
    else
    {
      return make_box<obj::persistent_list>(jtl::move(npl));
    }
  }

  object_ref eval(expr::vector_ref const expr)
  {
    runtime::detail::native_transient_vector ret;
    for(auto const &e : expr->data_exprs)
    {
      ret.push_back(eval(e));
    }
    if(expr->meta.is_some())
    {
      return make_box<obj::persistent_vector>(eval(expr->meta.unwrap()), ret.persistent());
    }
    else
    {
      return make_box<obj::persistent_vector>(ret.persistent());
    }
  }

  object_ref eval(expr::map_ref const expr)
  {
    auto const size(expr->data_exprs.size());
    if(size <= obj::persistent_array_map::max_size)
    {
      auto const array_box(make_array_box<object_ref>(size * 2llu));
      usize i{};
      for(auto const &e : expr->data_exprs)
      {
        array_box.data[i++] = eval(e.first);
        array_box.data[i++] = eval(e.second);
      }

      if(expr->meta.is_some())
      {
        return make_box<obj::persistent_array_map>(eval(expr->meta.unwrap()),
                                                   runtime::detail::in_place_unique{},
                                                   array_box,
                                                   size * 2);
      }
      else
      {
        return make_box<obj::persistent_array_map>(runtime::detail::in_place_unique{},
                                                   array_box,
                                                   size * 2);
      }
    }
    else
    {
      runtime::detail::native_transient_hash_map trans;
      for(auto const &e : expr->data_exprs)
      {
        trans.insert({ eval(e.first), eval(e.second) });
      }

      if(expr->meta.is_some())
      {
        return make_box<obj::persistent_hash_map>(eval(expr->meta.unwrap()), trans.persistent());
      }
      else
      {
        return make_box<obj::persistent_hash_map>(trans.persistent());
      }
    }
  }

  object_ref eval(expr::set_ref const expr)
  {
    runtime::detail::native_transient_hash_set ret;
    for(auto const &e : expr->data_exprs)
    {
      ret.insert(eval(e));
    }
    if(expr->meta.is_some())
    {
      return make_box<obj::persistent_hash_set>(eval(expr->meta.unwrap()),
                                                jtl::move(ret).persistent());
    }
    else
    {
      return make_box<obj::persistent_hash_set>(jtl::move(ret).persistent());
    }
  }

  object_ref eval(expr::local_reference_ref const)
  /* Doesn't make sense to eval these, since let is wrapped in a fn and JIT compiled. */
  {
    throw make_box("unsupported eval: local_reference").erase();
  }

  object_ref eval(expr::function_ref const expr)
  {
    return eval(expr, "");
  }

  object_ref eval(expr::function_ref const expr, jtl::immutable_string const &)
  {
    profile::timer const timer{ util::format("eval jit function {}", expr->name) };
    auto const module{ munge(expr->unique_name) };
    auto const mod{ ir::create(expr, module, codegen::compilation_target::eval) };

    if(util::cli::opts.eagerness == util::cli::compilation_eagerness::lazy)
    {
      auto const generated{ codegen::gen_cpp(mod) };
      native_vector<u8> arities;
      arities.reserve(mod.root_fn_expr->arities.size());
      for(auto const &arity : mod.root_fn_expr->arities)
      {
        arities.emplace_back(arity.params.size());
      }

      auto const ret{ make_box<obj::deferred_cpp_function>(__rt_ctx->eval(expr->meta),
                                                           current_def_var,
                                                           generated.declaration,
                                                           mod.arity_flags,
                                                           mod.name,
                                                           arities,
                                                           mod.root_fn_expr->is_variadic) };
      current_def_var = jank_nil;
      return ret;
    }
    else
    {
      auto const res{ __rt_ctx->jit_prc.eval(mod) };
      runtime::reset_meta(res, __rt_ctx->eval(expr->meta));
      return res;
    }
  }

  object_ref eval(expr::recur_ref const)
  /* This will always be in a fn or loop, which will be JIT compiled. */
  {
    throw make_box("unsupported eval: recur").erase();
  }

  object_ref eval(expr::recursion_reference_ref const)
  /* This will always be in a fn, which will be JIT compiled. */
  {
    throw make_box("unsupported eval: recursion_reference").erase();
  }

  object_ref eval(expr::named_recursion_ref const)
  /* This will always be in a fn, which will be JIT compiled. */
  {
    throw make_box("unsupported eval: named_recursion").erase();
  }

  object_ref eval(expr::do_ref const expr)
  {
    object_ref ret{};
    for(auto const &form : expr->values)
    {
      ret = eval(form);
    }
    return ret;
  }

  object_ref eval(expr::let_ref const expr)
  {
    return eval(wrap_expression(expr, "let")).call();
  }

  object_ref eval(expr::letfn_ref const expr)
  {
    return eval(wrap_expression(expr, "letfn")).call();
  }

  object_ref eval(expr::if_ref const expr)
  {
    auto const condition(eval(expr->condition));
    if(truthy(condition))
    {
      return eval(expr->then);
    }
    else if(expr->else_.is_some())
    {
      return eval(expr->else_.unwrap());
    }
    return {};
  }

  object_ref eval(expr::throw_ref const expr)
  {
    if(expr->value.is_some())
    {
      /* We wrap throws because we could be throwing native values from native expressions. If
       * we just wrap the native expression, we'll end up with a Clojure function trying to
       * return that native value, which could itself be invalid. */
      return eval(wrap_expression(expr, "throw")).call();
    }
    else
    {
      throw;
    }
  }

  object_ref eval(expr::try_ref const expr)
  {
    return eval(wrap_expression(expr, "try")).call();
  }

  object_ref eval(expr::case_ref const expr)
  {
    return eval(wrap_expression(expr, "case")).call();
  }

  object_ref eval(expr::cpp_raw_ref const expr)
  {
    __rt_ctx->jit_prc.eval_string(expr->code);
    return {};
  }

  object_ref eval(expr::cpp_type_ref const)
  {
    throw make_box("unsupported eval: cpp_type").erase();
  }

  object_ref eval(expr::cpp_value_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_value")).call();
  }

  object_ref eval(expr::cpp_literal_ref const expr)
  {
    return expr->data;
  }

  object_ref eval(expr::cpp_conversion_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_conversion")).call();
  }

  object_ref eval(expr::cpp_unsafe_cast_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_unsafe_cast")).call();
  }

  object_ref eval(expr::cpp_call_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_call")).call();
  }

  object_ref eval(expr::cpp_constructor_call_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_constructor_call")).call();
  }

  object_ref eval(expr::cpp_member_call_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_member_call")).call();
  }

  object_ref eval(expr::cpp_member_access_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_member_access")).call();
  }

  object_ref eval(expr::cpp_builtin_operator_call_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_builtin_operator_call")).call();
  }

  object_ref eval(expr::cpp_box_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_box")).call();
  }

  object_ref eval(expr::cpp_unbox_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_unbox")).call();
  }

  object_ref eval(expr::cpp_new_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_new")).call();
  }

  object_ref eval(expr::cpp_def_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_def", {})).call();
  }

  object_ref eval(expr::cpp_delete_ref const expr)
  {
    /* TODO: How do we get source info here? Or can we detect this earlier? */
    cpp_util::ensure_convertible(expr).expect_ok();
    return eval(wrap_expression(expr, "cpp_delete")).call();
  }

  bool safe_eval(jtl::immutable_string const &code, read::source_position const &p)
  {
    static auto const var_1{ __rt_ctx->find_var("clojure.core", "*1") };
    static auto const var_2{ __rt_ctx->find_var("clojure.core", "*2") };
    static auto const var_3{ __rt_ctx->find_var("clojure.core", "*3") };
    static auto const var_e{ __rt_ctx->find_var("clojure.core", "*e") };

    bool success{ false };
    cpptrace::try_catch(
      [&] {
        auto const value{ __rt_ctx->eval_string(code, p).unwrap() };
        success = true;

        var_3->set(var_2->deref()).expect_ok();
        var_2->set(var_1->deref()).expect_ok();
        var_1->set(value).expect_ok();
      },
      [&](error_ref const e) { var_e->set(make_box<obj::exception_info>(e)).expect_ok(); },
      [&](object_ref const e) {
        if(e.get_type() == runtime::object_type::exception_info)
        {
          var_e->set(e).expect_ok();
        }
        else
        {
          auto const ex{ runtime::ex_info(e.to_string(), {}) };
          ex->raw_trace
            = std::make_unique<cpptrace::raw_trace>(cpptrace::raw_trace_from_current_exception());
          var_e->set(ex).expect_ok();
        }
      },
      [&](std::exception const &e) {
        auto const ex{ runtime::ex_info(e.what(), {}) };
        ex->raw_trace
          = std::make_unique<cpptrace::raw_trace>(cpptrace::raw_trace_from_current_exception());
        var_e->set(ex).expect_ok();
      },
      [] {
        auto const ex{ runtime::ex_info("uncaught exception", {}) };
        ex->raw_trace
          = std::make_unique<cpptrace::raw_trace>(cpptrace::raw_trace_from_current_exception());
        var_e->set(ex).expect_ok();
      });

    return success;
  }
}
