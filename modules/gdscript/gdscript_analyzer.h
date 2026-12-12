/**************************************************************************/
/*  gdscript_analyzer.h                                                   */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "gdscript_cache.h"
#include "gdscript_parser.h"

#include "core/object/ref_counted.h"

class GDScriptAnalyzer {
	GDScriptParser *parser = nullptr;

	// `Infer[param]` nested in a parameter type, resolved at a call (see `resolve_infer_parameter_template()`): the types (and
	// constant dictionary/array values) of the arguments, by parameter index. Null outside of that.
	const HashMap<int, GDScriptParser::DataType> *infer_substitution_types = nullptr;
	const HashMap<int, Variant> *infer_substitution_values = nullptr;

	template <typename Fn>
	class Finally {
		Fn fn;

	public:
		Finally(Fn p_fn) :
				fn(p_fn) {}
		~Finally() {
			fn();
		}
	};

	const GDScriptParser::EnumNode *current_enum = nullptr;
	GDScriptParser::LambdaNode *current_lambda = nullptr;
	List<GDScriptParser::LambdaNode *> pending_body_resolution_lambdas;
	HashMap<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>> external_class_parser_cache;
	bool static_context = false;
	// > 0 while folding a value that must be constant (`const` initializers, struct key defaults). Only then is
	// `load_file()` loaded during analysis (like `preload()`); elsewhere (e.g. member variable defaults) it stays a runtime load.
	int constant_required_depth = 0;

	// Bare identifier keys in dictionary literals (`{ key: value }`) that could not be resolved as expressions.
	// They are valid if the literal is used where a `Struct[...]` is expected (TypeScript-like syntax),
	// so their errors are only reported if that doesn't happen.
	// Resolving the key as an expression may also mark the enclosing lambdas as using `self` (e.g. a key named like a
	// member variable). That mark is held back too: dropped if the key turns out to be a key name, applied otherwise.
	struct PendingStructKey {
		List<GDScriptParser::ParserError> errors;
#ifdef DEBUG_ENABLED
		List<GDScriptParser::PendingWarning> warnings;
#endif // DEBUG_ENABLED
		LocalVector<GDScriptParser::LambdaNode *> self_lambdas;
		bool unresolved = false; // The key could not be resolved as an expression (it has deferred diagnostics).
	};
	HashMap<GDScriptParser::IdentifierNode *, PendingStructKey> pending_struct_key_errors;

	// Tests for detecting invalid overloading of script members
	static _FORCE_INLINE_ bool has_member_name_conflict_in_script_class(const StringName &p_name, const GDScriptParser::ClassNode *p_current_class_node, const GDScriptParser::Node *p_member);
	static _FORCE_INLINE_ bool has_member_name_conflict_in_native_type(const StringName &p_name, const StringName &p_native_type_string);
	Error check_native_member_name_conflict(const StringName &p_member_name, const GDScriptParser::Node *p_member_node, const StringName &p_native_type_string);
	Error check_class_member_name_conflict(const GDScriptParser::ClassNode *p_class_node, const StringName &p_member_name, const GDScriptParser::Node *p_member_node);

	void get_class_node_current_scope_classes(GDScriptParser::ClassNode *p_node, List<GDScriptParser::ClassNode *> *p_list, GDScriptParser::Node *p_source);

