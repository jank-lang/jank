#pragma once

#include <CppInterOp/CppInterOp.h>

#include <jtl/ptr.hpp>
#include <jtl/result.hpp>

#include <jank/analyze/expression.hpp>
#include <jank/analyze/cppinterop.hpp>
#include <jank/error.hpp>

namespace jank::analyze::cpp_util
{
  struct literal_value_result
  {
    jtl::ptr<void> fn_scope{};
    jtl::ptr<void> ret_type{};
    jtl::immutable_string function_code{};
  };

  jtl::string_result<void> instantiate_if_needed(jtl::ptr<void> const scope);
  jtl::string_result<jtl::ptr<void>>
  instantiate(jtl::ptr<void> const scope, native_vector<Cpp::TemplateArgInfo> const &args);

  jtl::ptr<void> resolve_type(jtl::immutable_string const &sym);
  jtl::string_result<jtl::ptr<void>> resolve_scope(jtl::immutable_string const &sym);
  jtl::string_result<jtl::ptr<void>> resolve_literal_type(jtl::immutable_string const &literal);
  jtl::string_result<literal_value_result>
  resolve_literal_value(jtl::immutable_string const &literal);
  native_vector<jtl::ptr<void>> find_adl_scopes(native_vector<jtl::ptr<void>> const &starters);

  jtl::immutable_string get_qualified_name(jtl::ptr<void> scope);
  jtl::immutable_string get_qualified_type_name(jtl::ptr<void> type);
  jtl::immutable_string get_qualified_truncated_type_name(jtl::ptr<void> type);
  void register_rtti(jtl::ptr<void> type);

  jtl::ptr<void> expression_type(expression_ref expr);
  jtl::ptr<void> mutable_type(jtl::ptr<void> const type);
  std::pair<jtl::ptr<void>, jtl::ptr<void>>
  select_most_native_type(jtl::ptr<void> const left, jtl::ptr<void> const right);
  jtl::ptr<void> non_void_expression_type(expression_ref expr);
  jtl::ptr<void> non_void_type(jtl::ptr<void> const type);
  jtl::ptr<void> expression_scope(expression_ref const expr);

  jtl::string_result<std::vector<cppinterop::clang_type>>
  find_best_arg_types_with_conversions(std::vector<cppinterop::clang_decl> const &fns,
                                       std::vector<cppinterop::clang_type> const &arg_types,
                                       bool is_member_call);

  native_vector<error::candidate>
  resolve_candidates(std::vector<cppinterop::clang_decl> const &,
                     std::vector<cppinterop::clang_type> const &arg_types,
                     std::vector<cppinterop::clang_decl> const &arg_scopes,
                     bool const is_member_call);

  jtl::string_result<jtl::ptr<void>>
  find_best_overload(std::vector<cppinterop::clang_decl> const &fns,
                     std::vector<cppinterop::clang_type> &arg_types,
                     std::vector<cppinterop::clang_decl> const &arg_scopes);

  jtl::option<std::vector<cppinterop::clang_type>>
  find_aggregate_match_with_conversions(std::vector<cppinterop::clang_type> const &aggregate_types,
                                        std::vector<cppinterop::clang_type> const &arg_types);

  jtl::ptr<void> get_function_return_type(expression_ref expr);
  jtl::ptr<void> get_function_parameter_type(expression_ref expr, usize param_idx);

  bool is_trait_convertible(jtl::ptr<void> type);
  bool is_trait_convertible(jtl::ptr<void> type, jtl::ptr<void> object_type);
  bool is_untyped_object(jtl::ptr<void> type);
  bool is_typed_object_ref(jtl::ptr<void> type);
  bool is_any_object(jtl::ptr<void> type);
  bool is_any_object_ref(jtl::ptr<void> type);
  bool is_primitive(jtl::ptr<void> type);
  bool is_incomplete(jtl::ptr<void> type);
  bool is_empty_list_initializable(jtl::ptr<void> type);
  bool is_constructible(jtl::ptr<void> to_type, jtl::ptr<void> from_type);
  bool is_member_function(jtl::ptr<void> scope);
  bool is_non_static_member_function(jtl::ptr<void> scope);
  bool is_nullptr(jtl::ptr<void> type);
  bool is_bool(jtl::ptr<void> type);
  bool is_implicitly_convertible(jtl::ptr<void> from, jtl::ptr<void> to);
  bool is_implicitly_assignable(jtl::ptr<void> from, jtl::ptr<void> to);
  bool is_pointer_to_void_conversion(jtl::ptr<void> from, jtl::ptr<void> to);

  jtl::ptr<void> base_type(jtl::ptr<void> type);

  jtl::ptr<void> untyped_object_ptr_type();
  jtl::ptr<void> untyped_object_ref_type();
  jtl::ptr<void> char_type();
  jtl::ptr<void> bool_type();
  jtl::ptr<void> int_type();
  jtl::ptr<void> long_type();
  jtl::ptr<void> long_long_type();
  jtl::ptr<void> double_type();
  jtl::ptr<void> nil_ref_type();
  jtl::ptr<void> var_type();
  jtl::ptr<void> integer_ref_type();
  jtl::ptr<void> persistent_list_ref_type();
  jtl::ptr<void> persistent_vector_ref_type();
  jtl::ptr<void> persistent_array_map_ref_type();
  jtl::ptr<void> persistent_hash_map_ref_type();
  jtl::ptr<void> persistent_hash_set_ref_type();
  jtl::ptr<void> jit_function_ref_type();
  jtl::ptr<void> jit_closure_ref_type();
  jtl::ptr<void> literal_type(runtime::object_ref const o, bool const is_boxed);
  jtl::ptr<void> literal_codegen_type(runtime::object_ref const o, bool const is_boxed);

  usize offset_to_typed_object_base(jtl::ptr<void> type);

  jtl::option<Cpp::Operator> match_operator(jtl::immutable_string const &name);
  jtl::option<jtl::immutable_string> operator_name(Cpp::Operator const op);

  jtl::result<void, error_ref> ensure_convertible(expression_ref const expr);

  std::vector<jtl::ptr<void>> aggregate_initialization_types(jtl::ptr<void> scope);

  struct branch_common_type
  {
    cppinterop::clang_type type;
    bool then_needs_conversion{};
    bool else_needs_conversion{};
  };

  jtl::string_result<branch_common_type>
  find_branch_common_type(expression_ref const then_expr_,
                          jtl::option<expression_ref> const &else_expr_opt_,
                          bool const has_recur);

  enum class implicit_conversion_action : u8
  {
    unknown,
    none,
    into_object,
    from_object,
    cast
  };

  constexpr char const *implicit_conversion_action_str(implicit_conversion_action const a)
  {
    switch(a)
    {
      case implicit_conversion_action::none:
        return "none";
      case implicit_conversion_action::into_object:
        return "into_object";
      case implicit_conversion_action::from_object:
        return "from_object";
      case implicit_conversion_action::cast:
        return "cast";
      case implicit_conversion_action::unknown:
      default:
        return "unknown";
    }
  }

  implicit_conversion_action
  determine_implicit_conversion(jtl::ptr<void> expr_type, jtl::ptr<void> const expected_type);
}
