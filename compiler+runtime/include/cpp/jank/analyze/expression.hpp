#pragma once

#include <jtl/ptr.hpp>

#include <jank/runtime/object.hpp>

namespace jank::analyze
{
  using local_frame_ptr = jtl::ptr<struct local_frame>;
  using local_frame_ref = jtl::ref<struct local_frame>;
  using local_binding_ref = jtl::ref<struct local_binding>;

  enum class expression_position : u8
  {
    /* Used for function arguments, let bindings, and other places where the value is
     * immediately consumed (not ignored). */
    value,
    /* Used for the first form of a call. */
    call,
    /* Used for body forms within a `do` which are not the last. */
    statement,
    /* Used for the very last form of a function. */
    tail,
    /* Used when only types are permitted (cpp/cast, cpp/new, etc). Types are also viable
     * in call position, in case we're calling a constructor. */
    type
  };

  constexpr char const *expression_position_str(expression_position const pos)
  {
    switch(pos)
    {
      case expression_position::value:
        return "value";
      case expression_position::call:
        return "call";
      case expression_position::statement:
        return "statement";
      case expression_position::tail:
        return "tail";
      case expression_position::type:
        return "type";
    }
    return "unknown";
  }

  enum class expression_kind : u8
  {
    uninitialized,
    def,
    var_deref,
    var_ref,
    call,
    primitive_literal,
    list,
    vector,
    map,
    set,
    function,
    recur,
    recursion_reference,
    named_recursion,
    local_reference,
    let,
    letfn,
    do_,
    if_,
    throw_,
    try_,
    case_,
    /* We use min/max to easily group interop expressions. */
    cpp_value_min,
    cpp_raw = cpp_value_min,
    cpp_type,
    cpp_value,
    cpp_literal,
    cpp_conversion,
    cpp_unsafe_cast,
    cpp_call,
    cpp_constructor_call,
    cpp_member_call,
    cpp_member_access,
    cpp_builtin_operator_call,
    cpp_box,
    cpp_unbox,
    cpp_new,
    cpp_delete,
    cpp_function,
    cpp_value_max = cpp_function,
  };

  constexpr char const *expression_kind_str(expression_kind const kind)
  {
    switch(kind)
    {
      case expression_kind::uninitialized:
        return "uninitialized";
      case expression_kind::def:
        return "def";
      case expression_kind::var_deref:
        return "var_deref";
      case expression_kind::var_ref:
        return "var_ref";
      case expression_kind::call:
        return "call";
      case expression_kind::primitive_literal:
        return "primitive_literal";
      case expression_kind::list:
        return "list";
      case expression_kind::vector:
        return "vector";
      case expression_kind::map:
        return "map";
      case expression_kind::set:
        return "set";
      case expression_kind::function:
        return "function";
      case expression_kind::recur:
        return "recur";
      case expression_kind::recursion_reference:
        return "recursion_reference";
      case expression_kind::named_recursion:
        return "named_recursion";
      case expression_kind::local_reference:
        return "local_reference";
      case expression_kind::let:
        return "let";
      case expression_kind::letfn:
        return "letfn";
      case expression_kind::do_:
        return "do_";
      case expression_kind::if_:
        return "if_";
      case expression_kind::throw_:
        return "throw_";
      case expression_kind::try_:
        return "try_";
      case expression_kind::case_:
        return "case_";
      case expression_kind::cpp_raw:
        return "cpp_raw";
      case expression_kind::cpp_type:
        return "cpp_type";
      case expression_kind::cpp_value:
        return "cpp_value";
      case expression_kind::cpp_literal:
        return "cpp_literal";
      case expression_kind::cpp_conversion:
        return "cpp_conversion";
      case expression_kind::cpp_unsafe_cast:
        return "cpp_unsafe_cast";
      case expression_kind::cpp_call:
        return "cpp_call";
      case expression_kind::cpp_constructor_call:
        return "cpp_constructor_call";
      case expression_kind::cpp_member_call:
        return "cpp_member_call";
      case expression_kind::cpp_member_access:
        return "cpp_member_access";
      case expression_kind::cpp_builtin_operator_call:
        return "cpp_builtin_operator_call";
      case expression_kind::cpp_box:
        return "cpp_box";
      case expression_kind::cpp_unbox:
        return "cpp_unbox";
      case expression_kind::cpp_new:
        return "cpp_new";
      case expression_kind::cpp_delete:
        return "cpp_delete";
      case expression_kind::cpp_function:
        return "cpp_function";
    }
    return "unknown";
  }

  /* Common base class for every expression. */
  struct expression
  {
    static constexpr bool pointer_free{ false };

    expression(expression_kind kind);
    expression(expression_kind kind,
               expression_position position,
               local_frame_ptr frame,
               bool needs_box);
    expression(expression_kind kind,
               expression_position position,
               local_frame_ptr frame,
               bool needs_box,
               runtime::object_ref form);
    virtual ~expression() = default;

    virtual void propagate_position(expression_position const pos);
    virtual runtime::object_ref to_runtime_data() const;
    virtual void walk(std::function<void(jtl::ref<expression>)> const &f);
    virtual jtl::ptr<void> get_type() const;

    expression_kind kind{};
    expression_position position{};
    local_frame_ptr frame;
    bool needs_box{ true };
    runtime::object_ref form{};
  };

  using expression_ref = jtl::ref<expression>;
  using expression_ptr = jtl::ptr<expression>;

  /* Captures both expressions and things which inherit from expression. */
  template <typename T>
  concept expression_like = std::convertible_to<T *, expression *>;
}
