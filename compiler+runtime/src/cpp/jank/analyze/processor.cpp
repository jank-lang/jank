#include <ranges>

#include <clang/Basic/Diagnostic.h>

#include <cpptrace/from_current.hpp>

#include <jank/read/reparse.hpp>
#include <jank/runtime/visit.hpp>
#include <jank/runtime/context.hpp>
#include <jank/runtime/behavior/sequential.hpp>
#include <jank/runtime/behavior/map_like.hpp>
#include <jank/runtime/behavior/set_like.hpp>
#include <jank/runtime/core/call.hpp>
#include <jank/runtime/core/truthy.hpp>
#include <jank/runtime/core/meta.hpp>
#include <jank/runtime/core/make_box.hpp>
#include <jank/runtime/core/seq.hpp>
#include <jank/runtime/core/munge.hpp>
#include <jank/runtime/core/math.hpp>
#include <jank/runtime/sequence_range.hpp>
#include <jank/analyze/processor.hpp>
#include <jank/analyze/step/force_boxed.hpp>
#include <jank/evaluate.hpp>
#include <jtl/result.hpp>
#include <jank/util/scope_exit.hpp>
#include <jank/util/fmt/print.hpp>
#include <jank/util/try.hpp>
#include <jank/util/string.hpp>
#include <jank/util/escape.hpp>
#include <jank/error/analyze.hpp>
#include <jank/analyze/expr/def.hpp>
#include <jank/analyze/expr/var_deref.hpp>
#include <jank/analyze/expr/var_ref.hpp>
#include <jank/analyze/expr/call.hpp>
#include <jank/analyze/expr/primitive_literal.hpp>
#include <jank/analyze/expr/list.hpp>
#include <jank/analyze/expr/vector.hpp>
#include <jank/analyze/expr/map.hpp>
#include <jank/analyze/expr/set.hpp>
#include <jank/analyze/expr/function.hpp>
#include <jank/analyze/expr/recur.hpp>
#include <jank/analyze/expr/recursion_reference.hpp>
#include <jank/analyze/expr/named_recursion.hpp>
#include <jank/analyze/expr/local_reference.hpp>
#include <jank/analyze/expr/let.hpp>
#include <jank/analyze/expr/letfn.hpp>
#include <jank/analyze/expr/do.hpp>
#include <jank/analyze/expr/if.hpp>
#include <jank/analyze/expr/throw.hpp>
#include <jank/analyze/expr/try.hpp>
#include <jank/analyze/expr/case.hpp>
#include <jank/analyze/expr/cpp_raw.hpp>
#include <jank/analyze/expr/cpp_type.hpp>
#include <jank/analyze/expr/cpp_value.hpp>
#include <jank/analyze/expr/cpp_literal.hpp>
#include <jank/analyze/expr/cpp_conversion.hpp>
#include <jank/analyze/expr/cpp_unsafe_cast.hpp>
#include <jank/analyze/expr/cpp_call.hpp>
#include <jank/analyze/expr/cpp_constructor_call.hpp>
#include <jank/analyze/expr/cpp_member_call.hpp>
#include <jank/analyze/expr/cpp_member_access.hpp>
#include <jank/analyze/expr/cpp_builtin_operator_call.hpp>
#include <jank/analyze/expr/cpp_box.hpp>
#include <jank/analyze/expr/cpp_unbox.hpp>
#include <jank/analyze/expr/cpp_new.hpp>
#include <jank/analyze/expr/cpp_delete.hpp>
#include <jank/analyze/expr/cpp_function.hpp>
#include <jank/analyze/rtti.hpp>
#include <jank/analyze/cpp_util.hpp>
#include <jank/analyze/cppinterop.hpp>

namespace jank::analyze
{
  using namespace jank::runtime;

  /* For every form we analyze, we keep track of its macro-expansion meta. This allows
   * us to keep a stack of macro expansions, which we can then use for error reporting.
   * However, we need to pop the stack when we're done with that form, so we return
   * a scope_exit which will do so. Since we don't always push something, we lift this
   * up into a nullable pointer. */
  static std::unique_ptr<util::scope_exit>
  push_macro_expansions(processor &proc, object_ref const o)
  {
    auto const meta(runtime::meta(o));
    auto const expansion(
      runtime::get(meta, __rt_ctx->intern_keyword("jank/macro-expansion").expect_ok()));

    if(expansion.is_nil())
    {
      return nullptr;
    }

    proc.macro_expansions.push_back(runtime::second(expansion));

    return std::make_unique<util::scope_exit>([&]() { proc.macro_expansions.pop_back(); });
  }

  static object_ref latest_expansion(native_vector<runtime::object_ref> const &expansions)
  {
    if(expansions.empty())
    {
      return {};
    }

    /* Try to find an expansion which specifically has the `jank/macro-expansion` key
     * set in the meta. This is the root of our most recent expansion. */
    for(auto const &latest : std::ranges::reverse_view(expansions))
    {
      auto const latest_meta{ meta(latest) };
      auto const expansion(
        runtime::get(latest_meta, __rt_ctx->intern_keyword("jank/macro-expansion").expect_ok()));

      if(expansion.is_some())
      {
        return runtime::second(expansion);
      }
    }

    /* If we don't find a good match, just return the last macro expansion. We only
     * wouldn't find a match in the case of synthetic macro data. In which case, the
     * latest macro we have is the closest to the synthetic macro. */
    return expansions.back();
  }

  static bool is_private_var(runtime::var_ref const var)
  {
    static auto const private_kw{ __rt_ctx->intern_keyword("", "private").expect_ok() };
    return runtime::truthy(runtime::get(var->get_meta(), private_kw));
  }

  static bool can_access_var(runtime::var_ref const var, bool const from_macro_expansion)
  {
    /* Macro expansions may intentionally reference private implementation vars, such as
     * clojure.core's *loaded-libs* var. */
    return from_macro_expansion || !is_private_var(var) || var->n == __rt_ctx->current_ns();
  }

  static jtl::result<expression_ref, error_ref>
  apply_implicit_conversion(expression_ref const expr,
                            jtl::ptr<void> expr_type,
                            jtl::ptr<void> const expected_type,
                            native_vector<runtime::object_ref> const &macro_expansions);
  static jtl::result<void, error_ref>
  apply_implicit_conversions(std::vector<cppinterop::clang_type> const &param_types,
                             bool const is_non_static_member,
                             /* Out param. */
                             native_vector<expression_ref> &arg_exprs,
                             std::vector<cppinterop::clang_type> const &arg_types,
                             native_vector<runtime::object_ref> const &macro_expansions);
  static jtl::result<void, error_ref>
  apply_implicit_conversions(jtl::ptr<void> const fn,
                             /* Out param. */
                             native_vector<expression_ref> &arg_exprs,
                             std::vector<cppinterop::clang_type> const &arg_types,
                             native_vector<runtime::object_ref> const &macro_expansions);

  static jtl::result<jtl::option<expression_ref>, error_ref>
  analyze_collection_meta(processor &proc,
                          object_ref const meta,
                          local_frame_ptr const current_frame,
                          jtl::option<expr::function_context_ref> const &fn_ctx)
  {
    if(meta.is_nil())
    {
      return jtl::option<expression_ref>{};
    }

    auto const runtime_meta{ runtime::strip_source_from_meta(meta) };
    if(runtime_meta.is_nil())
    {
      return jtl::option<expression_ref>{};
    }

    /* The metadata map's own reader metadata describes the metadata form, not the target
     * collection. It must not be recursively analyzed as another collection metadata map. */
    auto const meta_form{ runtime::with_meta(runtime_meta, jank_nil) };
    auto meta_expr{
      proc.analyze(meta_form, current_frame, expression_position::value, fn_ctx, true)
    };
    if(meta_expr.is_err())
    {
      return meta_expr.expect_err();
    }

    meta_expr = apply_implicit_conversion(meta_expr.expect_ok(),
                                          cpp_util::expression_type(meta_expr.expect_ok()),
                                          cpp_util::untyped_object_ref_type(),
                                          proc.macro_expansions);
    if(meta_expr.is_err())
    {
      return meta_expr.expect_err();
    }

    return jtl::option<expression_ref>{ meta_expr.expect_ok() };
  }

  static processor::expression_result
  build_builtin_operator_call(expr::cpp_value_ref const val,
                              Cpp::Operator const op,
                              native_vector<expression_ref> &&arg_exprs,
                              std::vector<cppinterop::clang_type> const &arg_types,
                              local_frame_ptr const current_frame,
                              expression_position const position,
                              bool const needs_box,
                              object_ref const form,
                              native_vector<runtime::object_ref> const &macro_expansions)
  {
    auto const op_name{ try_object<obj::symbol>(val->form)->name };
    auto query_arg_types{ arg_types };
    for(auto &arg_type : query_arg_types)
    {
      auto const non_reference_type{ cppinterop::get_non_reference_type(arg_type) };
      if(cppinterop::is_array_type(non_reference_type))
      {
        /* Array-valued C++ names are materialized as pointers by codegen, so query Clang
         * with the type of the generated operand rather than the source array type. */
        arg_type
          = cppinterop::get_pointer_type(cppinterop::get_array_element_type(non_reference_type));
      }
    }

    auto const type{ cppinterop::get_builtin_operator_type(op, query_arg_types) };
    if(!type)
    {
      if(arg_types.size() == 1)
      {
        return error::analyze_invalid_cpp_operator_call(
          util::format("The unary operator `{}` is not supported for the type `{}`.",
                       op_name,
                       cpp_util::get_qualified_type_name(arg_types[0])),
          object_source(val->form),
          latest_expansion(macro_expansions));
      }
      return error::analyze_invalid_cpp_operator_call(
        util::format("The binary operator `{}` is not supported for the types `{}` and `{}`.",
                     op_name,
                     cpp_util::get_qualified_type_name(arg_types[0]),
                     cpp_util::get_qualified_type_name(arg_types[1])),
        object_source(val->form),
        latest_expansion(macro_expansions));
    }

    return jtl::make_ref<expr::cpp_builtin_operator_call>(position,
                                                          current_frame,
                                                          needs_box,
                                                          form,
                                                          op,
                                                          jtl::move(arg_exprs),
                                                          type);
  }

