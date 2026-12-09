#pragma once

#include <jank/runtime/obj/symbol.hpp>
#include <jank/analyze/expr/function.hpp>

namespace jank::analyze::expr
{
  using cpp_function_ref = jtl::ref<struct cpp_function>;

  struct cpp_function : expression
  {
    static constexpr expression_kind expr_kind{ expression_kind::cpp_function };

    cpp_function(expression_position position,
                 local_frame_ptr frame,
                 bool needs_box,
                 runtime::object_ref form,
                 jtl::immutable_string const &name,
                 jtl::immutable_string const &unique_name,
                 function_arity const &arity,
                 jtl::ptr<void> const type);

    /* Aggregates all `frame->captures` from each arity so that we can know the overall
     * captures for all arities of this fn. This is necessary for codegen to IR, since we
     * generate a context struct which is shared across all arities, even if one arity
     * doesn't use any captures. */
    native_unordered_map<runtime::obj::symbol_ref, local_binding_ptr> captures() const;
    runtime::object_ref to_runtime_data() const override;
    void walk(std::function<void(jtl::ref<expression>)> const &f) override;
    jtl::ptr<void> get_type() const override;

    jtl::immutable_string name;
    jtl::immutable_string unique_name;
    function_arity arity;
    jtl::ptr<void> type;
  };
}