	Error resolve_class_inheritance(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source = nullptr);
	Error resolve_class_inheritance(GDScriptParser::ClassNode *p_class, bool p_recursive);
	GDScriptParser::DataType resolve_datatype(GDScriptParser::TypeNode *p_type);
	// `List[...]`, `KeysOf[...]` and `NestedArray[...]`/`NestedDictionary[...]`.
	bool reduce_value_list_value(GDScriptParser::ExpressionNode *p_value, Variant &r_value);
	static GDScriptParser::DataType make_value_list_type(const Vector<Variant> &p_values);
	GDScriptParser::DataType resolve_keys_of_type(GDScriptParser::TypeNode *p_type, bool p_values = false);
	GDScriptParser::DataType resolve_function_arg_type(GDScriptParser::TypeNode *p_type);
	GDScriptParser::DataType resolve_extract_arg_type(GDScriptParser::TypeNode *p_type);
	GDScriptParser::DataType resolve_type_of(GDScriptParser::TypeNode *p_type);
	GDScriptParser::DataType resolve_infer_return_type(GDScriptParser::FunctionNode *p_function);
	int resolve_infer_parameter_reference(GDScriptParser::FunctionNode *p_function, int p_index, GDScriptParser::TypeNode *p_type);
	int find_earlier_infer_parameter(GDScriptParser::FunctionNode *p_function, int p_index, GDScriptParser::ExpressionNode *p_argument, const char *p_type_name);
	GDScriptParser::SubscriptNode *get_infer_value_subscript(GDScriptParser::TypeNode *p_type, const char *p_expected);
	GDScriptParser::DataType resolve_infer_value_source(GDScriptParser::TypeNode *p_type, GDScriptParser::SubscriptNode *p_subscript, const char *p_expected, GDScriptParser::ClassNode *&r_class);
	int resolve_infer_value_reference(GDScriptParser::FunctionNode *p_function, int p_index, GDScriptParser::TypeNode *p_type);
	GDScriptParser::DataType resolve_infer_value_type(GDScriptParser::TypeNode *p_type);
	GDScriptParser::DataType get_struct_value_type_at_key(const GDScriptParser::DataType &p_source_type, const GDScriptParser::ClassNode *p_source_class, const Variant *p_key_value, const GDScriptParser::DataType *p_key_type, const GDScriptParser::Node *p_error_node, bool p_report_missing_constant);
	GDScriptParser::DataType resolve_struct_key_infer_type(const GDScriptParser::DataType &p_struct_type, const GDScriptParser::DataType &p_declared_type, const GDScriptParser::ExpressionNode *p_key_value);
	void resolve_infer_parameter_types(GDScriptParser::FunctionNode *p_function, int p_index);
	static void collect_infer_type_nodes(GDScriptParser::TypeNode *p_type, LocalVector<GDScriptParser::TypeNode *> &r_nodes);
	void resolve_infer_parameter_template_type(GDScriptParser::FunctionNode *p_function, int p_index, const LocalVector<GDScriptParser::TypeNode *> &p_infer_nodes);
	bool resolve_infer_return_template(GDScriptParser::FunctionNode *p_function);
	GDScriptParser::DataType make_infer_erased_type(const GDScriptParser::TypeNode *p_type);
	GDScriptParser::DataType resolve_infer_template(GDScriptParser::TypeNode *p_type, GDScriptParser::ClassNode *p_class, const String &p_description, const HashMap<int, GDScriptParser::DataType> &p_argument_types, const HashMap<int, Variant> &p_argument_values, const GDScriptParser::Node *p_error_node);
	GDScriptParser::DataType resolve_infer_parameter_template(const GDScriptParser::ParameterNode *p_parameter, const HashMap<int, GDScriptParser::DataType> &p_argument_types, const HashMap<int, Variant> &p_argument_values, const GDScriptParser::Node *p_error_node);
	HashSet<int> apply_infer_parameter_types(GDScriptParser::CallNode *p_call, List<GDScriptParser::DataType> &r_par_types);
	void resolve_infer_rest_parameter_type(GDScriptParser::FunctionNode *p_function);
	void validate_infer_rest_arguments(GDScriptParser::CallNode *p_call, const GDScriptParser::FunctionNode *p_function, const List<GDScriptParser::DataType> &p_par_types, const GDScriptParser::DataType &p_unconverted_argument_type);
	void check_infer_default_argument(const GDScriptParser::CallNode *p_call, const GDScriptParser::ParameterNode *p_parameter, const GDScriptParser::DataType &p_type);
	GDScriptParser::DataType infer_type_from_call_argument(GDScriptParser::CallNode *p_call, int p_index, const List<GDScriptParser::DataType> &p_par_types, const GDScriptParser::DataType &p_unconverted_argument_type);
	GDScriptParser::DataType resolve_infer_call_type(const GDScriptParser::DataType &p_return_type, GDScriptParser::CallNode *p_call, const List<GDScriptParser::DataType> &p_par_types, const GDScriptParser::DataType &p_unconverted_argument_type);
	bool report_invalid_dictionary_with_keys_index(GDScriptParser::SubscriptNode *p_subscript, const GDScriptParser::DataType &p_base_type);
	GDScriptParser::DataType infer_function_type(GDScriptParser::ExpressionNode *p_function);
	void resolve_lambda_body(GDScriptParser::LambdaNode *p_lambda);
	static bool is_nested_container_type_name(const GDScriptParser::TypeNode *p_type);
	static bool is_container_element_type_equal(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source);
	GDScriptParser::DataType make_struct_type_from_class(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source, bool p_exported_only = false);
	static Vector<Variant> get_class_variable_names(const GDScriptParser::ClassNode *p_class);
	static bool is_struct_extractable_export(const GDScriptParser::VariableNode *p_variable);
	GDScriptParser::DataType infer_struct_type_from_literal(GDScriptParser::DictionaryNode *p_dictionary);
	GDScriptParser::DataType infer_literal_value_type(GDScriptParser::ExpressionNode *p_value);
	GDScriptParser::DataType reduce_infer_type_call(GDScriptParser::CallNode *p_call);
	GDScriptParser::DataType reduce_object_argument(GDScriptParser::ExpressionNode *p_argument);
	GDScriptParser::DataType reduce_merge_objects_call(GDScriptParser::CallNode *p_call);
	void check_merge_objects_excess_keys(const GDScriptParser::CallNode *p_call, const GDScriptParser::DataType &p_expected_type);
	HashSet<const GDScriptParser::CallNode *> merge_objects_calls; // `mergeObjects()` calls typed as a struct.
	GDScriptParser::DataType reduce_parse_optional_call(GDScriptParser::CallNode *p_call);
	bool is_struct_read_only_nullable(const GDScriptParser::ExpressionNode *p_expression);
	GDScriptParser::DataType get_non_null_type(const GDScriptParser::ExpressionNode *p_expression, bool *r_can_be_null = nullptr);
	GDScriptParser::DataType reduce_load_file_call(GDScriptParser::CallNode *p_call, const GDScriptParser::DataType &p_default_type);

