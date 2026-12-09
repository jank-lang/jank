#pragma once

#include <jank/runtime/obj/symbol.hpp>
#include <jank/runtime/obj/persistent_hash_map.hpp>
#include <jank/analyze/expr/do.hpp>

namespace jank::analyze
{
  using local_binding_ptr = jtl::ptr<struct local_binding>;
}

namespace jank::analyze::expr
{
  using function_ref = jtl::ref<struct function>;

  /* TODO: Rename to function_arity_context. */
  struct function_context
  {
    static constexpr bool pointer_free{ false };

    jtl::ptr<function> fn;
    jtl::immutable_string name;
    jtl::immutable_string unique_name;
    usize param_count{};
    bool is_variadic{};
    /* Is recur used within this function? */
    bool is_recur_recursive{};
    /* Is there any named recrusion within this function (tail or otherwise)?
     * This counts any named recursion reference, not just calls. */
    bool is_named_recursive{};
    bool is_cpp_fn{};
    /* TODO: is_pure */
  };

  using function_context_ref = jtl::ref<function_context>;

  struct parameter
  {
    runtime::obj::symbol_ref name;
    jtl::ptr<void> type;
  };

  struct function_arity
  {
    runtime::object_ref to_runtime_data() const;

    jtl::ptr<void> return_type;
    native_vector<parameter> params;
    do_ref body;
    local_frame_ptr frame;
    function_context_ref fn_ctx;
  };

  struct arity_key
  {
    bool operator==(arity_key const &rhs) const;

    usize param_count{};
    bool is_variadic{};
  };

  struct function : expression
  {
    static constexpr expression_kind expr_kind{ expression_kind::function };

    function();
    function(expression_position position,
             local_frame_ptr frame,
             bool needs_box,
             runtime::object_ref form,
             jtl::immutable_string const &name,
             jtl::immutable_string const &unique_name,
             native_vector<function_arity> &&arities,
             runtime::obj::persistent_hash_map_ref const meta);

    /* Aggregates all `frame->captures` from each arity so that we can know the overall
     * captures for all arities of this fn. This is necessary for codegen to IR, since we
     * generate a context struct which is shared across all arities, even if one arity
     * doesn't use any captures. */
    native_unordered_map<runtime::obj::symbol_ref, local_binding_ptr> captures() const;
    runtime::object_ref to_runtime_data() const override;
    void walk(std::function<void(jtl::ref<expression>)> const &f) override;

    jtl::immutable_string name;
    jtl::immutable_string unique_name;
    native_vector<function_arity> arities;
    runtime::obj::persistent_hash_map_ref meta{};
    /* TODO: This should just be a function, rather than copying state from the arity
     * function contexts. */
    bool is_variadic{};
  };
}

namespace std
{
  template <>
  struct hash<jank::analyze::expr::arity_key>
  {
    size_t operator()(jank::analyze::expr::arity_key const &k) const noexcept;
  };
}
