#include <algorithm>

#include <clang/AST/ComputeDependence.h>
#include <clang/Sema/Initialization.h>
#include <clang/Sema/Sema.h>
#include <CppInterOp/Compatibility.h>

#include <jank/analyze/cpp_util.hpp>
#include <jank/analyze/visit.hpp>
#include <jank/runtime/context.hpp>
#include <jank/runtime/core/munge.hpp>
#include <jank/runtime/core/meta.hpp>
#include <jank/runtime/rtti.hpp>
#include <jank/runtime/obj/persistent_string.hpp>
#include <jank/util/fmt/print.hpp>
#include <jank/util/scope_exit.hpp>
#include <jank/error/analyze.hpp>
#include <jank/error/codegen.hpp>

namespace jank::runtime
{
  i64 to_i64(object_ref const o);
}

namespace jank::analyze::cpp_util
{
  /* Even with a SFINAE trap, Clang can get into a bad state when failing to instantiate
   * templates. In that bad state, whatever the next thing is that we parse fails. So, we
   * hack around this by trying to detect that state and them just giving Clang something
   * very easy to parse and being ok with it failing.
   *
   * After that failure, Clang gets back into a good state. */
  static void reset_sfinae_state()
  {
    auto const locked_interpreter{ runtime::__rt_ctx->jit_prc.interpreter.lock() };
    static_cast<void>((*locked_interpreter)->Parse("1"));
  }

  jtl::string_result<void> instantiate_if_needed(jtl::ptr<void> scope)
  {
    if(!scope)
    {
      return ok();
    }

    /* We might have a type alias, which will not be considered a template, so we want
     * to get to the bottom of it. */
    scope = cppinterop::get_underlying_scope(scope);

    /* If we have a template specialization and we want to access one of its members, we
     * need to be sure that it's fully instantiated. If we don't, the member won't
     * be found. */
    if(cppinterop::is_template_specialization(scope) || cppinterop::is_templated_function(scope))
    {
      /* A function template without a body in any header can't be instantiated, but it
       * might be explicitly instantiated in a library which we can JIT link against later. */
      if(cppinterop::is_bodyless_function_template_specialization(scope))
      {
        return ok();
      }

      //util::println("instantiating {}", get_qualified_name(scope));
      /* TODO: Get template arg info and specify all of it? */
      if(cppinterop::instantiate_template(scope))
      {
        reset_sfinae_state();
        return err("Unable to instantiate template.");
      }

      if(cppinterop::is_templated_function(scope))
      {
        //util::println("\tinstantiating fn return type");
        return instantiate_if_needed(
          cppinterop::get_scope_from_type(cppinterop::get_function_return_type(scope)));
      }
    }
    else
    {
      //util::println("not instantiating {}", get_qualified_name(scope));
    }

    return ok();
  }

  jtl::string_result<jtl::ptr<void>>
  instantiate(jtl::ptr<void> const scope, native_vector<Cpp::TemplateArgInfo> const &args)
  {
    auto const locked_interpreter{ runtime::__rt_ctx->jit_prc.interpreter.lock() };
    auto &diag{ (*locked_interpreter)->getCompilerInstance()->getDiagnostics() };
    /* TODO: Capture the diagnostic output instead of showing it. Then put it together
     * in our own format. Until we have that, we might as well show it. */
    clang::DiagnosticErrorTrap const trap{ diag };
    clang::Sema::SFINAETrap const sfinae_trap{ (*locked_interpreter)->getSema(), true };

    auto const res{ cppinterop::instantiate_template(scope, args.data(), args.size()) };
    if(!res || sfinae_trap.hasErrorOccurred() || trap.hasErrorOccurred())
    {
      reset_sfinae_state();
      return err("Unable to instantiate template.");
    }

    if(cppinterop::is_templated_function(scope))
    {
      auto const ret_res{ instantiate_if_needed(
        cppinterop::get_scope_from_type(cppinterop::get_function_return_type(res))) };
      if(ret_res.is_err())
      {
        return err("Unable to instantiate template.");
      }
    }

    return res;
  }

  jtl::ptr<void> resolve_type(jtl::immutable_string const &sym)
  {
    if(sym == "char")
    {
      return char_type();
    }

    auto const type{ cppinterop::get_type(sym) };
    return type;
  }

  /* Resolves the specified dot-separated symbol into its scope.
   *
   * For example, `std.string.iterator` gives us the scope for iterator in std::string.
   *
   * This doesn't work on built-in types, such as `int`, since they don't have a scope.
   *
   * When resolving the scope for an overloaded function, this is tricksy. We just
   * return the scope of the first overload, whatever that is. Then, when we analyze
   * C++ function calls, we end up looking for all functions within the parent scope
   * of the one we chose.
   */
  jtl::string_result<jtl::ptr<void>> resolve_scope(jtl::immutable_string const &sym)
  {
    jtl::ptr<void> scope{ cppinterop::get_global_scope() };
    usize new_start{};
    while(true)
    {
      auto const dot{ sym.find('.', new_start) };
      if(dot == jtl::immutable_string::npos)
      {
        if(auto const res = instantiate_if_needed(scope); res.is_err())
        {
          return res.expect_err();
        }
        auto const old_scope{ scope };
        auto const subs{ sym.substr(new_start) };
        /* Finding dots will still leave us with the last part of the symbol to lookup. */
        scope = cppinterop::get_named(subs, scope);
        if(!scope)
        {
          auto const fns{ cppinterop::get_functions_using_name(old_scope, subs) };
          if(fns.empty())
          {
            auto const old_scope_name{ cppinterop::get_qualified_name(old_scope) };
            if(old_scope_name.empty())
            {
              if(subs == "&&")
              {
                return err(
                  util::format("jank doesn't expose the C++ cpp/{} operator. Instead, use `and`.",
                               subs));
              }
              else if(subs == "||")
              {
                return err(
                  util::format("jank doesn't expose the C++ cpp/{} operator. Instead, use `or`.",
                               subs));
              }
              return err(util::format("Unable to find `{}` within the global namespace.", subs));
            }
            else
            {
              return err(
                util::format("Unable to find `{}` within namespace `{}`.", subs, old_scope_name));
            }
          }
          if(auto const res{ instantiate_if_needed(fns[0]) }; res.is_err())
          {
            return res.expect_err();
          }

          return fns[0];
        }
        break;
      }
      auto const subs{ sym.substr(new_start, dot - new_start) };
      new_start = dot + 1;
      auto const old_scope{ scope };
      scope = cppinterop::get_underlying_scope(cppinterop::get_named(subs, scope));
      if(!scope)
      {
        auto const old_scope_name{ cppinterop::get_qualified_name(old_scope) };
        if(old_scope_name.empty())
        {
          return err(util::format("Unable to find `{}` within the global namespace.",
                                  subs,
                                  cppinterop::get_qualified_name(old_scope)));
        }

        return err(
          util::format("Unable to find `{}` within namespace `{}` while trying to resolve `{}`.",
                       subs,
                       cppinterop::get_qualified_name(old_scope),
                       sym));
      }
    }

    if(auto const res = instantiate_if_needed(scope); res.is_err())
    {
      return res.expect_err();
    }

    return ok(scope);
  }

  jtl::string_result<jtl::ptr<void>> resolve_literal_type(jtl::immutable_string const &literal)
  {
    auto const locked_interpreter{ runtime::__rt_ctx->jit_prc.interpreter.lock() };
    auto &diag{ (*locked_interpreter)->getCompilerInstance()->getDiagnostics() };
    clang::DiagnosticErrorTrap const trap{ diag };

    auto const alias{ runtime::__rt_ctx->unique_namespaced_string() };
    /* We add a new line so that a trailing // comment won't interfere with our code. */
    auto const code{ util::format("using {} = {}\n;", runtime::munge(alias), literal) };
    auto parse_res{ (*locked_interpreter)->Parse(code.c_str()) };
    if(!parse_res || trap.hasErrorOccurred())
    {
      reset_sfinae_state();
      return err("Unable to parse C++ literal.");
    }

    auto const * const translation_unit{ parse_res->TUPart };
    auto const size{ std::distance(translation_unit->decls_begin(),
                                   translation_unit->decls_end()) };
    if(size == 0)
    {
      return err("Invalid C++ literal.");
    }
    if(size != 1)
    {
      return err("Extra expressions found in C++ literal.");
    }
    auto const alias_decl{ llvm::cast<clang::TypeAliasDecl>(*translation_unit->decls_begin()) };
    auto const type{ alias_decl->getUnderlyingType().getAsOpaquePtr() };
    auto const scope{ cppinterop::get_scope_from_type(type) };

    if(auto const res = instantiate_if_needed(scope); res.is_err())
    {
      return res.expect_err();
    }

    return type;
  }