	void resolve_annotation(GDScriptParser::AnnotationNode *p_annotation);
	void resolve_class_member(GDScriptParser::ClassNode *p_class, const StringName &p_name, const GDScriptParser::Node *p_source = nullptr);
	void resolve_class_member(GDScriptParser::ClassNode *p_class, uint32_t p_index, const GDScriptParser::Node *p_source = nullptr);
	void resolve_class_interface(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source = nullptr);
	void resolve_class_interface(GDScriptParser::ClassNode *p_class, bool p_recursive);
	void resolve_class_body(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source = nullptr);
	void resolve_class_body(GDScriptParser::ClassNode *p_class, bool p_recursive);
	void resolve_function_signature(GDScriptParser::FunctionNode *p_function, const GDScriptParser::Node *p_source = nullptr, bool p_is_lambda = false);
	void resolve_function_body(GDScriptParser::FunctionNode *p_function, bool p_is_lambda = false);
	void resolve_node(GDScriptParser::Node *p_node, bool p_is_root = true);
	void resolve_suite(GDScriptParser::SuiteNode *p_suite, bool p_is_root = true);
	void resolve_assignable(GDScriptParser::AssignableNode *p_assignable, const char *p_kind);
	void resolve_variable(GDScriptParser::VariableNode *p_variable, bool p_is_local);
	void resolve_constant(GDScriptParser::ConstantNode *p_constant, bool p_is_local);
	void resolve_parameter(GDScriptParser::ParameterNode *p_parameter);
	void resolve_if(GDScriptParser::IfNode *p_if);
	void resolve_for(GDScriptParser::ForNode *p_for);
	void resolve_while(GDScriptParser::WhileNode *p_while);
	void resolve_assert(GDScriptParser::AssertNode *p_assert);
	void resolve_match(GDScriptParser::MatchNode *p_match);
	void check_match_all_keys(const GDScriptParser::MatchNode *p_match);
#ifdef DEBUG_ENABLED
	void check_enum_match_exhaustive(const GDScriptParser::MatchNode *p_match);
#endif // DEBUG_ENABLED
	void resolve_match_branch(GDScriptParser::MatchBranchNode *p_match_branch, GDScriptParser::ExpressionNode *p_match_test);
	void resolve_match_pattern(GDScriptParser::PatternNode *p_match_pattern, GDScriptParser::ExpressionNode *p_match_test);
	void resolve_return(GDScriptParser::ReturnNode *p_return);

