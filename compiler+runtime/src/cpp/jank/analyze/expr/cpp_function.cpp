#include <jank/analyze/expr/cpp_function.hpp>
#include <jank/detail/to_runtime_data.hpp>
#include <jank/analyze/local_frame.hpp>

namespace jank::analyze::expr
{
  using namespace jank::runtime;

  cpp_function::cpp_function(expression_position const position,
                             local_frame_ptr const frame,
                             bool const needs_box,
                             object_ref const form,
                             jtl::immutable_string const &name,
                             jtl::immutable_string const &unique_name,
                             function_arity const &arity,
                             jtl::ptr<void> const type)
    : expression{ expr_kind, position, frame, needs_box, form }
    , name{ name }
    , unique_name{ unique_name }
    , arity{ arity }
    , type{ type }
  {
  }

  native_unordered_map<obj::symbol_ref, analyze::local_binding_ptr> cpp_function::captures() const
  {
    native_unordered_map<obj::symbol_ref, analyze::local_binding_ptr> ret;
    for(auto const &capture : arity.frame->captures)
    {
      ret.emplace(capture.first, &capture.second.binding);
    }
    return ret;
  }

  object_ref cpp_function::to_runtime_data() const
  {
    auto arity_maps(make_box<obj::persistent_vector>());
    arity_maps = arity_maps->conj(arity.to_runtime_data());

    return merge(
      expression::to_runtime_data(),
      obj::persistent_array_map::create_unique(make_box("name"),
                                               jank::detail::to_runtime_data(name),
                                               make_box("unique_name"),
                                               jank::detail::to_runtime_data(unique_name),
                                               make_box("arities"),
                                               arity_maps));
  }

  void cpp_function::walk(std::function<void(jtl::ref<expression>)> const &f)
  {
    f(arity.body);
    expression::walk(f);
  }

  jtl::ptr<void> cpp_function::get_type() const
  {
    return type;
  }
}