  /* Resolving arbitrary literal C++ values is a difficult task. Firstly, we need to handle
   * invalid input gracefully and detect common issues. Secondly, we need to handle all sorts
   * of values, include functions, enums, class types, as well as primitives. Thirdly, we need
   * to maintain the reference/pointer/cv info of the original value.
   *
   * We accomplish this in two steps.
   *
   * The first step happens here, which is to take the arbitrary C++ string and build a
   * function around it. We then compile that function so we can later build a call to it and
   * know its final type. This is sufficient for evaluation.
   *
   * The second steps happens in codegen, where we need to copy the function code for this
   * value literal into the module we're building. We only do this during AOT compilation, since
   * it would otherwise cause an ODR violation. However, AOT builds still need that code, so
   * it has to be there. */
  jtl::string_result<literal_value_result>
  resolve_literal_value(jtl::immutable_string const &literal)
  {
    auto const locked_interpreter{ runtime::__rt_ctx->jit_prc.interpreter.lock() };
    auto &diag{ (*locked_interpreter)->getCompilerInstance()->getDiagnostics() };
    clang::DiagnosticErrorTrap const trap{ diag };

    auto const alias{ runtime::munge(runtime::__rt_ctx->unique_namespaced_string()) };
    /* We add a new line so that a trailing // comment won't interfere with our code. */
    auto const code{ util::format(
      "\n#ifndef JANK_DEFINED_{}\n#define JANK_DEFINED_{}\n[[gnu::always_inline]] inline "
      "decltype(auto) {}(){ return ({}\n); }\n#endif\n",
      alias,
      alias,
      alias,
      literal) };
    //util::println("cpp/value code: {}", code);
    auto parse_res{ (*locked_interpreter)->Parse(code.c_str()) };
    if(!parse_res || trap.hasErrorOccurred())
    {
      return err("Unable to parse C++ literal.");
    }

    /* TODO: Can we do a reliable size check for extra expressions? */
    auto const * const translation_unit{ parse_res->TUPart };
    auto const size{ std::distance(translation_unit->decls_begin(),
                                   translation_unit->decls_end()) };
    if(size == 0)
    {
      return err("Invalid C++ literal.");
    }

    auto exec_res{ (*locked_interpreter)->Execute(*parse_res) };
    if(exec_res)
    {
      return err("Unable to load C++ literal.");
    }

    auto const f_decl{ llvm::cast<clang::FunctionDecl>(*translation_unit->decls_begin()) };
    auto const ret_type{ cppinterop::get_function_return_type(f_decl) };
    if(auto const ret_scope = cppinterop::get_scope_from_type(ret_type))
    {
      if(auto const res = instantiate_if_needed(ret_scope); res.is_err())
      {
        return res.expect_err();
      }
    }

    return literal_value_result{ f_decl, ret_type, code };
  }

  /* When we're looking up operator usage, for example, we need to look in the scopes for
   * all of the arguments, including their parent scopes, all the way up to the gobal scope.
   * The operator could be defined in any of those scopes. This function, given some starting
   * scopes, will fill in the rest.
   *
   * The output may contain duplicates. */
  native_vector<jtl::ptr<void>> find_adl_scopes(native_vector<jtl::ptr<void>> const &starters)
  {
    native_vector<jtl::ptr<void>> ret;
    for(auto const scope : starters)
    {
      if(!scope)
      {
        continue;
      }

      ret.emplace_back(scope);
      for(auto s{ cppinterop::get_parent_scope(scope) }; s != nullptr;
          s = cppinterop::get_parent_scope(s))
      {
        ret.emplace_back(s);
      }
    }
    return ret;
  }

  jtl::immutable_string get_qualified_name_helper(jtl::ptr<void> const scope, bool const truncated)
  {
    auto res{ truncated ? cppinterop::get_truncated_name(scope)
                        : cppinterop::get_qualified_complete_name(scope) };
    if(res == "<unnamed>")
    {
      if(truncated)
      {
        res = cppinterop::get_type_as_truncated_string(cppinterop::get_type_from_scope(scope));
      }
      else
      {
        res = cppinterop::get_type_as_string(cppinterop::get_type_from_scope(scope));
      }
    }
    return res;
  }

  /* For some scopes, CppInterOp will give an <unnamed> result here. That's not
   * helpful for error reporting, so we turn that into the full type name if
   * needed. */
  jtl::immutable_string get_qualified_name(jtl::ptr<void> const scope)
  {
    return get_qualified_name_helper(scope, false);
  }

  static jtl::immutable_string
  get_qualified_type_name_helper(jtl::ptr<void> const type, bool const truncated)
  {
    if(type == untyped_object_ptr_type())
    {
      return "jank::runtime::object_ref";
    }
    /* TODO: Handle typed object refs, too. */

    /* TODO: We probably want a recursive approach to this, for types and scopes. */
    auto const qual_type{ clang::QualType::getFromOpaquePtr(type) };
    if(qual_type.isNull())
    {
      return "<null>";
    }
    if(qual_type->isNullPtrType())
    {
      return "std::nullptr_t";
    }

    if(auto const *alias{
         llvm::dyn_cast_or_null<clang::TypedefType>(qual_type.getTypePtrOrNull()) };
       alias)
    {
      /* Printing an alias nested in a class template specialization, like
       * `std::vector<int>::size_type`, omits the template arguments of its parent. Such
       * aliases are spelled using their canonical type instead. */
      if(auto const *alias_decl{ alias->getDecl() }; alias_decl)
      {
        if(llvm::isa<clang::RecordDecl>(alias_decl->getDeclContext()))
        {
          return get_qualified_type_name_helper(qual_type.getCanonicalType().getAsOpaquePtr(),
                                                truncated);
        }
        return get_qualified_name_helper(alias_decl, truncated);
      }
    }

    /* Unnamed enums should just be treated as their underlying type. */
    if(auto const enum_type{ qual_type->getAs<clang::EnumType>() }; enum_type)
    {
      auto const decl{ enum_type->getDecl() };

      if(decl->getName().empty())
      {
        return cppinterop::get_type_as_string(decl->getIntegerType().getAsOpaquePtr());
      }
    }

    if(auto const scope{ cppinterop::get_scope_from_type(type) }; scope)
    {
      auto name{ get_qualified_name_helper(scope, truncated) };
      if(cppinterop::is_pointer_type(type))
      {
        name = name + "*";
      }
      return name;
    }

    if(truncated)
    {
      return cppinterop::get_type_as_truncated_string(type);
    }

    return cppinterop::get_type_as_string(type);
  }

  jtl::immutable_string get_qualified_type_name(jtl::ptr<void> const type)
  {
    return get_qualified_type_name_helper(type, false);
  }

  jtl::immutable_string get_qualified_truncated_type_name(jtl::ptr<void> const type)
  {
    return get_qualified_type_name_helper(type, true);
  }

  /* This is a quick and dirty helper to get the RTTI for a given QualType. We need
   * this for exception catching. */
  void register_rtti(jtl::ptr<void> const type)
  {
    auto const locked_interpreter{ runtime::__rt_ctx->jit_prc.interpreter.lock() };
    auto &diag{ (*locked_interpreter)->getCompilerInstance()->getDiagnostics() };
    clang::DiagnosticErrorTrap const trap{ diag };
    auto const alias{ runtime::__rt_ctx->unique_namespaced_string() };
    auto const code{ util::format("&typeid({})", cppinterop::get_type_as_string(type)) };
    clang::Value value;
    auto exec_res{ (*locked_interpreter)->ParseAndExecute(code.c_str(), &value) };
    if(exec_res || trap.hasErrorOccurred())
    {
      throw error::codegen_internal_failure(
        util::format("Unable to get RTTI for `{}`.", cppinterop::get_type_as_string(type)));
    }

    auto const lljit{ (*locked_interpreter)->getExecutionEngine() };
    llvm::orc::SymbolMap symbols;
    llvm::orc::MangleAndInterner interner{ lljit->getExecutionSession(), lljit->getDataLayout() };
    auto const &symbol{ cppinterop::mangle_rtti(type) };
    symbols[interner(symbol)] = llvm::orc::ExecutorSymbolDef(
      llvm::orc::ExecutorAddr(llvm::pointerToJITTargetAddress(value.getPtr())),
      llvm::JITSymbolFlags());

    auto res{ lljit->getMainJITDylib().define(llvm::orc::absoluteSymbols(symbols)) };
    /* We may have duplicate definitions of RTTI in some circumstances, but we
     * can just ignore those. */
    llvm::consumeError(jtl::move(res));
  }

  jtl::ptr<void> untyped_object_ptr_type()
  {
    static jtl::ptr<void> const ret{ cppinterop::get_pointer_type(cppinterop::get_type_from_scope(
      cppinterop::get_named("object",
                            cppinterop::get_named("runtime", cppinterop::get_named("jank"))))) };
    return ret;
  }