	// Reduction functions.
	void reduce_expression(GDScriptParser::ExpressionNode *p_expression, bool p_is_root = false);
	void reduce_array(GDScriptParser::ArrayNode *p_array);
	void reduce_assignment(GDScriptParser::AssignmentNode *p_assignment);
	void reduce_await(GDScriptParser::AwaitNode *p_await);
	void reduce_binary_op(GDScriptParser::BinaryOpNode *p_binary_op);
	void reduce_call(GDScriptParser::CallNode *p_call, bool p_is_await = false, bool p_is_root = false);
	void reduce_cast(GDScriptParser::CastNode *p_cast);
	void reduce_dictionary(GDScriptParser::DictionaryNode *p_dictionary);
	void reduce_get_node(GDScriptParser::GetNodeNode *p_get_node);
	void reduce_identifier(GDScriptParser::IdentifierNode *p_identifier, bool can_be_builtin = false);
	void reduce_identifier_from_base(GDScriptParser::IdentifierNode *p_identifier, GDScriptParser::DataType *p_base = nullptr);
	void reduce_lambda(GDScriptParser::LambdaNode *p_lambda);
	void reduce_literal(GDScriptParser::LiteralNode *p_literal);
	void reduce_preload(GDScriptParser::PreloadNode *p_preload);
	void reduce_self(GDScriptParser::SelfNode *p_self);
	void reduce_subscript(GDScriptParser::SubscriptNode *p_subscript, bool p_can_be_pseudo_type = false);
	static void weaken_optional_chain_type(GDScriptParser::ExpressionNode *p_expression);
	void reduce_ternary_op(GDScriptParser::TernaryOpNode *p_ternary_op, bool p_is_root = false);
	void reduce_type_test(GDScriptParser::TypeTestNode *p_type_test);
	void reduce_unary_op(GDScriptParser::UnaryOpNode *p_unary_op);

	// These methods provide a fallback mechanism for constant folding in constant contexts (constant initializers,
	// annotation arguments) and allow constant folding even when the normal constant folding mechanism does not consider
	// an expression to be constant (usually due to the presence of `[...]` and `{...}` constructs in it).
	// These methods assume that the normal expression reduction mechanism has already been performed.
	Variant make_expression_reduced_value(GDScriptParser::ExpressionNode *p_expression, bool &r_is_reduced);
	Variant make_array_reduced_value(GDScriptParser::ArrayNode *p_array, bool &r_is_reduced);
	Variant make_dictionary_reduced_value(GDScriptParser::DictionaryNode *p_dictionary, bool &r_is_reduced);
	Variant make_subscript_reduced_value(GDScriptParser::SubscriptNode *p_subscript, bool &r_is_reduced);
	Variant make_call_reduced_value(GDScriptParser::CallNode *p_call, bool &r_is_reduced);
	Variant make_load_file_reduced_value(GDScriptParser::CallNode *p_call, bool &r_is_reduced);
	Variant make_binary_op_reduced_value(GDScriptParser::BinaryOpNode *p_binary_op, bool &r_is_reduced);
	Variant make_ternary_op_reduced_value(GDScriptParser::TernaryOpNode *p_ternary_op, bool &r_is_reduced);
	Variant make_cast_reduced_value(GDScriptParser::CastNode *p_cast, bool &r_is_reduced);
	Variant make_type_test_reduced_value(GDScriptParser::TypeTestNode *p_type_test, bool &r_is_reduced);