  static processor::expression_result
  build_cpp_call(expr::cpp_value_ref const val,
                 native_vector<expression_ref> arg_exprs,
                 std::vector<cppinterop::clang_type> arg_types,
                 std::vector<cppinterop::clang_decl> const &arg_scopes,
                 local_frame_ptr const current_frame,
                 expression_position const position,
                 bool const needs_box,
                 object_ref const form,
                 native_vector<runtime::object_ref> const &macro_expansions,
                 bool const allow_implicit_conversions = true)
  {
    /* TODO: Make this a set. */
    std::vector<cppinterop::clang_decl> fns;

    auto const is_ctor{ val->val_kind == expr::cpp_value::value_kind::constructor };
    if(is_ctor && cpp_util::is_primitive(cppinterop::get_non_reference_type(val->type)))
    {
      if(arg_types.size() > 1)
      {
        return error::analyze_invalid_cpp_constructor_call(
                 util::format("The type `{}` can only be constructed with one argument.",
                              cpp_util::get_qualified_type_name(val->type)),
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }

      if(cppinterop::is_void(val->type))
      {
        return error::analyze_invalid_cpp_constructor_call(
                 "A `void` instance cannot be constructed.",
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }

      if(arg_types.size() == 1 && !cpp_util::is_constructible(val->type, arg_types[0]))
      {
        if(!(cpp_util::is_trait_convertible(val->type) && cpp_util::is_any_object(arg_types[0]))
           && !cpp_util::is_pointer_to_void_conversion(arg_types[0], val->type))
        {
          return error::analyze_invalid_cpp_constructor_call(
                   util::format("The type `{}` cannot be constructed from a value of type `{}`.",
                                cpp_util::get_qualified_type_name(val->type),
                                cpp_util::get_qualified_type_name(arg_types[0])),
                   object_source(val->form),
                   latest_expansion(macro_expansions))
            ->add_usage(object_source(form));
        }

        auto const conversion_res{
          apply_implicit_conversion(arg_exprs[0], arg_types[0], val->type, macro_expansions)
        };
        if(conversion_res.is_err())
        {
          return conversion_res.expect_err()->add_usage(object_source(form));
        }
        arg_exprs[0] = conversion_res.expect_ok();
      }

      return jtl::make_ref<expr::cpp_constructor_call>(position,
                                                       current_frame,
                                                       needs_box,
                                                       form,
                                                       val->type,
                                                       nullptr,
                                                       false,
                                                       jtl::move(arg_exprs));
    }

    /* We may set this later, if the operator we choose ends up being a member function. */
    auto is_member_call{ val->val_kind == expr::cpp_value::value_kind::member_call };
    if(is_member_call)
    {
      if(arg_exprs.empty())
      {
        return error::analyze_invalid_cpp_member_call(
                 "A member function call requires an invoking object.",
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }

      auto const obj_type{ cppinterop::get_non_reference_type(arg_types[0]) };
      auto const obj_scope{ cppinterop::get_scope_from_type(obj_type) };
      auto const member_name{ try_object<obj::symbol>(val->form)->name.substr(1) };
      auto const parent_name{ cpp_util::get_qualified_name(obj_scope) };
      if(!obj_scope)
      {
        return error::analyze_invalid_cpp_member_call(
                 util::format("There is no member function `{}` on the type `{}`.",
                              member_name,
                              cpp_util::get_qualified_type_name(obj_type)),
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }

      if(!cppinterop::is_reference_type(arg_types[0]))
      {
        arg_types[0] = cppinterop::get_lvalue_reference_type(obj_type);
      }

      fns = cppinterop::lookup_methods(member_name, obj_scope);
      if(fns.empty())
      {
        return error::analyze_invalid_cpp_member_call(
                 util::format("There is no member function `{}` on the type `{}`.",
                              member_name,
                              parent_name),
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }
    }

    auto const is_operator_call{ val->val_kind == expr::cpp_value::value_kind::operator_call };
    if(is_operator_call)
    {
      auto const op_name{ try_object<obj::symbol>(val->form)->name };
      auto const op{ cpp_util::match_operator(op_name).unwrap() };
      auto const arg_count{ arg_exprs.size() };
      if(arg_count == 0)
      {
        return error::analyze_invalid_cpp_operator_call(
          "An operator call requires an invoking object.",
          object_source(val->form),
          latest_expansion(macro_expansions));
      }
      /* Call operators can have any number of arguments. */
      else if(op != Cpp::OP_Call && arg_count > 2)
      {
        return error::analyze_invalid_cpp_operator_call(
                 "Operator calls may only take one or two arguments.",
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }

      auto const obj_type{ cppinterop::get_non_reference_type(arg_types[0]) };
      auto const is_addressof{ op == Cpp::OP_Amp && arg_types.size() == 1 };
      auto const always_use_builtin{ is_addressof };

      if(always_use_builtin || cpp_util::is_primitive(obj_type))
      {
        /* Handle primitive on primitive action. */
        if(always_use_builtin
           || (arg_types.size() == 1
               || cpp_util::is_primitive(cppinterop::get_non_reference_type(arg_types[1]))))
        {
          return build_builtin_operator_call(val,
                                             op,
                                             std::move(arg_exprs),
                                             arg_types,
                                             current_frame,
                                             position,
                                             needs_box,
                                             form,
                                             macro_expansions);
        }
        /* Handle binary ops: <primitive> op <object> */
        else if(!cpp_util::is_any_object(obj_type) && cpp_util::is_trait_convertible(obj_type)
                && cpp_util::is_any_object(cppinterop::get_non_reference_type(arg_types[1])))
        {
          auto const conversion_res{
            apply_implicit_conversion(arg_exprs[1], arg_types[1], obj_type, macro_expansions)
          };
          if(conversion_res.is_err())
          {
            return conversion_res.expect_err();
          }
          arg_exprs[1] = conversion_res.expect_ok();
          arg_types[1] = obj_type;
          return build_builtin_operator_call(val,
                                             op,
                                             std::move(arg_exprs),
                                             arg_types,
                                             current_frame,
                                             position,
                                             needs_box,
                                             form,
                                             macro_expansions);
        }
      }
      /* Handle binary ops: <object> op <primitive> */
      else if(arg_types.size() == 2 && !cpp_util::is_any_object(arg_types[1])
              && cpp_util::is_trait_convertible(arg_types[1])
              && cpp_util::is_any_object(cppinterop::get_non_reference_type(obj_type)))
      {
        auto const conversion_res{
          apply_implicit_conversion(arg_exprs[1], arg_types[1], obj_type, macro_expansions)
        };
        if(conversion_res.is_err())
        {
          return conversion_res.expect_err();
        }
        arg_exprs[1] = conversion_res.expect_ok();
        arg_types[1] = obj_type;
        return build_builtin_operator_call(val,
                                           op,
                                           std::move(arg_exprs),
                                           arg_types,
                                           current_frame,
                                           position,
                                           needs_box,
                                           form,
                                           macro_expansions);
      }

      auto const arity{ arg_count == 1 ? Cpp::kUnary : Cpp::kBinary };
      cppinterop::get_operator(op, arg_types, fns, arity);

      /* Logical operators contextually convert their operands to bool, so class types which
       * are convertible to bool, but which have no overloaded operator, are still valid. */
      auto const is_logical_op{ op == Cpp::OP_Exclaim };
      if(fns.empty() && is_logical_op)
      {
        auto const bool_type{ cpp_util::bool_type() };
        auto convertible{ true };
        for(usize i{}; i < arg_exprs.size(); ++i)
        {
          auto const arg_type{ cppinterop::get_non_reference_type(arg_types[i]) };
          if(!cpp_util::is_primitive(arg_type)
             && !cppinterop::is_constructible(bool_type, arg_types[i]))
          {
            convertible = false;
            break;
          }
        }

        if(convertible)
        {
          for(usize i{}; i < arg_exprs.size(); ++i)
          {
            if(cpp_util::is_primitive(cppinterop::get_non_reference_type(arg_types[i])))
            {
              continue;
            }
            auto const conversion_res{
              apply_implicit_conversion(arg_exprs[i], arg_types[i], bool_type, macro_expansions)
            };
            if(conversion_res.is_err())
            {
              return conversion_res.expect_err();
            }
            arg_exprs[i] = conversion_res.expect_ok();
            arg_types[i] = bool_type;
          }
          return build_builtin_operator_call(val,
                                             op,
                                             std::move(arg_exprs),
                                             arg_types,
                                             current_frame,
                                             position,
                                             needs_box,
                                             form,
                                             macro_expansions);
        }
      }

      if(fns.empty())
      {
        /* TODO: Show arg types. */
        return error::analyze_invalid_cpp_operator_call(
                 util::format("The operator `{}` is not supported for the type `{}`.",
                              op_name,
                              cpp_util::get_qualified_type_name(obj_type)),
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }
    }

    std::string scope_name{};
    switch(val->val_kind)
    {
      case expr::cpp_value::value_kind::null:
      case expr::cpp_value::value_kind::bool_true:
      case expr::cpp_value::value_kind::bool_false:
      case expr::cpp_value::value_kind::variable:
      case expr::cpp_value::value_kind::enum_constant:
      case expr::cpp_value::value_kind::member_access:
        return error::analyze_invalid_cpp_call(
                 util::format("Values of type `{}` are not callable.",
                              cpp_util::get_qualified_type_name(val->get_type())),
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      case expr::cpp_value::value_kind::constructor:
        scope_name = cppinterop::get_name(val->scope);
        cppinterop::lookup_constructors("", val->scope, fns);
        break;
      case expr::cpp_value::value_kind::member_call:
        scope_name = try_object<obj::symbol>(val->form)->name.substr(1);
        break;
      case expr::cpp_value::value_kind::operator_call:
        scope_name = try_object<obj::symbol>(val->form)->name;
        break;
      case expr::cpp_value::value_kind::function:
        scope_name = cppinterop::get_name(val->scope);
        fns = cppinterop::get_functions_using_name(cppinterop::get_parent_scope(val->scope),
                                                   scope_name);
        if(fns.empty())
        {
          return error::analyze_invalid_cpp_call(
                   util::format("There is no function named `{}`.", scope_name),
                   object_source(val->form),
                   latest_expansion(macro_expansions))
            ->add_usage(object_source(form));
        }
        break;
    }

    for(auto &arg : arg_types)
    {
      if(!cppinterop::is_pointer_type(arg) && !cppinterop::is_reference_type(arg)
         && !cppinterop::is_builtin(arg))
      {
        arg = cppinterop::get_lvalue_reference_type(arg);
      }
    }

    //util::println("all fns (ctor {}, member {}, operator {})",
    //              is_ctor,
    //              is_member_call,
    //              is_operator_call);
    //for(auto const fn : fns)
    //{
    //  util::println("\t{} -- {}",
    //                cpp_util::get_qualified_name(fn),
    //                cpp_util::get_qualified_type_name(cppinterop::get_type_from_scope(fn)));
    //}
    //util::println("args");
    //for(auto const arg : arg_types)
    //{
    //  util::println("\targ type {}", cpp_util::get_qualified_type_name(arg));
    //}

    //util::println("looking for normal match");
    auto const match_res{ cpp_util::find_best_overload(fns, arg_types, arg_scopes) };
    if(match_res.is_err())
    {
      return error::analyze_invalid_cpp_call(
               util::format("{}", match_res.expect_err()),
               cpp_util::resolve_candidates(fns, arg_types, arg_scopes, is_member_call),
               object_source(val->form),
               latest_expansion(macro_expansions))
        ->add_usage(object_source(form));
    }
    jtl::ptr<void> match{ match_res.expect_ok() };
    if(match)
    {
      if(cpp_util::is_non_static_member_function(match))
      {
        is_member_call = true;
      }

      if(auto const res{ cpp_util::instantiate_if_needed(match) }; res.is_err())
      {
        return error::analyze_invalid_cpp_call(res.expect_err(),
                                               object_source(val->form),
                                               latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }

      //util::println("match found\n\t{}",
      //              cpp_util::get_qualified_type_name(cppinterop::get_type_from_scope(match)));
      //util::println("new args");
      //for(auto const arg : arg_types)
      //{
      //  util::println("\targ type {}", cpp_util::get_qualified_type_name(arg));
      //}

      /* The arg types could have changed during overload resolution (see find_best_overload), so
       * we want to apply any new types. We really only care about doing this for raw C++ values.
       * Nothing else could have an unresolved template up until now. */
      for(size_t i{}; i < arg_types.size(); ++i)
      {
        /* Just adding a reference to the same type is not worthy of change.
         * For some situations, this would fuck up codegen. For example, with enum constants. */
        if(auto const value{ llvm::dyn_cast<expr::cpp_value>(arg_exprs[i].data) };
           value && value->type.data != cppinterop::get_non_reference_type(arg_types[i]))
        {
          value->type = arg_types[i];
        }
      }

      if(allow_implicit_conversions)
      {
        auto const conversion_res{
          apply_implicit_conversions(match, arg_exprs, arg_types, macro_expansions)
        };
        if(conversion_res.is_err())
        {
          return conversion_res.expect_err();
        }
      }

      if(is_member_call)
      {
        arg_types.erase(arg_types.begin());
      }
      if(is_ctor)
      {
        return jtl::make_ref<expr::cpp_constructor_call>(position,
                                                         current_frame,
                                                         needs_box,
                                                         form,
                                                         val->type,
                                                         match,
                                                         false,
                                                         jtl::move(arg_exprs));
      }
      else if(is_member_call)
      {
        return jtl::make_ref<expr::cpp_member_call>(position,
                                                    current_frame,
                                                    needs_box,
                                                    form,
                                                    cppinterop::get_function_return_type(match),
                                                    match,
                                                    jtl::move(arg_exprs));
      }
      else
      {
        auto const return_type{ cppinterop::get_function_return_type(match) };
        auto const source{ jtl::make_ref<expr::cpp_value>(expression_position::value,
                                                          current_frame,
                                                          needs_box,
                                                          form,
                                                          /* TODO: Is symbol needed? */
                                                          try_object<obj::symbol>(val->form),
                                                          cppinterop::get_type_from_scope(match),
                                                          match,
                                                          expr::cpp_value::value_kind::function) };
        return jtl::make_ref<expr::cpp_call>(position,
                                             current_frame,
                                             needs_box,
                                             form,
                                             return_type,
                                             source,
                                             jtl::move(arg_exprs));
      }
    }

    //util::println("looking for conversion match");
    auto new_types_res{
      cpp_util::find_best_arg_types_with_conversions(fns, arg_types, is_member_call)
    };
    if(new_types_res.is_err())
    {
      return error::analyze_invalid_cpp_call(
               new_types_res.expect_err(),
               cpp_util::resolve_candidates(fns, arg_types, arg_scopes, is_member_call),
               object_source(val->form),
               latest_expansion(macro_expansions))
        ->add_usage(object_source(form));
    }

    /* If we're doing an operator call on a non-primitive type, we also need to consider
     * member functions. However, `is_member_call` will be false because this isn't an explicit
     * member call. Operators can be free fns as well, so that's why we check this last. */
    if(is_operator_call
       && !cpp_util::is_primitive(cppinterop::get_non_reference_type(arg_types[0])))
    {
      new_types_res = cpp_util::find_best_arg_types_with_conversions(fns, arg_types, true);
      if(new_types_res.is_err())
      {
        return error::analyze_invalid_cpp_call(
                 new_types_res.expect_err(),
                 cpp_util::resolve_candidates(fns, arg_types, arg_scopes, is_member_call),
                 object_source(val->form),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }
    }

    /* TODO: We don't actually use this. Is it needed? */
    auto new_types{ new_types_res.expect_ok() };
    /* We don't bother with figuring out scopes for conversion calls. They need to match up
     * perfectly or we just won't do it. */
    std::vector<cppinterop::clang_decl> const empty_scopes(arg_scopes.size(), nullptr);
    auto const conversion_match_res{ cpp_util::find_best_overload(fns, new_types, empty_scopes) };
    if(conversion_match_res.is_err())
    {
      return error::analyze_invalid_cpp_call(
               util::format("{}", conversion_match_res.expect_err()),
               cpp_util::resolve_candidates(fns, arg_types, arg_scopes, is_member_call),
               object_source(val->form),
               latest_expansion(macro_expansions))
        ->add_usage(object_source(form));
    }
    match = conversion_match_res.expect_ok();
    if(match)
    {
      if(cpp_util::is_non_static_member_function(match))
      {
        is_member_call = true;
      }

      if(auto const res{ cpp_util::instantiate_if_needed(match) }; res.is_err())
      {
        return error::analyze_invalid_cpp_call(res.expect_err(),
                                               object_source(val->form),
                                               latest_expansion(macro_expansions))
          ->add_usage(object_source(form));
      }

      //util::println("\tconversion match found with new arg types");
      //for(auto const arg : new_types_res.expect_ok())
      //{
      //  util::println("\t\targ type {}", cpp_util::get_qualified_type_name(arg));
      //}

      auto const conversion_res{
        apply_implicit_conversions(match, arg_exprs, arg_types, macro_expansions)
      };
      if(conversion_res.is_err())
      {
        return conversion_res.expect_err();
      }
      if(is_member_call)
      {
        arg_types.erase(arg_types.begin());
      }
      if(is_ctor)
      {
        return jtl::make_ref<expr::cpp_constructor_call>(position,
                                                         current_frame,
                                                         needs_box,
                                                         form,
                                                         val->type,
                                                         match,
                                                         false,
                                                         jtl::move(arg_exprs));
      }
      else if(is_member_call)
      {
        return jtl::make_ref<expr::cpp_member_call>(position,
                                                    current_frame,
                                                    needs_box,
                                                    form,
                                                    cppinterop::get_function_return_type(match),
                                                    match,
                                                    jtl::move(arg_exprs));
      }
      else
      {
        auto const return_type{ cppinterop::get_function_return_type(match) };
        auto const source{ jtl::make_ref<expr::cpp_value>(expression_position::value,
                                                          current_frame,
                                                          needs_box,
                                                          form,
                                                          /* TODO: Is symbol needed? */
                                                          try_object<obj::symbol>(val->form),
                                                          cppinterop::get_type_from_scope(match),
                                                          match,
                                                          expr::cpp_value::value_kind::function) };
        return jtl::make_ref<expr::cpp_call>(position,
                                             current_frame,
                                             needs_box,
                                             form,
                                             return_type,
                                             source,
                                             jtl::move(arg_exprs));
      }
    }

    if(is_ctor && !cppinterop::is_complete(cppinterop::get_scope_from_type(val->type)))
    {
      return error::analyze_invalid_cpp_constructor_call(
               util::format("Unable to construct incomplete type `{}`. Are you missing an include?",
                            cpp_util::get_qualified_type_name(val->type)),
               object_source(val->form),
               latest_expansion(macro_expansions))
        ->add_usage(object_source(form));
    }
    if(is_ctor)
    {
      auto const aggregate_types{ cpp_util::aggregate_initialization_types(val->scope) };
      auto const aggregate_match{ cpp_util::find_aggregate_match_with_conversions(aggregate_types,
                                                                                  arg_types) };
      if(aggregate_match.is_some())
      {
        auto const conversion_res{
          apply_implicit_conversions(aggregate_types, false, arg_exprs, arg_types, macro_expansions)
        };
        if(conversion_res.is_err())
        {
          /* TODO: Identify the exact member. */
          return conversion_res.expect_err()->add_usage(object_source(form));
        }

        //util::println("using aggregate initialization");
        return jtl::make_ref<expr::cpp_constructor_call>(position,
                                                         current_frame,
                                                         needs_box,
                                                         form,
                                                         val->type,
                                                         nullptr,
                                                         true,
                                                         jtl::move(arg_exprs));
      }
    }

    return error::analyze_invalid_cpp_call(
             util::format("No matching overload of the `{}` {} was found for this call.",
                          scope_name,
                          is_ctor ? "constructor" : "function"),
             cpp_util::resolve_candidates(fns, arg_types, arg_scopes, is_member_call),
             object_source(val->form),
             latest_expansion(macro_expansions))
      ->add_usage(object_source(form));
  }

  /* Most of our C++ calls are just straight up grabbing the function name from its
   * scope, looking for overloads, and then finding the best fit. However, some cases
   * are more complex and indirect than that. These cases include calls through
   * function pointers and custom functor objects. Function pointers have no
   * overloads and no Clang decl/scope. Custom functors use the call operator. */
  static processor::expression_result
  build_indirect_cpp_call(obj::persistent_list_ref const o,
                          expression_ref const source,
                          native_vector<expression_ref> arg_exprs,
                          std::vector<cppinterop::clang_type> arg_types,
                          std::vector<cppinterop::clang_decl> arg_scopes,
                          local_frame_ptr const current_frame,
                          expression_position const position,
                          bool const needs_box,
                          native_vector<runtime::object_ref> const &macro_expansions)
  {
    auto source_type{ cppinterop::get_non_reference_type(cpp_util::expression_type(source)) };

    if(cppinterop::is_pointer_to_member_type(source_type))
    {
      auto const parent_type{ cppinterop::get_parent_type_from_pointer_to_member(source_type) };
      if(arg_exprs.empty())
      {
        return error::analyze_invalid_cpp_call(
          util::format(
            "Invalid pointer to member invocation. An argument of type `{}` is required.",
            cpp_util::get_qualified_type_name(parent_type)),
          object_source(o),
          latest_expansion(macro_expansions));
      }

      auto const arg_type{ cpp_util::expression_type(arg_exprs[0]) };
      auto const obj_type{ cppinterop::get_canonical_type(
        cppinterop::get_type_without_cv(cpp_util::base_type(arg_type))) };
      if(cppinterop::get_canonical_type(parent_type) != obj_type
         && !cppinterop::is_type_derived_from(obj_type, parent_type))
      {
        return error::analyze_invalid_cpp_call(
                 util::format(
                   "Invalid pointer to member invocation. The pointer to member is for type "
                   "`{}`, but the object supplied is of type `{}`.",
                   cpp_util::get_qualified_type_name(parent_type),
                   cpp_util::get_qualified_type_name(arg_type)),
                 object_source(second(o)),
                 latest_expansion(macro_expansions))
          ->add_usage(read::parse::reparse_nth(o, 1));
      }
      else if(cppinterop::is_pointer_to_member_function_type(source_type)
              && cppinterop::is_const_type(cpp_util::base_type(arg_type))
              && !cppinterop::is_function_type_const(source_type))
      {
        return error::analyze_invalid_cpp_call(
                 util::format(
                   "Invalid pointer to member invocation. The object supplied has the type "
                   "`{}`, which is const, but the member function to call is non-const.",
                   cpp_util::get_qualified_type_name(arg_type)),
                 object_source(second(o)),
                 latest_expansion(macro_expansions))
          ->add_usage(read::parse::reparse_nth(o, 1));
      }

      source_type = cppinterop::get_function_type_from_pointer_to_member(source_type, arg_type);
    }
    else if(!cppinterop::is_function_pointer_type(source_type))
    {
      /* If we get to this function but we don't have a function pointer, we assume
       * that we must have some callable object type. This could be a custom functor, a
       * std::function, a lambda, etc. So, to call this, we rely on finding the operator()
       * overloads for that type. */
      auto const scope{ cppinterop::get_scope_from_type(source_type) };
      if(scope)
      {
        auto const value{ jtl::make_ref<expr::cpp_value>(
          position,
          current_frame,
          needs_box,
          o,
          /* TODO: This works, but it has no source info. */
          make_box<obj::symbol>("()"),
          source_type,
          scope,
          expr::cpp_value::value_kind::operator_call) };

        arg_exprs.insert(arg_exprs.begin(), source);
        arg_types.insert(arg_types.begin(), { source_type });
        arg_scopes.insert(arg_scopes.begin(), scope);
        return build_cpp_call(value,
                              jtl::move(arg_exprs),
                              jtl::move(arg_types),
                              jtl::move(arg_scopes),
                              current_frame,
                              position,
                              needs_box,
                              o,
                              macro_expansions);
      }

      return error::analyze_invalid_cpp_call(
        util::format("There is no call operator for `{}`.",
                     cpp_util::get_qualified_type_name(source_type)),
        object_source(o),
        latest_expansion(macro_expansions));
    }

    auto const param_count{ cppinterop::get_function_num_args_from_type(source_type) };
    /* TODO: Variadic fns. */
    if(param_count != arg_types.size())
    {
      return error::analyze_invalid_cpp_call(
        util::format(
          "Unable to call function with {} arguments since it expects {} arguments instead.",
          arg_types.size(),
          param_count),
        object_source(o),
        latest_expansion(macro_expansions));
    }

    for(usize i{}; i < param_count; ++i)
    {
      /* TODO: Also check jank conversions. */
      auto const param_type{ cppinterop::get_function_arg_type_from_type(source_type, i) };
      if(!cpp_util::is_implicitly_convertible(arg_types[i], param_type))
      {
        return error::analyze_invalid_cpp_call(
          util::format(
            "Unable to call function since argument {} is not convertible from `{}` to `{}`.",
            i,
            cpp_util::get_qualified_type_name(arg_types[i]),
            cpp_util::get_qualified_type_name(param_type)),
          object_source(o),
          latest_expansion(macro_expansions));
      }
    }

    return jtl::make_ref<expr::cpp_call>(
      position,
      current_frame,
      needs_box,
      o,
      cppinterop::get_function_return_type_from_type(source_type),
      source,
      jtl::move(arg_exprs));
  }

  static jtl::result<jtl::option<jtl::ptr<void>>, error_ref>
  extract_tag_type(processor &p,
                   runtime::obj::symbol_ref const sym,
                   bool const allow_non_trait_convertible,
                   local_frame_ptr const current_frame,
                   native_vector<runtime::object_ref> const &macro_expansions)
  {
    static auto const tag_kw(__rt_ctx->intern_keyword("", "tag").expect_ok());
    auto type_meta{ sym->get_meta().get(tag_kw) };
    if(type_meta.is_some())
    {
      type_meta = __rt_ctx->eval(type_meta);
      if(type_meta.get_type() != object_type::symbol
         && type_meta.get_type() != object_type::persistent_list)
      {
        return error::analyze_invalid_cpp_type(
          util::format(
            "Value type meta data is expected to be a symbol or list which resolves to a "
            "C++ type. The `:tag` meta for this value is a `{}` instead.",
            object_type_str(type_meta.get_type())),
          object_source(sym),
          latest_expansion(macro_expansions));
      }

      auto const type_expr(p.analyze_type(type_meta, current_frame, none));
      if(type_expr.is_err())
      {
        return type_expr.expect_err();
      }

      auto const type{ type_expr.expect_ok() };

      if(cppinterop::is_reference_type(type))
      {
        return error::analyze_invalid_cpp_type("Type-hints for values cannot be reference types.",
                                               object_source(sym),
                                               latest_expansion(macro_expansions));
      }

      if(cppinterop::is_void(type))
      {
        return error::analyze_invalid_cpp_type("Type-hints for values cannot be void.",
                                               object_source(sym),
                                               latest_expansion(macro_expansions));
      }

      /* Type hints on let bindings allow non-trait-convertible types, but we reuse this function
       * for parameters too. */
      if(!allow_non_trait_convertible && !cpp_util::is_trait_convertible(type)
         && !cppinterop::is_pointer_type(type))
      {
        return error::analyze_invalid_cpp_type(
          "Type-hints for values either need to be jank object types, trait-convertible "
          "types, or raw pointers which will be extracted from opaque boxes.",
          object_source(sym),
          latest_expansion(macro_expansions));
      }

      return some(type);
    }

    return none;
  }

  static jtl::result<expression_ref, error_ref>
  apply_implicit_conversion(expression_ref const expr,
                            jtl::ptr<void> expr_type,
                            jtl::ptr<void> const expected_type,
                            native_vector<runtime::object_ref> const &macro_expansions)
  {
    auto const action{ cpp_util::determine_implicit_conversion(expr_type, expected_type) };
    //util::println("implicit conversion action: {}",
    //              cpp_util::implicit_conversion_action_str(action));
    switch(action)
    {
      case cpp_util::implicit_conversion_action::none:
        return expr;
      case cpp_util::implicit_conversion_action::into_object:
        {
          if(expr->kind == expression_kind::cpp_literal)
          {
            auto const cpp_lit{ llvm::cast<expr::cpp_literal>(expr.data) };
            return apply_implicit_conversion(jtl::make_ref<expr::primitive_literal>(expr->position,
                                                                                    expr->frame,
                                                                                    expr->needs_box,
                                                                                    cpp_lit->data,
                                                                                    cpp_lit->data),
                                             cpp_util::literal_type(cpp_lit->data, true),
                                             expected_type,
                                             macro_expansions);
          }

          auto const cast_position{ expr->position };
          expr->propagate_position(expression_position::value);
          return jtl::make_ref<expr::cpp_conversion>(cast_position,
                                                     expr->frame,
                                                     expr->needs_box,
                                                     expr->form,
                                                     expected_type,
                                                     expr_type,
                                                     conversion_policy::into_object,
                                                     expr);
        }

      case cpp_util::implicit_conversion_action::from_object:
        {
          auto const cast_position{ expr->position };
          expr->propagate_position(expression_position::value);
          return jtl::make_ref<expr::cpp_conversion>(
            cast_position,
            expr->frame,
            expr->needs_box,
            expr->form,
            cppinterop::get_non_reference_type(expected_type),
            expected_type,
            conversion_policy::from_object,
            expr);
        }
      case cpp_util::implicit_conversion_action::cast:
        {
          auto const cast_position{ expr->position };
          expr->propagate_position(expression_position::value);
          auto const bare_param_type{ cppinterop::get_non_reference_type(
            cppinterop::get_type_without_cv(expected_type)) };
          auto const cpp_value{ jtl::make_ref<expr::cpp_value>(
            cast_position,
            expr->frame,
            false,
            expr->form,
            /* TODO: Can we do better here? */
            make_box<obj::symbol>(cppinterop::get_type_as_string(bare_param_type)),
            bare_param_type,
            cppinterop::get_scope_from_type(bare_param_type),
            expr::cpp_value::value_kind::constructor) };
          auto const new_expr{ build_cpp_call(cpp_value,
                                              { expr },
                                              { { expr_type } },
                                              { cppinterop::get_scope_from_type(bare_param_type) },
                                              expr->frame,
                                              cast_position,
                                              expr->needs_box,
                                              expr->form,
                                              macro_expansions,
                                              false) };
          if(new_expr.is_err())
          {
            return new_expr.expect_err();
          }
          return new_expr.expect_ok();
        }
      case cpp_util::implicit_conversion_action::unknown:
      default:
        return error::analyze_invalid_cpp_conversion(
          util::format("There is no implicit conversion from `{}` to `{}`.",
                       cpp_util::get_qualified_type_name(expr_type),
                       cpp_util::get_qualified_type_name(expected_type)),
          object_source(expr->form),
          latest_expansion(macro_expansions));
    }
  }

  static jtl::result<expression_ref, error_ref>
  apply_implicit_conversion(expression_ref const expr,
                            jtl::ptr<void> const expected_type,
                            native_vector<runtime::object_ref> const &macro_expansions)
  {
    auto const expr_type{ cpp_util::expression_type(expr) };
    return apply_implicit_conversion(expr, expr_type, expected_type, macro_expansions);
  }

  static jtl::result<void, error_ref>
  apply_implicit_conversions(std::vector<cppinterop::clang_type> const &param_types,
                             bool const is_non_static_member,
                             /* Out param. */
                             native_vector<expression_ref> &arg_exprs,
                             std::vector<cppinterop::clang_type> const &arg_types,
                             native_vector<runtime::object_ref> const &macro_expansions)
  {
    auto const member_offset{ is_non_static_member ? 1 : 0 };
    /* We loop through the args rather than the params, since there may be
     * more params than args, if some of them support default values. */
    for(usize i{}; i < arg_exprs.size() - member_offset; ++i)
    {
      /* For variadic C functions, we won't have a parameter type for anything which goes
       * into the va_list. For those, we'll just take the arg type as is. */
      auto const param_type{ param_types[i] };
      cppinterop::clang_type const arg_type{ arg_types[i + member_offset] };
      auto const res{ apply_implicit_conversion(arg_exprs[i + member_offset],
                                                arg_type,
                                                param_type ?: arg_type,
                                                macro_expansions) };
      if(res.is_err())
      {
        return res.expect_err();
      }
      arg_exprs[i + member_offset] = res.expect_ok();
    }
    return ok();
  }

  static jtl::result<void, error_ref>
  apply_implicit_conversions(jtl::ptr<void> const fn,
                             /* Out param. */
                             native_vector<expression_ref> &arg_exprs,
                             std::vector<cppinterop::clang_type> const &arg_types,
                             native_vector<runtime::object_ref> const &macro_expansions)
  {
    std::vector<jtl::ptr<void>> param_types;
    param_types.reserve(arg_exprs.size());
    for(usize i{}; i < arg_exprs.size(); ++i)
    {
      param_types.emplace_back(cppinterop::get_function_arg_type(fn, i));
    }
    return apply_implicit_conversions(param_types,
                                      cpp_util::is_non_static_member_function(fn),
                                      arg_exprs,
                                      arg_types,
                                      macro_expansions);
  }

  static auto &specials()
  {
    using runtime::obj::symbol;
    static native_unordered_map<runtime::obj::symbol_ref, processor::special_function_type> ret{
      {             make_box<symbol>("def"),             &processor::analyze_def },
      {             make_box<symbol>("fn*"),              &processor::analyze_fn },
      {           make_box<symbol>("recur"),           &processor::analyze_recur },
      {              make_box<symbol>("do"),              &processor::analyze_do },
      {            make_box<symbol>("let*"),             &processor::analyze_let },
      {          make_box<symbol>("letfn*"),           &processor::analyze_letfn },
      {           make_box<symbol>("loop*"),            &processor::analyze_loop },
      {              make_box<symbol>("if"),              &processor::analyze_if },
      {           make_box<symbol>("quote"),           &processor::analyze_quote },
      {             make_box<symbol>("var"),        &processor::analyze_var_call },
      {           make_box<symbol>("throw"),           &processor::analyze_throw },
      {             make_box<symbol>("try"),             &processor::analyze_try },
      {           make_box<symbol>("case*"),            &processor::analyze_case },
      {         make_box<symbol>("cpp/raw"),         &processor::analyze_cpp_raw },
      {         make_box<symbol>("cpp/dsl"),         &processor::analyze_cpp_dsl },
      {        make_box<symbol>("cpp/cast"),        &processor::analyze_cpp_cast },
      { make_box<symbol>("cpp/unsafe-cast"), &processor::analyze_cpp_unsafe_cast },
      {         make_box<symbol>("cpp/box"),         &processor::analyze_cpp_box },
      {       make_box<symbol>("cpp/unbox"),       &processor::analyze_cpp_unbox },
      {         make_box<symbol>("cpp/new"),         &processor::analyze_cpp_new },
      {      make_box<symbol>("cpp/delete"),      &processor::analyze_cpp_delete },
      {          make_box<symbol>("cpp/fn"),          &processor::analyze_cpp_fn },
    };
    return ret;
  }

  processor::processor()
    : root_frame{ jtl::make_ref<local_frame>(local_frame::frame_type::root, none) }
  {
  }

  processor::expression_result processor::analyze(read::parse::processor::iterator parse_current,
                                                  read::parse::processor::iterator const &parse_end)
  {
    if(parse_current == parse_end)
    {
      return error::analyze_internal_failure(
        "The parser iterator is invalid because it has reached the end of the parse stream.",
        latest_expansion(macro_expansions));
    }

    /* We wrap all of the expressions we get in an anonymous fn so that we can call it easily.
     * This also simplifies codegen, since we only ever codegen a single fn, even if that fn
     * represents a ns, a single REPL expression, or an actual source fn. */
    runtime::detail::native_transient_vector fn;
    fn.push_back(make_box<runtime::obj::symbol>("fn*"));
    fn.push_back(make_box<runtime::obj::persistent_vector>());
    for(; parse_current != parse_end; ++parse_current)
    {
      if(parse_current->is_err())
      {
        return err(parse_current->expect_err_move());
      }
      fn.push_back(parse_current->expect_ok().unwrap().ptr);
    }
    auto const fn_list(
      make_box<runtime::obj::persistent_list>(std::in_place, fn.rbegin(), fn.rend()));
    return analyze(fn_list, expression_position::value);
  }

  processor::expression_result
  processor::analyze_def(runtime::obj::persistent_list_ref const l,
                         local_frame_ptr const current_frame,
                         expression_position const position,
                         jtl::option<expr::function_context_ref> const &fn_ctx,
                         bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, l) };

    auto const length(l->count());
    if(length < 2)
    {
      return error::analyze_invalid_def("The `def` form is missing a var name.",
                                        meta_source(l->get_meta()),
                                        latest_expansion(macro_expansions));
    }
    else if(length > 4)
    {
      return error::analyze_invalid_def("The `def` form received too many arguments.",
                                        meta_source(l->get_meta()),
                                        latest_expansion(macro_expansions));
    }

    auto const sym_obj(l->data.rest().first().unwrap());
    if(sym_obj.get_type() != runtime::object_type::symbol)
    {
      return error::analyze_invalid_def("The var name in a `def` form must be a symbol.",
                                        object_source(sym_obj),
                                        "A symbol is needed for the name here.",
                                        latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 1));
    }

    auto const sym(runtime::expect_object<runtime::obj::symbol>(sym_obj));
    if(!sym->ns.empty())
    {
      return error::analyze_invalid_def("The var name in a `def` form must not be qualified.",
                                        meta_source(sym->get_meta()),
                                        latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 1));
    }

    /* Symbols starting with a dot are C++ member syntax, which only has meaning in call position. */
    if(sym->name.starts_with('.'))
    {
      return error::analyze_invalid_cpp_position(sym->to_string(),
                                                 object_source(sym_obj),
                                                 latest_expansion(macro_expansions));
    }

    auto qualified_sym(runtime::__rt_ctx->qualify_symbol(sym));
    qualified_sym->set_meta(sym->get_meta());
    /* We always def in the current ns, so we want an owned var. */
    auto const var_res(__rt_ctx->intern_owned_var(qualified_sym));
    if(var_res.is_err())
    {
      return error::analyze_internal_failure(var_res.expect_err(),
                                             meta_source(sym),
                                             latest_expansion(macro_expansions));
    }

    jtl::option<jtl::ref<expression>> value_expr;
    bool const has_value{ 3 <= length };
    bool const has_docstring{ 4 <= length };

    if(has_value)
    {
      auto const value_opt(has_docstring ? l->data.rest().rest().rest().first()
                                         : l->data.rest().rest().first());
      auto value_result(
        analyze(value_opt.unwrap(), current_frame, expression_position::value, fn_ctx, true));
      if(value_result.is_err())
      {
        return value_result;
      }
      value_result = apply_implicit_conversion(value_result.expect_ok(),
                                               cpp_util::untyped_object_ref_type(),
                                               macro_expansions);
      if(value_result.is_err())
      {
        return value_result;
      }
      value_expr = some(value_result.expect_ok());

      vars.insert_or_assign(var_res.expect_ok(), value_expr.unwrap());
    }

    if(has_docstring)
    {
      auto const docstring_obj(l->data.rest().rest().first().unwrap());
      if(docstring_obj.get_type() != runtime::object_type::persistent_string)
      {
        return error::analyze_invalid_def("The docstring for a `def` form must be a string.",
                                          object_source(docstring_obj),
                                          latest_expansion(macro_expansions))
          ->add_usage(read::parse::reparse_nth(l, 2));
      }
      auto const meta_with_doc(runtime::assoc(qualified_sym->get_meta(),
                                              __rt_ctx->intern_keyword("doc").expect_ok(),
                                              docstring_obj));
      qualified_sym = qualified_sym->with_meta(meta_with_doc);
    }

    return jtl::make_ref<expr::def>(position, current_frame, true, l, qualified_sym, value_expr);
  }

  /* We use this to find `recur` expressions. We need to recursively dig into `do` and `let`
   * expressions to see if their tail expression is a `recur`. Every other expression is
   * just returned as is. */
  static expression_ref resolve_tail_expression(expression_ref const expr)
  {
    if(expr->kind == expression_kind::do_)
    {
      auto const do_{ static_box_cast<expr::do_>(expr) };
      if(!do_->values.empty())
      {
        return resolve_tail_expression(do_->values.back());
      }
      return expr;
    }
    if(expr->kind == expression_kind::let)
    {
      auto const let{ static_box_cast<expr::let>(expr) };
      if(!let->body->values.empty())
      {
        return resolve_tail_expression(let->body->values.back());
      }
      return expr;
    }
    return expr;
  }

  processor::expression_result
  processor::analyze_case(obj::persistent_list_ref const o,
                          local_frame_ptr const current_frame,
                          expression_position const position,
                          jtl::option<expr::function_context_ref> const &fn_ctx,
                          bool const needs_box)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };

    if(auto const length(o->count()); length != 6)
    {
      return error::analyze_invalid_case("The `case*` form requires exactly six parameters.",
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }

    auto it{ o->data.rest() };
    if(it.first().is_none())
    {
      return error::analyze_invalid_case("The value expression for `case*` is missing.",
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }
    auto const value_expr_obj{ it.first().unwrap() };
    auto value_expr{
      analyze(value_expr_obj, current_frame, expression_position::value, fn_ctx, needs_box)
    };
    if(value_expr.is_err())
    {
      return error::analyze_invalid_case(value_expr.expect_err()->message,
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }
    value_expr = apply_implicit_conversion(value_expr.expect_ok(),
                                           cpp_util::untyped_object_ref_type(),
                                           macro_expansions);
    if(value_expr.is_err())
    {
      return value_expr.expect_err();
    }

    it = it.rest();
    if(it.first().is_none())
    {
      return error::analyze_invalid_case("The shift value for `case*` is missing.",
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }
    auto const shift_obj{ it.first().unwrap() };
    if(!runtime::is_integral(shift_obj))
    {
      return error::analyze_invalid_case("The shift value for `case*` must be an integer.",
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }
    auto const shift{ runtime::to_i64(shift_obj) };

    it = it.rest();
    if(it.first().is_none())
    {
      return error::analyze_invalid_case("The mask value for `case*` is missing.",
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }
    auto const mask_obj{ it.first().unwrap() };
    if(!runtime::is_integral(mask_obj))
    {
      return error::analyze_invalid_case("The mask value for `case*` must be an integer.",
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }
    auto const mask{ runtime::to_i64(mask_obj) };

    it = it.rest();
    if(it.first().is_none())
    {
      return error::analyze_invalid_case("The default expression for `case*` is missing.",
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }
    auto const default_expr_obj{ it.first().unwrap() };
    auto default_expr{ analyze(default_expr_obj, current_frame, position, fn_ctx, needs_box) };

    it = it.rest();
    if(it.first().is_none())
    {
      return error::analyze_invalid_case("The keys and expressions for `case*` are missing.",
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }
    auto const imap_obj{ it.first().unwrap() };

    struct keys_and_exprs
    {
      native_vector<i64> keys{};
      native_vector<expression_ref> exprs{};
    };

    auto needs_conversion{ false };
    auto chosen_type{ cpp_util::expression_type(default_expr.expect_ok()) };
    auto has_recur{ resolve_tail_expression(default_expr.expect_ok())->kind
                    == expression_kind::recur };
    auto keys_exprs{ visit_map_like(
      [&](auto const typed_imap_obj) -> jtl::string_result<keys_and_exprs> {
        keys_and_exprs ret{};
        for(auto seq{ typed_imap_obj.fresh_seq() }; seq.is_some(); seq = seq.next_in_place())
        {
          auto const e{ seq.first().seq() };
          auto const k_obj{ e.first() };
          auto const v_obj{ e.next().first() };
          if(!runtime::is_integral(k_obj))
          {
            return err("Each key in a `case*` map must be an integer.");
          }
          auto const key{ runtime::to_i64(k_obj) };
          auto expr{ analyze(v_obj, current_frame, position, fn_ctx, needs_box) };
          if(expr.is_err())
          {
            return err(expr.expect_err()->message);
          }

          has_recur = has_recur
            || resolve_tail_expression(expr.expect_ok())->kind == expression_kind::recur;
          auto const branch_common_type_result{
            cpp_util::find_branch_common_type(expr.expect_ok(), default_expr.expect_ok(), has_recur)
          };

          if(branch_common_type_result.is_err())
          {
            return branch_common_type_result.expect_err();
          }

          auto const branch_common_type{ branch_common_type_result.expect_ok() };

          needs_conversion = needs_conversion || branch_common_type.then_needs_conversion
            || branch_common_type.else_needs_conversion;
          chosen_type = branch_common_type.type;
          ret.keys.push_back(key);
          ret.exprs.push_back(expr.expect_ok());
        }
        return ret;
      },
      [&]() -> jtl::string_result<keys_and_exprs> {
        return err("The keys and expressions for `case*` must be in a map-like structure.");
      },
      imap_obj) };

    if(keys_exprs.is_err())
    {
      return error::analyze_invalid_case(keys_exprs.expect_err(),
                                         meta_source(o->get_meta()),
                                         latest_expansion(macro_expansions));
    }

    auto pairs{ keys_exprs.expect_ok() };
    native_vector<expression_ref> converted_exprs{};
    converted_exprs.reserve(pairs.exprs.size());

    if(needs_conversion)
    {
      auto const converted_default_expr{
        apply_implicit_conversion(default_expr.expect_ok(), chosen_type, macro_expansions)
      };

      if(converted_default_expr.is_err())
      {
        return converted_default_expr.expect_err();
      }

      default_expr = converted_default_expr.expect_ok();

      for(auto const expr : pairs.exprs)
      {
        auto const converted_expr{ apply_implicit_conversion(expr, chosen_type, macro_expansions) };

        if(converted_expr.is_err())
        {
          return converted_expr.expect_err();
        }

        converted_exprs.push_back(converted_expr.expect_ok());
      }
    }

    return jtl::make_ref<expr::case_>(position,
                                      current_frame,
                                      needs_box,
                                      o,
                                      chosen_type,
                                      value_expr.expect_ok(),
                                      shift,
                                      mask,
                                      default_expr.expect_ok(),
                                      std::move(pairs.keys),
                                      std::move(needs_conversion ? converted_exprs : pairs.exprs));
  }

  processor::expression_result
  processor::analyze_symbol(runtime::obj::symbol_ref const sym,
                            local_frame_ptr const current_frame,
                            expression_position const position,
                            jtl::option<expr::function_context_ref> const &fc,
                            bool needs_box)
  {
    if((sym->ns == "cpp" && sym->name != "raw") || (sym->ns.empty() && sym->name.starts_with('.')))
    {
      return analyze_cpp_symbol(sym, current_frame, position, fc, needs_box);
    }

    auto const pop_macro_expansions{ push_macro_expansions(*this, sym) };

    jank_debug_assert(!sym->to_string().empty());

    /* TODO: Assert it doesn't start with __. */
    auto found_local(current_frame->find_local_or_capture(sym));
    if(found_local.is_some())
    {
      auto &unwrapped_local(found_local.unwrap());

      if(!unwrapped_local.crossed_fns.empty())
      {
        auto const binding_type{ unwrapped_local.binding->type };
        if(!cppinterop::is_constructible(cppinterop::get_non_reference_type(binding_type),
                                         binding_type))
        {
          return error::analyze_invalid_cpp_capture(
            util::format("The `{}` local cannot be captured, since its type `{}` is not copyable.",
                         sym->to_string(),
                         cpp_util::get_qualified_type_name(binding_type)),
            meta_source(sym->get_meta()),
            latest_expansion(macro_expansions));
        }
      }

      local_frame::register_captures(unwrapped_local);

      /* Since we're referring to a local, we're boxed if it is boxed. */
      needs_box |= unwrapped_local.binding->needs_box;

      /* Captured locals are always boxed, even if the originating local is not. */
      if(!unwrapped_local.crossed_fns.empty())
      {
        needs_box = true;

        /* Capturing counts as a boxed usage for the originating local. */
        unwrapped_local.binding->has_boxed_usage = true;

        /* The first time we reference a captured local from within a function, we get here.
         * We determine that we had to cross one or more function scopes to find the relevant
         * local, so it's a new capture. We register the capture above, but we need to search
         * again to get the binding within our current function, since the one we have now
         * is the originating binding.
         *
         * All future lookups for this captured local, in this function, will skip this branch. */
        found_local = current_frame->find_local_or_capture(sym);
      }

      if(needs_box)
      {
        unwrapped_local.binding->has_boxed_usage = true;
      }
      else
      {
        unwrapped_local.binding->has_unboxed_usage = true;
      }

      return jtl::make_ref<expr::local_reference>(position,
                                                  current_frame,
                                                  needs_box,
                                                  sym,
                                                  unwrapped_local.binding);
    }

    /* If it's not a local and it matches a fn's name, we're dealing with a
     * reference to a fn. We don't want to go to var lookup now. */
    auto const found_named_recursion(current_frame->find_named_recursion(sym));
    if(found_named_recursion.is_some())
    {
      auto &unwrapped_named_recursion(found_named_recursion.unwrap());
      local_frame::register_captures(current_frame, unwrapped_named_recursion);

      unwrapped_named_recursion.fn_frame->fn_ctx->is_named_recursive = true;

      return jtl::make_ref<expr::recursion_reference>(
        position,
        current_frame,
        needs_box,
        sym,
        unwrapped_named_recursion.fn_frame->fn_ctx.data);
    }

    auto const qualified_sym(__rt_ctx->qualify_symbol(sym));
    auto const var(__rt_ctx->find_var(qualified_sym));
    if(var.is_nil())
    {
      /* We only want to analyze it as a C++ symbol if we have a referred global. Otherwise,
       * it's just a normal unresolved symbol, rather than an unresolved C++ symbol. */
      auto const found_referred_global{ runtime::__rt_ctx->current_ns()->find_referred_global(
        sym) };
      if(found_referred_global.is_some())
      {
        return analyze_cpp_symbol(try_object<obj::symbol>(found_referred_global),
                                  current_frame,
                                  position,
                                  fc,
                                  needs_box);
      }

      return error::analyze_unresolved_symbol(
        util::format("The symbol `{}` could not be resolved.", sym->to_string()),
        meta_source(sym->get_meta()),
        latest_expansion(macro_expansions));
    }

    if(!can_access_var(var, !macro_expansions.empty()))
    {
      return error::analyze_private_var(
        util::format("The var `{}` is private and can only be accessed from namespace `{}`.",
                     qualified_sym->to_string(),
                     var->n->to_string()),
        meta_source(sym->get_meta()),
        latest_expansion(macro_expansions));
    }

    return jtl::make_ref<expr::var_deref>(position, current_frame, true, qualified_sym, var);
  }

  jtl::result<expr::function_arity, error_ref>
  processor::analyze_fn_arity(runtime::obj::persistent_list_ref const list,
                              jtl::immutable_string const &name,
                              local_frame_ptr const current_frame)
  {
    auto const first_form(list->data.first());
    if(first_form.is_none())
    {
      return error::analyze_invalid_fn_parameters("This function is missing its parameter vector.",
                                                  object_source(list),
                                                  "The missing [] was expected here.",
                                                  latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(list, 0));
    }
    auto const &params_obj(first_form.unwrap());
    if(params_obj.get_type() != runtime::object_type::persistent_vector)
    {
      return error::analyze_invalid_fn_parameters(
               "The parameter vector for this function must be a vector.",
               object_source(params_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(list, 0));
    }

    auto const params(runtime::expect_object<runtime::obj::persistent_vector>(params_obj));
    /* Using recur from this function is fine, even if we're in a try, since the jump target
     * is this function. */
    context::binding_scope const _{ runtime::obj::persistent_hash_map::create_unique(
      std::make_pair(__rt_ctx->no_recur_var, runtime::jank_false)) };

    auto frame{ jtl::make_ref<local_frame>(local_frame::frame_type::fn, current_frame) };

    native_vector<expr::parameter> param_symbols;
    param_symbols.reserve(params->data.size());
    native_set<runtime::obj::symbol> unique_param_symbols;

    bool is_variadic{};
    for(auto it(params->data.begin()); it != params->data.end(); ++it)
    {
      auto const &p(*it);
      if(p.get_type() != runtime::object_type::symbol)
      {
        auto const param_idx{ std::distance(params->data.begin(), it) };
        return error::analyze_invalid_fn_parameters("Each function parameter must be a symbol.",
                                                    object_source(p),
                                                    latest_expansion(macro_expansions))
          ->add_usage(read::parse::reparse_nth(params, param_idx));
      }

      auto const sym(runtime::expect_object<runtime::obj::symbol>(p));
      if(!sym->ns.empty())
      {
        return error::analyze_invalid_fn_parameters(
          "Each function parameter must be an unqualified symbol.",
          object_source(p),
          latest_expansion(macro_expansions));
      }
      else if(sym->name.starts_with('.'))
      {
        return error::analyze_invalid_cpp_position(sym->to_string(),
                                                   object_source(p),
                                                   latest_expansion(macro_expansions));
      }
      else if(sym->name == "&")
      {
        if(it + 1 == params->data.end())
        {
          return error::analyze_invalid_fn_parameters(
            "A symbol must follow `&` to name the variadic parameter.",
            object_source(*it),
            "A symbol should come after this '&'.",
            latest_expansion(macro_expansions));
        }
        else if(it + 2 != params->data.end())
        {
          /* TODO: Note the variadic param. */
          return error::analyze_invalid_fn_parameters(
            "There may be no additional parameters after the variadic parameter.",
            object_source(*(it + 2)),
            "Every parameter starting here is after the variadic parameter.",
            latest_expansion(macro_expansions));
        }

        is_variadic = true;
        continue;
      }

      auto const param_type_res{
        extract_tag_type(*this, sym, false, current_frame, macro_expansions)
      };
      if(param_type_res.is_err())
      {
        return param_type_res.expect_err();
      }
      auto const param_type{ param_type_res.expect_ok().unwrap_or(
        cpp_util::untyped_object_ref_type()) };

      auto const unique_res(unique_param_symbols.emplace(*sym));
      if(!unique_res.second)
      {
        /* TODO: Output a warning here. */
        for(auto &param : param_symbols)
        {
          if(param.name->equal(*sym))
          {
            /* C++ doesn't allow multiple params with the same name, so we generate a unique
             * name for shared params. */
            param.name = make_box<runtime::obj::symbol>(__rt_ctx->unique_string("shadowed"));
            break;
          }
        }
      }

      frame->locals[sym].emplace_back(sym, sym->name, none, current_frame);
      frame->locals[sym].back().type = param_type;
      param_symbols.emplace_back(sym, param_type);
    }

    /* We do this after building the symbols vector, since the & symbol isn't a param
     * and would cause an off-by-one error. */
    if(param_symbols.size() > runtime::max_params)
    {
      return error::analyze_invalid_fn_parameters(
        util::format("This function has too many parameters. The max is {}. If you need more, use "
                     "a variadic function.",
                     runtime::max_params),
        object_source(params_obj),
        latest_expansion(macro_expansions));
    }

    auto fn_ctx(jtl::make_ref<expr::function_context>());
    fn_ctx->name = name;
    fn_ctx->is_variadic = is_variadic;
    fn_ctx->param_count = param_symbols.size();
    frame->fn_ctx = fn_ctx;
    auto const body_do{ jtl::make_ref<expr::do_>(expression_position::tail, frame, true, list) };
    usize const form_count{ list->count() - 1 };
    usize i{};
    for(auto const &item : list->data.rest())
    {
      auto const last_item{ (++i == form_count) };
      auto const position(last_item ? expression_position::tail : expression_position::statement);
      auto const needs_box{ position != expression_position::statement };
      auto const form(analyze(item, frame, position, fn_ctx, needs_box));
      if(form.is_err())
      {
        return form.expect_err();
      }
      body_do->values.emplace_back(form.expect_ok());
    }

    /* Ensure return type is an object. We'll handle automatic erasure from typed objects during
     * codegen. */
    if(!body_do->values.empty())
    {
      auto const last_expression{ body_do->values.back() };
      auto const last_expression_type{ cpp_util::expression_type(last_expression) };
      if(!cpp_util::is_any_object(last_expression_type)
         && !cpp_util::is_trait_convertible(last_expression_type))
      {
        /* TODO: Error. */
        return error::analyze_invalid_cpp_conversion(
          util::format("This function is returning a native object of type `{}`, which is not "
                       "convertible to a jank runtime object.",
                       cpp_util::get_qualified_type_name(last_expression_type)),
          object_source(list),
          latest_expansion(macro_expansions));
      }

      auto const new_last_expression{ apply_implicit_conversion(last_expression,
                                                                last_expression_type,
                                                                cpp_util::untyped_object_ref_type(),
                                                                macro_expansions) };
      if(new_last_expression.is_err())
      {
        return new_last_expression.expect_err();
      }
      body_do->values.back() = new_last_expression.expect_ok();
    }

    return ok(expr::function_arity{ cpp_util::untyped_object_ref_type(),
                                    std::move(param_symbols),
                                    body_do,
                                    std::move(frame),
                                    std::move(fn_ctx) });
  }

  processor::expression_result
  processor::analyze_fn(runtime::obj::persistent_list_ref const full_list,
                        local_frame_ptr const current_frame,
                        expression_position const position,
                        jtl::option<expr::function_context_ref> const &,
                        bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, full_list) };

    auto const length(full_list->count());
    if(length < 2)
    {
      return error::analyze_invalid_fn("This function is missing its parameter vector.",
                                       object_source(full_list->data.first().unwrap()),
                                       latest_expansion(macro_expansions));
    }
    auto list(full_list);

    jtl::immutable_string name, unique_name;
    auto first_elem(list->data.rest().first().unwrap());
    if(first_elem.get_type() == runtime::object_type::symbol)
    {
      auto const s(runtime::expect_object<runtime::obj::symbol>(first_elem));
      if(s->name.starts_with('.'))
      {
        return error::analyze_invalid_cpp_position(s->to_string(),
                                                   object_source(first_elem),
                                                   latest_expansion(macro_expansions));
      }
      name = s->name;
      unique_name = __rt_ctx->unique_namespaced_string(name);
      if(length < 3)
      {
        return error::analyze_invalid_fn("This function is missing its parameter vector.",
                                         object_source(full_list->data.first().unwrap()),
                                         latest_expansion(macro_expansions));
      }
      first_elem = list->data.rest().rest().first().unwrap();
      list = make_box(list->data.rest());
    }
    else
    {
      name = __rt_ctx->unique_namespaced_string("fn");
      unique_name = name;
    }

    native_vector<expr::function_arity> arities;

    if(first_elem.get_type() == runtime::object_type::persistent_vector)
    {
      auto const result(analyze_fn_arity(make_box<runtime::obj::persistent_list>(list->data.rest()),
                                         name,
                                         current_frame));
      if(result.is_err())
      {
        return result.expect_err()->add_fallback_usage(object_source(list->data.first().unwrap()));
      }
      arities.emplace_back(result.expect_ok());
    }
    else
    {
      for(auto it(list->data.rest()); !it.empty(); it = it.rest())
      {
        auto const arity_list_obj(it.first().unwrap());

        if(arity_list_obj.has_behavior(object_behavior::sequence_like))
        {
          auto const arity_list(runtime::obj::persistent_list::create(arity_list_obj));

          auto result(analyze_fn_arity(arity_list, name, current_frame));
          if(result.is_err())
          {
            return result.expect_err()->add_fallback_usage(
              object_source(list->data.first().unwrap()));
          }
          arities.emplace_back(result.expect_ok_move());
        }
        else
        {
          return error::analyze_invalid_fn(
            "Invalid 'fn' syntax. Please provide either a list of arities or a "
            "parameter vector.",
            object_source(list->data.first().unwrap()),
            latest_expansion(macro_expansions));
        }
      }
    }

    /* There can only be one variadic arity. Clojure requires this. */
    usize found_variadic{};
    usize variadic_arity{};
    for(auto const &arity : arities)
    {
      if(arity.fn_ctx->is_variadic)
      {
        found_variadic += 1;
        variadic_arity = arity.params.size();
      }
    }
    if(found_variadic > 1)
    {
      return error::analyze_invalid_fn("A function may only have one variadic arity.",
                                       object_source(list->data.first().unwrap()),
                                       latest_expansion(macro_expansions));
    }

    /* The variadic arity, if present, must have at least as many fixed params as the
     * highest non-variadic arity. Clojure requires this. */
    if(found_variadic > 0)
    {
      for(auto const &arity : arities)
      {
        if(!arity.fn_ctx->is_variadic && arity.params.size() >= variadic_arity)
        {
          /* TODO: Note the variadic arity and the highest fixed arity. */
          return error::analyze_invalid_fn(
            "The variadic arity of this function has fewer parameters than one of "
            "its fixed arities, which would lead to ambiguities when it's called.",
            object_source(list->data.first().unwrap()),
            latest_expansion(macro_expansions));
        }
      }
    }

    auto const meta(runtime::obj::persistent_hash_map::create_unique(std::make_pair(
      __rt_ctx->intern_keyword("name").expect_ok(),
      make_box(
        runtime::obj::symbol{ runtime::__rt_ctx->current_ns()->to_string(), name }.to_string()))));

    auto ret(jtl::make_ref<expr::function>(position,
                                           current_frame,
                                           true,
                                           full_list,
                                           name,
                                           unique_name,
                                           native_vector<expr::function_arity>{},
                                           meta));

    /* Assert that arities are unique. Lazy implementation, but N is small anyway. */
    for(auto base(arities.begin()); base != arities.end(); ++base)
    {
      base->fn_ctx->fn = ret;
      /* TODO: remove these, since we have a ptr to the fn now. */
      base->fn_ctx->name = name;
      base->fn_ctx->unique_name = unique_name;
      if(base + 1 == arities.end())
      {
        break;
      }

      for(auto other(base + 1); other != arities.end(); ++other)
      {
        if(base->params.size() == other->params.size()
           && base->fn_ctx->is_variadic == other->fn_ctx->is_variadic)
        {
          /* TODO: Point at each arity. */
          return error::analyze_invalid_fn(
            "There are multiple arities with the same number of parameters. Each "
            "one must be unique.",
            object_source(list->data.first().unwrap()),
            latest_expansion(macro_expansions));
        }
      }
    }

    static_ref_cast<expr::function>(ret)->arities = std::move(arities);
    static_ref_cast<expr::function>(ret)->is_variadic = found_variadic != 0;

    return ret;
  }

  processor::expression_result
  processor::analyze_recur(runtime::obj::persistent_list_ref const list,
                           local_frame_ptr const current_frame,
                           expression_position const position,
                           jtl::option<expr::function_context_ref> const &fn_ctx,
                           bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, list) };

    if(fn_ctx.is_none() && loop_details.is_none())
    {
      return error::analyze_invalid_recur_position(
        "`recur` may only be used inside a function or a `loop`.",
        meta_source(list->get_meta()),
        latest_expansion(macro_expansions));
    }
    else if(__rt_ctx->no_recur_var->is_bound() && runtime::truthy(__rt_ctx->no_recur_var->deref()))
    {
      /* TODO: Note where the try is. */
      return error::analyze_invalid_recur_from_try("`recur` may not be used through a `try` form.",
                                                   meta_source(list->get_meta()),
                                                   latest_expansion(macro_expansions));
    }
    else if(position != expression_position::tail)
    {
      return error::analyze_invalid_recur_position("`recur` must be used in tail position.",
                                                   meta_source(list->get_meta()),
                                                   latest_expansion(macro_expansions));
    }

    /* Minus one to remove the recur symbol. */
    auto const arg_count(list->count() - 1);
    auto const is_loop{ loop_details.is_some() };
    if(is_loop)
    {
      if(loop_details.unwrap()->pairs.size() != arg_count)
      {
        /* TODO: Note where the loop args are. */
        return error::analyze_invalid_recur_args(
          util::format("`recur` received {} argument(s), but it requires exactly {} here.",
                       arg_count,
                       loop_details.unwrap()->pairs.size()),
          meta_source(list->get_meta()),
          latest_expansion(macro_expansions));
      }
    }
    else
    {
      if(fn_ctx.unwrap()->param_count != arg_count)
      {
        /* TODO: Note where the fn args are. */
        return error::analyze_invalid_recur_args(
          util::format("`recur` received {} argument(s), but it requires exactly {} here.",
                       arg_count,
                       fn_ctx.unwrap()->param_count),
          meta_source(list->get_meta()),
          latest_expansion(macro_expansions));
      }
    }


    u8 arg_index{};
    native_vector<expression_ref> arg_exprs, op_equal_exprs;
    arg_exprs.reserve(arg_count);
    for(auto const &form : list->data.rest())
    {
      auto arg_expr(analyze(form, current_frame, expression_position::value, fn_ctx, true));
      if(arg_expr.is_err())
      {
        return arg_expr;
      }

      jtl::ptr<void> expected_type{ cpp_util::untyped_object_ref_type() };
      if(is_loop)
      {
        /* Loop bindings are mutable. If they start as typed objects, we have no idea what
         * kind of object they'll end up as, so we need to type erase. */
        expected_type
          = cpp_util::mutable_type(loop_details.unwrap()->pairs[arg_index].second->get_type());

        /* Check if op = can be used, since we'll be using it to update the loop values. */
        auto const op_equal_sym{ make_box<obj::symbol>("cpp", "=") };
        auto const op_equal_call{ analyze_call(
          make_box<obj::persistent_list>(std::in_place,
                                         op_equal_sym,
                                         loop_details.unwrap()->pairs[arg_index].first->name,
                                         form),
          current_frame,
          expression_position::statement,
          fn_ctx,
          false) };
        if(op_equal_call.is_err() && !cpp_util::is_trait_convertible(expected_type))
        {
          /* TODO: Improve error to reference let binding and provide a custom recur message
           * instead of operator = stuff. */

          /* We add one to account for 'recur'. */
          return op_equal_call.expect_err()->add_usage(
            read::parse::reparse_nth(list, arg_index + 1));
        }
        op_equal_exprs.emplace_back(op_equal_call.expect_ok());
      }

      arg_expr = apply_implicit_conversion(arg_expr.expect_ok(), expected_type, macro_expansions);
      if(arg_expr.is_err())
      {
        return arg_expr;
      }
      arg_exprs.emplace_back(arg_expr.expect_ok());
      ++arg_index;
    }

    /* A loop* is only considered a loop if there's actually a recur. Otherwise, it's
     * just a let* by another name. */
    if(is_loop)
    {
      loop_details.unwrap()->loop_kind = expr::let::loop_kind::loop_with_recur;
    }
    else
    {
      fn_ctx.unwrap()->is_recur_recursive = true;
    }

    return jtl::make_ref<expr::recur>(position,
                                      current_frame,
                                      true,
                                      list,
                                      make_box<runtime::obj::persistent_list>(list->data.rest()),
                                      std::move(arg_exprs),
                                      std::move(op_equal_exprs),
                                      is_loop ? some(loop_details.unwrap()) : none);
  }

  processor::expression_result
  processor::analyze_do(runtime::obj::persistent_list_ref const list,
                        local_frame_ptr const current_frame,
                        expression_position const position,
                        jtl::option<expr::function_context_ref> const &fn_ctx,
                        bool const needs_box)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, list) };

    expr::do_ ret{ position, current_frame, true, {} };
    usize const form_count{ list->count() - 1 };
    usize i{};
    for(auto const &item : list->data.rest())
    {
      auto const is_last(++i == form_count);
      auto const form_type(is_last ? position : expression_position::statement);
      auto const form(analyze(item,
                              current_frame,
                              form_type,
                              fn_ctx,
                              form_type == expression_position::statement ? false : needs_box));
      if(form.is_err())
      {
        return form.expect_err();
      }

      if(is_last)
      {
        ret.needs_box = form.expect_ok()->needs_box;
      }

      ret.values.emplace_back(form.expect_ok());
    }

    if(ret.values.empty())
    {
      auto const nil{ analyze_primitive_literal({}, current_frame, position, fn_ctx, needs_box) };
      if(nil.is_err())
      {
        return nil.expect_err();
      }
      ret.values.emplace_back(nil.expect_ok());
    }

    return jtl::make_ref<expr::do_>(std::move(ret));
  }

  processor::expression_result
  processor::analyze_let(runtime::obj::persistent_list_ref const o,
                         local_frame_ptr const current_frame,
                         expression_position const position,
                         jtl::option<expr::function_context_ref> const &fn_ctx,
                         bool const needs_box)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };

    if(o->count() < 2)
    {
      return error::analyze_invalid_let("The `let` form requires a bindings vector.",
                                        meta_source(o->get_meta()),
                                        latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(o, 1));
    }

    auto const bindings_obj(o->data.rest().first().unwrap());
    if(bindings_obj.get_type() != runtime::object_type::persistent_vector)
    {
      return error::analyze_invalid_let("The bindings for `let` must be in a vector.",
                                        object_source(bindings_obj),
                                        latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(o, 1));
    }

    auto const bindings(runtime::expect_object<runtime::obj::persistent_vector>(bindings_obj));
    auto const binding_parts(bindings->data.size());
    if(binding_parts % 2 == 1)
    {
      /* TODO: Note the last value (maybe reparse). Check if it's a symbol? */
      return error::analyze_invalid_let(
        "The `let` bindings vector must contain an even number of entries.",
        read::parse::reparse_nth(bindings, binding_parts - 1),
        latest_expansion(macro_expansions));
    }

    auto frame{ jtl::make_ref<local_frame>(local_frame::frame_type::let, current_frame) };
    auto ret{ jtl::make_ref<expr::let>(
      position,
      frame,
      needs_box,
      o,
      jtl::make_ref<expr::do_>(position, frame, needs_box, o, native_vector<expression_ref>{})) };

    static auto const loop_kw{ make_box<obj::symbol>("loop*") };
    bool is_loop{};
    if(loop_details.is_some() && runtime::equal(o->first(), loop_kw))
    {
      is_loop = true;
      loop_details = ret.data;
    }

    for(usize i{}; i < binding_parts; i += 2)
    {
      auto const &sym_obj(bindings->data[i]);
      auto const &val(bindings->data[i + 1]);

      if(sym_obj.get_type() != runtime::object_type::symbol)
      {
        return error::analyze_invalid_let(
                 "The left-hand side of each `let` binding must be a symbol.",
                 object_source(sym_obj),
                 latest_expansion(macro_expansions))
          ->add_usage(read::parse::reparse_nth(bindings, i));
      }
      auto const sym(runtime::expect_object<runtime::obj::symbol>(sym_obj));
      if(!sym->ns.empty())
      {
        return error::analyze_invalid_let("The binding symbols in `let` must be unqualified.",
                                          object_source(sym_obj),
                                          latest_expansion(macro_expansions));
      }
      if(sym->name.starts_with('.'))
      {
        return error::analyze_invalid_cpp_position(sym->to_string(),
                                                   object_source(sym_obj),
                                                   latest_expansion(macro_expansions));
      }

      auto const tag_type_res{
        extract_tag_type(*this, sym, true, current_frame, macro_expansions)
      };
      if(tag_type_res.is_err())
      {
        return tag_type_res.expect_err();
      }
      auto const &tag_type_opt{ tag_type_res.expect_ok() };

      auto const value_res(analyze(val, ret->frame, expression_position::value, fn_ctx, false));
      if(value_res.is_err())
      {
        return value_res.expect_err();
      }
      auto value_expr{ value_res.expect_ok() };
      auto expr_type{ value_expr->get_type() };

      /* We need to have a value for every binding, so convert void to nil. */
      if(cppinterop::is_void(expr_type))
      {
        value_expr = jtl::make_ref<expr::cpp_conversion>(value_expr->position,
                                                         value_expr->frame,
                                                         value_expr->needs_box,
                                                         value_expr->form,
                                                         cpp_util::untyped_object_ref_type(),
                                                         expr_type,
                                                         conversion_policy::into_object,
                                                         value_expr);
        expr_type = cpp_util::untyped_object_ref_type();
      }

      if(tag_type_opt.is_some())
      {
        /* If our tag type is a raw pointer and we have an object expression, we assume
         * the object is an opaque box and implicitly do a cpp/unbox. */
        if(cppinterop::is_pointer_type(tag_type_opt.unwrap()) && cpp_util::is_any_object(expr_type))
        {
          static auto const tag_kw(__rt_ctx->intern_keyword("", "tag").expect_ok());
          auto const type_meta{ __rt_ctx->eval(runtime::meta(sym).get(tag_kw)) };

          auto const res{ analyze_cpp_unbox(
            make_box<obj::persistent_list>(std::in_place,
                                           make_box<obj::symbol>("cpp/unbox"),
                                           type_meta,
                                           val),
            current_frame,
            expression_position::value,
            fn_ctx,
            needs_box) };
          if(res.is_err())
          {
            return res.expect_err();
          }

          value_expr = res.expect_ok();
          expr_type = tag_type_opt.unwrap();
        }
        else
        {
          auto const res{
            apply_implicit_conversion(value_expr, tag_type_opt.unwrap(), macro_expansions)
          };
          if(res.is_err())
          {
            return res.expect_err();
          }
          value_expr = res.expect_ok();
          expr_type = value_expr->get_type();
        }
      }

      /* Loop bindings are mutable, so if we have a typed object, force it to be untyped since
       * we have no idea what type it'll be assigned to later on. For example, you might start
       * with an empty array map, but then assoc some stuff on and get a hash map afterward. */
      if(is_loop)
      {
        auto const old_type{ expr_type };
        expr_type = cpp_util::mutable_type(expr_type);
        /* If old type is not an object and new type is, we need a conversion. */
        if(!cpp_util::is_any_object(old_type) && cpp_util::is_any_object(expr_type))
        {
          value_expr = jtl::make_ref<expr::cpp_conversion>(value_expr->position,
                                                           value_expr->frame,
                                                           value_expr->needs_box,
                                                           value_expr->form,
                                                           expr_type,
                                                           old_type,
                                                           conversion_policy::into_object,
                                                           value_expr);
        }
      }

      auto const &binding{ ret->frame->locals[sym].emplace_back(
        local_binding{ sym,
                       __rt_ctx->unique_string(sym->name),
                       value_expr,
                       frame,
                       value_expr->needs_box,
                       .is_loop_variable = is_loop,
                       .type = expr_type }) };
      ret->pairs.emplace_back(&binding, value_expr);
    }

    usize const form_count{ o->count() - 2 };
    usize i{};
    for(auto const &item : o->data.rest().rest())
    {
      auto const is_last(++i == form_count);
      auto const form_type(is_last ? position : expression_position::statement);
      auto const res(analyze(item, ret->frame, form_type, fn_ctx, needs_box));
      if(res.is_err())
      {
        return res.expect_err();
      }

      /* Ultimately, whether or not this let is boxed is up to the last form. */
      if(is_last)
      {
        ret->needs_box = res.expect_ok()->needs_box;
      }

      ret->body->values.emplace_back(res.expect_ok());
    }

    if(ret->body->values.empty())
    {
      auto const nil{ analyze_primitive_literal({}, ret->frame, ret->position, fn_ctx, needs_box) };
      if(nil.is_err())
      {
        return nil.expect_err();
      }
      ret->body->values.emplace_back(nil.expect_ok());
    }

    return ret;
  }

  processor::expression_result
  processor::analyze_letfn(runtime::obj::persistent_list_ref const o,
                           local_frame_ptr const current_frame,
                           expression_position const position,
                           jtl::option<expr::function_context_ref> const &fn_ctx,
                           bool const needs_box)
  {
    if(o->count() < 2)
    {
      return error::analyze_invalid_letfn("The `letfn*` form requires a bindings vector.",
                                          object_source(o),
                                          latest_expansion(macro_expansions));
    }

    auto const bindings_obj(o->data.rest().first().unwrap());
    if(bindings_obj.get_type() != runtime::object_type::persistent_vector)
    {
      return error::analyze_invalid_letfn("The bindings for `letfn*` must be in a vector.",
                                          object_source(bindings_obj),
                                          latest_expansion(macro_expansions))
        ->add_fallback_usage(read::parse::reparse_nth(o, 1));
    }

    auto const bindings(runtime::expect_object<runtime::obj::persistent_vector>(bindings_obj));
    auto const binding_parts(bindings->data.size());
    if(binding_parts % 2 == 1)
    {
      return error::analyze_invalid_letfn(
        "The `letfn*` bindings vector must contain an even number of entries.",
        read::parse::reparse_nth(bindings, binding_parts - 1),
        latest_expansion(macro_expansions));
    }

    auto const frame{ make_box<local_frame>(local_frame::frame_type::letfn, current_frame) };
    auto ret{ make_box<expr::letfn>(
      position,
      frame,
      needs_box,
      o,
      make_box<expr::do_>(position, frame, needs_box, o, native_vector<expression_ref>{})) };

    /* All bindings in a letfn appear simultaneously and may be mutually recursive.
     * This makes creating a letfn locals frame a bit more involved than let, where locals
     * are introduced left-to-right. For example, each binding in (letfn [(a [] b) (b [] a)])
     * requires the other to be in scope in order to be analyzed.
     *
     * We tackle this in two steps. First, we create empty local bindings for all names.
     * Then, we analyze each value under the created scope and use the result to mutate the
     * respective local binding value. */
    for(usize i{}; i < binding_parts; i += 2)
    {
      auto const &sym_obj(bindings->data[i]);

      if(sym_obj.get_type() != runtime::object_type::symbol)
      {
        return error::analyze_invalid_letfn(
                 "The left-hand side of each `letfn*` binding must be a symbol.",
                 object_source(sym_obj),
                 latest_expansion(macro_expansions))
          ->add_fallback_usage(read::parse::reparse_nth(bindings, i));
      }
      auto const &sym(runtime::expect_object<runtime::obj::symbol>(sym_obj));
      if(!sym->ns.empty())
      {
        return error::analyze_invalid_letfn("The binding symbols in `letfn*` must be unqualified.",
                                            object_source(sym_obj),
                                            latest_expansion(macro_expansions))
          ->add_fallback_usage(read::parse::reparse_nth(bindings, i));
      }
      if(sym->name.starts_with('.'))
      {
        return error::analyze_invalid_cpp_position(sym->to_string(),
                                                   object_source(sym_obj),
                                                   latest_expansion(macro_expansions));
      }
      ret->frame->locals[sym].emplace_back(sym, sym->name, none, current_frame);
    }

    for(usize i{}; i < binding_parts; i += 2)
    {
      auto const &sym(expect_object<runtime::obj::symbol>(bindings->data[i]));
      auto const &val(bindings->data[i + 1]);

      auto const value_res(analyze(val, ret->frame, expression_position::value, fn_ctx, false));
      if(value_res.is_err())
      {
        return value_res.expect_err()->add_fallback_usage(
          read::parse::reparse_nth(bindings, i + 1));
      }
      auto const maybe_fexpr(value_res.expect_ok());
      if(maybe_fexpr->kind != expression_kind::function)
      {
        return error::analyze_invalid_letfn(
                 "The right-hand side of each `letfn*` binding must be a function.",
                 object_source(val),
                 latest_expansion(macro_expansions))
          ->add_fallback_usage(read::parse::reparse_nth(bindings, i + 1));
      }
      auto const fexpr(runtime::static_box_cast<expr::function>(maybe_fexpr));

      /* Populate the local frame we prepared for sym in the previous loop with its binding. */
      auto const expr_type{ cpp_util::non_void_expression_type(fexpr) };
      auto &binding(ret->frame->locals.find(sym)->second.back());
      binding.value_expr = some(fexpr);
      binding.needs_box = fexpr->needs_box;
      binding.type = expr_type;
      ret->pairs.emplace_back(&binding, fexpr);
    }

    usize const form_count{ o->count() - 2 };
    usize i{};
    for(auto const &item : o->data.rest().rest())
    {
      auto const is_last(++i == form_count);
      auto const form_type(is_last ? position : expression_position::statement);
      auto const res(analyze(item, ret->frame, form_type, fn_ctx, needs_box));
      if(res.is_err())
      {
        return res.expect_err();
      }

      /* Ultimately, whether or not this letfn is boxed is up to the last form. */
      if(is_last)
      {
        ret->needs_box = res.expect_ok()->needs_box;
      }

      ret->body->values.emplace_back(res.expect_ok());
    }

    if(ret->body->values.empty())
    {
      auto const nil{ analyze_primitive_literal({}, ret->frame, ret->position, fn_ctx, needs_box) };
      if(nil.is_err())
      {
        return nil.expect_err();
      }
      ret->body->values.emplace_back(nil.expect_ok());
    }

    return ret;
  }

  processor::expression_result
  processor::analyze_loop(runtime::obj::persistent_list_ref const list,
                          local_frame_ptr const current_frame,
                          expression_position const position,
                          jtl::option<expr::function_context_ref> const &fn_ctx,
                          bool const)
  {
    /* When we analyze a loop, we actually just set a flag and then analyze a let.
     * The flag is setting `loop_details` to `some`, which conveys that we're in a loop. */
    auto const old_loop_details{ loop_details };
    loop_details = some(nullptr);
    util::scope_exit const finally{ [&]() { loop_details = old_loop_details; } };

    /* Using recur from this loop is fine, even if we're in a try, since the jump target
     * is this loop. */
    context::binding_scope const _{ runtime::obj::persistent_hash_map::create_unique(
      std::make_pair(__rt_ctx->no_recur_var, runtime::jank_false)) };

    /* We always analyze loops in tail position, since `recur` always expects to be in
     * tail position, and it can be used within a loop. We then later reset the position
     * of this expression back to what it should be. */
    auto let_res{ analyze_let(list, current_frame, expression_position::tail, fn_ctx, true) };
    if(let_res.is_err())
    {
      return let_res;
    }

    auto const let{ static_box_cast<expr::let>(let_res.expect_ok()) };
    let->propagate_position(position);

    /* If no recur is found, we still need to note that this is a loop, since loop bindings
     * are type-erased. During IR gen, this is crucial information to ensure the IR matches
     * what was analyzed. */
    if(let->loop_kind == expr::let::loop_kind::normal)
    {
      let->loop_kind = expr::let::loop_kind::loop_without_recur;
    }

    return let;
  }

  processor::expression_result
  processor::analyze_if(runtime::obj::persistent_list_ref const o,
                        local_frame_ptr const current_frame,
                        expression_position const position,
                        jtl::option<expr::function_context_ref> const &fn_ctx,
                        bool needs_box)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };

    /* We can't (yet) guarantee that each branch of an if returns the same unboxed type,
     * so we're unable to unbox them. */
    needs_box = true;

    auto const form_count(o->count());
    if(form_count < 3)
    {
      return error::analyze_invalid_if("Each `if` form requires a condition and a `then` form.",
                                       meta_source(o->get_meta()),
                                       latest_expansion(macro_expansions));
    }
    else if(form_count > 4)
    {
      return error::analyze_invalid_if(
               "An extra form specified in this 'if'. There may only be a condition, a 'then' "
               "form, and "
               "then optionally an 'else' form.",
               object_source(o->data.rest().rest().rest().rest().first().unwrap()),
               "Everything starting here is excess. Perhaps you wanted to wrap some of these forms "
               "in a 'do'?",
               latest_expansion(macro_expansions))
        ->add_fallback_usage(read::parse::reparse_nth(o, 4));
    }

    auto const condition(o->data.rest().first().unwrap());
    auto condition_expr(
      analyze(condition, current_frame, expression_position::value, fn_ctx, false));
    if(condition_expr.is_err())
    {
      return condition_expr.expect_err();
    }

    auto const condition_type{ condition_expr.expect_ok()->get_type() };
    if(!cpp_util::is_any_object(condition_type) && !cpp_util::is_bool(condition_type))
    {
      /* Clojure treats 0 and 0.0 as true, so we just box any non-bool built-ins. C-strings
       * will already by truthy as long as they're non-null, so there's no need to box
       * our native string literals. */
      if(cppinterop::is_builtin(condition_type))
      {
        condition_expr = apply_implicit_conversion(condition_expr.expect_ok(),
                                                   cpp_util::untyped_object_ref_type(),
                                                   macro_expansions);
      }
      else
      {
        condition_expr = apply_implicit_conversion(condition_expr.expect_ok(),
                                                   cpp_util::bool_type(),
                                                   macro_expansions);
      }
    }
    if(condition_expr.is_err())
    {
      return condition_expr.expect_err()->add_usage(read::parse::reparse_nth(o, 1));
    }

    bool has_recur{};

    auto const then(o->data.rest().rest().first().unwrap());
    auto then_expr(analyze(then, current_frame, position, fn_ctx, needs_box));
    if(then_expr.is_err())
    {
      return then_expr.expect_err();
    }

    if(resolve_tail_expression(then_expr.expect_ok())->kind == expression_kind::recur)
    {
      has_recur = true;
    }

    jtl::option<expression_ref> else_expr_opt;
    if(form_count == 4)
    {
      auto const else_(o->data.rest().rest().rest().first().unwrap());
      auto else_expr(analyze(else_, current_frame, position, fn_ctx, needs_box));
      if(else_expr.is_err())
      {
        return else_expr.expect_err();
      }

      if(resolve_tail_expression(else_expr.expect_ok())->kind == expression_kind::recur)
      {
        has_recur = true;
      }

      else_expr_opt = else_expr.expect_ok();
    }

    auto const branch_common_type_result{
      cpp_util::find_branch_common_type(then_expr.expect_ok(), else_expr_opt, has_recur)
    };

    if(branch_common_type_result.is_err())
    {
      return error::analyze_mismatched_if_types(branch_common_type_result.expect_err(),
                                                object_source(o->first()),
                                                latest_expansion(macro_expansions));
    }

    auto const branch_common_type{ branch_common_type_result.expect_ok() };

    if(branch_common_type.then_needs_conversion)
    {
      then_expr = apply_implicit_conversion(then_expr.expect_ok(),
                                            cpp_util::untyped_object_ref_type(),
                                            macro_expansions);
    }
    if(else_expr_opt.is_some() && branch_common_type.else_needs_conversion)
    {
      auto const converted_else_expr{ apply_implicit_conversion(else_expr_opt.unwrap(),
                                                                cpp_util::untyped_object_ref_type(),
                                                                macro_expansions) };

      if(converted_else_expr.is_err())
      {
        return converted_else_expr.expect_err();
      }

      else_expr_opt = converted_else_expr.expect_ok();
    }

    return jtl::make_ref<expr::if_>(position,
                                    current_frame,
                                    needs_box,
                                    o,
                                    branch_common_type.type,
                                    condition_expr.expect_ok(),
                                    then_expr.expect_ok(),
                                    else_expr_opt);
  }

  processor::expression_result
  processor::analyze_quote(runtime::obj::persistent_list_ref const o,
                           local_frame_ptr const current_frame,
                           expression_position const position,
                           jtl::option<expr::function_context_ref> const &fn_ctx,
                           bool const needs_box)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };

    if(o->count() != 2)
    {
      return error::analyze_invalid_quote("The `quote` form requires exactly one form to quote.",
                                          meta_source(o->get_meta()),
                                          latest_expansion(macro_expansions));
    }

    return analyze_primitive_literal(o->data.rest().first().unwrap(),
                                     current_frame,
                                     position,
                                     fn_ctx,
                                     needs_box);
  }

  processor::expression_result
  processor::analyze_var_call(runtime::obj::persistent_list_ref const o,
                              local_frame_ptr const current_frame,
                              expression_position const position,
                              jtl::option<expr::function_context_ref> const &,
                              bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };

    if(o->count() != 2)
    {
      return error::analyze_invalid_var_reference(
        "The `var` form requires exactly one form to resolve.",
        meta_source(o->get_meta()),
        latest_expansion(macro_expansions));
    }

    auto const arg(o->data.rest().first().unwrap());
    if(arg.get_type() != runtime::object_type::symbol)
    {
      return error::analyze_invalid_var_reference("The argument to `var` must be a symbol.",
                                                  object_source(arg),
                                                  latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(o, 1));
    }

    auto const arg_sym(runtime::expect_object<runtime::obj::symbol>(arg));

    auto const qualified_sym{ __rt_ctx->qualify_symbol(arg_sym) };
    auto const found_var(__rt_ctx->find_var(qualified_sym));
    if(found_var.is_nil())
    {
      return error::analyze_unresolved_var(
        util::format("This `{}` cannot be resolved as a var.", qualified_sym->to_string()),
        meta_source(arg_sym->get_meta()),
        latest_expansion(macro_expansions));
    }

    return jtl::make_ref<expr::var_ref>(position,
                                        current_frame,
                                        true,
                                        found_var->to_qualified_symbol(),
                                        found_var);
  }