  jtl::ptr<void> untyped_object_ref_type()
  {
    static jtl::ptr<void> const ret{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.object_ref").expect_ok()) };
    return ret;
  }

  jtl::ptr<void> char_type()
  {
    /* Clang canonicalizes "char" to "signed char" on some platforms, which breaks exception
     * handling since they are distinct types. We use resolve_literal_type to get the
     * exact type for "char". */
    static auto const char_literal_type{ resolve_literal_type("char").expect_ok() };
    return char_literal_type;
  }

  jtl::ptr<void> bool_type()
  {
    static auto const type{ cppinterop::get_type("bool") };
    return type;
  }

  jtl::ptr<void> int_type()
  {
    static auto const type{ cppinterop::get_type("int") };
    return type;
  }

  jtl::ptr<void> long_type()
  {
    static auto const type{ cppinterop::get_type("long") };
    return type;
  }

  jtl::ptr<void> long_long_type()
  {
    static auto const type{ cppinterop::get_type("long") };
    return type;
  }

  jtl::ptr<void> double_type()
  {
    static auto const type{ cppinterop::get_type("double") };
    return type;
  }

  jtl::ptr<void> c_string_type(usize const size)
  {
    auto const type{ cppinterop::get_array_type(cppinterop::get_type_with_const(char_type()),
                                                size + 1) };
    return type;
  }

  jtl::ptr<void> nil_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.nil_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> var_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.var_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> integer_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.integer_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> persistent_list_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.persistent_list_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> persistent_vector_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.persistent_vector_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> persistent_array_map_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.persistent_array_map_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> persistent_hash_map_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.persistent_hash_map_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> persistent_hash_set_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.persistent_hash_set_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> jit_function_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.jit_function_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> jit_closure_ref_type()
  {
    static auto const type{ cppinterop::get_type_from_scope(
      resolve_scope("jank.runtime.obj.jit_closure_ref").expect_ok()) };
    return type;
  }

  jtl::ptr<void> literal_type(runtime::object_ref const o, bool const is_boxed)
  {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wswitch-enum"
    switch(o.get_type())
    {
      case jank::runtime::object_type::nil:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.nil_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::boolean:
        {
          if(!is_boxed)
          {
            static auto const type{ bool_type() };
            return type;
          }
          else
          {
            static auto const type{ cppinterop::get_type_from_scope(
              resolve_scope("jank.runtime.obj.boolean_ref").expect_ok()) };
            return type;
          }
        }
      case jank::runtime::object_type::integer:
        {
          if(!is_boxed)
          {
            auto const i{ runtime::to_i64(o) };
            if(static_cast<i32>(i) == i)
            {
              static auto const type{ int_type() };
              return type;
            }
#ifdef WIN32
            static auto const type{ long_long_type() };
#else
            static auto const type{ long_type() };
#endif
            return type;
          }
          else
          {
            static auto const type{ cppinterop::get_type_from_scope(
              resolve_scope("jank.runtime.obj.integer_ref").expect_ok()) };
            return type;
          }
        }
      case jank::runtime::object_type::small_integer:
        {
          if(!is_boxed)
          {
            static auto const type{ int_type() };
            return type;
          }
          else
          {
            static auto const type{ cppinterop::get_type_from_scope(
              resolve_scope("jank.runtime.obj.small_integer_ref").expect_ok()) };
            return type;
          }
        }
      case jank::runtime::object_type::character:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.character_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::real:
        {
          if(!is_boxed)
          {
            static auto const type{ double_type() };
            return type;
          }
          else
          {
            static auto const type{ cppinterop::get_type_from_scope(
              resolve_scope("jank.runtime.obj.real_ref").expect_ok()) };
            return type;
          }
        }
      case jank::runtime::object_type::small_real:
        {
          if(!is_boxed)
          {
            static auto const type{ double_type() };
            return type;
          }
          else
          {
            static auto const type{ cppinterop::get_type_from_scope(
              resolve_scope("jank.runtime.obj.small_real_ref").expect_ok()) };
            return type;
          }
        }
      case jank::runtime::object_type::symbol:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.symbol_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::keyword:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.keyword_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::persistent_string:
        {
          if(!is_boxed)
          {
            auto const type{ c_string_type(
              runtime::expect_object<runtime::obj::persistent_string>(o)->data.size()) };
            return type;
          }
          else
          {
            static auto const type{ cppinterop::get_type_from_scope(
              resolve_scope("jank.runtime.obj.persistent_string_ref").expect_ok()) };
            return type;
          }
        }
      case jank::runtime::object_type::persistent_list:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.persistent_list_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::persistent_vector:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.persistent_vector_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::persistent_hash_set:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.persistent_hash_set_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::persistent_array_map:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.persistent_array_map_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::persistent_hash_map:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.persistent_hash_map_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::re_pattern:
        {
          static auto const type{ cppinterop::get_type_from_scope(
            resolve_scope("jank.runtime.obj.re_pattern_ref").expect_ok()) };
          return type;
        }
      case jank::runtime::object_type::var:
        return var_type();
      case jank::runtime::object_type::array:
        {
          auto const type(o.get_element_type());
          switch(type)
          {
            case runtime::array_element_type::boolean:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.bool_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::character:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.char_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::u8:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.u8_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::i8:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.i8_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::u16:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.u16_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::i16:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.i16_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::u32:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.u32_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::i32:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.i32_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::u64:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.u64_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::i64:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.i64_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::f32:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.f32_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::f64:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.f64_array_ref").expect_ok()) };
                return type;
              }
            case runtime::array_element_type::object:
              {
                static auto const type{ cppinterop::get_type_from_scope(
                  resolve_scope("jank.runtime.obj.object_array_ref").expect_ok()) };
                return type;
              }
            default:
              throw error::codegen_internal_failure(
                util::format("An array with elements of type `{}` cannot be visited.",
                             object_type_str(o.get_type())));
          }
        }
      default:
        {
          static auto const type{ untyped_object_ref_type() };
          return type;
        }
    }
#pragma clang diagnostic pop
  }

  jtl::ptr<void> literal_codegen_type(runtime::object_ref const o, bool const is_boxed)
  {
    if(o.get_type() == runtime::object_type::integer)
    {
      auto const i{ runtime::expect_object<runtime::obj::integer>(o)->data };
      if(static_cast<i32>(i) == i)
      {
        static auto const type{ cppinterop::get_type_from_scope(
          resolve_scope("jank.runtime.obj.small_integer_ref").expect_ok()) };
        return type;
      }
      else
      {
        static auto const type{ cppinterop::get_type_from_scope(
          resolve_scope("jank.runtime.obj.integer_ref").expect_ok()) };
        return type;
      }
    }
    else if(o.get_type() == runtime::object_type::persistent_hash_map)
    {
      auto const m{ runtime::expect_object<runtime::obj::persistent_hash_map>(o) };
      if(m->count() <= runtime::detail::native_array_map::max_size)
      {
        static auto const type{ cppinterop::get_type_from_scope(
          resolve_scope("jank.runtime.obj.persistent_array_map_ref").expect_ok()) };
        return type;
      }
      else
      {
        static auto const type{ cppinterop::get_type_from_scope(
          resolve_scope("jank.runtime.obj.persistent_hash_map_ref").expect_ok()) };
        return type;
      }
    }

    return literal_type(o, is_boxed);
  }

  bool is_member_function(jtl::ptr<void> const scope)
  {
    return cppinterop::is_method(scope) && !cppinterop::is_constructor(scope)
      && !cppinterop::is_destructor(scope);
  }

  bool is_non_static_member_function(jtl::ptr<void> const scope)
  {
    return is_member_function(scope) && !cppinterop::is_static_method(scope);
  }

  bool is_nullptr(jtl::ptr<void> const type)
  {
    static jtl::ptr<void> const ret{ cppinterop::get_canonical_type(cppinterop::get_type_from_scope(
      cppinterop::get_scope_from_complete_name("std::nullptr_t"))) };
    return cppinterop::get_canonical_type(type) == ret;
  }