	// Helpers.
	Array make_array_from_element_datatype(const GDScriptParser::DataType &p_element_datatype, const GDScriptParser::Node *p_source_node = nullptr);
	Dictionary make_dictionary_from_element_datatype(const GDScriptParser::DataType &p_key_element_datatype, const GDScriptParser::DataType &p_value_element_datatype, const GDScriptParser::Node *p_source_node = nullptr);
	GDScriptParser::DataType meta_type_from_container_type(const ContainerType &p_type, const GDScriptParser::Node *p_source);
	GDScriptParser::DataType type_from_script(const Ref<Script> &p_script, const GDScriptParser::Node *p_source, bool p_is_meta_type);
	GDScriptParser::DataType type_from_variant(const Variant &p_value, const GDScriptParser::Node *p_source);
	GDScriptParser::DataType type_from_property_hint_string(const String &p_type_name) const;
	GDScriptParser::DataType type_from_property(const PropertyInfo &p_property, bool p_is_arg, const GDScriptParser::Node *p_source) const;
	GDScriptParser::DataType make_global_class_meta_type(const StringName &p_class_name, const GDScriptParser::Node *p_source) const;
	bool get_function_signature(GDScriptParser::Node *p_source, bool p_is_constructor, GDScriptParser::DataType base_type, const StringName &p_function, GDScriptParser::DataType &r_return_type, List<GDScriptParser::DataType> &r_par_types, int &r_default_arg_count, BitField<MethodFlags> &r_method_flags, StringName *r_native_class = nullptr, GDScriptParser::FunctionNode **r_function = nullptr);
	bool function_signature_from_info(const MethodInfo &p_info, GDScriptParser::DataType &r_return_type, List<GDScriptParser::DataType> &r_par_types, int &r_default_arg_count, BitField<MethodFlags> &r_method_flags, const GDScriptParser::Node *p_source);
	void validate_call_arg(const List<GDScriptParser::DataType> &p_par_types, int p_default_args_count, bool p_is_vararg, const GDScriptParser::CallNode *p_call);
	void validate_call_arg(const MethodInfo &p_method, const GDScriptParser::CallNode *p_call);
	GDScriptParser::DataType get_operation_type(Variant::Operator p_operation, const GDScriptParser::DataType &p_a, const GDScriptParser::DataType &p_b, bool &r_valid, const GDScriptParser::Node *p_source);
	GDScriptParser::DataType get_operation_type(Variant::Operator p_operation, const GDScriptParser::DataType &p_a, bool &r_valid, const GDScriptParser::Node *p_source);
	void update_const_expression_builtin_type(GDScriptParser::ExpressionNode *p_expression, const GDScriptParser::DataType &p_type, const char *p_usage, bool p_is_cast = false);
	void update_array_literal_element_type(GDScriptParser::ArrayNode *p_array, const GDScriptParser::DataType &p_element_type);
	void update_dictionary_literal_element_type(GDScriptParser::DictionaryNode *p_dictionary, const GDScriptParser::DataType &p_key_element_type, const GDScriptParser::DataType &p_value_element_type);
	void update_struct_literal(GDScriptParser::DictionaryNode *p_dictionary, const GDScriptParser::DataType &p_struct_type);
	void convert_struct_literal_value(GDScriptParser::ExpressionNode *p_value, const GDScriptParser::DataType &p_expected_type, bool &r_changed_constant_value);
	void check_struct_literal_value(const StringName &p_key, GDScriptParser::ExpressionNode *p_value, const GDScriptParser::DataType &p_expected_type, bool &r_changed_constant_value);
	void update_literal_for_expected_type(GDScriptParser::ExpressionNode *p_expression, const GDScriptParser::DataType &p_expected_type);
	static bool is_value_list_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, String *r_reason = nullptr);
	static bool is_struct_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, String *r_reason = nullptr);
	static bool is_struct_assignment_unsafe(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source);
	static bool is_struct_mismatch(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source);
	void flush_pending_struct_key_errors();
	// Typed callables (`Callable[int, String]`).
	static void set_callable_arg_infer(GDScriptParser::DataType &r_type, int p_index);
	static void set_callable_arg_infer_from_parameter(GDScriptParser::DataType &r_type, const GDScriptParser::ParameterNode *p_parameter);
	static const GDScriptParser::DataType &get_callable_arg_type(const GDScriptParser::DataType &p_callable, int p_index);
	static bool is_callable_signature_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, String *r_reason = nullptr);
	static bool is_callable_return_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, String *r_reason = nullptr);
	static bool is_callable_return_unsafe(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source);
	static void set_callable_signature_from_function(GDScriptParser::DataType &r_type, const GDScriptParser::FunctionNode *p_function);
	void set_callable_signature_from_method_info(GDScriptParser::DataType &r_type, const MethodInfo &p_info, const GDScriptParser::Node *p_source) const;

