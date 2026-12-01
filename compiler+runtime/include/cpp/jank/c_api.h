#pragma once

#ifdef __cplusplus
extern "C"
{
#endif

  /***** TYPES *****
   *
   * jank uses opaque handles for object refs. They may not be valid pointers, since
   * jank uses NaN boxing. This means you should never dereference them directly or
   * try to cast them to another pointer type.
   *
   * Aside from that, jank uses fixed size numerics and you're expected to lean into this. */
  typedef void *jank_object_ref;

  typedef char jank_bool;

  typedef signed char jank_i8;
  typedef unsigned char jank_u8;

  typedef short jank_i16;
  typedef unsigned short jank_u16;

  typedef int jank_i32;
  typedef unsigned int jank_u32;

  typedef long long jank_i64;
  typedef unsigned long long jank_u64;

  typedef float jank_f32;
  typedef double jank_f64;

  typedef unsigned long long jank_uptr;
  typedef jank_uptr jank_usize;
  typedef jank_u32 jank_uhash;
  typedef jank_u8 jank_arity_flags;

  /***** ERROR HANDLING *****
   *
   * Functions which can fail never let a C++ exception escape. Instead, they record a
   * thread-local error and return a failure value.
   *
   * - NULL for functions returning a pointer or object ref
   * - Zero for numbers and booleans
   * - Nothing for void functions
   *
   * When the failure value is also a valid result, such as with numbers, check
   * `jank_error_occurred` to know if a new error occurred. A successful call does not clear
   * an existing error, so you check often. Call `jank_error_clear` before an operation
   * if you intend to check `jank_error_occurred` after it. A failing call replaces any
   * earlier error, losing track of it.
   *
   * Errors are opaque. You can only report them to see what's inside. Errors can come from a
   * jank compiler error, a thrown jank object, a C++ std::exception, or anything else which
   * was thrown. Use `jank_error_report` to print it. */
  typedef struct jank_error jank_error;

  /* Returns whether an error has occurred since the last clear. */
  jank_bool jank_error_occurred();
  /* Returns a borrowed pointer to the current thread-local error. The pointer is valid until the
   * next failing C API call on this thread, or until the next call to
   * `jank_error_clear` or `jank_error_take`. Returns NULL if there's no error. */
  jank_error const *jank_error_borrow();
  /* Returns an owned pointer to the current error, clearing the error slot at the same time.
   * This error must be freed with `jank_error_free`. Returns NULL if there's no error. */
  jank_error *jank_error_take();
  /* Clears any current error for the current thread. */
  void jank_error_clear();
  /* Frees the provided error. If the error is NULL, nothing happens. */
  void jank_error_free(jank_error *e);
  /* Prints the error, including any source snippet or stack trace, to stderr. This doesn't
   * clear or free the error. If the error is NULL, nothing happens. */
  void jank_error_report(jank_error const *e);

  /***** EVALUATION *****/
  jank_object_ref jank_read_string(jank_object_ref s);
  jank_object_ref jank_read_string_c(char const * const s);

  jank_object_ref jank_eval(jank_object_ref o);
  jank_object_ref jank_eval_file(jank_object_ref path);
  jank_object_ref jank_eval_file_c(char const * const path);

  /***** MODULES *****/
  void jank_require_c(char const * const ns);

  jank_object_ref jank_ns_intern(jank_object_ref sym);
  jank_object_ref jank_ns_intern_c(char const * const sym);

  /***** VARS *****/
  jank_object_ref jank_var_intern(jank_object_ref ns, jank_object_ref name);
  jank_object_ref jank_var_intern_c(char const * const ns, char const * const name);
  jank_object_ref jank_var_bind_root(jank_object_ref var, jank_object_ref val);
  jank_object_ref jank_var_set_dynamic(jank_object_ref var, jank_object_ref dynamic);

  /***** FUNCTION CALLS *****/
  jank_object_ref jank_call0(jank_object_ref f);
  jank_object_ref jank_call1(jank_object_ref f, jank_object_ref a1);
  jank_object_ref jank_call2(jank_object_ref f, jank_object_ref a1, jank_object_ref a2);
  jank_object_ref
  jank_call3(jank_object_ref f, jank_object_ref a1, jank_object_ref a2, jank_object_ref a3);
  jank_object_ref jank_call4(jank_object_ref f,
                             jank_object_ref a1,
                             jank_object_ref a2,
                             jank_object_ref a3,
                             jank_object_ref a4);
  jank_object_ref jank_call5(jank_object_ref f,
                             jank_object_ref a1,
                             jank_object_ref a2,
                             jank_object_ref a3,
                             jank_object_ref a4,
                             jank_object_ref a5);
  jank_object_ref jank_call6(jank_object_ref f,
                             jank_object_ref a1,
                             jank_object_ref a2,
                             jank_object_ref a3,
                             jank_object_ref a4,
                             jank_object_ref a5,
                             jank_object_ref a6);
  jank_object_ref jank_call7(jank_object_ref f,
                             jank_object_ref a1,
                             jank_object_ref a2,
                             jank_object_ref a3,
                             jank_object_ref a4,
                             jank_object_ref a5,
                             jank_object_ref a6,
                             jank_object_ref a7);
  jank_object_ref jank_call8(jank_object_ref f,
                             jank_object_ref a1,
                             jank_object_ref a2,
                             jank_object_ref a3,
                             jank_object_ref a4,
                             jank_object_ref a5,
                             jank_object_ref a6,
                             jank_object_ref a7,
                             jank_object_ref a8);
  jank_object_ref jank_call9(jank_object_ref f,
                             jank_object_ref a1,
                             jank_object_ref a2,
                             jank_object_ref a3,
                             jank_object_ref a4,
                             jank_object_ref a5,
                             jank_object_ref a6,
                             jank_object_ref a7,
                             jank_object_ref a8,
                             jank_object_ref a9);
  jank_object_ref jank_call10(jank_object_ref f,
                              jank_object_ref a1,
                              jank_object_ref a2,
                              jank_object_ref a3,
                              jank_object_ref a4,
                              jank_object_ref a5,
                              jank_object_ref a6,
                              jank_object_ref a7,
                              jank_object_ref a8,
                              jank_object_ref a9,
                              jank_object_ref a10);
  jank_object_ref jank_call11(jank_object_ref f,
                              jank_object_ref a1,
                              jank_object_ref a2,
                              jank_object_ref a3,
                              jank_object_ref a4,
                              jank_object_ref a5,
                              jank_object_ref a6,
                              jank_object_ref a7,
                              jank_object_ref a8,
                              jank_object_ref a9,
                              jank_object_ref a10,
                              jank_object_ref rest);

  jank_object_ref jank_keyword_intern(jank_object_ref ns, jank_object_ref name);
  jank_object_ref jank_const_nil();
  jank_object_ref jank_const_true();
  jank_object_ref jank_const_false();
  jank_object_ref jank_integer_create(jank_i64 i);
  jank_object_ref jank_big_integer_create(char const * const s);
  jank_object_ref jank_big_decimal_create(char const * const s);
  jank_object_ref jank_real_create(jank_f64 r);
  jank_object_ref jank_ratio_create(jank_object_ref numerator, jank_object_ref denominator);
  jank_object_ref jank_string_create(char const *s);
  jank_object_ref jank_symbol_create(jank_object_ref ns, jank_object_ref name);
  jank_object_ref jank_character_create(char const *s);
  jank_object_ref jank_regex_create(char const *s);
  jank_object_ref jank_uuid_create(char const *s);
  jank_object_ref jank_inst_create(char const *s);

  jank_object_ref jank_list_create(jank_u64 size, ...);
  jank_object_ref jank_vector_create(jank_u64 size, ...);
  jank_object_ref jank_map_create(jank_u64 pairs, ...);
  jank_object_ref jank_set_create(jank_u64 size, ...);

  jank_object_ref jank_box(char const *type, void const *o);
  char const *jank_box_type(jank_object_ref o);
  void *jank_unbox(char const *type, jank_object_ref o);
  void *jank_unbox_with_source(char const *type, jank_object_ref o, jank_object_ref source);
  void *jank_unbox_with_source_c(char const *type, jank_object_ref o, char const *source);

  jank_arity_flags jank_function_build_arity_flags(jank_u8 highest_fixed_arity,
                                                   jank_bool is_variadic,
                                                   jank_bool is_variadic_ambiguous);
  jank_object_ref jank_function_create(jank_arity_flags arity_flags);
  void jank_function_set_arity0(jank_object_ref fn, jank_object_ref (*f)(jank_object_ref));
  void jank_function_set_arity1(jank_object_ref fn,
                                jank_object_ref (*f)(jank_object_ref, jank_object_ref));
  void
  jank_function_set_arity2(jank_object_ref fn,
                           jank_object_ref (*f)(jank_object_ref, jank_object_ref, jank_object_ref));
  void jank_function_set_arity3(
    jank_object_ref fn,
    jank_object_ref (*f)(jank_object_ref, jank_object_ref, jank_object_ref, jank_object_ref));
  void jank_function_set_arity4(jank_object_ref fn,
                                jank_object_ref (*f)(jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref));
  void jank_function_set_arity5(jank_object_ref fn,
                                jank_object_ref (*f)(jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref));
  void jank_function_set_arity6(jank_object_ref fn,
                                jank_object_ref (*f)(jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref));
  void jank_function_set_arity7(jank_object_ref fn,
                                jank_object_ref (*f)(jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref));
  void jank_function_set_arity8(jank_object_ref fn,
                                jank_object_ref (*f)(jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref));
  void jank_function_set_arity9(jank_object_ref fn,
                                jank_object_ref (*f)(jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref));
  void jank_function_set_arity10(jank_object_ref fn,
                                 jank_object_ref (*f)(jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref,
                                                      jank_object_ref));

  jank_object_ref jank_closure_create(jank_arity_flags arity_flags, void *context);
  void jank_closure_set_arity0(jank_object_ref fn, jank_object_ref (*f)(jank_object_ref));
  void jank_closure_set_arity1(jank_object_ref fn,
                               jank_object_ref (*f)(jank_object_ref, jank_object_ref));
  void
  jank_closure_set_arity2(jank_object_ref fn,
                          jank_object_ref (*f)(jank_object_ref, jank_object_ref, jank_object_ref));
  void jank_closure_set_arity3(
    jank_object_ref fn,
    jank_object_ref (*f)(jank_object_ref, jank_object_ref, jank_object_ref, jank_object_ref));
  void jank_closure_set_arity4(jank_object_ref fn,
                               jank_object_ref (*f)(jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref));
  void jank_closure_set_arity5(jank_object_ref fn,
                               jank_object_ref (*f)(jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref));
  void jank_closure_set_arity6(jank_object_ref fn,
                               jank_object_ref (*f)(jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref));
  void jank_closure_set_arity7(jank_object_ref fn,
                               jank_object_ref (*f)(jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref));
  void jank_closure_set_arity8(jank_object_ref fn,
                               jank_object_ref (*f)(jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref));
  void jank_closure_set_arity9(jank_object_ref fn,
                               jank_object_ref (*f)(jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref,
                                                    jank_object_ref));
  void jank_closure_set_arity10(jank_object_ref fn,
                                jank_object_ref (*f)(jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref,
                                                     jank_object_ref));

  jank_bool jank_truthy(jank_object_ref o);
  jank_bool jank_equal(jank_object_ref l, jank_object_ref r);
  jank_uhash jank_to_hash(jank_object_ref o);
  char const *jank_to_string(jank_object_ref o);
  char const *jank_to_code_string(jank_object_ref o);
  jank_i64 jank_to_integer(jank_object_ref o);
  jank_f64 jank_to_real(jank_object_ref o);
  jank_i64 jank_shift_mask_case_integer(jank_object_ref o, jank_i64 shift, jank_i64 mask);

  jank_object_ref jank_first(jank_object_ref o);
  jank_object_ref jank_second(jank_object_ref o);

  void jank_set_meta(jank_object_ref o, jank_object_ref meta);

  jank_object_ref jank_deref(jank_object_ref o);

  jank_object_ref jank_tag_pointer(void *ptr);

  void jank_throw(jank_object_ref o);
  void jank_profile_enter(char const *label);
  void jank_profile_exit(char const *label);
  void jank_profile_report(char const *label);

  void jank_resource_register(char const *name, char const *data, jank_usize size);
  void jank_module_register(char const *module, void (*fn)());
  void jank_module_set_loaded(char const *module);

  void jank_init_base();
  int jank_init_static(int const argc,
                       char const ** const argv,
                       jank_bool const init_default_ctx,
                       int (*fn)(int const, char const ** const));
  int jank_init_dynamic(int const argc,
                        char const ** const argv,
                        jank_bool const init_default_ctx,
                        char const * const pch_data,
                        jank_usize pch_size,
                        int (*fn)(int const, char const ** const));

  void jank_override_resource_dir(char const * const jank_resource_dir);
  void jank_set_eagerness(bool const eager);
  void jank_add_include_path(char const * const path);
  int jank_init_dynamic_embedded(jank_bool const init_default_ctx,
                                 char const * const pch_data,
                                 jank_usize pch_size);
  void jank_shutdown_dynamic_embedded();

  void jank_init_core_libs();

  bool jank_check_health();

  jank_object_ref jank_parse_command_line_args(int const argc, char const * const * const argv);

#ifdef __cplusplus
}
#endif