  bool is_bool(jtl::ptr<void> type)
  {
    auto const can_type{ cppinterop::get_canonical_type(
      cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(type))) };
    return can_type == bool_type();
  }

  bool is_implicitly_convertible(jtl::ptr<void> const from, jtl::ptr<void> const to)
  {
    auto const from_no_ref{ cppinterop::get_canonical_type(
      cppinterop::get_non_reference_type(from)) };
    auto const to_no_ref{ cppinterop::get_canonical_type(cppinterop::get_non_reference_type(to)) };
    if(from_no_ref == to_no_ref || from_no_ref == cppinterop::get_type_without_cv(to_no_ref)
       || cppinterop::is_type_derived_from(from_no_ref, to_no_ref))
    {
      return true;
    }

    return cppinterop::is_implicitly_convertible(from, to);
  }

  /* Implicit convertibility isn't enough for class types, since `to = from` can still be
   * ambiguous across multiple operator= overloads. */
  bool is_implicitly_assignable(jtl::ptr<void> const from, jtl::ptr<void> const to)
  {
    if(!is_implicitly_convertible(from, to))
    {
      return false;
    }

    auto const to_no_ref{ cppinterop::get_canonical_type(cppinterop::get_non_reference_type(to)) };
    auto const to_scope{ cppinterop::get_scope_from_type(to_no_ref) };
    /* Only class types can have multiple competing operator= overloads. jank objects and
     * primitives are handled by the convertibility check above. */
    if(is_any_object(to) || !to_scope || !cppinterop::is_class(to_scope))
    {
      return true;
    }

    return cppinterop::is_assignable(to_no_ref, from);
  }

  bool is_pointer_to_void_conversion(jtl::ptr<void> const from, jtl::ptr<void> const to)
  {
    return (cppinterop::is_pointer_type(from) && cppinterop::is_pointer_type(to))
      && (cppinterop::is_void(cppinterop::get_pointee_type(from))
          || cppinterop::is_void(cppinterop::get_pointee_type(to)));
  }

  bool is_untyped_object(jtl::ptr<void> const type)
  {
    auto const can_type{ cppinterop::get_canonical_type(
      cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(type))) };
    return can_type == untyped_object_ptr_type()
      || can_type == cppinterop::get_canonical_type(untyped_object_ref_type());
  }

  bool is_untyped_object_ref(jtl::ptr<void> const type)
  {
    auto const can_type{ cppinterop::get_canonical_type(
      cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(type))) };
    return can_type == cppinterop::get_canonical_type(untyped_object_ref_type());
  }

  jtl::ptr<void> base_type(jtl::ptr<void> type)
  {
    type = cppinterop::get_non_reference_type(type);
    while(cppinterop::is_pointer_type(type))
    {
      type = cppinterop::get_pointee_type(type);
    }
    return type;
  }

  static jtl::ptr<void> oref_template()
  {
    static jtl::ptr<void> const ret{ cppinterop::get_underlying_scope(
      cppinterop::get_scope_from_complete_name("jank::runtime::oref")) };
    return ret;
  }

  /* TODO: Support for typed object raw pointers. */
  bool is_typed_object_ref(jtl::ptr<void> const type)
  {
    auto const can_type{ cppinterop::get_canonical_type(
      cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(type))) };
    /* TODO: Need underlying? */
    auto const scope{ cppinterop::get_underlying_scope(cppinterop::get_scope_from_type(can_type)) };
    return !is_untyped_object(can_type) && scope
      && cppinterop::is_template_specialization_of(scope, oref_template());
  }

  bool is_any_object(jtl::ptr<void> type)
  {
    return is_untyped_object(type) || is_typed_object_ref(type);
  }

  bool is_any_object_ref(jtl::ptr<void> type)
  {
    return is_untyped_object_ref(type) || is_typed_object_ref(type);
  }

  /* Clang treats int, long, float, etc as built-in, but not pointers. I consider
   * all of them built-in, but to not confuse the nomenclature, I'm calling them
   * primitives instead. */
  bool is_primitive(jtl::ptr<void> const type)
  {
    return cppinterop::is_builtin(type) || cppinterop::is_pointer_type(type)
      || cppinterop::is_array_type(type) || cppinterop::is_enum_type(type);
  }

  bool is_incomplete(jtl::ptr<void> const type)
  {
    return Cpp::IsVoid(type) || !Cpp::IsComplete(type);
  }

  bool is_empty_list_initializable(jtl::ptr<void> type)
  {
    clang::QualType const T = clang::QualType::getFromOpaquePtr(type);
    auto &sema = runtime::__rt_ctx->jit_prc.interpreter->getSema();

    clang::SourceLocation loc;
    auto init_list_result = sema.ActOnInitList(loc, {}, loc);

    if(init_list_result.isInvalid())
    {
      return false;
    }

    auto *init_list = llvm::cast<clang::InitListExpr>(init_list_result.get());

    clang::Expr *args[] = { init_list };
    auto const entity = clang::InitializedEntity::InitializeTemporary(T);
    auto const kind = clang::InitializationKind::CreateDirectList(loc);
    clang::InitializationSequence sequence(sema, entity, kind, args);

    return !sequence.Failed();
  }

  /* The C++ is_constructible trait doesn't include reference construction from values
   * of the same type, so we do that here. */
  bool is_constructible(jtl::ptr<void> const to_type, jtl::ptr<void> const from_type)
  {
    auto const res{ cppinterop::is_constructible(to_type, from_type) };
    if(res)
    {
      return res;
    }

    if(cppinterop::is_reference_type(to_type) && !cppinterop::is_reference_type(from_type))
    {
      return cppinterop::get_canonical_type(cppinterop::get_non_reference_type(to_type))
        == cppinterop::get_canonical_type(from_type);
    }

    return false;
  }

  /* TODO: Remove entirely. */
  jtl::ptr<void> expression_type(expression_ref const expr)
  {
    return expr->get_type();
  }

  bool is_c_string(jtl::ptr<void> const type)
  {
    return (cppinterop::is_array_type(type)
            && cppinterop::get_canonical_type(
                 cppinterop::get_type_without_cv(cppinterop::get_array_element_type(type)))
              == char_type());
  }

  jtl::ptr<void> mutable_type(jtl::ptr<void> const type)
  {
    /* foo_ref => object_ref */
    if(is_typed_object_ref(type))
    {
      return untyped_object_ref_type();
    }
    if(is_c_string(type))
    {
      return untyped_object_ref_type();
    }

    /* foo const & => foo */
    /* foo const => foo */
    if(cppinterop::is_const_type(cppinterop::get_non_reference_type(type)))
    {
      return cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(type));
    }
    /* void & => object_ref */
    /* void => object_ref */
    if(cppinterop::is_void(cppinterop::get_non_reference_type(type)))
    {
      return untyped_object_ref_type();
    }

    return type;
  }

  /* Returns the two types, in a pair, ordered with the first type being the "most native".
   * The ordering is based on these rules:
   *
   * 1. (most native) Non-jank object (i.e. int, std::string, etc)
   * 2. Typed jank object
   * 3. (least native) Untyped jank object
   */
  std::pair<jtl::ptr<void>, jtl::ptr<void>>
  select_most_native_type(jtl::ptr<void> const left, jtl::ptr<void> const right)
  {
    auto const is_left_any_object{ is_any_object(left) };
    auto const is_right_any_object{ is_any_object(right) };
    auto const is_left_typed_object{ is_typed_object_ref(left) };
    auto const is_right_typed_object{ is_typed_object_ref(right) };

    if(!is_left_any_object)
    {
      return { left, right };
    }
    if(!is_right_any_object)
    {
      return { right, left };
    }
    if(is_left_typed_object)
    {
      return { left, right };
    }
    if(is_right_typed_object)
    {
      return { right, left };
    }

    return { left, right };
  }

  jtl::ptr<void> expression_scope(expression_ref const expr)
  {
    return visit_expr(
      [](auto const typed_expr) -> jtl::ptr<void> {
        using T = typename decltype(typed_expr)::value_type;

        if constexpr(jtl::is_same<T, expr::cpp_value>)
        {
          return typed_expr->scope;
        }
        else
        {
          return nullptr;
        }
      },
      expr);
  }

  /* Void is a special case which gets turned into nil, but only in some circumstances. */
  jtl::ptr<void> non_void_expression_type(expression_ref const expr)
  {
    auto const type{ expression_type(expr) };
    jank_debug_assert(type);
    if(cppinterop::is_void(type))
    {
      return untyped_object_ref_type();
    }
    return type;
  }

  jtl::ptr<void> non_void_type(jtl::ptr<void> const type)
  {
    if(cppinterop::is_void(type))
    {
      return nil_ref_type();
    }
    return type;
  }

  jtl::string_result<std::vector<cppinterop::clang_type>>
  find_best_arg_types_with_conversions(std::vector<cppinterop::clang_decl> const &fns,
                                       std::vector<cppinterop::clang_type> const &arg_types,
                                       bool const is_member_call)
  {
    auto const member_offset{ (is_member_call ? 1 : 0) };
    auto const arg_count{ arg_types.size() - member_offset };
    usize max_arg_count{};
    std::vector<cppinterop::clang_decl> matching_fns;

    /* First rule out any fns not matching the arity we've specified. However, note that C++
     * fns can have default arguments which needn't be specified. */
    for(auto const fn : fns)
    {
      auto const num_args{ cppinterop::get_function_num_args(fn) };
      if(cppinterop::is_function_deleted(fn))
      {
        continue;
      }
      if(cppinterop::get_function_required_args(fn) <= arg_count && arg_count <= num_args)
      {
        matching_fns.emplace_back(fn);
        max_arg_count = std::max<usize>(max_arg_count, num_args);
      }
    }

    std::vector<cppinterop::clang_type> converted_args{ arg_types };

    /* If any arg can be implicitly converted to multiple functions, we have an ambiguity.
     * The user will need to specify the correct type by using a cast. */
    for(usize arg_idx{}; arg_idx < arg_count; ++arg_idx)
    {
      /* If our input argument here isn't an object ptr, there's no implicit conversion
       * we're going to consider. Skip to the next argument. */
      auto const arg_type{ cppinterop::get_non_reference_type(arg_types[arg_idx + member_offset]) };
      auto const is_arg_untyped_obj{ is_untyped_object(arg_type) };
      auto const is_arg_typed_obj{ is_typed_object_ref(arg_type) };
      auto const is_arg_obj{ is_arg_untyped_obj || is_arg_typed_obj };

      jtl::option<usize> needed_conversion;
      for(usize fn_idx{}; fn_idx < matching_fns.size(); ++fn_idx)
      {
        auto const param_type{ cppinterop::get_function_arg_type(matching_fns[fn_idx], arg_idx) };
        if(!param_type)
        {
          continue;
        }
        if(is_implicitly_convertible(arg_types[arg_idx + member_offset], param_type))
        {
          continue;
        }
        auto const is_param_obj{ is_untyped_object(param_type) || is_typed_object_ref(param_type) };
        if(!is_arg_obj && !is_param_obj)
        {
          continue;
        }

        auto const trait_type{ is_arg_obj ? param_type : arg_type };
        if(is_trait_convertible(trait_type))
        {
          /* If we're handling trait conversion for a parameter which can be T&& and also a
           * T const& in another overload, we detect this case and prefer the T&&. Any other
           * scenarios where this parameter is trait convertible for both fns is considered
           * ambiguous. */
          bool apply{ true };
          if(needed_conversion.is_some())
          {
            auto const prev_param_type{
              cppinterop::get_function_arg_type(matching_fns[needed_conversion.unwrap()], arg_idx)
            };
            auto const same_type{ cppinterop::get_canonical_type(param_type)
                                  == cppinterop::get_canonical_type(prev_param_type) };
            auto const same_type_without_ref{
              cppinterop::get_canonical_type(
                cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(param_type)))
              == cppinterop::get_type_without_cv(
                cppinterop::get_canonical_type(cppinterop::get_non_reference_type(prev_param_type)))
            };
            if(same_type
               || (same_type_without_ref && cppinterop::is_rvalue_reference_type(param_type)
                   && cppinterop::get_value_category(prev_param_type)
                     == cppinterop::value_category::lvalue))
            {
              /* Overloads, including templates, which all accept the same type for this param
               * require the same conversion, so there's nothing ambiguous about it. The final
               * overload resolution will pick between them.
               *
               * Or, if we're comparing against lvalue ref vs rvalue ref, we'll also rely
               * on the final overload resolution. */
            }
            else if(same_type_without_ref && cppinterop::is_rvalue_reference_type(prev_param_type)
                    && cppinterop::get_value_category(param_type)
                      == cppinterop::value_category::lvalue)
            {
              apply = false;
            }
            else
            {
              return err("No matching overload was found. When considering automatic trait "
                         "conversions, this call is ambiguous.");
            }
          }

          if(apply)
          {
            needed_conversion = fn_idx;
          }
          converted_args[arg_idx + member_offset] = param_type;
        }
      }
    }

    return ok(std::move(converted_args));
  }

  namespace
  {
    /* Declaration order here is significant: rank_candidates sorts candidates by
     * ascending tier value, so earlier enumerators are treated as more relevant and
     * are placed earlier in the resulting candidate list.
     *
     * This doesn't follow the C++ standard for resolution ranking, since we're ranking
     * failures, not viable candidates. Our goal is to determine which failed candidates
     * are most likely what the user intended. */
    enum class candidate_rank_tier : u8
    {
      viable,
      deleted,
      access_violation,
      conversion_failure,
      const_mismatch,
      template_failure,
      arity_mismatch,
    };

    struct candidate_rank
    {
      candidate_rank_tier tier{};
      usize conversion_score{};
      usize arity_delta{};
    };

    struct ranked_fn
    {
      jtl::ptr<void> fn;
      candidate_rank rank{};
      Cpp::OverloadCandidateInfo cand_info;
    };

    ranked_fn rank_candidate(jtl::ptr<void> const fn,
                             std::vector<cppinterop::clang_type> const &arg_types,
                             std::vector<cppinterop::clang_decl> const &arg_scopes,
                             bool const is_member_call)
    {
      auto const arg_count{ is_member_call && !arg_types.empty() ? arg_types.size() - 1
                                                                 : arg_types.size() };
      auto const num_required_params{ cppinterop::get_function_required_args(fn) };
      auto const num_params{ cppinterop::get_function_num_args(fn) };
      auto const has_arity_mismatch{ (arg_count < num_required_params)
                                     || (!cppinterop::is_function_variadic(fn)
                                         && !cppinterop::is_function_variadic_template(fn)
                                         && num_params < arg_count) };
      auto const cand_info{ cppinterop::get_overload_candidate_info(fn, arg_types, arg_scopes) };

      if(cppinterop::is_function_deleted(fn))
      {
        return { fn, { candidate_rank_tier::deleted }, cand_info };
      }
      if(cppinterop::is_private_method(fn) || cppinterop::is_protected_method(fn))
      {
        return { fn, { candidate_rank_tier::access_violation }, cand_info };
      }
      if(has_arity_mismatch)
      {
        auto const arity_delta{ arg_count < num_required_params ? num_required_params - arg_count
                                                                : arg_count - num_required_params };
        return {
          fn,
          { candidate_rank_tier::arity_mismatch, 0, arity_delta },
          cand_info
        };
      }
      if(is_member_call && !arg_types.empty() && !cppinterop::is_const_method(fn)
         && !cppinterop::is_const_type(arg_types[0]))
      {
        return { fn, { candidate_rank_tier::const_mismatch }, cand_info };
      }

      if(cand_info.m_Viable)
      {
        return { fn, { candidate_rank_tier::viable }, cand_info };
      }
      if(cand_info.m_IsTemplateInstantiationFailure)
      {
        return { fn, { candidate_rank_tier::template_failure }, cand_info };
      }

      usize conversion_score{};
      for(auto const &argument : cand_info.m_Arguments)
      {
        switch(argument.m_Conversion)
        {
          case Cpp::OverloadCandidateConversion::Invalid:
            conversion_score += 3;
            break;
          case Cpp::OverloadCandidateConversion::UserDefined:
            conversion_score += 2;
            break;
          case Cpp::OverloadCandidateConversion::Implicit:
            conversion_score += 1;
            break;
          case Cpp::OverloadCandidateConversion::None:
            break;
        }
      }
      return {
        fn,
        { candidate_rank_tier::conversion_failure, conversion_score },
        cand_info
      };
    }

    error::candidate resolve_candidate(cppinterop::clang_decl const fn,
                                       jtl::immutable_string const &reason,
                                       bool const viable)
    {
      error::candidate ret;
      ret.signature = cppinterop::get_function_signature(fn);
      ret.reason = reason;
      ret.source = cppinterop::get_function_source_info(fn);
      ret.viable = viable;
      return ret;
    }

    error::candidate resolve_candidate_impl(cppinterop::clang_decl const fn,
                                            std::vector<cppinterop::clang_type> const &arg_types,
                                            std::vector<cppinterop::clang_decl> const &arg_scopes,
                                            bool const viable)
    {
      auto ret{ resolve_candidate(fn, "", viable) };

      auto const cand_info{ cppinterop::get_overload_candidate_info(fn, arg_types, arg_scopes) };
      if(cand_info.m_IsTemplateInstantiationFailure)
      {
        ret.reason = "Template instantiation failure.";
        ret.clang_reason = cand_info.m_Reason;
        return ret;
      }

      /* TODO: Detect trait ambiguity, too. */
      if(viable)
      {
        ret.reason = "This candidate is ambiguous.";
      }

      for(usize i{}; i < cand_info.m_Arguments.size(); ++i)
      {
        auto arg_conversion{ error::argument_conversion_type::invalid };
        auto const param_type{ cand_info.m_Arguments[i].m_ParamType };
        auto arg_name{ cppinterop::get_function_arg_name(fn, i) };
        if(arg_name.empty())
        {
          arg_name = "arg" + std::to_string(i);
        }

        if(param_type)
        {
          auto const conversion{ determine_implicit_conversion(arg_types[i], param_type) };
          switch(conversion)
          {
            case implicit_conversion_action::unknown:
              if(ret.reason.empty())
              {
                ret.reason = util::format("No known conversion for argument `{}`.", arg_name);
              }
              break;
            case implicit_conversion_action::none:
              if(cppinterop::get_canonical_type(arg_types[i])
                   == cppinterop::get_canonical_type(param_type)
                 || (cppinterop::get_canonical_type(arg_types[i])
                     == cppinterop::get_canonical_type(cppinterop::get_type_with_const(param_type)))
                 || (cppinterop::get_canonical_type(cppinterop::get_type_with_const(arg_types[i]))
                     == cppinterop::get_canonical_type(
                       cppinterop::get_non_reference_type(param_type))))
              {
                arg_conversion = error::argument_conversion_type::none;
                break;
              }
              /* Fallthrough. */
            case implicit_conversion_action::cast:
              arg_conversion = error::argument_conversion_type::implicit;
              break;
            case implicit_conversion_action::into_object:
            case implicit_conversion_action::from_object:
              arg_conversion = error::argument_conversion_type::trait;
              break;
          }
        }

        ret.arguments.emplace_back(arg_name, arg_types[i], param_type, arg_conversion);
      }

      if(ret.reason.empty())
      {
        ret.reason = "See details below.";
        ret.clang_reason = cand_info.m_Reason;
      }

      return ret;
    }

    error::candidate resolve_candidate(ranked_fn const &ranked,
                                       std::vector<cppinterop::clang_type> const &arg_types,
                                       std::vector<cppinterop::clang_decl> const &arg_scopes,
                                       bool const is_member_call)
    {
      if(cppinterop::is_function_deleted(ranked.fn))
      {
        return resolve_candidate(ranked.fn, "This function is deleted.", false);
      }
      if(cppinterop::is_private_method(ranked.fn))
      {
        return resolve_candidate(ranked.fn, "This member function is private.", false);
      }
      if(cppinterop::is_protected_method(ranked.fn))
      {
        return resolve_candidate(ranked.fn, "This member function is protected.", false);
      }

      auto const num_required_params{ cppinterop::get_function_required_args(ranked.fn) };
      auto const num_params{ cppinterop::get_function_num_args(ranked.fn) };
      auto const arg_count{ is_member_call && !arg_types.empty() ? arg_types.size() - 1
                                                                 : arg_types.size() };
      if((arg_count < num_required_params)
         || (!cppinterop::is_function_variadic(ranked.fn)
             && !cppinterop::is_function_variadic_template(ranked.fn) && num_params < arg_count))
      {
        return resolve_candidate(
          ranked.fn,
          util::format("This function requires {} argument{}, but {} {} provided.",
                       num_required_params,
                       num_required_params == 1 ? "" : "s",
                       arg_count,
                       arg_count == 1 ? "was" : "were"),
          false);
      }

      if(is_member_call)
      {
        if(cppinterop::is_method(ranked.fn) && !arg_types.empty()
           && !cppinterop::is_const_method(ranked.fn) && cppinterop::is_const_type(arg_types[0]))
        {
          return resolve_candidate(
            ranked.fn,
            "This member function is non-const, but the invoking object is const.",
            false);
        }

        auto member_arg_types{ arg_types };
        member_arg_types.erase(member_arg_types.begin());
        return resolve_candidate_impl(ranked.fn,
                                      member_arg_types,
                                      arg_scopes,
                                      ranked.cand_info.m_Viable);
      }
      else
      {
        return resolve_candidate_impl(ranked.fn, arg_types, arg_scopes, ranked.cand_info.m_Viable);
      }
    }
  }

  native_vector<error::candidate>
  resolve_candidates(std::vector<cppinterop::clang_decl> const &fns,
                     std::vector<cppinterop::clang_type> const &arg_types,
                     std::vector<cppinterop::clang_decl> const &arg_scopes,
                     bool const is_member_call)
  {
    std::vector<ranked_fn> ranked_fns;
    ranked_fns.reserve(fns.size());
    for(auto const fn : fns)
    {
      ranked_fns.emplace_back(rank_candidate(fn, arg_types, arg_scopes, is_member_call));
    }

    std::ranges::stable_sort(ranked_fns, [](ranked_fn const &left, ranked_fn const &right) {
      if(left.rank.tier != right.rank.tier)
      {
        return left.rank.tier < right.rank.tier;
      }
      if(left.rank.tier == candidate_rank_tier::arity_mismatch
         && left.rank.arity_delta != right.rank.arity_delta)
      {
        return left.rank.arity_delta < right.rank.arity_delta;
      }
      return left.rank.conversion_score < right.rank.conversion_score;
    });

    native_vector<error::candidate> candidates;
    candidates.reserve(ranked_fns.size());
    for(auto const &ranked : ranked_fns)
    {
      candidates.emplace_back(resolve_candidate(ranked, arg_types, arg_scopes, is_member_call));
    }
    return candidates;
  }

  jtl::string_result<jtl::ptr<void>>
  find_best_overload(std::vector<cppinterop::clang_decl> const &fns,
                     std::vector<cppinterop::clang_type> &arg_types,
                     std::vector<cppinterop::clang_decl> const &arg_scopes)
  {
    if(fns.empty())
    {
      return ok(nullptr);
    }
    jank_debug_assert(arg_types.size() == arg_scopes.size());

    auto matches{ cppinterop::best_overload_match(fns, arg_types, arg_scopes) };
    if(!matches.empty())
    {
      auto const match{ matches[0] };
      if(matches.size() != 1)
      {
        return err(
          util::format("This call is ambiguous between {} different overloads.", matches.size()));
      }

      auto const member{ is_non_static_member_function(match) };
      if(cppinterop::is_function_deleted(match))
      {
        return err(util::format("The `{}` function cannot be called, since it's deleted.",
                                cppinterop::get_name(match)));
      }
      if(cppinterop::is_private_method(match))
      {
        return err(
          util::format("The `{}` function is private. It can only be accessed if it's public.",
                       cppinterop::get_name(match)));
      }
      if(cppinterop::is_protected_method(match))
      {
        return err(
          util::format("The `{}` function is protected. It can only be accessed if it's public.",
                       cppinterop::get_name(match)));
      }

      /* It's possible that we instantiated some unresolved templates during overload resolution.
       * To handle this, we modify the input arg types to convey their new type. Most cases, this
       * won't be different, but some design patterns require this.
       *
       * An example is `std::cout << std::endl`, since `endl` is actually a function template
       * which is parameterized on the char type and char traits. We don't have those until we
       * try to find an overload. */
      for(size_t i{ 0 }; i < arg_types.size() - member; ++i)
      {
        auto const scope{ arg_scopes[i + member] };
        if(scope && cppinterop::is_template(scope))
        {
          auto const new_type{ cppinterop::get_function_arg_type(match, i) };
          arg_types[i + member] = new_type;
        }
      }

      return match;
    }
    return ok(nullptr);
  }

  jtl::option<std::vector<cppinterop::clang_type>>
  find_aggregate_match_with_conversions(std::vector<cppinterop::clang_type> const &aggregate_types,
                                        std::vector<cppinterop::clang_type> const &arg_types)
  {
    if(aggregate_types.size() != arg_types.size())
    {
      return none;
    }

    std::vector<cppinterop::clang_type> converted_args{ arg_types };

    for(usize arg_idx{}; arg_idx < arg_types.size(); ++arg_idx)
    {
      /* If our input argument here isn't an object ptr, there's no implicit conversion
       * we're going to consider. Skip to the next argument. */
      auto const arg_type{ cppinterop::get_non_reference_type(arg_types[arg_idx]) };
      auto const is_arg_obj{ is_any_object(arg_type) };

      auto const param_type{ aggregate_types[arg_idx] };
      if(!param_type)
      {
        continue;
      }
      if(is_implicitly_convertible(arg_types[arg_idx], param_type))
      {
        continue;
      }
      auto const is_param_obj{ is_any_object(param_type) };
      if(!is_arg_obj && !is_param_obj)
      {
        continue;
      }

      auto const trait_type{ is_arg_obj ? param_type : arg_type };
      if(is_trait_convertible(trait_type))
      {
        converted_args[arg_idx] = param_type.data;
      }
      else
      {
        return none;
      }
    }

    return converted_args;
  }

  jtl::ptr<void> get_function_return_type(expression_ref const expr)
  {
    if(expr->kind == expression_kind::cpp_value)
    {
      auto const source{ expr::static_box_cast<expr::cpp_value>(expr) };
      auto const type{ cppinterop::get_non_reference_type(source->type) };
      if(cppinterop::is_function_pointer_type(type))
      {
        return cppinterop::get_function_return_type_from_type(type);
      }
      return analyze::cppinterop::get_function_return_type(source->scope);
    }

    /* TODO: Handle other cases? */
    return nullptr;
  }

  jtl::ptr<void> get_function_parameter_type(expression_ref const expr, usize const param_idx)
  {
    if(expr->kind == expression_kind::cpp_value)
    {
      auto const source{ expr::static_box_cast<expr::cpp_value>(expr) };
      auto const type{ cppinterop::get_non_reference_type(source->type) };
      if(cppinterop::is_function_pointer_type(type))
      {
        return cppinterop::get_function_arg_type_from_type(type, param_idx);
      }
      return analyze::cppinterop::get_function_arg_type(source->scope, param_idx);
    }

    /* TODO: Handle other cases? */
    return nullptr;
  }

  /* TODO: Cache result. */
  bool is_trait_convertible(jtl::ptr<void> const type)
  {
    auto const locked_interpreter{ runtime::__rt_ctx->jit_prc.interpreter.lock() };
    static auto const convert_template{ cppinterop::get_scope_from_complete_name(
      "jank::runtime::convert") };
    Cpp::TemplateArgInfo const arg{ cppinterop::get_canonical_type(
      cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(type))) };
    clang::Sema::SFINAETrap const trap{ (*locked_interpreter)->getSema(), true };
    Cpp::TCppScope_t instantiation{};
    {
      auto &diag{ (*locked_interpreter)->getCompilerInstance()->getDiagnostics() };
      auto old_client{ diag.takeClient() };
      diag.setClient(new clang::IgnoringDiagConsumer{}, true);
      util::scope_exit const finally{ [&] { diag.setClient(old_client.release(), true); } };
      instantiation = cppinterop::instantiate_template(convert_template, &arg, 1);
    }
    return !trap.hasErrorOccurred() && cppinterop::is_complete(instantiation);
  }

  /* TODO: Cache result. */
  bool is_trait_convertible(jtl::ptr<void> const type, jtl::ptr<void> const object_type)
  {
    auto const locked_interpreter{ runtime::__rt_ctx->jit_prc.interpreter.lock() };
    static auto const box_template{ cppinterop::get_scope_from_complete_name(
      "jank::runtime::can_box_as") };
    std::array<Cpp::TemplateArgInfo, 2> const args{
      Cpp::TemplateArgInfo{ cppinterop::get_canonical_type(
        cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(type))) },
      Cpp::TemplateArgInfo{ cppinterop::get_canonical_type(
        cppinterop::get_type_without_cv(cppinterop::get_non_reference_type(object_type))) }
    };
    clang::Sema::SFINAETrap const trap{ (*locked_interpreter)->getSema(), true };
    Cpp::TCppScope_t instantiation{};
    {
      auto &diag{ (*locked_interpreter)->getCompilerInstance()->getDiagnostics() };
      auto old_client{ diag.takeClient() };
      diag.setClient(new clang::IgnoringDiagConsumer{}, true);
      util::scope_exit const finally{ [&] { diag.setClient(old_client.release(), true); } };
      instantiation = cppinterop::instantiate_template(box_template, args.data(), args.size());
    }
    return !trap.hasErrorOccurred() && cppinterop::is_complete(instantiation);
  }

  usize offset_to_typed_object_base(jtl::ptr<void> const type)
  {
    jank_debug_assert(is_typed_object_ref(type));
    auto const can_type{ cppinterop::get_canonical_type(type) };
    auto const scope{ cppinterop::get_underlying_scope(
      cppinterop::get_named("value_type", cppinterop::get_scope_from_type(can_type))) };
    jank_debug_assert(scope);
    auto const base{ cppinterop::lookup_datamember("base", scope) };
    jank_debug_assert(base);
    auto const offset{ cppinterop::get_variable_offset(base, scope) };
    return offset;
  }

  jtl::option<Cpp::Operator> match_operator(jtl::immutable_string const &name)
  {
    static native_unordered_map<jtl::immutable_string, Cpp::Operator> const operators{
      {    "+",                Cpp::OP_Plus },
      {    "-",               Cpp::OP_Minus },
      {    "*",                Cpp::OP_Star },
      {    "/",               Cpp::OP_Slash },
      {    "%",             Cpp::OP_Percent },
      {   "++",            Cpp::OP_PlusPlus },
      {   "--",          Cpp::OP_MinusMinus },
      {   "==",          Cpp::OP_EqualEqual },
      {   "!=",        Cpp::OP_ExclaimEqual },
      {    ">",             Cpp::OP_Greater },
      {    "<",                Cpp::OP_Less },
      {   ">=",        Cpp::OP_GreaterEqual },
      {   "<=",           Cpp::OP_LessEqual },
      {  "<=>",           Cpp::OP_Spaceship },
      {    "!",             Cpp::OP_Exclaim },
      {    "~",               Cpp::OP_Tilde },
      {    "&",                 Cpp::OP_Amp },
      {    "|",                Cpp::OP_Pipe },
      {    "^",               Cpp::OP_Caret },
      {   "<<",            Cpp::OP_LessLess },
      {   ">>",      Cpp::OP_GreaterGreater },
      {    "=",               Cpp::OP_Equal },
      {   "+=",           Cpp::OP_PlusEqual },
      {   "-=",          Cpp::OP_MinusEqual },
      {   "*=",           Cpp::OP_StarEqual },
      {   "/=",          Cpp::OP_SlashEqual },
      {   "%=",        Cpp::OP_PercentEqual },
      {   "&=",            Cpp::OP_AmpEqual },
      {   "|=",           Cpp::OP_PipeEqual },
      {   "^=",          Cpp::OP_CaretEqual },
      {  "<<=",       Cpp::OP_LessLessEqual },
      {  ">>=", Cpp::OP_GreaterGreaterEqual },
      { "aget",           Cpp::OP_Subscript },
      /* This is not accessible through jank's syntax, but we use it internally. */
      {   "()",                Cpp::OP_Call }
    };

    auto const op{ operators.find(name) };
    if(op != operators.end())
    {
      return op->second;
    }
    return none;
  }

  jtl::option<jtl::immutable_string> operator_name(Cpp::Operator const op)
  {
    static native_unordered_map<Cpp::Operator, jtl::immutable_string> const operators{
      {                Cpp::OP_Plus,    "+" },
      {               Cpp::OP_Minus,    "-" },
      {                Cpp::OP_Star,    "*" },
      {               Cpp::OP_Slash,    "/" },
      {             Cpp::OP_Percent,    "%" },
      {            Cpp::OP_PlusPlus,   "++" },
      {          Cpp::OP_MinusMinus,   "--" },
      {          Cpp::OP_EqualEqual,   "==" },
      {        Cpp::OP_ExclaimEqual,   "!=" },
      {             Cpp::OP_Greater,    ">" },
      {                Cpp::OP_Less,    "<" },
      {        Cpp::OP_GreaterEqual,   ">=" },
      {           Cpp::OP_LessEqual,   "<=" },
      {           Cpp::OP_Spaceship,  "<=>" },
      {             Cpp::OP_Exclaim,    "!" },
      {               Cpp::OP_Tilde,    "~" },
      {                 Cpp::OP_Amp,    "&" },
      {                Cpp::OP_Pipe,    "|" },
      {               Cpp::OP_Caret,    "^" },
      {            Cpp::OP_LessLess,   "<<" },
      {      Cpp::OP_GreaterGreater,   ">>" },
      {               Cpp::OP_Equal,    "=" },
      {           Cpp::OP_PlusEqual,   "+=" },
      {          Cpp::OP_MinusEqual,   "-=" },
      {           Cpp::OP_StarEqual,   "*=" },
      {          Cpp::OP_SlashEqual,   "/=" },
      {        Cpp::OP_PercentEqual,   "%=" },
      {            Cpp::OP_AmpEqual,   "&=" },
      {           Cpp::OP_PipeEqual,   "|=" },
      {          Cpp::OP_CaretEqual,   "^=" },
      {       Cpp::OP_LessLessEqual,  "<<=" },
      { Cpp::OP_GreaterGreaterEqual,  ">>=" },
      {           Cpp::OP_Subscript, "aget" },
      {                Cpp::OP_Call,   "()" }
    };

    auto const name{ operators.find(op) };
    if(name != operators.end())
    {
      return name->second;
    }
    return none;
  }

  jtl::result<void, error_ref> ensure_convertible(expression_ref const expr)
  {
    auto const type{ expression_type(expr) };
    if(!is_any_object(type) && !is_trait_convertible(type))
    {
      return error::analyze_invalid_cpp_conversion(
        util::format("This function returns a native object of type `{}` that is not convertible "
                     "to a jank runtime object.",
                     cppinterop::get_type_as_string(type)),
        runtime::object_source(expr->form));
    }
    return ok();
  }

  void aggregate_initialization_types_impl(jtl::ptr<void> const scope,
                                           std::vector<cppinterop::clang_type> &member_types)
  {
    auto const num_bases{ cppinterop::get_num_bases(scope) };
    for(usize i{}; i != num_bases; ++i)
    {
      auto const base{ cppinterop::get_base_class(scope, i) };
      aggregate_initialization_types_impl(base, member_types);
    }

    std::vector<cppinterop::clang_type> members;
    cppinterop::get_datamembers(scope, members);
    /* Clang flattens the members of anonymous unions and structs into the enclosing record, but
     * an anonymous union only takes a single initializer, which goes to its first member. */
    jtl::ptr<void> last_union{};
    for(auto const member : members)
    {
      auto const parent{ cppinterop::get_parent_scope(member) };
      if(parent && parent != scope && cppinterop::is_union(parent))
      {
        if(parent == last_union)
        {
          continue;
        }
        last_union = parent;
      }
      else
      {
        last_union = nullptr;
      }

      auto const member_type{ cppinterop::get_type_from_scope(member) };
      member_types.emplace_back(member_type);
    }
  }

  /* When we're aggregate initializing a type, we need to recursively know all of its base types,
   * and their base types, to build the correct order of members and their types. */
  std::vector<cppinterop::clang_type> aggregate_initialization_types(jtl::ptr<void> const scope)
  {
    std::vector<jtl::ptr<void>> member_types;
    aggregate_initialization_types_impl(scope, member_types);
    return member_types;
  }

  jtl::string_result<branch_common_type>
  find_branch_common_type(expression_ref const then_expr,
                          jtl::option<expression_ref> const &else_expr_opt,
                          bool const has_recur)
  {
    auto const then_type{ cpp_util::expression_type(then_expr) };
    auto const else_type{ else_expr_opt.is_some()
                            ? cpp_util::expression_type(else_expr_opt.unwrap())
                            : cpp_util::untyped_object_ref_type() };
    auto const is_then_object{ cpp_util::is_any_object(then_type) };
    auto const is_else_object{ cpp_util::is_any_object(else_type) };
    auto const is_then_convertible{ cpp_util::is_trait_convertible(then_type) };
    auto const is_else_convertible{ cpp_util::is_trait_convertible(else_type) };
    auto const common_type{ cppinterop::get_common_type(then_type, else_type) };
    auto const is_same_type{ cppinterop::get_canonical_type(then_type)
                             == cppinterop::get_canonical_type(else_type) };
    auto const is_compatible{ cpp_util::is_implicitly_assignable(then_type, else_type)
                              || cpp_util::is_implicitly_assignable(else_type, then_type)
                              || common_type };

    /* If one of the branches has a native type, we need to match one of these scenarios.
     *
     * 1. The other branch has the same native type.
     * 2. The other branch has a native type and the two native types are compatible.
     * 3. The other branch has an object type and the native branch is trait convertible.
     * 4. Both branches are trait convertible.
     * 5. One of the branches recurs, meaning we have no comparison to do.
     *
     * If neither of these are the case, we have an error. */
    if(is_same_type || is_compatible
       || ((is_else_object && is_then_convertible) || (is_then_object && is_else_convertible))
       || (is_then_convertible && is_else_convertible) || has_recur)
    {
      auto const then_needs_conversion{ !is_same_type && (is_else_object || !is_compatible)
                                        && is_then_convertible && is_else_convertible };
      auto const else_needs_conversion{ !is_same_type && (is_then_object || !is_compatible)
                                        && is_else_convertible && is_then_convertible };
      auto const final_then_type{ then_needs_conversion ? cpp_util::untyped_object_ref_type()
                                                        : then_expr->get_type() };
      auto const final_else_type{ else_expr_opt.is_some() && !else_needs_conversion
                                    ? else_expr_opt.unwrap()->get_type()
                                    : cpp_util::untyped_object_ref_type() };
      auto [chosen_type, other_type]{ cpp_util::select_most_native_type(
        cpp_util::non_void_type(final_else_type),
        cpp_util::non_void_type(final_then_type)) };
      auto const final_is_same_type{
        (cppinterop::get_canonical_type(final_then_type)
         == cppinterop::get_canonical_type(final_else_type))
        /* Arrays are pushed to use the common type instead, since they can't be assigned. */
        && !cppinterop::is_array_type(final_then_type)
      };
      auto const final_common_type{ cppinterop::get_common_type(final_then_type, final_else_type) };

      /* If we have a typed object on one side, and anything other than that same typed object
       * on the other side, we need to type-erase to find the common type.
       *
       * We also calculate the types again, since they may have changed due to the implicit
       * conversions above. */
      if(cpp_util::is_typed_object_ref(chosen_type) && cpp_util::is_any_object(other_type)
         && cppinterop::get_canonical_type(chosen_type)
           != cppinterop::get_canonical_type(other_type))
      {
        chosen_type = cpp_util::untyped_object_ref_type();
      }
      else if(!final_is_same_type && final_common_type)
      {
        chosen_type = final_common_type;
      }
      /* If the chosen type is implicitly convertible to the other type, and both are native types,
       * we fall into option 2 from above. In that case, we actually want the other type.
       *
       * Example: if branch returning std::string and C string literal. Regardless of which branch
       * it's in, we want to take the std::string as our chosen type. */
      else if(!cpp_util::is_any_object(chosen_type) && !cpp_util::is_any_object(other_type)
              && is_compatible && cpp_util::is_implicitly_convertible(chosen_type, other_type))
      {
        std::swap(chosen_type, other_type);
      }

      return branch_common_type{ chosen_type, then_needs_conversion, else_needs_conversion };
    }
    else
    {
      return err(util::format("Mismatched branch types `{}` and `{}`. Each branch must have the "
                              "same type, a common type, or a trait conversion.",
                              cpp_util::get_qualified_type_name(then_type),
                              cpp_util::get_qualified_type_name(else_type)));
    }
  }

  /* By the time we get here, we know that the types are compatible in *some* fashion. This
   * is because we only apply this after using Clang to match types in the first place.
   * However, Clang doesn't tell us what needs to happen, so we then need to figure that
   * out ourselves. The benefit, though, is that we're not checking *if* two types are compatible.
   * We're checking *how* they're compatible. In other words, we're checking what we need to
   * do in order to make them compatible, with the knowledge that there's something we can do. */
  implicit_conversion_action
  determine_implicit_conversion(jtl::ptr<void> expr_type, jtl::ptr<void> const expected_type)
  {
    //util::println("determine_implicit_conversion expr type {} (canon {}), expected type {} (canon "
    //              "{}), underlying "
    //              "subclass {}",
    //              cppinterop::get_type_as_string(expr_type),
    //              cppinterop::get_type_as_string(cppinterop::get_canonical_type(expr_type)),
    //              cppinterop::get_type_as_string(expected_type),
    //              cppinterop::get_type_as_string(cppinterop::get_canonical_type(expected_type)),
    //              cppinterop::is_type_derived_from(cppinterop::get_underlying_type(expr_type),
    //                                               cppinterop::get_underlying_type(expected_type)));

    expr_type = cppinterop::get_non_reference_type(expr_type);
    if(cppinterop::get_canonical_type(expr_type) == cppinterop::get_canonical_type(expected_type)
       || (cppinterop::get_canonical_type(expr_type)
           == cppinterop::get_canonical_type(cppinterop::get_type_with_const(expected_type)))
       || (cppinterop::get_canonical_type(cppinterop::get_type_with_const(expr_type))
           == cppinterop::get_canonical_type(cppinterop::get_non_reference_type(expected_type)))
       || cppinterop::is_type_derived_from(cppinterop::get_canonical_type(expr_type),
                                           cppinterop::get_canonical_type(expected_type))
       || (is_untyped_object(expr_type) && is_untyped_object(expected_type)))
    {
      return implicit_conversion_action::none;
    }

    if(is_untyped_object(expected_type) && is_typed_object_ref(expr_type))
    {
      return implicit_conversion_action::none;
    }

    if(is_typed_object_ref(expected_type) && is_untyped_object(expr_type))
    {
      return implicit_conversion_action::from_object;
    }

    /* We can only allow an `into_object` action under these conditions, assuming the
      * value type is trait convertible:
      *
      * 1. The expected type is a type-erased object
      * 2. The value type is integral
      * 3. The expected type is a typed object and we do a `can_box_as` check
      *
      * The second case is an edge case built around the third case, since the `can_box_as`
      * check will fail for integral types since the `into_object` function on the integral
      * trait will return an `object_ref` rather then a typed object. This is because it might
      * be a `small_integer` or an `integer` and we can only know at runtime. */
    if((is_any_object(expected_type) && is_trait_convertible(expr_type))
       && (!is_typed_object_ref(expected_type) || is_any_object(expr_type)
           || (cppinterop::is_integral(expr_type) && !is_bool(expr_type)
               && cppinterop::get_canonical_type(cppinterop::get_type_without_cv(
                    cppinterop::get_non_reference_type(expected_type)))
                 == cppinterop::get_canonical_type(integer_ref_type()))
           || is_trait_convertible(expr_type, expected_type)))
    {
      return implicit_conversion_action::into_object;
    }

    if(is_any_object(expr_type) && is_trait_convertible(expected_type))
    {
      return implicit_conversion_action::from_object;
    }

    if(/* Up cast. */
       cppinterop::is_type_derived_from(cppinterop::get_underlying_type(expr_type),
                                        cppinterop::get_underlying_type(expected_type))
       /* Same type or adding reference. */
       || (cppinterop::get_canonical_type(expr_type)
             == cppinterop::get_canonical_type(cppinterop::get_non_reference_type(expected_type))
           && !cppinterop::is_reference_type(expr_type)
           && cppinterop::is_reference_type(expected_type))
       /* Matching nullptr to any pointer type or array parameter, which adjusts to a pointer. */
       || (is_nullptr(expr_type)
           && (cppinterop::is_pointer_type(expected_type)
               || cppinterop::is_array_type(expected_type)))
       /* TODO: Array size. */
       || (cppinterop::is_array_type(expr_type) && cppinterop::is_array_type(expected_type)
           && cppinterop::get_array_element_type(expr_type)
             == cppinterop::get_array_element_type(expected_type)))
    {
      return implicit_conversion_action::none;
    }

    if((cppinterop::is_pointer_type(expr_type) || cppinterop::is_array_type(expr_type))
       && (cppinterop::is_pointer_type(expected_type) || cppinterop::is_array_type(expected_type)))
    {
      auto const expr_pointee_type{ cppinterop::get_pointee_type(expr_type) };
      auto const expected_pointee_type{ cppinterop::get_pointee_type(expected_type) };
      if(cppinterop::is_void(expr_pointee_type) || cppinterop::is_void(expected_pointee_type))
      {
        return implicit_conversion_action::none;
      }

      auto const res{ determine_implicit_conversion(expr_pointee_type, expected_pointee_type) };
      switch(res)
      {
        case implicit_conversion_action::none:
          return res;
        case implicit_conversion_action::unknown:
        case implicit_conversion_action::into_object:
        case implicit_conversion_action::from_object:
        case implicit_conversion_action::cast:
          return implicit_conversion_action::unknown;
      }
    }

    if(cppinterop::is_constructible(expected_type, expr_type))
    {
      return implicit_conversion_action::cast;
    }

    return implicit_conversion_action::unknown;
  }
}