  processor::expression_result
  processor::analyze_var_val(runtime::var_ref const o,
                             local_frame_ptr const current_frame,
                             expression_position const position,
                             jtl::option<expr::function_context_ref> const &,
                             bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };

    auto const qualified_sym(__rt_ctx->qualify_symbol(o->to_qualified_symbol()));
    return jtl::make_ref<expr::var_ref>(position, current_frame, true, qualified_sym, o);
  }

  processor::expression_result
  processor::analyze_throw(runtime::obj::persistent_list_ref const o,
                           local_frame_ptr const current_frame,
                           expression_position const position,
                           jtl::option<expr::function_context_ref> const &fn_ctx,
                           bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };

    if(3 <= o->count())
    {
      return error::analyze_invalid_throw("The `throw` form requires at most one argument.",
                                          meta_source(o->get_meta()),
                                          latest_expansion(macro_expansions));
    }

    /* Throwing without an argument just re-throws the current exception. This can
     * be done anywhere, not even just within a catch. */
    if(o->count() == 1)
    {
      return jtl::make_ref<expr::throw_>(position, current_frame, true, o);
    }

    auto const arg(o->data.rest().first().unwrap());
    auto arg_expr(analyze(arg, current_frame, expression_position::value, fn_ctx, true));
    if(arg_expr.is_err())
    {
      return arg_expr.expect_err();
    }

    /* By default, thrown values will be moved. If there is no move ctor, the copy ctor can
     * also be used. But if the move ctor is deleted, even if there is a copy ctor, the
     * value is not throwable. These are C++'s semantics and we mirror them here. */
    auto const arg_type{ arg_expr.expect_ok()->get_type() };
    auto const arg_scope{ cppinterop::get_scope_from_type(arg_type) };
    if(arg_scope
       && (!cppinterop::has_usable_copy_constructor(arg_scope)
           && !cppinterop::has_usable_move_constructor(arg_scope)))
    {
      return error::analyze_invalid_throw(
        util::format("This value of type `{}` cannot be thrown. It is neither copy constructible "
                     "nor move constructible.",
                     cpp_util::get_qualified_type_name(arg_type)),
        meta_source(o->get_meta()),
        latest_expansion(macro_expansions));
    }
    else if(arg_scope
            && (cppinterop::has_usable_copy_constructor(arg_scope)
                && cppinterop::has_deleted_move_constructor(arg_scope)))
    {
      return error::analyze_invalid_throw(
        util::format("This value of type `{}` cannot be thrown. Its move constructor is deleted.",
                     cpp_util::get_qualified_type_name(arg_type)),
        meta_source(o->get_meta()),
        latest_expansion(macro_expansions));
    }

    return jtl::make_ref<expr::throw_>(position, current_frame, true, o, arg_expr.unwrap_move());
  }

  processor::expression_result
  processor::analyze_try(runtime::obj::persistent_list_ref const list,
                         local_frame_ptr const current_frame,
                         expression_position const position,
                         jtl::option<expr::function_context_ref> const &fn_ctx,
                         bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, list) };

    auto try_frame(jtl::make_ref<local_frame>(local_frame::frame_type::try_, current_frame));
    /* We introduce a new frame so that we can register the sym as a local.
     * It holds the exception value which was caught. */
    auto const finally_frame(
      jtl::make_ref<local_frame>(local_frame::frame_type::finally, current_frame));
    auto ret{
      jtl::make_ref<expr::try_>(position, try_frame, true, list, jtl::make_ref<expr::do_>())
    };

    /* Clojure JVM doesn't support recur across try/catch/finally, so we don't either. */
    context::binding_scope const _(runtime::obj::persistent_hash_map::create_unique(
      std::make_pair(__rt_ctx->no_recur_var, runtime::jank_true)));

    enum class try_expression_type : u8
    {
      other,
      catch_,
      finally_
    };

    static runtime::obj::symbol_ref const catch_{ make_box<obj::symbol>("catch") },
      finally_{ make_box<obj::symbol>("finally") };
    bool has_catch{}, has_catch_all{}, has_finally{};

    usize index{ 1 };
    for(auto it(list->fresh_seq().next_in_place()); it.is_some(); it = it.next_in_place(), ++index)
    {
      auto const item(it.first());
      try_expression_type type{};
      if(item.is_nil() || !item.has_behavior(object_behavior::seqable))
      {
        type = try_expression_type::other;
      }
      else
      {
        auto const first(item.seq().first());
        if(runtime::equal(first, catch_))
        {
          type = try_expression_type::catch_;
        }
        else if(runtime::equal(first, finally_))
        {
          type = try_expression_type::finally_;
        }
        else
        {
          type = try_expression_type::other;
        }
      }

      switch(type)
      {
        case try_expression_type::other:
          {
            if(has_catch || has_finally)
            {
              return error::analyze_invalid_try(
                       "No extra forms may appear after `catch` or `finally`.",
                       object_source(item),
                       latest_expansion(macro_expansions))
                ->add_fallback_usage(read::parse::reparse_nth(list, index));
            }

            auto const is_last(it.next().is_nil());
            auto const form_type(is_last ? position : expression_position::statement);
            auto const form(analyze(item, try_frame, form_type, fn_ctx, is_last));
            if(form.is_err())
            {
              return form.expect_err();
            }

            ret->body->values.emplace_back(form.expect_ok());
          }
          break;
        case try_expression_type::catch_:
          {
            if(has_finally)
            {
              /* TODO: Note where the finally is. */
              return error::analyze_invalid_try(
                "No 'catch' forms are permitted after a 'finally' form has been been provided.",
                object_source(item),
                latest_expansion(macro_expansions));
            }
            if(has_catch_all)
            {
              /* TODO: Note where the catch-all is. */
              return error::analyze_invalid_try("No 'catch' forms are permitted after a catch-all "
                                                "(:default) form has been been provided.",
                                                object_source(item),
                                                latest_expansion(macro_expansions));
            }
            has_catch = true;

            /* Verify we have (catch cpp/type <sym> ...) */
            auto const catch_list(runtime::list(item));
            if(auto const catch_body_size(catch_list->count()); catch_body_size < 2)
            {
              return error::analyze_invalid_try(
                "Each 'catch' form requires the type of exception to catch and a symbol for the "
                "name of the exception value.",
                object_source(item),
                latest_expansion(macro_expansions));
            }

            auto catch_it(catch_list->data.rest());

            auto const catch_type_form(catch_it.first().unwrap());
            /* Void here represents a catch-all. */
            jtl::ptr<void> catch_type{ cppinterop::get_void_type() };
            static auto const default_kw{
              __rt_ctx->intern_keyword("", "default", true).expect_ok()
            };

            catch_it = catch_it.rest();
            auto const catch_sym_form(catch_it.first().unwrap());

            if(catch_type_form.equal(default_kw))
            {
              has_catch_all = true;
            }
            else
            {
              auto const catch_type_res(analyze_type(catch_type_form, current_frame, fn_ctx));
              if(catch_type_res.is_err())
              {
                return error::analyze_invalid_try(catch_type_res.expect_err()->message,
                                                  object_source(catch_type_form),
                                                  latest_expansion(macro_expansions))
                  ->add_usage(read::parse::reparse_nth(item, 1));
              }
              catch_type = catch_type_res.expect_ok();

              if(cppinterop::is_void(cppinterop::get_non_reference_type(catch_type)))
              {
                return error::analyze_invalid_try("Void is not a valid exception type to catch.",
                                                  object_source(catch_type_form),
                                                  latest_expansion(macro_expansions))
                  ->add_usage(read::parse::reparse_nth(item, 1));
              }

              /* If we're catching a C++ class/struct by value, we want to promote it to a reference
               * to avoid object slicing and to enable polymorphism. */
              if(!cppinterop::is_pointer_type(catch_type))
              {
                catch_type = cppinterop::get_lvalue_reference_type(catch_type);
              }
            }

            if(catch_sym_form.get_type() != runtime::object_type::symbol)
            {
              return error::analyze_invalid_try(
                       "A symbol is required after 'catch', which is used as the binding to "
                       "hold the exception value.",
                       object_source(item),
                       error::note{
                         "A symbol is required before this form.",
                         object_source(catch_sym_form),
                       },
                       latest_expansion(macro_expansions))
                ->add_usage(read::parse::reparse_nth(item, 2));
            }
            auto const catch_sym(runtime::expect_object<runtime::obj::symbol>(catch_sym_form));
            if(!catch_sym->get_namespace().empty())
            {
              return error::analyze_invalid_try(
                       "The binding symbol in `catch` must be unqualified.",
                       object_source(item),
                       latest_expansion(macro_expansions))
                ->add_usage(read::parse::reparse_nth(item, 2));
            }

            if(catch_sym->name.starts_with('.'))
            {
              return error::analyze_invalid_cpp_position(catch_sym->to_string(),
                                                         object_source(catch_sym_form),
                                                         latest_expansion(macro_expansions));
            }

            /* Check for duplicate catch types. */
            for(auto const &existing_catch : ret->catch_bodies)
            {
              if(existing_catch.type == catch_type)
              {
                return error::analyze_invalid_try(
                  "Each `catch` form must specify a unique exception type.",
                  object_source(item),
                  error::note{
                    "Type previously caught here.",
                    object_source(existing_catch.sym),
                  },
                  latest_expansion(macro_expansions));
              }
            }

            bool const is_object{ cpp_util::is_any_object(catch_type) };
            auto const catch_frame(
              jtl::make_ref<local_frame>(local_frame::frame_type::catch_, current_frame));
            catch_frame->locals[catch_sym].emplace_back(catch_sym,
                                                        catch_sym->name,
                                                        none,
                                                        catch_frame,
                                                        is_object,
                                                        false,
                                                        false,
                                                        false,
                                                        false,
                                                        catch_type);

            /* Now we just turn the body into a do block and have the do analyzer handle the rest. */
            auto const do_list(catch_it.rest().conj(make_box<runtime::obj::symbol>("do")));
            auto const do_res(analyze(make_box(do_list), catch_frame, position, fn_ctx, true));
            if(do_res.is_err())
            {
              return do_res.expect_err();
            }
            do_res.expect_ok()->frame = catch_frame;
            ret->catch_bodies.emplace_back(catch_sym,
                                           catch_type,
                                           static_ref_cast<expr::do_>(do_res.expect_ok()));
          }
          break;
        case try_expression_type::finally_:
          {
            if(has_finally)
            {
              /* TODO: Note the other finally */
              return error::analyze_invalid_try("Only one `finally` form may be supplied.",
                                                object_source(item),
                                                latest_expansion(macro_expansions));
            }
            has_finally = true;

            auto const finally_list(runtime::list(item));
            auto const do_list(
              finally_list->data.rest().conj(make_box<runtime::obj::symbol>("do")));
            auto const do_res(analyze(make_box(do_list),
                                      finally_frame,
                                      expression_position::statement,
                                      fn_ctx,
                                      false));
            if(do_res.is_err())
            {
              return do_res.expect_err();
            }
            ret->finally_body = static_ref_cast<expr::do_>(do_res.expect_ok());
          }
          break;
      }
    }

    /* If we have no catch and no finally, just treat this as a `do` instead of a `try`. */
    if(!has_catch && !has_finally)
    {
      return ret->body;
    }

    ret->body->frame = try_frame;
    ret->body->propagate_position(position);
    if(ret->finally_body.is_some())
    {
      ret->finally_body.unwrap()->frame = finally_frame;
    }

    auto const ensure_boxed_return
      = [&](jtl::ref<expr::do_> const do_ref_) -> jtl::result<void, error_ref> {
      if(!do_ref_->values.empty())
      {
        auto const last_expression{ do_ref_->values.back() };
        auto const last_expression_type{ cpp_util::expression_type(last_expression) };
        auto const new_last_expression{ apply_implicit_conversion(
          last_expression,
          last_expression_type,
          cpp_util::untyped_object_ref_type(),
          macro_expansions) };
        if(new_last_expression.is_err())
        {
          return new_last_expression.expect_err();
        }
        do_ref_->values.back() = new_last_expression.expect_ok();
      }
      return ok();
    };

    if(auto const res{ ensure_boxed_return(ret->body) }; res.is_err())
    {
      return res.expect_err();
    }

    for(auto const &catch_body : ret->catch_bodies)
    {
      if(auto const res{ ensure_boxed_return(catch_body.body) }; res.is_err())
      {
        return res.expect_err();
      }
    }

    return ret;
  }

  processor::expression_result
  processor::analyze_primitive_literal(runtime::object_ref const o,
                                       local_frame_ptr const current_frame,
                                       expression_position const position,
                                       jtl::option<expr::function_context_ref> const &,
                                       bool const needs_box)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };
    auto const type{ cpp_util::literal_type(o, false) };
    if(cpp_util::is_any_object(type))
    {
      return jtl::make_ref<expr::primitive_literal>(position, current_frame, needs_box, o, o);
    }
    return jtl::make_ref<expr::cpp_literal>(position, current_frame, needs_box, o, o);
  }

  /* TODO: Test for this. */
  processor::expression_result
  processor::analyze_vector(runtime::obj::persistent_vector_ref const o,
                            local_frame_ptr const current_frame,
                            expression_position const position,
                            jtl::option<expr::function_context_ref> const &fn_ctx,
                            bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };
    auto const meta_result{ analyze_collection_meta(*this, o->get_meta(), current_frame, fn_ctx) };
    if(meta_result.is_err())
    {
      return meta_result.expect_err();
    }
    auto const &meta{ meta_result.expect_ok() };

    native_vector<expression_ref> exprs;
    exprs.reserve(o->count());
    bool literal{ meta.is_none() };
    for(auto d = o->fresh_seq(); d.is_some(); d = d.next_in_place())
    {
      auto res(analyze(d.first(), current_frame, expression_position::value, fn_ctx, true));
      if(res.is_err())
      {
        return res.expect_err();
      }
      res = apply_implicit_conversion(res.expect_ok(),
                                      cpp_util::untyped_object_ref_type(),
                                      macro_expansions);
      if(res.is_err())
      {
        return res.expect_err();
      }
      exprs.emplace_back(res.expect_ok());
      if(exprs.back()->kind != expression_kind::primitive_literal)
      {
        literal = false;
      }
    }

    if(literal)
    {
      /* Eval the literal to resolve exprs such as quotes. */
      auto const pre_eval_expr(
        jtl::make_ref<expr::vector>(position, current_frame, true, o, std::move(exprs), meta));
      auto const oref(evaluate::eval(pre_eval_expr));
      return jtl::make_ref<expr::primitive_literal>(position, current_frame, true, o, oref);
    }

    return jtl::make_ref<expr::vector>(position, current_frame, true, o, std::move(exprs), meta);
  }

  processor::expression_result
  processor::analyze_map(object_ref const o,
                         local_frame_ptr const current_frame,
                         expression_position const position,
                         jtl::option<expr::function_context_ref> const &fn_ctx,
                         bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };
    auto const meta_result{
      analyze_collection_meta(*this, runtime::meta(o), current_frame, fn_ctx)
    };
    if(meta_result.is_err())
    {
      return meta_result.expect_err();
    }
    auto const &meta{ meta_result.expect_ok() };

    /* TODO: Detect literal and act accordingly. */
    return visit_map_like(
      [&](auto const typed_o) -> processor::expression_result {
        native_vector<std::pair<expression_ref, expression_ref>> exprs;
        exprs.reserve(typed_o->data.size());

        for(auto const &kv : typed_o->data)
        {
          object_ref const first{ kv.first }, second{ kv.second };

          auto k_expr(analyze(first, current_frame, expression_position::value, fn_ctx, true));
          if(k_expr.is_err())
          {
            return k_expr.expect_err();
          }
          k_expr = apply_implicit_conversion(k_expr.expect_ok(),
                                             cpp_util::untyped_object_ref_type(),
                                             macro_expansions);
          if(k_expr.is_err())
          {
            return k_expr.expect_err();
          }

          auto v_expr(analyze(second, current_frame, expression_position::value, fn_ctx, true));
          if(v_expr.is_err())
          {
            return v_expr.expect_err();
          }
          v_expr = apply_implicit_conversion(v_expr.expect_ok(),
                                             cpp_util::untyped_object_ref_type(),
                                             macro_expansions);
          if(v_expr.is_err())
          {
            return v_expr.expect_err();
          }

          exprs.emplace_back(k_expr.expect_ok(), v_expr.expect_ok());
        }

        return jtl::make_ref<expr::map>(position, current_frame, true, o, std::move(exprs), meta);
      },
      o);
  }

  processor::expression_result
  processor::analyze_set(object_ref const o,
                         local_frame_ptr const current_frame,
                         expression_position const position,
                         jtl::option<expr::function_context_ref> const &fn_ctx,
                         bool const)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, o) };
    auto const meta_result{
      analyze_collection_meta(*this, runtime::meta(o), current_frame, fn_ctx)
    };
    if(meta_result.is_err())
    {
      return meta_result.expect_err();
    }
    auto const &meta{ meta_result.expect_ok() };

    return visit_set_like(
      [&](auto const typed_o) -> processor::expression_result {
        native_vector<expression_ref> exprs;
        exprs.reserve(typed_o->count());
        bool literal{ true };
        for(auto d{ typed_o->fresh_seq() }; d.is_some(); d = d.next_in_place())
        {
          auto res(analyze(d.first(), current_frame, expression_position::value, fn_ctx, true));
          if(res.is_err())
          {
            return res.expect_err();
          }
          res = apply_implicit_conversion(res.expect_ok(),
                                          cpp_util::untyped_object_ref_type(),
                                          macro_expansions);
          if(res.is_err())
          {
            return res.expect_err();
          }
          exprs.emplace_back(res.expect_ok());
          if(exprs.back()->kind != expression_kind::primitive_literal)
          {
            literal = false;
          }
        }

        if(literal)
        {
          /* Eval the literal to resolve exprs such as quotes. */
          auto const pre_eval_expr(
            jtl::make_ref<expr::set>(position, current_frame, true, o, std::move(exprs), meta));
          auto const constant(evaluate::eval(pre_eval_expr));

          return jtl::make_ref<expr::primitive_literal>(position, current_frame, true, o, constant);
        }

        return jtl::make_ref<expr::set>(position, current_frame, true, o, std::move(exprs), meta);
      },
      o);
  }

  processor::expression_result
  processor::analyze_call(runtime::obj::persistent_list_ref const o,
                          local_frame_ptr const current_frame,
                          expression_position const position,
                          jtl::option<expr::function_context_ref> const &fn_ctx,
                          bool const needs_box)
  {
    std::unique_ptr<util::scope_exit> pop_macro_expansions{};

    /* An empty list evaluates to a list, not a call. */
    auto const count(o->count());
    if(count == 0)
    {
      auto const meta_result{
        analyze_collection_meta(*this, o->get_meta(), current_frame, fn_ctx)
      };
      if(meta_result.is_err())
      {
        return meta_result.expect_err();
      }
      if(meta_result.expect_ok().is_some())
      {
        return jtl::make_ref<expr::list>(position,
                                         current_frame,
                                         needs_box,
                                         o,
                                         native_vector<expression_ref>{},
                                         meta_result.expect_ok());
      }
      return analyze_primitive_literal(o, current_frame, position, fn_ctx, needs_box);
    }

    auto const arg_count(count - 1);

    auto const first(o->data.first().unwrap());
    jtl::ptr<expression> source;
    bool needs_ret_box{ true };
    bool needs_arg_box{ true };

    /* TODO: If this is a recursive call, note that and skip the var lookup. */
    if(first.get_type() == runtime::object_type::symbol)
    {
      auto const sym(runtime::expect_object<runtime::obj::symbol>(first));
      auto const found_special(specials().find(sym));
      if(found_special != specials().end())
      {
        return (*this.*found_special->second)(o, current_frame, position, fn_ctx, needs_box);
      }

      pop_macro_expansions = push_macro_expansions(*this, o);

      auto sym_result(analyze_symbol(sym, current_frame, expression_position::call, fn_ctx, true));
      if(sym_result.is_err())
      {
        return sym_result;
      }

      source = sym_result.expect_ok();

      if(source->kind == expression_kind::cpp_type)
      {
        auto const type{ llvm::cast<expr::cpp_type>(source.data) };
        auto const value{ jtl::make_ref<expr::cpp_value>(
          position,
          current_frame,
          needs_box,
          o,
          sym,
          type->type,
          cppinterop::get_scope_from_type(type->type),
          expr::cpp_value::value_kind::constructor) };
        return analyze_cpp_call(o, value, current_frame, position, fn_ctx, needs_box);
      }

      if((source->kind >= expression_kind::cpp_value_min
          && source->kind <= expression_kind::cpp_value_max)
         || !cpp_util::is_any_object(cpp_util::expression_type(source.data)))
      {
        return analyze_cpp_call(o, source.data, current_frame, position, fn_ctx, needs_box);
      }

      if(source->kind != expression_kind::local_reference)
      {
        object_ref expanded{ o };
        jtl::ptr<error::base> expansion_error{};
        cpptrace::try_catch([&] { expanded = __rt_ctx->macroexpand(o); },
                            [&](std::exception const &e) {
                              expansion_error = error::analyze_macro_expansion_exception(
                                e,
                                cpptrace::raw_trace_from_current_exception(),
                                object_source(o),
                                latest_expansion(macro_expansions));
                            },
                            [&](object_ref const e) {
                              expansion_error = error::analyze_macro_expansion_exception(
                                e,
                                cpptrace::raw_trace_from_current_exception(),
                                object_source(o),
                                latest_expansion(macro_expansions));
                            },
                            [&](error_ref const e) {
                              expansion_error = error::analyze_macro_expansion_exception(
                                e,
                                cpptrace::raw_trace_from_current_exception(),
                                object_source(o),
                                latest_expansion(macro_expansions));
                            });
        if(expansion_error)
        {
          return expansion_error.as_ref();
        }

        if(expanded != o)
        {
          return analyze(expanded, current_frame, position, fn_ctx, needs_box);
        }
      }

      auto const var_deref(llvm::dyn_cast<expr::var_deref>(source.data));

      /* Some vars have meta which defines how calls to it can be inlined. This works similarly
       * to macro expansion in that there's just a function for us to call which gives us the
       * new form to analyze in place of this form. */
      if(var_deref)
      {
        auto const inline_arities(
          runtime::get(var_deref->var->get_meta(),
                       __rt_ctx->intern_keyword("", "inline-arities", true).expect_ok()));

        if(inline_arities.is_nil() || runtime::contains(inline_arities, make_box(arg_count)))
        {
          auto const inline_fn(
            runtime::get(var_deref->var->get_meta(),
                         __rt_ctx->intern_keyword("", "inline", true).expect_ok()));
          if(inline_fn.is_some())
          {
            /* Forward metadata from the original call to the inline result. This allows us
             * to keep source info for inline calls sanely. */
            auto expanded{ apply_to(inline_fn, o->next()) };
            /* The inline fn may have attached its own meta to the result, so we merge rather
             * than replace. The call's meta wins on conflicts, so source info stays accurate. */
            expanded = runtime::with_meta_graceful(
              expanded,
              runtime::merge(runtime::meta(expanded), runtime::meta(o)));
            return analyze(expanded, current_frame, position, fn_ctx, needs_box);
          }
        }
      }
    }
    /* If we're calling a keyword with one or two params, just change the call to an inlined
     * `get` instead. */
    else if(first.get_type() == runtime::object_type::keyword && count <= 3)
    {
      return analyze(cons(make_box<obj::symbol>("cpp/jank.runtime.get"),
                          cons(o->next().first(), cons(first, o->next().next()))),
                     current_frame,
                     position,
                     fn_ctx,
                     needs_box);
    }
    else
    {
      pop_macro_expansions = push_macro_expansions(*this, o);

      auto const callable_expr(
        analyze(first, current_frame, expression_position::call, fn_ctx, needs_box));
      if(callable_expr.is_err())
      {
        return callable_expr;
      }
      source = callable_expr.expect_ok();

      if(source->kind == expression_kind::cpp_type)
      {
        auto const type{ llvm::cast<expr::cpp_type>(source.data) };
        auto const value{ jtl::make_ref<expr::cpp_value>(
          position,
          current_frame,
          needs_box,
          o,
          try_object<obj::symbol>(runtime::first(first)),
          type->type,
          cppinterop::get_scope_from_type(type->type),
          expr::cpp_value::value_kind::constructor) };
        return analyze_cpp_call(o, value, current_frame, position, fn_ctx, needs_box);
      }

      if(!cpp_util::is_any_object(cpp_util::expression_type(source.data)))
      {
        return analyze_cpp_call(o, source.data, current_frame, position, fn_ctx, needs_box);
      }
    }

    native_vector<expression_ref> arg_exprs;
    arg_exprs.reserve(std::min(arg_count, runtime::max_params + 1));

    auto it(o->data.rest());
    for(usize i{}; i < runtime::max_params && i < arg_count; ++i, it = it.rest())
    {
      auto arg_expr(analyze(it.first().unwrap(),
                            current_frame,
                            expression_position::value,
                            fn_ctx,
                            needs_arg_box));
      if(arg_expr.is_err())
      {
        return arg_expr.expect_err()->add_usage(read::parse::reparse_nth(o, i + 1));
      }
      arg_expr = apply_implicit_conversion(arg_expr.expect_ok(),
                                           cpp_util::untyped_object_ref_type(),
                                           macro_expansions);
      if(arg_expr.is_err())
      {
        return arg_expr;
      }
      arg_exprs.emplace_back(arg_expr.expect_ok());
    }

    /* If we have more args than a fn allows, we need to pack all of the extras
     * into a single list and tack that on at the end. So, if max_params is 10, and
     * we pass 15 args, we'll pass 10 normally and then we'll have a special 11th
     * arg which is a list containing the 5 remaining params. We rely on the object's
     * call function to do the hard work of packing that in the shape the function
     * actually wants, based on its highest fixed arity flag. */
    if(runtime::max_params < arg_count)
    {
      native_vector<expression_ref> packed_arg_exprs;
      for(usize i{ runtime::max_params }; i < arg_count; ++i, it = it.rest())
      {
        auto const arg_expr(analyze(it.first().unwrap(),
                                    current_frame,
                                    expression_position::value,
                                    fn_ctx,
                                    needs_arg_box));
        if(arg_expr.is_err())
        {
          return arg_expr;
        }

        /* Everything we pack into a list needs to be boxed. */
        auto converted_arg{ apply_implicit_conversion(arg_expr.expect_ok(),
                                                      cpp_util::untyped_object_ref_type(),
                                                      macro_expansions) };
        if(converted_arg.is_err())
        {
          return converted_arg;
        }
        packed_arg_exprs.emplace_back(converted_arg.expect_ok());
      }
      arg_exprs.emplace_back(jtl::make_ref<expr::list>(expression_position::value,
                                                       current_frame,
                                                       needs_arg_box,
                                                       o,
                                                       std::move(packed_arg_exprs),
                                                       jtl::option<expression_ref>{}));
    }

    auto const recursion_ref(llvm::dyn_cast<expr::recursion_reference>(source.data));
    if(recursion_ref)
    {
      return jtl::make_ref<expr::named_recursion>(
        position,
        current_frame,
        needs_ret_box,
        o,
        std::move(*recursion_ref),
        make_box<runtime::obj::persistent_list>(o->data.rest()),
        std::move(arg_exprs));
    }
    else
    {
      return jtl::make_ref<expr::call>(position,
                                       current_frame,
                                       needs_ret_box,
                                       source.as_ref(),
                                       std::move(arg_exprs),
                                       o);
    }
  }

  static processor::expression_result
  build_cpp_value(runtime::obj::symbol_ref const sym,
                  jtl::ptr<void> const scope,
                  bool const is_ctor,
                  local_frame_ptr const current_frame,
                  expression_position const position,
                  bool const needs_box,
                  native_vector<runtime::object_ref> const &macro_expansions)
  {
    if(cppinterop::is_namespace(scope))
    {
      return error::analyze_invalid_cpp_symbol("A C++ namespace cannot be taken by value.",
                                               object_source(sym),
                                               latest_expansion(macro_expansions));
    }

    if(cppinterop::is_templated_function(scope))
    {
      if(is_ctor)
      {
        return jtl::make_ref<expr::cpp_value>(position,
                                              current_frame,
                                              needs_box,
                                              sym,
                                              cppinterop::get_function_return_type(scope),
                                              scope,
                                              expr::cpp_value::value_kind::constructor);
      }

      return jtl::make_ref<expr::cpp_value>(position,
                                            current_frame,
                                            needs_box,
                                            sym,
                                            cppinterop::get_type_from_scope(scope),
                                            scope,
                                            expr::cpp_value::value_kind::function);
    }

    auto resolved_scope{ scope };
    if(cppinterop::is_class_template(scope) && (is_ctor || position == expression_position::call))
    {
      auto const instantiated_scope{ cpp_util::instantiate(scope, {}) };
      if(instantiated_scope.is_err())
      {
        return error::analyze_invalid_cpp_constructor_call(
          util::format("`{}` cannot be constructed because it is missing the necessary "
                       "template parameters.",
                       cpp_util::get_qualified_name(scope)),
          object_source(sym),
          latest_expansion(macro_expansions));
      }
      resolved_scope = instantiated_scope.expect_ok();
    }

    auto type{ cppinterop::get_type_from_scope(resolved_scope) };

    /* Primitive types through an alias use a scope which needs to be resolved before
     * we can figure out that we're working with a primitive type. */
    if(cpp_util::is_primitive(cppinterop::get_canonical_type(type)) && is_ctor)
    {
      return jtl::make_ref<expr::cpp_value>(position,
                                            current_frame,
                                            needs_box,
                                            sym,
                                            type,
                                            scope,
                                            expr::cpp_value::value_kind::constructor);
    }

    if(cppinterop::is_class(resolved_scope)
       || cppinterop::is_template_specialization(resolved_scope)
       || ((position == expression_position::type || position == expression_position::call)
           && cppinterop::is_enum_type(type) && !cppinterop::is_enum_constant(scope)))
    {
      if(is_ctor)
      {
        return jtl::make_ref<expr::cpp_value>(position,
                                              current_frame,
                                              needs_box,
                                              sym,
                                              type,
                                              resolved_scope,
                                              expr::cpp_value::value_kind::constructor);
      }

      return jtl::make_ref<expr::cpp_type>(position, current_frame, needs_box, sym, type);
    }

    if(cppinterop::is_class_template(resolved_scope) && is_ctor)
    {
      /* TODO: Specify what's missing, where the template is defined, etc. */
      return error::analyze_invalid_cpp_constructor_call(
        util::format("`{}` cannot be constructed because it's missing the necessary type "
                     "parameters. You may want 'cpp/value' in order to specify them.",
                     cpp_util::get_qualified_name(scope)),
        object_source(sym),
        latest_expansion(macro_expansions));
    }

    /* We're not a type, but we have a . suffix, so this is an error. */
    if(is_ctor)
    {
      return error::analyze_invalid_cpp_symbol(
        util::format("The '.' suffix for constructors may only be used on types. In this case, "
                     "`{}` is a value of type `{}`.",
                     cpp_util::get_qualified_name(scope),
                     cpp_util::get_qualified_type_name(type)),
        object_source(sym),
        latest_expansion(macro_expansions));
    }

    jtl::option<expr::cpp_value::value_kind> vk;
    if(cppinterop::is_variable(scope))
    {
      vk = expr::cpp_value::value_kind::variable;
      if(!cppinterop::is_pointer_type(type))
      {
        type = cppinterop::get_lvalue_reference_type(type);
      }
    }
    else if(cppinterop::is_enum_constant(scope))
    {
      vk = expr::cpp_value::value_kind::enum_constant;
      type = cppinterop::get_non_reference_type(type);
    }
    else if(cppinterop::is_function(scope))
    {
      vk = expr::cpp_value::value_kind::function;
    }

    if(vk.is_some())
    {
      return jtl::make_ref<expr::cpp_value>(position,
                                            current_frame,
                                            needs_box,
                                            sym,
                                            type,
                                            scope,
                                            vk.unwrap());
    }

    if(position == expression_position::type || position == expression_position::call)
    {
      return jtl::make_ref<expr::cpp_type>(position, current_frame, needs_box, sym, type);
    }

    return error::analyze_invalid_cpp_value(
      "This value could not be resolved to something jank can use.",
      /* TODO: Source of original string value. */
      object_source(sym),
      /* TODO: Add usage, which requires original list. */
      latest_expansion(macro_expansions));
  }

  processor::expression_result
  processor::analyze_cpp_symbol(obj::symbol_ref const sym,
                                local_frame_ptr const current_frame,
                                expression_position const position,
                                jtl::option<expr::function_context_ref> const &,
                                bool const needs_box)
  {
    auto const pop_macro_expansions{ push_macro_expansions(*this, sym) };

    /* TODO: Error if sym ends in . and we're not in a cpp call. */

    bool is_ctor{};
    auto name{ sym->name };
    if(name.ends_with('.'))
    {
      is_ctor = true;
      name = name.substr(0, name.size() - 1);
    }

    if(name.ends_with('.') || name.contains(".."))
    {
      return error::analyze_invalid_cpp_symbol("Name must not contain consecutive '.' dots. Each "
                                               "'.' corresponds with a '::' in C++.",
                                               object_source(sym),
                                               latest_expansion(macro_expansions));
    }

    if(name == "nullptr")
    {
      static auto const scope_res{ cpp_util::resolve_scope("std.nullptr_t") };
      auto const scope{ cppinterop::get_underlying_scope(scope_res.expect_ok()) };
      auto const type{ cppinterop::get_type_from_scope(scope) };
      return jtl::make_ref<expr::cpp_value>(position,
                                            current_frame,
                                            needs_box,
                                            sym,
                                            type,
                                            scope,
                                            expr::cpp_value::value_kind::null);
    }
    else if(name == "true" || name == "false")
    {
      static auto const type{ cppinterop::get_type("bool") };
      auto const kind{ (name == "true") ? expr::cpp_value::value_kind::bool_true
                                        : expr::cpp_value::value_kind::bool_false };
      return jtl::make_ref<expr::cpp_value>(position,
                                            current_frame,
                                            needs_box,
                                            sym,
                                            type,
                                            nullptr,
                                            kind);
    }

    auto const op{ cpp_util::match_operator(name) };
    if(op.is_some())
    {
      if(position != expression_position::call)
      {
        return error::analyze_invalid_cpp_position(sym->to_string(),
                                                   object_source(sym),
                                                   latest_expansion(macro_expansions));
      }

      return jtl::make_ref<expr::cpp_value>(position,
                                            current_frame,
                                            needs_box,
                                            sym,
                                            nullptr,
                                            nullptr,
                                            expr::cpp_value::value_kind::operator_call);
    }

    if(name.starts_with(".-"))
    {
      if(position != expression_position::call)
      {
        return error::analyze_invalid_cpp_position(sym->to_string(),
                                                   object_source(sym),
                                                   latest_expansion(macro_expansions));
      }

      return jtl::make_ref<expr::cpp_value>(position,
                                            current_frame,
                                            needs_box,
                                            sym,
                                            nullptr,
                                            nullptr,
                                            expr::cpp_value::value_kind::member_access);
    }
    else if(name.starts_with('.'))
    {
      if(position != expression_position::call)
      {
        return error::analyze_invalid_cpp_position(sym->to_string(),
                                                   object_source(sym),
                                                   latest_expansion(macro_expansions));
      }

      return jtl::make_ref<expr::cpp_value>(position,
                                            current_frame,
                                            needs_box,
                                            sym,
                                            nullptr,
                                            nullptr,
                                            expr::cpp_value::value_kind::member_call);
    }

    if(name == "void")
    {
      auto const type{ cppinterop::get_void_type() };
      return jtl::make_ref<expr::cpp_type>(position, current_frame, needs_box, sym, type);
    }

    auto const global_type{ cpp_util::resolve_type(name) };

    /* Find a primitive type first. Then we know it's a cpp_type expression. */
    if(global_type && cpp_util::is_primitive(global_type))
    {
      if(is_ctor)
      {
        return jtl::make_ref<expr::cpp_value>(position,
                                              current_frame,
                                              needs_box,
                                              sym,
                                              global_type,
                                              nullptr,
                                              expr::cpp_value::value_kind::constructor);
      }

      if(position != expression_position::type && position != expression_position::call)
      {
        return error::analyze_invalid_cpp_type_position(object_source(sym),
                                                        latest_expansion(macro_expansions));
      }

      return jtl::make_ref<expr::cpp_type>(position, current_frame, needs_box, sym, global_type);
    }

    auto const scope_res{ cpp_util::resolve_scope(name) };
    if(scope_res.is_err())
    {
      /* If we fail to resolve a symbol, it could be that it's a C preprocessor define. Normal
       * Clang resolution only works with Clang Decls (variables, classes, enums, etc). This
       * entirely skips past the preprocessor. Just in case, since we failed to find it as
       * as Decl, let's try to sent it through the preprocessor for full parsing and see if
       * that works.
       *
       * We silence the diagnostics for this because it'll likely fail for any invalid symbols
       * anyway. */
      auto const finally{ runtime::__rt_ctx->jit_prc.push_diagnostics_consumer(
        new clang::IgnoringDiagConsumer{}) };

      auto const literal_value{ cpp_util::resolve_literal_value(name) };
      if(literal_value.is_ok())
      {
        auto const &result{ literal_value.expect_ok() };
        auto const source{ jtl::make_ref<expr::cpp_value>(
          expression_position::value,
          current_frame,
          needs_box,
          sym,
          cppinterop::get_type_from_scope(result.fn_scope),
          result.fn_scope,
          expr::cpp_value::value_kind::function) };
        auto const res{ build_cpp_call(source,
                                       {},
                                       {},
                                       {},
                                       current_frame,
                                       position,
                                       needs_box,
                                       sym,
                                       macro_expansions) };
        if(res.is_ok())
        {
          llvm::cast<expr::cpp_call>(res.expect_ok().data)->function_code = result.function_code;
        }
        return res;
      }

      return error::analyze_unresolved_cpp_symbol(scope_res.expect_err(),
                                                  object_source(sym),
                                                  latest_expansion(macro_expansions));
    }

    /* The scope could represent either a type or a value, if it's valid. However, it's
     * possible that it represents a whole bunch of other things that we need to filter
     * out. */
    auto const scope{ cppinterop::get_underlying_scope(scope_res.expect_ok()) };

    return build_cpp_value(sym,
                           scope,
                           is_ctor,
                           current_frame,
                           position,
                           needs_box,
                           macro_expansions);
  }

  processor::expression_result
  processor::analyze_cpp_call(obj::persistent_list_ref const o,
                              expression_ref const source,
                              local_frame_ptr const current_frame,
                              expression_position const position,
                              jtl::option<expr::function_context_ref> const &fn_ctx,
                              bool const needs_box)
  {
    if(source->kind == expression_kind::cpp_value)
    {
      auto const value{ llvm::cast<expr::cpp_value>(source.data) };
      if(value->val_kind == expr::cpp_value::value_kind::member_access)
      {
        return analyze_cpp_member_access(o, value, current_frame, position, fn_ctx, needs_box);
      }
    }

    auto it{ o->data.rest() };
    auto const arg_count{ it.size() };
    native_vector<expression_ref> arg_exprs;
    std::vector<cppinterop::clang_type> arg_types;
    std::vector<cppinterop::clang_decl> arg_scopes;
    for(usize i{}; i < arg_count; ++i, it = it.rest())
    {
      auto arg_expr{
        analyze(it.first().unwrap(), current_frame, expression_position::value, fn_ctx, true)
      };
      if(arg_expr.is_err())
      {
        return arg_expr;
      }
      arg_exprs.emplace_back(arg_expr.expect_ok());
      arg_types.emplace_back(cpp_util::expression_type(arg_exprs.back()));

      auto const scope{ cpp_util::expression_scope(arg_exprs.back()) };
      arg_scopes.emplace_back(scope);
    }

    auto const direct_call{ source->kind == expression_kind::cpp_value
                            && llvm::cast<expr::cpp_value>(source.data)->val_kind
                              != expr::cpp_value::value_kind::variable };
    if(direct_call)
    {
      auto const value{ llvm::cast<expr::cpp_value>(source.data) };
      auto const source_type{ cpp_util::expression_type(source) };
      if(source_type && cppinterop::is_pointer_to_member_type(source_type))
      {
        return build_indirect_cpp_call(o,
                                       source,
                                       jtl::move(arg_exprs),
                                       jtl::move(arg_types),
                                       jtl::move(arg_scopes),
                                       current_frame,
                                       position,
                                       needs_box,
                                       macro_expansions);
      }
      return build_cpp_call(value,
                            jtl::move(arg_exprs),
                            jtl::move(arg_types),
                            jtl::move(arg_scopes),
                            current_frame,
                            position,
                            needs_box,
                            o,
                            macro_expansions);
    }
    else
    {
      return build_indirect_cpp_call(o,
                                     source,
                                     jtl::move(arg_exprs),
                                     jtl::move(arg_types),
                                     jtl::move(arg_scopes),
                                     current_frame,
                                     position,
                                     needs_box,
                                     macro_expansions);
    }
  }

  processor::expression_result
  processor::analyze_cpp_raw(obj::persistent_list_ref const l,
                             local_frame_ptr const current_frame,
                             expression_position const position,
                             jtl::option<expr::function_context_ref> const &fn_ctx,
                             bool const needs_box)
  {
    auto const count(l->count());
    if(count < 2)
    {
      return error::analyze_invalid_cpp_raw(
               "This call to 'cpp/raw' is missing the value string literal of C++ code.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    else if(2 < count)
    {
      return error::analyze_invalid_cpp_raw(
               "A call to 'cpp/raw' must take a string literal of C++ code and nothing else.",
               object_source(l->next().next().first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 2));
    }

    auto const string_obj(l->data.rest().first().unwrap());
    auto const string_expr_res(
      analyze(string_obj, current_frame, expression_position::value, fn_ctx, false));
    if(string_expr_res.is_err())
    {
      return string_expr_res.expect_err();
    }
    auto const string_expr{ string_expr_res.expect_ok() };

    if(string_expr->kind != expression_kind::cpp_literal)
    {
      return error::analyze_invalid_cpp_raw(
               "The first and only argument to 'cpp/raw' must be a string of C++ code.",
               object_source(string_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 1));
    }
    auto const obj{ llvm::cast<expr::cpp_literal>(string_expr.data)->data };
    if(obj.get_type() != runtime::object_type::persistent_string)
    {
      return error::analyze_invalid_cpp_raw(
               "The first and only argument to 'cpp/raw' must be a string of C++ code.",
               object_source(string_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 1));
    }

    auto const raw_string{ expect_object<runtime::obj::persistent_string>(obj)->data };

    auto const source{ object_source(l) };
    auto const has_source{ source != read::source::unknown() };

    /* We wrap all cpp/raw strings in unique preprocessor guards because jank currently does
     * codegen twice when compiling and this can lead to ODR violations. */
    auto const content_hash{ std::hash<jtl::immutable_string>{}(raw_string) };
    auto const guard_name{ util::format("JANK_CPP_RAW_{}", content_hash) };
    auto const guarded_code{ util::format(
      "#ifndef {}\n"
      "#define {}\n"
      "\n"
      "{}\n"
      "{}\n"
      "#endif\n",
      guard_name,
      guard_name,
      (has_source ? util::format("#line {} \"{}\"", source.start.line, util::escape(source.file))
                  : ""),
      raw_string) };

    return jtl::make_ref<expr::cpp_raw>(position, current_frame, needs_box, l, guarded_code);
  }

  processor::expression_result
  processor::analyze_cpp_type(obj::persistent_list_ref const l,
                              local_frame_ptr const current_frame,
                              expression_position const,
                              jtl::option<expr::function_context_ref> const &fn_ctx,
                              bool const needs_box)
  {
    if(l->count() != 2)
    {
      return error::analyze_invalid_cpp_type(
        util::format("Exactly 1 argument is expected for 'cpp/type', but {} were provided.",
                     l->count() - 1),
        object_source(l),
        latest_expansion(macro_expansions));
    }

    auto const type_res{ analyze_type(l, current_frame, fn_ctx) };
    if(type_res.is_err())
    {
      return type_res.expect_err();
    }

    return jtl::make_ref<expr::cpp_type>(expression_position::type,
                                         current_frame,
                                         needs_box,
                                         try_object<obj::symbol>(l->first()),
                                         type_res.expect_ok());
  }

  processor::expression_result
  processor::analyze_cpp_cast(obj::persistent_list_ref const l,
                              local_frame_ptr const current_frame,
                              expression_position const position,
                              jtl::option<expr::function_context_ref> const &fn_ctx,
                              bool const needs_box)
  {
    auto const count(l->count());
    if(count < 2)
    {
      return error::analyze_invalid_cpp_cast(
               "This call to 'cpp/cast' is missing a C++ type and a value as arguments.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_fallback_usage(read::parse::reparse_nth(l, 0));
    }
    else if(count < 3)
    {
      return error::analyze_invalid_cpp_cast(
               "This call to 'cpp/cast' is missing a value to cast as an argument.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_fallback_usage(read::parse::reparse_nth(l, 0));
    }
    else if(3 < count)
    {
      return error::analyze_invalid_cpp_cast("A call to 'cpp/cast' must only have a C++ type and a "
                                             "value as arguments and nothing else.",
                                             object_source(l->next().first()),
                                             error::note{
                                               "This form and all after it are unexpected.",
                                               object_source(l->next().next().next().first()),
                                             },
                                             latest_expansion(macro_expansions))
        ->add_fallback_usage(read::parse::reparse_nth(l, 0));
    }

    auto const type_obj(l->data.rest().first().unwrap());
    auto const type_expr_res(analyze_type(type_obj, current_frame, fn_ctx));
    if(type_expr_res.is_err())
    {
      return type_expr_res.expect_err()->add_fallback_usage(read::parse::reparse_nth(l, 1));
    }

    auto const type{ type_expr_res.expect_ok() };
    auto const value_obj(l->data.rest().rest().first().unwrap());
    auto const value_expr_res(
      analyze(value_obj, current_frame, expression_position::value, fn_ctx, false));
    if(value_expr_res.is_err())
    {
      return value_expr_res.expect_err();
    }

    auto const value_expr{ value_expr_res.expect_ok() };
    auto const value_type{ cpp_util::expression_type(value_expr) };
    auto const nullptr_to_array{ cpp_util::is_nullptr(value_type)
                                 && cppinterop::is_array_type(type) };
    auto const cast_type{ nullptr_to_array
                            ? cppinterop::get_pointer_type(cppinterop::get_array_element_type(type))
                            : type };
    if(cppinterop::get_canonical_type(cast_type) == cppinterop::get_canonical_type(value_type))
    {
      return value_expr;
    }
    else if(nullptr_to_array || cpp_util::is_constructible(cast_type, value_type)
            || cppinterop::is_implicitly_convertible(value_type, cast_type)
            || cpp_util::is_pointer_to_void_conversion(value_type, cast_type))
    {
      auto const cpp_value{ jtl::make_ref<expr::cpp_value>(
        position,
        current_frame,
        needs_box,
        l,
        /* TODO: We don't want to be limited to symbols. */
        runtime::try_object<obj::symbol>(l->first()),
        cast_type,
        cppinterop::get_scope_from_type(cast_type),
        expr::cpp_value::value_kind::constructor) };

      /* Since we're reusing analyze_cpp_call, we need to rebuild our list a bit. We
       * want to remove the cpp/cast and the type and then add back in a new head. Since
       * cpp_call takes in a cpp_value, it doesn't look at the head, but it needs to be there. */
      auto const call_l{ make_box(l->data.rest().rest().conj({})) };
      return analyze_cpp_call(call_l, cpp_value, current_frame, position, fn_ctx, needs_box);
    }

    if((cpp_util::is_typed_object_ref(type) && cpp_util::is_untyped_object(value_type))
       || (cpp_util::is_any_object(value_type) && cpp_util::is_trait_convertible(type)))
    {
      return jtl::make_ref<expr::cpp_conversion>(position,
                                                 current_frame,
                                                 needs_box,
                                                 l,
                                                 type,
                                                 type,
                                                 conversion_policy::from_object,
                                                 value_expr);
    }

    if(cpp_util::is_any_object(type) && cpp_util::is_trait_convertible(value_type))
    {
      return jtl::make_ref<expr::cpp_conversion>(position,
                                                 current_frame,
                                                 needs_box,
                                                 l,
                                                 type,
                                                 value_type,
                                                 conversion_policy::into_object,
                                                 value_expr);
    }

    return error::analyze_invalid_cpp_cast(
             util::format(
               "Invalid cast from `{}` to `{}`. This is impossible considering both constructors "
               "and any specializations of 'jank::runtime::convert'.",
               cpp_util::get_qualified_type_name(value_type),
               cpp_util::get_qualified_type_name(type)),
             object_source(l->next().next().first()),
             latest_expansion(macro_expansions))
      ->add_fallback_usage(read::parse::reparse_nth(l, 2));
  }

  processor::expression_result
  processor::analyze_cpp_unsafe_cast(obj::persistent_list_ref const l,
                                     local_frame_ptr const current_frame,
                                     expression_position const position,
                                     jtl::option<expr::function_context_ref> const &fn_ctx,
                                     bool const needs_box)
  {
    auto const count(l->count());
    if(count < 2)
    {
      return error::analyze_invalid_cpp_unsafe_cast(
               "This call to 'cpp/unsafe-cast' is missing its C++ type and value arguments.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_fallback_usage(read::parse::reparse_nth(l, 0));
    }
    else if(count < 3)
    {
      return error::analyze_invalid_cpp_unsafe_cast(
               "This call to 'cpp/unsafe-cast' is missing its value argument.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_fallback_usage(read::parse::reparse_nth(l, 0));
    }
    else if(3 < count)
    {
      return error::analyze_invalid_cpp_unsafe_cast(
               "A call to 'cpp/unsafe-cast' must only have a C++ type and a "
               "value as arguments and nothing else.",
               object_source(l->next().first()),
               /* TODO: Reparse for the note. */
               error::note{
                 "This form and all after it are unexpected.",
                 object_source(l->next().next().next().first()),
               },
               latest_expansion(macro_expansions))
        ->add_fallback_usage(read::parse::reparse_nth(l, 0));
    }

    auto const type_obj(l->data.rest().first().unwrap());
    auto const type_expr_res(analyze_type(type_obj, current_frame, fn_ctx));
    if(type_expr_res.is_err())
    {
      return type_expr_res.expect_err()->add_fallback_usage(read::parse::reparse_nth(l, 1));
    }

    auto const type{ type_expr_res.expect_ok() };
    auto const value_obj(l->data.rest().rest().first().unwrap());
    auto const value_expr_res(
      analyze(value_obj, current_frame, expression_position::value, fn_ctx, false));
    if(value_expr_res.is_err())
    {
      return value_expr_res.expect_err();
    }

    auto const value_expr{ value_expr_res.expect_ok() };
    auto const value_type{ cpp_util::expression_type(value_expr) };
    auto const nullptr_to_array{ cpp_util::is_nullptr(value_type)
                                 && cppinterop::is_array_type(type) };
    auto const cast_type{ nullptr_to_array
                            ? cppinterop::get_pointer_type(cppinterop::get_array_element_type(type))
                            : type };
    if(cppinterop::get_canonical_type(cast_type) == cppinterop::get_canonical_type(value_type))
    {
      return value_expr;
    }
    /* TODO: Share this with cpp/cast more cleanly? */
    else if(cpp_util::is_constructible(cast_type, value_type))
    {
      auto const cpp_value{ jtl::make_ref<expr::cpp_value>(
        position,
        current_frame,
        needs_box,
        runtime::try_object<obj::symbol>(l->first()),
        cast_type,
        cppinterop::get_scope_from_type(cast_type),
        expr::cpp_value::value_kind::constructor) };

      /* Since we're reusing analyze_cpp_call, we need to rebuild our list a bit. We
       * want to remove the cpp/cast and the type and then add back in a new head. Since
       * cpp_call takes in a cpp_value, it doesn't look at the head, but it needs to be there. */
      auto const call_l{ make_box(l->data.rest().rest().conj({})) };
      return analyze_cpp_call(call_l, cpp_value, current_frame, position, fn_ctx, needs_box);
    }
    else if(nullptr_to_array || cppinterop::is_c_style_convertible(value_type, cast_type))
    {
      return jtl::make_ref<expr::cpp_unsafe_cast>(position,
                                                  current_frame,
                                                  needs_box,
                                                  l,
                                                  cast_type,
                                                  value_expr);
    }

    return error::analyze_invalid_cpp_unsafe_cast(
             util::format("Invalid unsafe-cast from `{}` to `{}`.",
                          cpp_util::get_qualified_type_name(value_type),
                          cpp_util::get_qualified_type_name(type)),
             object_source(l->next().next().first()),
             latest_expansion(macro_expansions))
      ->add_fallback_usage(read::parse::reparse_nth(l, 2));
  }

  processor::expression_result
  processor::analyze_cpp_box(obj::persistent_list_ref const l,
                             local_frame_ptr const current_frame,
                             expression_position const position,
                             jtl::option<expr::function_context_ref> const &fn_ctx,
                             bool const needs_box)
  {
    auto const count(l->count());
    if(count < 2)
    {
      return error::analyze_invalid_cpp_box(
               "This call to 'cpp/box' is missing a C++ pointer value.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    else if(2 < count)
    {
      return error::analyze_invalid_cpp_box("A call to 'cpp/box' must only have a C++ pointer "
                                            "value as argument and nothing else.",
                                            object_source(l->next().next().first()),
                                            latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 2));
    }


    auto const value_obj(l->data.rest().first().unwrap());
    auto const value_expr_res(
      analyze(value_obj, current_frame, expression_position::value, fn_ctx, false));
    if(value_expr_res.is_err())
    {
      return value_expr_res.expect_err();
    }

    auto const value_expr{ value_expr_res.expect_ok() };
    auto const value_type{ cppinterop::get_non_reference_type(
      cpp_util::expression_type(value_expr)) };
    if(!cppinterop::is_pointer_type(value_type))
    {
      return error::analyze_invalid_cpp_box(
               util::format(
                 "Unable to create an opaque box from `{}`, since it's not a raw pointer type."
                 " In most cases, wrapping the value in a 'cpp/&' will work, but be mindful of "
                 "its lifetime.",
                 cpp_util::get_qualified_type_name(value_type)),
               object_source(value_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 1));
    }
    else if(cpp_util::is_any_object(value_type))
    {
      return error::analyze_invalid_cpp_box(
               util::format(
                 "Unable to create an opaque box from `{}`, since it's already a boxed jank object."
                 " Opaque boxes are meant to be for native raw pointers only.",
                 cpp_util::get_qualified_type_name(value_type)),
               object_source(value_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 1));
    }

    return jtl::make_ref<expr::cpp_box>(position,
                                        current_frame,
                                        needs_box,
                                        l,
                                        value_expr,
                                        object_source(l->first()));
  }

  processor::expression_result
  processor::analyze_cpp_unbox(obj::persistent_list_ref const l,
                               local_frame_ptr const current_frame,
                               expression_position const position,
                               jtl::option<expr::function_context_ref> const &fn_ctx,
                               bool const needs_box)
  {
    auto const count(l->count());
    if(count < 2)
    {
      return error::analyze_invalid_cpp_unbox(
               "This call to 'cpp/unbox' is missing a C++ type and a value as arguments.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    else if(count < 3)
    {
      return error::analyze_invalid_cpp_unbox(
               "This call to 'cpp/unbox' is missing a value to unbox as an argument.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    else if(3 < count)
    {
      return error::analyze_invalid_cpp_unbox(
               "A call to 'cpp/unbox' must only have a C++ type and a "
               "value as arguments and nothing else.",
               object_source(l->next().next().next().first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 3));
    }

    auto const type_obj(l->data.rest().first().unwrap());
    auto const type_expr_res(analyze_type(type_obj, current_frame, fn_ctx));
    if(type_expr_res.is_err())
    {
      return type_expr_res.expect_err()->add_usage(read::parse::reparse_nth(l, 1));
    }

    auto const type{ type_expr_res.expect_ok() };
    auto const value_obj(l->data.rest().rest().first().unwrap());
    auto const value_expr_res(
      analyze(value_obj, current_frame, expression_position::value, fn_ctx, false));
    if(value_expr_res.is_err())
    {
      return value_expr_res.expect_err();
    }

    auto const value_expr{ value_expr_res.expect_ok() };
    if(!cppinterop::is_pointer_type(type))
    {
      return error::analyze_invalid_cpp_unbox(
               util::format(
                 "Unable to unbox to `{}`, since it's not a raw pointer type."
                 " The type specified here should be the exact type of the value originally "
                 "passed to 'cpp/box'.",
                 cpp_util::get_qualified_type_name(type)),
               object_source(type_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 1));
    }

    auto const value_type{ cpp_util::expression_type(value_expr) };
    if(!cpp_util::is_any_object(value_type))
    {
      return error::analyze_invalid_cpp_unbox(
               util::format("Unable to unbox value of type `{}`, since it's not a jank object type."
                            " You can only unbox the same object you get back from 'cpp/box'.",
                            cpp_util::get_qualified_type_name(value_type)),
               object_source(value_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 2));
    }

    return jtl::make_ref<expr::cpp_unbox>(position,
                                          current_frame,
                                          needs_box,
                                          l,
                                          type,
                                          value_expr,
                                          object_source(l->first()));
  }

  processor::expression_result
  processor::analyze_cpp_new(obj::persistent_list_ref const l,
                             local_frame_ptr const current_frame,
                             expression_position const position,
                             jtl::option<expr::function_context_ref> const &fn_ctx,
                             bool const needs_box)
  {
    auto const count(l->count());
    if(count < 2)
    {
      return error::analyze_invalid_cpp_new("The `cpp/new` form is missing the type to allocate.",
                                            object_source(l->first()),
                                            latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }

    auto const type_obj(l->data.rest().first().unwrap());
    auto const type_expr_res(analyze_type(type_obj, current_frame, fn_ctx));
    if(type_expr_res.is_err())
    {
      return type_expr_res.expect_err()->add_usage(read::parse::reparse_nth(l, 1));
    }

    auto const type{ type_expr_res.expect_ok() };
    auto const cpp_value_expr{ jtl::make_ref<expr::cpp_value>(
      position,
      current_frame,
      needs_box,
      try_object<obj::symbol>(l->data.first().unwrap()),
      type,
      cppinterop::get_scope_from_type(type),
      expr::cpp_value::value_kind::constructor) };

    /* We build a normal ctor call, then just wrap that in a cpp_new expr. During codegen,
     * the cpp_new expr will allow us to allocate memory from the GC first, then initialize it with
     * the normal call. */
    auto const value_expr_res(analyze_cpp_call(make_box(l->data.rest()),
                                               cpp_value_expr,
                                               current_frame,
                                               position,
                                               fn_ctx,
                                               false));
    if(value_expr_res.is_err())
    {
      return value_expr_res.expect_err();
    }

    return jtl::make_ref<expr::cpp_new>(position,
                                        current_frame,
                                        needs_box,
                                        l,
                                        type,
                                        value_expr_res.expect_ok());
  }

  processor::expression_result
  processor::analyze_cpp_delete(obj::persistent_list_ref const l,
                                local_frame_ptr const current_frame,
                                expression_position const position,
                                jtl::option<expr::function_context_ref> const &fn_ctx,
                                bool const needs_box)
  {
    auto const count(l->count());
    if(count < 2)
    {
      return error::analyze_invalid_cpp_delete(
               "The `cpp/delete` form is missing the value to delete.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    else if(2 < count)
    {
      return error::analyze_invalid_cpp_delete(
               "The `cpp/delete` form may only take one argument, which is the value to delete.",
               object_source(l->next().next().first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 2));
    }

    auto const value_obj(l->data.rest().first().unwrap());
    auto const value_expr_res(
      analyze(value_obj, current_frame, expression_position::value, fn_ctx, false));
    if(value_expr_res.is_err())
    {
      return value_expr_res.expect_err();
    }

    auto const value_expr{ value_expr_res.expect_ok() };
    auto const value_type{ cpp_util::expression_type(value_expr) };
    if(!cppinterop::is_pointer_type(value_type))
    {
      return error::analyze_invalid_cpp_delete(
               util::format(
                 "The value `{}` cannot be deleted because it is not a raw pointer type.",
                 cpp_util::get_qualified_type_name(value_type)),
               object_source(value_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 1));
    }

    return jtl::make_ref<expr::cpp_delete>(position, current_frame, needs_box, l, value_expr);
  }

  processor::expression_result
  processor::analyze_cpp_fn(obj::persistent_list_ref const l,
                            local_frame_ptr const current_frame,
                            expression_position const position,
                            jtl::option<expr::function_context_ref> const &fn_ctx,
                            bool const needs_box)
  {
    auto const count(l->count());
    if(count < 3)
    {
      return error::analyze_invalid_cpp_delete(
               "Correct `cpp/fn` forms need a return type and a parameter vector.",
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }

    auto const return_type_obj(l->data.rest().first().unwrap());
    auto const return_type_expr_res(analyze_type(return_type_obj, current_frame, fn_ctx));
    if(return_type_expr_res.is_err())
    {
      return return_type_expr_res.expect_err()->add_usage(read::parse::reparse_nth(l, 1));
    }
    auto const return_type{ return_type_expr_res.expect_ok() };
    auto const is_void_return_type{ cppinterop::is_void(return_type) };

    auto const &params_obj(l->data.rest().rest().first().unwrap());
    if(params_obj.get_type() != runtime::object_type::persistent_vector)
    {
      return error::analyze_invalid_fn_parameters(
               "The parameter vector for this function must be a vector.",
               object_source(params_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }

    auto const params(runtime::expect_object<runtime::obj::persistent_vector>(params_obj));

    if(params->count() % 2 != 0)
    {
      return error::analyze_invalid_fn_parameters(
               "The parameter vector for this function has an odd number of elements. Each "
               "paramter must be preceded by its type, leading to an even number of elements.",
               object_source(params_obj),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }

    /* Using recur from this function is fine, even if we're in a try, since the jump target
     * is this function. */
    context::binding_scope const _{ runtime::obj::persistent_hash_map::create_unique(
      std::make_pair(__rt_ctx->no_recur_var, runtime::jank_false)) };

    auto frame{ jtl::make_ref<local_frame>(local_frame::frame_type::fn, current_frame) };

    native_vector<expr::parameter> param_symbols;
    param_symbols.reserve(params->data.size());
    native_set<runtime::obj::symbol> unique_param_symbols;
    std::vector<cppinterop::clang_type> param_types;
    param_types.reserve(params->data.size());

    for(auto it(params->data.begin()); it != params->data.end(); ++it)
    {
      auto const &type_sym(*it);
      auto const type_res{ analyze_type(type_sym, current_frame, fn_ctx) };
      if(type_res.is_err())
      {
        return type_res.expect_err();
      }
      auto const param_type{ type_res.expect_ok() };
      param_types.emplace_back(param_type);
      ++it;

      auto const &p(*it);
      if(p.get_type() != runtime::object_type::symbol)
      {
        auto const param_idx{ std::distance(params->data.begin(), it) };
        return error::analyze_invalid_fn_parameters("Each function parameter must be a symbol.",
                                                    object_source(p),
                                                    latest_expansion(macro_expansions))
          ->add_usage(read::parse::reparse_nth(params, param_idx));
      }

      auto const sym(runtime::expect_object<runtime::obj::symbol>(p));
      if(!sym->ns.empty())
      {
        return error::analyze_invalid_fn_parameters(
          "Each function parameter must be an unqualified symbol.",
          object_source(p),
          latest_expansion(macro_expansions));
      }
      else if(sym->name.starts_with('.'))
      {
        return error::analyze_invalid_cpp_position(sym->to_string(),
                                                   object_source(p),
                                                   latest_expansion(macro_expansions));
      }

      auto const unique_res(unique_param_symbols.emplace(*sym));
      if(!unique_res.second)
      {
        /* TODO: Output a warning here. */
        for(auto &param : param_symbols)
        {
          if(param.name->equal(*sym))
          {
            /* C++ doesn't allow multiple params with the same name, so we generate a unique
             * name for shared params. */
            param.name = make_box<runtime::obj::symbol>(__rt_ctx->unique_string("shadowed"));
            break;
          }
        }
      }

      frame->locals[sym].emplace_back(sym, sym->name, none, current_frame);
      frame->locals[sym].back().type = param_type;
      param_symbols.emplace_back(sym, param_type);
    }

    auto const name{ __rt_ctx->unique_namespaced_string("cpp_fn") };
    auto cpp_fn_ctx(jtl::make_ref<expr::function_context>());
    cpp_fn_ctx->name = name;
    cpp_fn_ctx->unique_name = name;
    cpp_fn_ctx->param_count = param_symbols.size();
    cpp_fn_ctx->is_cpp_fn = true;
    frame->fn_ctx = cpp_fn_ctx;
    auto const body_do{ jtl::make_ref<expr::do_>(expression_position::tail, frame, true, l) };
    usize const form_count{ l->count() - 3 };
    usize i{};
    for(auto const &item : l->data.rest().rest().rest())
    {
      auto const last_item{ (++i == form_count) && !is_void_return_type };
      auto const position(last_item ? expression_position::tail : expression_position::statement);
      auto const needs_box{ position != expression_position::statement };
      auto const form(analyze(item, frame, position, cpp_fn_ctx, needs_box));
      if(form.is_err())
      {
        return form.expect_err();
      }
      body_do->values.emplace_back(form.expect_ok());
    }

    /* Ensure the return expression is compatible with the specified return type. */
    if(!body_do->values.empty() && !is_void_return_type)
    {
      auto const last_expression{ body_do->values.back() };
      auto const last_expression_type{ cpp_util::expression_type(last_expression) };
      auto const is_trait_convertible{ (cpp_util::is_any_object(return_type)
                                        && cpp_util::is_trait_convertible(last_expression_type))
                                       || (cpp_util::is_any_object(last_expression_type)
                                           && cpp_util::is_trait_convertible(return_type)) };
      if(!cpp_util::is_constructible(return_type, last_expression_type) && !is_trait_convertible)
      {
        /* TODO: Point at last expression. */
        return error::analyze_invalid_cpp_conversion(
          util::format("This function is returning a `{}` which is not compatible with the "
                       "specified return type of `{}`.",
                       cpp_util::get_qualified_type_name(last_expression_type),
                       cpp_util::get_qualified_type_name(return_type)),
          object_source(l),
          latest_expansion(macro_expansions));
      }

      auto const new_last_expression{ apply_implicit_conversion(last_expression,
                                                                last_expression_type,
                                                                return_type,
                                                                macro_expansions) };
      if(new_last_expression.is_err())
      {
        return new_last_expression.expect_err();
      }
      body_do->values.back() = new_last_expression.expect_ok();
    }
    else if(!is_void_return_type)
    {
      return error::analyze_invalid_cpp_conversion(
        util::format("This function is expected to return a `{}`, but the function body is empty.",
                     cpp_util::get_qualified_type_name(return_type)),
        object_source(l),
        latest_expansion(macro_expansions));
    }

    auto const fn_type{ cppinterop::get_pointer_type(
      cppinterop::get_function_type(return_type, param_types)) };

    return jtl::make_ref<expr::cpp_function>(position,
                                             current_frame,
                                             needs_box,
                                             l,
                                             name,
                                             name,
                                             expr::function_arity{ return_type,
                                                                   std::move(param_symbols),
                                                                   body_do,
                                                                   std::move(frame),
                                                                   std::move(cpp_fn_ctx) },
                                             fn_type);
  }

  processor::expression_result
  processor::analyze_cpp_member_access(obj::persistent_list_ref const l,
                                       expr::cpp_value_ref const val,
                                       local_frame_ptr const current_frame,
                                       expression_position const position,
                                       jtl::option<expr::function_context_ref> const &fn_ctx,
                                       bool const needs_box)
  {
    /* We strip out the .- to get the member name. */
    auto const name{ try_object<obj::symbol>(val->form)->name.substr(2) };
    auto const count(l->count());
    if(count < 2)
    {
      return error::analyze_invalid_cpp_member_access(
               util::format("Missing value from which to access `{}` member.", name),
               object_source(l->first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    else if(2 < count)
    {
      return error::analyze_invalid_cpp_member_access(
               util::format(
                 "Excess arguments provided for `{}` member access. Only one is expected.",
                 name),
               object_source(l->next().next().first()),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 2));
    }

    auto const member(l->first());
    auto const obj(l->data.rest().first().unwrap());
    auto const obj_res(analyze(obj, current_frame, expression_position::value, fn_ctx, false));
    if(obj_res.is_err())
    {
      return obj_res;
    }

    auto const obj_expr{ obj_res.expect_ok() };
    auto const parent_type{ cppinterop::get_non_reference_type(
      cpp_util::expression_type(obj_expr)) };
    auto const parent_scope{ cppinterop::get_scope_from_type(parent_type) };
    auto member_scope{ cppinterop::lookup_datamember(name, parent_scope) };
    if(!parent_scope)
    {
      return error::analyze_invalid_cpp_member_access(
               util::format("Unable to find any members within `{}`.",
                            cpp_util::get_qualified_type_name(parent_type)),
               object_source(member),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    if(member_scope && cppinterop::is_private_variable(member_scope))
    {
      return error::analyze_invalid_cpp_member_access(
               util::format("The `{}` member within `{}` is private. It can only be accessed if "
                            "it's public.",
                            name,
                            cpp_util::get_qualified_name(parent_scope)),
               object_source(member),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    if(member_scope && cppinterop::is_protected_variable(member_scope))
    {
      return error::analyze_invalid_cpp_member_access(
               util::format("The `{}` member within `{}` is protected. It can only be accessed if "
                            "it's public.",
                            name,
                            cpp_util::get_qualified_name(parent_scope)),
               object_source(member),
               latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(l, 0));
    }
    else if(!member_scope)
    {
      /* We could be referencing a static member through an instance. This is totally
       * fine, but we need to do a separate lookup in order to check it. */
      std::vector<cppinterop::clang_decl> static_members;
      cppinterop::get_static_datamembers(parent_scope, static_members);
      for(auto const m : static_members)
      {
        if(cppinterop::get_name(m) == name)
        {
          member_scope = m;
          break;
        }
      }

      if(!member_scope)
      {
        return error::analyze_invalid_cpp_member_access(
                 util::format("There is no `{}` member within `{}`.",
                              name,
                              cpp_util::get_qualified_name(parent_scope)),
                 object_source(member),
                 latest_expansion(macro_expansions))
          ->add_usage(read::parse::reparse_nth(l, 0));
      }

      val->val_kind = expr::cpp_value::value_kind::variable;
      val->type
        = cppinterop::get_lvalue_reference_type(cppinterop::get_type_from_scope(member_scope));
      val->scope = member_scope;
      return val;
    }

    auto const member_type{ cppinterop::get_lvalue_reference_type(
      cppinterop::get_type_from_scope(member_scope)) };
    return jtl::make_ref<expr::cpp_member_access>(position,
                                                  current_frame,
                                                  needs_box,
                                                  l,
                                                  member_type,
                                                  member_scope,
                                                  name,
                                                  obj_expr);
  }

  processor::expression_result
  processor::analyze(object_ref const o, expression_position const position)
  {
    return analyze(o, root_frame, position, none, true);
  }

  processor::expression_result
  processor::analyze(object_ref const o,
                     local_frame_ptr const current_frame,
                     expression_position const position,
                     jtl::option<expr::function_context_ref> const &fn_ctx,
                     bool const needs_box)
  {
    /* TODO: Port visit_object: sequential. */
    return runtime::visit_object(
      [&](auto const typed_o) -> processor::expression_result {
        using T = typename decltype(typed_o)::value_type;

        if constexpr(std::same_as<T, runtime::obj::persistent_list>)
        {
          return analyze_call(typed_o, current_frame, position, fn_ctx, needs_box);
        }
        else if constexpr(std::same_as<T, runtime::obj::persistent_vector>)
        {
          return analyze_vector(typed_o, current_frame, position, fn_ctx, needs_box);
        }
        else if constexpr(runtime::behavior::map_like<T>)
        {
          return analyze_map(typed_o, current_frame, position, fn_ctx, needs_box);
        }
        else if constexpr(runtime::behavior::set_like<T>)
        {
          return analyze_set(typed_o, current_frame, position, fn_ctx, needs_box);
        }
        else if constexpr(std::same_as<T, runtime::obj::symbol>)
        {
          return analyze_symbol(typed_o, current_frame, position, fn_ctx, needs_box);
        }
        /* This is used when building code from macros; they may end up being other forms of
         * sequences and not just lists. */
        if constexpr(runtime::behavior::sequential<T>)
        {
          return analyze_call(runtime::obj::persistent_list::create(meta(typed_o), typed_o->seq()),
                              current_frame,
                              position,
                              fn_ctx,
                              needs_box);
        }
        else if constexpr(std::same_as<T, runtime::var>)
        {
          return analyze_var_val(typed_o, current_frame, position, fn_ctx, needs_box);
        }
        // https://clojure.org/reference/evaluation
        // > Any object other than those discussed above will evaluate to itself.
        else
        {
          return analyze_primitive_literal(o, current_frame, position, fn_ctx, needs_box);
        }
      },
      o);
  }

  processor::expression_result
  processor::analyze_cpp_dsl(runtime::obj::persistent_list_ref const o,
                             local_frame_ptr const current_frame,
                             expression_position const position,
                             jtl::option<expr::function_context_ref> const &fn_ctx,
                             bool const)
  {
    return analyze_cpp_dsl_impl(o, current_frame, position, fn_ctx);
  }

  processor::expression_result
  processor::analyze_cpp_dsl_impl(object_ref o,
                                  local_frame_ptr const current_frame,
                                  expression_position const position,
                                  jtl::option<expr::function_context_ref> const &fn_ctx)
  {
    if(o.get_type() == object_type::symbol)
    {
      auto const found_referred_global{ runtime::__rt_ctx->current_ns()->find_referred_global(
        expect_object<obj::symbol>(o)) };
      if(found_referred_global.is_some())
      {
        o = found_referred_global;
      }

      auto const res{ analyze_cpp_symbol(expect_object<obj::symbol>(o),
                                         current_frame,
                                         expression_position::type,
                                         fn_ctx,
                                         false) };
      if(res.is_err())
      {
        return res.expect_err();
      }

      return res;
    }

    static auto const require_args{ [](runtime::object_ref const seq,
                                       u8 const expected,
                                       read::source const &source,
                                       native_vector<runtime::object_ref> const &macro_expansions)
                                      -> jtl::result<void, error_ref> {
      auto const count{ runtime::sequence_length(seq) };
      if(count != expected)
      {
        return error::analyze_invalid_cpp_dsl(
          util::format("Invalid C++ type form. There were {} args expected, but {} were provided.",
                       expected,
                       count),
          source,
          latest_expansion(macro_expansions));
      }
      return ok();
    } };

    static auto const require_one_arg{
      [](runtime::object_ref const seq,
         read::source const &source,
         native_vector<runtime::object_ref> const &macro_expansions)
        -> jtl::result<void, error_ref> { return require_args(seq, 1, source, macro_expansions); }
    };

    auto const transform_type{ [this, current_frame, o, fn_ctx](
                                 runtime::object_ref const seq,
                                 auto const &validate_seq,
                                 auto const &validate_type,
                                 auto const &transform) -> processor::expression_result {
      if(auto const err{ validate_seq(next(seq), object_source(o), this->macro_expansions) };
         err.is_err())
      {
        return err.expect_err();
      }

      auto const arg_res{ analyze_type(second(seq), current_frame, fn_ctx) };
      if(arg_res.is_err())
      {
        return arg_res.expect_err()->add_usage(object_source(o));
      }

      if(auto const err{ validate_type(arg_res.expect_ok()) }; err.is_err())
      {
        return err.expect_err()->add_usage(object_source(o));
      }

      auto const res{ transform(arg_res.expect_ok()) };
      if(res.is_err())
      {
        return res.expect_err()->add_usage(object_source(o));
      }

      return jtl::make_ref<expr::cpp_type>(expression_position::type,
                                           current_frame,
                                           false,
                                           /* TODO: Use something better. */
                                           make_box<obj::symbol>("cpp/dsl"),
                                           res.expect_ok());
    } };

    if(o.has_behavior(object_behavior::seqable))
    {
      auto const seq{ o.seq() };
      auto const first{ runtime::first(seq) };

      if(first.get_type() == object_type::keyword)
      {
        static auto const ptr{ runtime::__rt_ctx->intern_keyword("*").expect_ok() };
        static auto const lref{ runtime::__rt_ctx->intern_keyword("&").expect_ok() };
        static auto const rref{ runtime::__rt_ctx->intern_keyword("&&").expect_ok() };
        static auto const const_{ runtime::__rt_ctx->intern_keyword("const").expect_ok() };
        static auto const volatile_{ runtime::__rt_ctx->intern_keyword("volatile").expect_ok() };
        static auto const signed_{ runtime::__rt_ctx->intern_keyword("signed").expect_ok() };
        static auto const unsigned_{ runtime::__rt_ctx->intern_keyword("unsigned").expect_ok() };
        static auto const short_{ runtime::__rt_ctx->intern_keyword("short").expect_ok() };
        static auto const long_{ runtime::__rt_ctx->intern_keyword("long").expect_ok() };
        static auto const array{ runtime::__rt_ctx->intern_keyword("array").expect_ok() };
        static auto const fn{ runtime::__rt_ctx->intern_keyword("fn").expect_ok() };
        static auto const member{ runtime::__rt_ctx->intern_keyword("member").expect_ok() };
        static auto const member_ptr{ runtime::__rt_ctx->intern_keyword("member*").expect_ok() };
        static auto const member_addr{ runtime::__rt_ctx->intern_keyword("&member").expect_ok() };

        auto const kw{ expect_object<obj::keyword>(first) };
        if(kw == ptr)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              if(cppinterop::is_reference_type(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format(
                    "C++ does not allow pointers to references. The full type here is `{}`.",
                    cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_pointer_type(type);
            });
        }
        else if(kw == lref)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              if(cppinterop::is_void(type))
              {
                return error::analyze_invalid_cpp_dsl("C++ does not allow references to void.",
                                                      object_source(o),
                                                      latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_lvalue_reference_type(type);
            });
        }
        else if(kw == rref)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              if(cppinterop::is_void(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("C++ does not allow references to void. The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_rvalue_reference_type(type);
            });
        }
        else if(kw == const_)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              if(cppinterop::is_reference_type(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("C++ does not allow const references. Note that there's a "
                               "difference between a const reference and a reference to const. "
                               "You likely want the latter. The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_type_with_const(type);
            });
        }
        else if(kw == volatile_)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              if(cppinterop::is_reference_type(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format(
                    "C++ does not allow volatile references. Note that there's a "
                    "difference between a volatile reference and a reference to volatile. "
                    "You likely want the latter. The full type here is `{}`.",
                    cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_type_with_volatile(type);
            });
        }
        else if(kw == signed_)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              if(!cppinterop::is_integral(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("Only integral types can be signed. "
                               "The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_signed_type(type);
            });
        }
        else if(kw == unsigned_)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              if(!cppinterop::is_integral(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("Only integral types can be unsigned. "
                               "The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_unsigned_type(type);
            });
        }
        else if(kw == short_)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              static auto const char_type{ cpp_util::char_type() };
              if(!cppinterop::is_integral(type)
                 || cppinterop::get_type_without_cv(type) == char_type)
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("Only integer types can be short. "
                               "The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              if(cppinterop::is_short_type(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("This type is already short. "
                               "The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_short_type(type);
            });
        }
        else if(kw == long_)
        {
          return transform_type(
            seq,
            require_one_arg,
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              static auto const char_type{ cpp_util::char_type() };
              static auto const double_type{ cppinterop::get_type("double") };
              if((!cppinterop::is_integral(type)
                  || cppinterop::get_type_without_cv(type) == char_type)
                 && cppinterop::get_type_without_cv(type) != double_type)
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("Only integer types and double can be long. "
                               "The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              if(cppinterop::is_short_type(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("This type is already short, so it cannot be made long. "
                               "The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              return cppinterop::get_long_type(type);
            });
        }
        else if(kw == array)
        {
          auto const arg_count{ runtime::sequence_length(next(seq)) };
          return transform_type(
            seq,
            [&](runtime::object_ref const,
                read::source const &source,
                native_vector<runtime::object_ref> const &macro_expansions)
              -> jtl::result<void, error_ref> {
              if(arg_count != 1 && arg_count != 2)
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("Invalid C++ array form. Either 1 or 2 args were expected, but {} "
                               "were provided.",
                               arg_count),
                  source,
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<void, error_ref> {
              if(cppinterop::is_reference_type(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format(
                    "C++ does not allow arrays of references. The full type here is `{}`.",
                    cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              else if(cppinterop::is_void(type))
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format("C++ does not allow arrays of void. The full type here is `{}`.",
                               cpp_util::get_qualified_type_name(type)),
                  object_source(o),
                  latest_expansion(macro_expansions));
              }
              return ok();
            },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              if(arg_count == 1)
              {
                return cppinterop::get_array_type(type);
              }

              auto const size_obj{ runtime::second(next(seq)) };
              if(runtime::is_integral(size_obj))
              {
                auto const size{ runtime::to_i64(size_obj) };
                if(size < 0)
                {
                  return error::analyze_invalid_cpp_dsl(
                    "Array sizes must be either zero or positive integers.",
                    object_source(o),
                    latest_expansion(macro_expansions));
                }
                return cppinterop::get_array_type(type, size);
              }

              return error::analyze_invalid_cpp_dsl(
                util::format("Invalid array size. An integer was expected, but a {} was found.",
                             object_type_str(size_obj.get_type())),
                object_source(o),
                latest_expansion(macro_expansions));
            });
        }
        else if(kw == fn)
        {
          return transform_type(
            seq,
            [&](runtime::object_ref const seq,
                read::source const &source,
                native_vector<runtime::object_ref> const &macro_expansions)
              -> jtl::result<void, error_ref> {
              return require_args(seq, 2, source, macro_expansions);
            },
            [&](jtl::ptr<void> const) -> jtl::result<void, error_ref> { return ok(); },
            [&](jtl::ptr<void> const type) -> jtl::result<jtl::ptr<void>, error_ref> {
              auto const params{ runtime::second(next(seq)) };

              if(params.has_behavior(object_behavior::seqable))
              {
                std::vector<cppinterop::clang_type> param_types;

                for(auto const param : make_sequence_range(params))
                {
                  auto const param_res{ analyze_type(param, current_frame, fn_ctx) };
                  if(param_res.is_err())
                  {
                    return param_res.expect_err()->add_usage(object_source(o));
                  }
                  if(cppinterop::is_void(param_res.expect_ok()))
                  {
                    return error::analyze_invalid_cpp_dsl(
                      "Function parameter types may not be void.",
                      object_source(o),
                      latest_expansion(macro_expansions));
                  }

                  param_types.emplace_back(param_res.expect_ok());
                }

                return cppinterop::get_function_type(type, param_types);
              }
              else
              {
                return error::analyze_invalid_cpp_dsl(
                  util::format(
                    "A sequence of parameter types was expected, but a {} was found instead.",
                    object_type_str(params.get_type())),
                  object_source(params),
                  latest_expansion(macro_expansions));
              }
            });
        }
        else if(kw == member)
        {
          if(auto const err{
               require_args(runtime::next(seq), 2, object_source(o), macro_expansions) };
             err.is_err())
          {
            return err.expect_err();
          }

          auto const member_arg{ runtime::second(runtime::next(seq)) };
          if(member_arg.get_type() != object_type::symbol)
          {
            return error::analyze_invalid_cpp_dsl("Member names need to be symbols.",
                                                  object_source(member_arg),
                                                  latest_expansion(macro_expansions))
              ->add_usage(object_source(o));
          }

          auto const type_res{ analyze_type(runtime::second(seq), current_frame, fn_ctx) };
          if(type_res.is_err())
          {
            return type_res.expect_err()->add_usage(object_source(o));
          }

          auto const type{ type_res.expect_ok() };

          auto const parent_scope{ cppinterop::get_scope_from_type(type) };
          if(!parent_scope)
          {
            return error::analyze_invalid_cpp_dsl(
              util::format("There is no `{}` member within `{}`.",
                           member_arg.to_string(),
                           cpp_util::get_qualified_type_name(type)),
              object_source(member_arg),
              latest_expansion(macro_expansions));
          }

          auto const member_name{ runtime::expect_object<obj::symbol>(member_arg) };
          auto const member_scope{ cppinterop::get_underlying_scope(
            cppinterop::get_named(member_name->name.c_str(), parent_scope)) };
          if(!member_scope)
          {
            return error::analyze_invalid_cpp_dsl(
              util::format("There is no `{}` member within `{}`.",
                           member_arg.to_string(),
                           cpp_util::get_qualified_type_name(type)),
              object_source(member_arg),
              latest_expansion(macro_expansions));
          }

          auto const is_type{ cppinterop::is_class(member_scope)
                              || cppinterop::is_enum_scope(member_scope)
                              || cppinterop::is_typedefed(member_scope)
                              || cpp_util::is_primitive(type) };
          if(cppinterop::is_private_variable(member_scope)
             || cppinterop::is_protected_variable(member_scope))
          {
            return error::analyze_invalid_cpp_dsl(
              util::format("This member is declared {}, so it cannot be accessed.",
                           cppinterop::is_private_variable(member_scope) ? "private" : "protected"),
              object_source(member_arg),
              latest_expansion(macro_expansions));
          }

          if(position == expression_position::type)
          {
            if(!is_type)
            {
              return error::analyze_invalid_cpp_dsl(
                "A type was expected here.",
                object_source(runtime::second(runtime::next(seq))),
                latest_expansion(macro_expansions));
            }
            return jtl::make_ref<expr::cpp_type>(
              expression_position::type,
              current_frame,
              false,
              try_object<obj::symbol>(runtime::second(runtime::next(seq))),
              cppinterop::get_type_from_scope(member_scope));
          }

          auto member_type{ cppinterop::get_type_from_scope(member_scope) };

          jtl::option<expr::cpp_value::value_kind> vk;
          if(cppinterop::is_variable(member_scope))
          {
            vk = expr::cpp_value::value_kind::variable;
            if(!cppinterop::is_pointer_type(member_type))
            {
              member_type = cppinterop::get_lvalue_reference_type(member_type);
            }
          }
          else if(cppinterop::is_enum_constant(member_scope))
          {
            vk = expr::cpp_value::value_kind::enum_constant;
            member_type = cppinterop::get_non_reference_type(member_type);
          }
          else if(cppinterop::is_function(member_scope))
          {
            vk = expr::cpp_value::value_kind::function;
          }

          if(vk.is_some())
          {
            return jtl::make_ref<expr::cpp_value>(
              position,
              current_frame,
              false,
              try_object<obj::symbol>(runtime::second(runtime::next(seq))),
              member_type,
              member_scope,
              vk.unwrap());
          }

          if(position == expression_position::call)
          {
            if(!is_type)
            {
              return error::analyze_invalid_cpp_dsl(
                "A type was expected here.",
                object_source(runtime::second(runtime::next(seq))),
                latest_expansion(macro_expansions));
            }
            return jtl::make_ref<expr::cpp_type>(
              expression_position::type,
              current_frame,
              false,
              try_object<obj::symbol>(runtime::second(runtime::next(seq))),
              cppinterop::get_type_from_scope(member_scope));
          }

          return error::analyze_invalid_cpp_dsl("A C++ value was expected here.",
                                                object_source(runtime::second(runtime::next(seq))),
                                                latest_expansion(macro_expansions));
        }
        else if(kw == member_ptr || kw == member_addr)
        {
          if(auto const err{
               require_args(runtime::next(seq), 2, object_source(o), macro_expansions) };
             err.is_err())
          {
            return err.expect_err();
          }

          auto const member_arg{ runtime::second(runtime::next(seq)) };
          if(member_arg.get_type() != object_type::symbol)
          {
            return error::analyze_invalid_cpp_dsl("Member names need to be symbols.",
                                                  object_source(member_arg),
                                                  latest_expansion(macro_expansions))
              ->add_usage(object_source(o));
          }

          auto const type_res{ analyze_type(runtime::second(seq), current_frame, fn_ctx) };
          if(type_res.is_err())
          {
            return type_res.expect_err()->add_usage(object_source(o));
          }

          auto const type{ type_res.expect_ok() };

          auto const parent_scope{ cppinterop::get_scope_from_type(type) };
          if(!parent_scope)
          {
            return error::analyze_invalid_cpp_dsl(
                     util::format("There is no `{}` member within `{}`.",
                                  member_arg.to_string(),
                                  cpp_util::get_qualified_type_name(type)),
                     object_source(member_arg),
                     latest_expansion(macro_expansions))
              ->add_usage(object_source(o));
          }

          auto const member_name{ runtime::expect_object<obj::symbol>(member_arg) };
          auto const member_scope{ cppinterop::get_underlying_scope(
            cppinterop::get_named(member_name->name.c_str(), parent_scope)) };
          if(!member_scope)
          {
            return error::analyze_invalid_cpp_dsl(
                     util::format("There is no `{}` member within `{}`.",
                                  member_arg.to_string(),
                                  cpp_util::get_qualified_type_name(type)),
                     object_source(member_arg),
                     latest_expansion(macro_expansions))
              ->add_usage(object_source(o));
          }
          else if(!cppinterop::is_non_static_variable(member_scope)
                  && !cppinterop::is_method(member_scope))
          {
            return error::analyze_invalid_cpp_dsl(
                     util::format(
                       "A member variable or function was expected here, but '{}::{}' was found.",
                       cpp_util::get_qualified_type_name(type),
                       member_arg.to_string()),
                     object_source(member_arg),
                     latest_expansion(macro_expansions))
              ->add_usage(object_source(o));
          }
          if(cppinterop::is_static_method(member_scope))
          {
            return error::analyze_invalid_cpp_dsl(
                     util::format("A non-static member was expected here, but '{}::{}' is static.",
                                  cpp_util::get_qualified_type_name(type),
                                  member_arg.to_string()),
                     object_source(member_arg),
                     latest_expansion(macro_expansions))
              ->add_usage(object_source(o));
          }

          if(kw == member_ptr)
          {
            return jtl::make_ref<expr::cpp_type>(
              expression_position::type,
              current_frame,
              false,
              try_object<obj::symbol>(runtime::second(runtime::next(seq))),
              cppinterop::get_pointer_to_member_type(member_scope));
          }

          return jtl::make_ref<expr::cpp_value>(
            position,
            current_frame,
            false,
            try_object<obj::symbol>(runtime::second(runtime::next(seq))),
            cppinterop::get_pointer_to_member_type(member_scope),
            member_scope,
            expr::cpp_value::value_kind::function);
        }

        return error::analyze_invalid_cpp_dsl(
                 util::format("Invalid C++ type modifier `{}`.", kw->to_code_string()),
                 object_source(o),
                 latest_expansion(macro_expansions))
          ->add_usage(object_source(o));
      }
      else if(first.get_type() == object_type::symbol)
      {
        static obj::symbol const cpp_type{ "cpp", "dsl" };
        if(expect_object<obj::symbol>(first)->equal(cpp_type))
        {
          auto res{ analyze_cpp_dsl_impl(runtime::second(seq), current_frame, position, fn_ctx) };
          if(res.is_err())
          {
            return res.expect_err()->add_usage(object_source(o));
          }
          return res;
        }

        auto const sym{ expect_object<obj::symbol>(first) };
        auto const type{ cppinterop::get_type(sym->name) };
        if(type)
        {
          return error::analyze_invalid_cpp_dsl(
                   util::format(
                     "Unable to use `{}` as a template. If you just want the type, remove "
                     "the surrounding parens.",
                     cpp_util::get_qualified_type_name(type)),
                   object_source(first),
                   latest_expansion(macro_expansions))
            ->add_usage(object_source(o));
        }

        auto const scope{ cpp_util::resolve_scope(sym->name) };
        if(scope.is_err())
        {
          return error::analyze_invalid_cpp_dsl(scope.expect_err(),
                                                object_source(first),
                                                latest_expansion(macro_expansions))
            ->add_usage(object_source(o));
        }
        else if(!cppinterop::is_template(scope.expect_ok()))
        {
          return error::analyze_invalid_cpp_dsl(
                   util::format(
                     "Unable to use `{}` as a template. If you just want the type, remove "
                     "the surrounding parens.",
                     cpp_util::get_qualified_name(scope.expect_ok())),
                   object_source(first),
                   latest_expansion(macro_expansions))
            ->add_usage(object_source(o));
        }

        native_vector<Cpp::TemplateArgInfo> args;
        for(auto const arg : make_sequence_range(rest(o)))
        {
          if(runtime::is_boolean(arg))
          {
            static auto const bool_type{ cpp_util::bool_type() };
            /* CppInterOp parses the value as a number. */
            auto const * const text{ expect_object<obj::boolean>(arg)->data ? "1" : "0" };
            args.emplace_back(bool_type.data, text);
            continue;
          }

          if(runtime::is_integral(arg))
          {
            auto const int_arg{ runtime::to_i64(arg) };
            static auto const int_type{ cpp_util::resolve_literal_type("long long").expect_ok() };
            jtl::string_builder sb;
            sb(int_arg);
            /* XXX: Safe, due to the GC. */
            args.emplace_back(int_type.data, sb.release().c_str());
            continue;
          }

          auto const arg_type{ analyze_type(arg, current_frame, fn_ctx) };
          if(arg_type.is_err())
          {
            return arg_type.expect_err()->add_usage(object_source(o));
          }
          args.emplace_back(arg_type.expect_ok().data);
        }
        auto const instantiated_scope{ cpp_util::instantiate(scope.expect_ok(), args) };
        if(instantiated_scope.is_err())
        {
          return error::analyze_invalid_cpp_dsl(
                   "Unable to instantiate this template with these arguments.",
                   object_source(first),
                   latest_expansion(macro_expansions))
            ->add_usage(object_source(o));
        }

        /* TODO: Allow for macro expansion. */

        auto const inst_scope{ instantiated_scope.expect_ok() };

        if(position == expression_position::type)
        {
          return jtl::make_ref<expr::cpp_type>(expression_position::type,
                                               current_frame,
                                               false,
                                               sym,
                                               cppinterop::get_type_from_scope(inst_scope));
        }


        jtl::option<expr::cpp_value::value_kind> vk;
        jtl::ptr<void> inst_type{ cppinterop::get_type_from_scope(inst_scope) };
        if(cppinterop::is_variable(inst_scope))
        {
          vk = expr::cpp_value::value_kind::variable;
          if(!cppinterop::is_pointer_type(inst_type))
          {
            inst_type = cppinterop::get_lvalue_reference_type(inst_type);
          }
        }
        else if(cppinterop::is_enum_constant(inst_scope))
        {
          vk = expr::cpp_value::value_kind::enum_constant;
          inst_type = cppinterop::get_non_reference_type(inst_type);
        }
        else if(cppinterop::is_method(inst_scope))
        {
          vk = expr::cpp_value::value_kind::function;
          inst_type = cppinterop::get_pointer_to_member_type(inst_scope);
        }
        else if(cppinterop::is_function(inst_scope))
        {
          vk = expr::cpp_value::value_kind::function;
        }

        if(vk.is_some())
        {
          return jtl::make_ref<expr::cpp_value>(position,
                                                current_frame,
                                                false,
                                                sym,
                                                inst_type,
                                                inst_scope,
                                                vk.unwrap());
        }

        if(position == expression_position::call)
        {
          return jtl::make_ref<expr::cpp_type>(expression_position::type,
                                               current_frame,
                                               false,
                                               sym,
                                               inst_type);
        }

        return error::analyze_invalid_cpp_dsl(
                 "A C++ value was expected here, but a type was found.",
                 object_source(first),
                 latest_expansion(macro_expansions))
          ->add_usage(read::parse::reparse_nth(seq.erase(), 0))
          ->add_usage(object_source(o));
      }
      return error::analyze_invalid_cpp_dsl("Invalid form for the C++ DSL here.",
                                            object_source(first),
                                            latest_expansion(macro_expansions))
        ->add_usage(read::parse::reparse_nth(seq.erase(), 0))
        ->add_usage(object_source(o));
    }
    else
    {
      return error::analyze_invalid_cpp_dsl("Invalid C++ type.",
                                            object_source(o),
                                            latest_expansion(macro_expansions));
    }
  }

  jtl::result<jtl::ptr<void>, error_ref>
  processor::analyze_type(runtime::object_ref const o,
                          local_frame_ptr const current_frame,
                          jtl::option<expr::function_context_ref> const &fn_ctx)
  {
    auto const res{ analyze_cpp_dsl_impl(o, current_frame, expression_position::type, fn_ctx) };
    if(res.is_err())
    {
      return res.expect_err();
    }
    if(res.expect_ok()->kind != expression_kind::cpp_type)
    {
      return error::analyze_invalid_cpp_type("A type was expected here.",
                                             object_source(o),
                                             latest_expansion(macro_expansions));
    }

    auto const type(runtime::static_box_cast<expr::cpp_type>(res.expect_ok()));
    return type->type;
  }

  bool processor::is_special(runtime::object_ref const form)
  {
    if(form.get_type() != runtime::object_type::symbol)
    {
      return false;
    }

    auto const sym(runtime::expect_object<runtime::obj::symbol>(form));
    if(sym->ns.empty() && (sym->name == "finally" || sym->name == "catch"))
    {
      return true;
    }

    auto const found_special(specials().find(sym));
    return found_special != specials().end();
  }
}