public:
	bool resolve_struct_key_default(const GDScriptParser::TypeNode::StructField &p_field, GDScriptParser::DataType &r_type, Variant &r_default);
	static GDScriptParser::DataType get_struct_key_read_type(const GDScriptParser::DataType &p_struct_type, int p_key_index);
	static int get_struct_key_index(const GDScriptParser::ExpressionNode *p_expression);

private:
	bool is_type_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, bool p_allow_implicit_conversion = false, const GDScriptParser::Node *p_source_node = nullptr);
	bool is_type_compatible_strict_collections(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source);
	void push_error(const String &p_message, const GDScriptParser::Node *p_origin = nullptr) const;
	void push_error(const String &p_message, const GDScriptParser::Node *p_origin, int p_start_line, int p_start_column, int p_end_line, int p_end_column) const;
	void mark_node_unsafe(const GDScriptParser::Node *p_node) const;
	void downgrade_node_type_source(GDScriptParser::ExpressionNode *p_node);
	void mark_lambda_use_self();
	void resolve_pending_lambda_bodies();
	void reduce_identifier_from_base_set_class(GDScriptParser::IdentifierNode *p_identifier, GDScriptParser::DataType p_identifier_datatype);
	Ref<GDScriptParserRef> ensure_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, const GDScriptParser::ClassNode *p_from_class, const char *p_context, const GDScriptParser::Node *p_source);
	void ensure_cached_external_parsers_for_type(const GDScriptParser::DataType &p_type, const GDScriptParser::ClassNode *p_from_class, const char *p_context, const GDScriptParser::Node *p_source, int p_depth = 0);
	Ref<GDScriptParserRef> find_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, const Ref<GDScriptParserRef> &p_dependant_parser);
	Ref<GDScriptParserRef> find_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, GDScriptParser *p_dependant_parser);
	Ref<GDScript> get_depended_shallow_script(const String &p_path, Error &r_error);

#ifdef DEBUG_ENABLED
	void is_shadowing(GDScriptParser::IdentifierNode *p_identifier, const String &p_context, const bool p_in_local_scope);
	void warn_confusable_temporary_modification(GDScriptParser::ExpressionNode *p_expression);
#endif // DEBUG_ENABLED

public:
	Error resolve_inheritance();
	Error resolve_interface();
	Error resolve_body();
	Error resolve_dependencies();
	Error analyze();

	Variant make_variable_default_value(GDScriptParser::VariableNode *p_variable);

	static bool check_type_compatibility(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, bool p_allow_implicit_conversion = false, const GDScriptParser::Node *p_source_node = nullptr);
	static bool is_typed_callable_return_call(const GDScriptParser::CallNode *p_call);
	static bool is_load_file_call(const GDScriptParser::CallNode *p_call);
	static GDScriptParser::DataType type_from_metatype(const GDScriptParser::DataType &p_meta_type);
	static bool class_exists(const StringName &p_class);

	GDScriptAnalyzer(GDScriptParser *p_parser);
};
