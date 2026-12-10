#include <jank/analyze/expr/cpp_new.hpp>
#include <jank/analyze/cppinterop.hpp>
#include <jank/detail/to_runtime_data.hpp>

namespace jank::analyze::expr
{
  using namespace jank::runtime;

  cpp_new::cpp_new(expression_position const position,
                   local_frame_ptr const frame,
                   bool const needs_box,
                   object_ref const form,
                   jtl::ptr<void> const type,
                   expression_ref const value_expr)
    : expression{ expr_kind, position, frame, needs_box, form }
    , type{ type }
    , value_expr{ value_expr }
  {
  }

  void cpp_new::propagate_position(expression_position const pos)
  {
    position = pos;
  }

  object_ref cpp_new::to_runtime_data() const
  {
    /* TODO: Fill in. */
    return merge(expression::to_runtime_data(), obj::persistent_array_map::create_unique());
  }

  void cpp_new::walk(std::function<void(jtl::ref<expression>)> const &f)
  {
    f(value_expr);
    expression::walk(f);
  }

  jtl::ptr<void> cpp_new::get_type() const
  {
    if(cppinterop::is_array_type(type))
    {
      return cppinterop::get_pointer_type(cppinterop::get_array_element_type(type));
    }
    return cppinterop::get_pointer_type(type);
  }
}
