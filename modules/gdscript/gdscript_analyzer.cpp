/**************************************************************************/
/*  gdscript_analyzer.cpp                                                 */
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

#include "gdscript_analyzer.h"

#include "gdscript.h"
#include "gdscript_utility_callable.h"
#include "gdscript_utility_functions.h"
#include "struct_ref.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/core_constants.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/templates/hash_map.h"
#include "core/variant/container_type_validate.h"
#include "scene/main/node.h"

#include "modules/gdscript/gdscript_parser.h"

#if defined(TOOLS_ENABLED) && !defined(DISABLE_DEPRECATED)
#define SUGGEST_GODOT4_RENAMES
#include "editor/project_upgrade/renames_map_3_to_4.h"
#endif

#define UNNAMED_ENUM "<anonymous enum>"
#define ENUM_SEPARATOR "."

static MethodInfo info_from_utility_func(const StringName &p_function) {
	ERR_FAIL_COND_V(!Variant::has_utility_function(p_function), MethodInfo());

	MethodInfo info(p_function);

	if (Variant::has_utility_function_return_value(p_function)) {
		info.return_val.type = Variant::get_utility_function_return_type(p_function);
		if (info.return_val.type == Variant::NIL) {
			info.return_val.usage |= PROPERTY_USAGE_NIL_IS_VARIANT;
		}
	}

	if (Variant::is_utility_function_vararg(p_function)) {
		info.flags |= METHOD_FLAG_VARARG;
	} else {
		for (int i = 0; i < Variant::get_utility_function_argument_count(p_function); i++) {
			PropertyInfo pi;
#ifdef DEBUG_ENABLED
			pi.name = Variant::get_utility_function_argument_name(p_function, i);
#else
			pi.name = "arg" + itos(i + 1);
#endif // DEBUG_ENABLED
			pi.type = Variant::get_utility_function_argument_type(p_function, i);
			info.arguments.push_back(pi);
		}
	}

	return info;
}

static GDScriptParser::DataType make_callable_type(const MethodInfo &p_info) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::BUILTIN;
	type.builtin_type = Variant::CALLABLE;
	type.is_constant = true;
	type.method_info = p_info;
	return type;
}

static GDScriptParser::DataType make_signal_type(const MethodInfo &p_info) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::BUILTIN;
	type.builtin_type = Variant::SIGNAL;
	type.is_constant = true;
	type.method_info = p_info;
	return type;
}

static GDScriptParser::DataType make_native_meta_type(const StringName &p_class_name) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::NATIVE;
	type.builtin_type = Variant::OBJECT;
	type.native_type = p_class_name;
	type.is_constant = true;
	type.is_meta_type = true;
	return type;
}

// WARNING: Use this function **only** to create non-GDScript script metatypes. Otherwise, `check_type_compatibility()`
// may return an incorrect result due to the assumption "A script type cannot be a subtype of a GDScript class".
static GDScriptParser::DataType make_script_meta_type(const Ref<Script> &p_script) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::SCRIPT;
	type.builtin_type = Variant::OBJECT;
	type.native_type = p_script->get_instance_base_type();
	type.script_type = p_script;
	type.script_path = p_script->get_path();
	type.is_constant = true;
	type.is_meta_type = true;
	return type;
}

// In enum types, native_type is used to store the class (native or otherwise) that the enum belongs to.
// This disambiguates between similarly named enums in base classes or outer classes
static GDScriptParser::DataType make_enum_type(const StringName &p_enum_name, const String &p_base_name, const bool p_meta = false) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::ENUM;
	type.builtin_type = p_meta ? Variant::DICTIONARY : Variant::INT;
	type.enum_type = p_enum_name;
	type.is_constant = true;
	type.is_meta_type = p_meta;

	// For enums, native_type is only used to check compatibility in is_type_compatible()
	// We can set anything readable here for error messages, as long as it uniquely identifies the type of the enum
	if (p_base_name.is_empty()) {
		type.native_type = p_enum_name;
	} else {
		type.native_type = p_base_name + ENUM_SEPARATOR + p_enum_name;
	}

	return type;
}

static GDScriptParser::DataType make_class_enum_type(const StringName &p_enum_name, GDScriptParser::ClassNode *p_class, const String &p_script_path, bool p_meta = true) {
	GDScriptParser::DataType type = make_enum_type(p_enum_name, p_class->fqcn, p_meta);

	type.class_type = p_class;
	type.script_path = p_script_path;

	return type;
}

static GDScriptParser::DataType make_native_enum_type(const StringName &p_enum_name, const StringName &p_native_class, bool p_meta = true) {
	// Find out which base class declared the enum, so the name is always the same even when coming from other contexts.
	StringName native_base = p_native_class;
	while (true && native_base != StringName()) {
		if (ClassDB::has_enum(native_base, p_enum_name, true)) {
			break;
		}
		native_base = ClassDB::get_parent_class_nocheck(native_base);
	}

	GDScriptParser::DataType type = make_enum_type(p_enum_name, native_base, p_meta);
	if (p_meta) {
		// Native enum types are not dictionaries.
		type.builtin_type = Variant::NIL;
		type.is_pseudo_type = true;
	}

	List<StringName> enum_values;
	ClassDB::get_enum_constants(native_base, p_enum_name, &enum_values, true);

	for (const StringName &E : enum_values) {
		type.enum_values[E] = ClassDB::get_integer_constant(native_base, E);
	}

	return type;
}

static GDScriptParser::DataType make_builtin_enum_type(const StringName &p_enum_name, Variant::Type p_type, bool p_meta = true) {
	GDScriptParser::DataType type = make_enum_type(p_enum_name, Variant::get_type_name(p_type), p_meta);
	if (p_meta) {
		// Built-in enum types are not dictionaries.
		type.builtin_type = Variant::NIL;
		type.is_pseudo_type = true;
	}

	List<StringName> enum_values;
	Variant::get_enumerations_for_enum(p_type, p_enum_name, &enum_values);

	for (const StringName &E : enum_values) {
		type.enum_values[E] = Variant::get_enum_value(p_type, p_enum_name, E);
	}

	return type;
}

static GDScriptParser::DataType make_global_enum_type(const StringName &p_enum_name, const StringName &p_base, bool p_meta = true) {
	GDScriptParser::DataType type = make_enum_type(p_enum_name, p_base, p_meta);
	if (p_meta) {
		// Global enum types are not dictionaries.
		type.builtin_type = Variant::NIL;
		type.is_pseudo_type = true;
	}

	HashMap<StringName, int64_t> enum_values;
	CoreConstants::get_enum_values(type.native_type, &enum_values);
	for (const KeyValue<StringName, int64_t> &element : enum_values) {
		type.enum_values[element.key] = element.value;
	}

	return type;
}

static GDScriptParser::DataType make_builtin_meta_type(Variant::Type p_type) {
	GDScriptParser::DataType type;
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.kind = GDScriptParser::DataType::BUILTIN;
	type.builtin_type = p_type;
	type.is_constant = true;
	type.is_meta_type = true;
	return type;
}

bool GDScriptAnalyzer::has_member_name_conflict_in_script_class(const StringName &p_member_name, const GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_member) {
	if (p_class->members_indices.has(p_member_name)) {
		const GDScriptParser::ClassNode::Member &member = p_class->get_member(p_member_name);

		if (member.type == GDScriptParser::ClassNode::Member::VARIABLE ||
				member.type == GDScriptParser::ClassNode::Member::CONSTANT ||
				member.type == GDScriptParser::ClassNode::Member::ENUM ||
				member.type == GDScriptParser::ClassNode::Member::ENUM_VALUE ||
				member.type == GDScriptParser::ClassNode::Member::CLASS ||
				member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
			return true;
		}
		if (p_member->type != GDScriptParser::Node::FUNCTION && member.type == GDScriptParser::ClassNode::Member::FUNCTION) {
			return true;
		}
	}

	return false;
}

bool GDScriptAnalyzer::has_member_name_conflict_in_native_type(const StringName &p_member_name, const StringName &p_native_type_string) {
	if (ClassDB::has_signal(p_native_type_string, p_member_name)) {
		return true;
	}
	if (ClassDB::has_property(p_native_type_string, p_member_name)) {
		return true;
	}
	if (ClassDB::has_integer_constant(p_native_type_string, p_member_name)) {
		return true;
	}
	if (p_member_name == CoreStringName(script)) {
		return true;
	}

	return false;
}

Error GDScriptAnalyzer::check_native_member_name_conflict(const StringName &p_member_name, const GDScriptParser::Node *p_member_node, const StringName &p_native_type_string) {
	if (has_member_name_conflict_in_native_type(p_member_name, p_native_type_string)) {
		push_error(vformat(R"(Member "%s" redefined (original in native class '%s'))", p_member_name, p_native_type_string), p_member_node);
		return ERR_PARSE_ERROR;
	}

	if (class_exists(p_member_name)) {
		push_error(vformat(R"(The member "%s" shadows a native class.)", p_member_name), p_member_node);
		return ERR_PARSE_ERROR;
	}

	if (GDScriptParser::get_builtin_type(p_member_name) < Variant::VARIANT_MAX) {
		push_error(vformat(R"(The member "%s" cannot have the same name as a builtin type.)", p_member_name), p_member_node);
		return ERR_PARSE_ERROR;
	}

	return OK;
}

Error GDScriptAnalyzer::check_class_member_name_conflict(const GDScriptParser::ClassNode *p_class_node, const StringName &p_member_name, const GDScriptParser::Node *p_member_node) {
	// TODO check outer classes for static members only
	const GDScriptParser::DataType *current_data_type = &p_class_node->base_type;
	while (current_data_type && current_data_type->kind == GDScriptParser::DataType::Kind::CLASS) {
		GDScriptParser::ClassNode *current_class_node = current_data_type->class_type;
		if (has_member_name_conflict_in_script_class(p_member_name, current_class_node, p_member_node)) {
			String parent_class_name = current_class_node->fqcn;
			if (current_class_node->identifier != nullptr) {
				parent_class_name = current_class_node->identifier->name;
			}
			push_error(vformat(R"(The member "%s" already exists in parent class %s.)", p_member_name, parent_class_name), p_member_node);
			return ERR_PARSE_ERROR;
		}
		current_data_type = &current_class_node->base_type;
	}

	// No need for native class recursion because Node exposes all Object's properties.
	if (current_data_type && current_data_type->kind == GDScriptParser::DataType::Kind::NATIVE) {
		if (current_data_type->native_type != StringName()) {
			return check_native_member_name_conflict(
					p_member_name,
					p_member_node,
					current_data_type->native_type);
		}
	}

	return OK;
}

void GDScriptAnalyzer::get_class_node_current_scope_classes(GDScriptParser::ClassNode *p_node, List<GDScriptParser::ClassNode *> *p_list, GDScriptParser::Node *p_source) {
	ERR_FAIL_NULL(p_node);
	ERR_FAIL_NULL(p_list);

	if (p_list->find(p_node) != nullptr) {
		return;
	}

	p_list->push_back(p_node);

	// TODO: Try to solve class inheritance if not yet resolving.

	// Prioritize node base type over its outer class
	if (p_node->base_type.class_type != nullptr) {
		// TODO: 'ensure_cached_external_parser_for_class()' is only necessary because 'resolve_class_inheritance()' is not getting called here.
		ensure_cached_external_parser_for_class(p_node->base_type.class_type, p_node, "Trying to fetch classes in the current scope", p_source);
		get_class_node_current_scope_classes(p_node->base_type.class_type, p_list, p_source);
	}

	if (p_node->outer != nullptr) {
		// TODO: 'ensure_cached_external_parser_for_class()' is only necessary because 'resolve_class_inheritance()' is not getting called here.
		ensure_cached_external_parser_for_class(p_node->outer, p_node, "Trying to fetch classes in the current scope", p_source);
		get_class_node_current_scope_classes(p_node->outer, p_list, p_source);
	}
}

Error GDScriptAnalyzer::resolve_class_inheritance(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source) {
	if (p_source == nullptr && parser->has_class(p_class)) {
		p_source = p_class;
	}

	Ref<GDScriptParserRef> parser_ref = ensure_cached_external_parser_for_class(p_class, nullptr, "Trying to resolve class inheritance", p_source);
	Finally finally([&]() {
		for (GDScriptParser::ClassNode *look_class = p_class; look_class != nullptr; look_class = look_class->base_type.class_type) {
			ensure_cached_external_parser_for_class(look_class->base_type.class_type, look_class, "Trying to resolve class inheritance", p_source);
		}
	});

	if (p_class->base_type.is_resolving()) {
		push_error(vformat(R"(Could not resolve class "%s": Cyclic reference.)", type_from_metatype(p_class->self_type).to_string()), p_source);
		return ERR_PARSE_ERROR;
	}

	if (!p_class->base_type.has_no_type()) {
		// Already resolved.
		return OK;
	}

	if (!parser->has_class(p_class)) {
		if (parser_ref.is_null()) {
			// Error already pushed.
			return ERR_PARSE_ERROR;
		}

		Error err = parser_ref->raise_status(GDScriptParserRef::PARSED);
		if (err) {
			push_error(vformat(R"(Could not parse script "%s": %s.)", p_class->self_type.script_path, error_names[err]), p_source);
			return ERR_PARSE_ERROR;
		}

		GDScriptAnalyzer *other_analyzer = parser_ref->get_analyzer();
		GDScriptParser *other_parser = parser_ref->get_parser();

		int error_count = other_parser->errors.size();
		other_analyzer->resolve_class_inheritance(p_class);
		if (other_parser->errors.size() > error_count) {
			push_error(vformat(R"(Could not resolve inheritance for class "%s".)", p_class->fqcn), p_source);
			return ERR_PARSE_ERROR;
		}

		return OK;
	}

	GDScriptParser::ClassNode *previous_class = parser->current_class;
	parser->current_class = p_class;

	if (p_class->identifier) {
		StringName class_name = p_class->identifier->name;
		if (GDScriptParser::get_builtin_type(class_name) < Variant::VARIANT_MAX) {
			push_error(vformat(R"(Class "%s" hides a built-in type.)", class_name), p_class->identifier);
		} else if (class_exists(class_name)) {
			push_error(vformat(R"(Class "%s" hides a native class.)", class_name), p_class->identifier);
		} else if (ScriptServer::is_global_class(class_name) && (!GDScript::is_canonically_equal_paths(ScriptServer::get_global_class_path(class_name), parser->script_path) || p_class != parser->head)) {
			push_error(vformat(R"(Class "%s" hides a global script class.)", class_name), p_class->identifier);
		} else if (ProjectSettings::get_singleton()->has_autoload(class_name) && ProjectSettings::get_singleton()->get_autoload(class_name).is_singleton) {
			push_error(vformat(R"(Class "%s" hides an autoload singleton.)", class_name), p_class->identifier);
		}
	}

	GDScriptParser::DataType resolving_datatype;
	resolving_datatype.kind = GDScriptParser::DataType::RESOLVING;
	p_class->base_type = resolving_datatype;

	// Set datatype for class.
	GDScriptParser::DataType class_type;
	class_type.is_constant = true;
	class_type.is_meta_type = true;
	class_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	class_type.kind = GDScriptParser::DataType::CLASS;
	class_type.class_type = p_class;
	class_type.script_path = parser->script_path;
	class_type.builtin_type = Variant::OBJECT;
	p_class->self_type = class_type;

	GDScriptParser::DataType result;
	if (!p_class->extends_used) {
		result.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
		result.kind = GDScriptParser::DataType::NATIVE;
		result.builtin_type = Variant::OBJECT;
		result.native_type = SNAME("RefCounted");
	} else {
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

		GDScriptParser::DataType base;

		int extends_index = 0;

		if (!p_class->extends_path.is_empty()) {
			if (p_class->extends_path.is_relative_path()) {
				p_class->extends_path = class_type.script_path.get_base_dir().path_join(p_class->extends_path).simplify_path();
			}
			if (!p_class->extends_path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
				push_error(vformat(R"("%s" is not a GDScript.)", p_class->extends_path), p_class, p_class->extends_end_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column);
				return ERR_PARSE_ERROR;
			}
			Ref<GDScriptParserRef> ext_parser = parser->get_depended_parser_for(p_class->extends_path);
			if (ext_parser.is_null()) {
				push_error(vformat(R"(Could not resolve super class path "%s".)", p_class->extends_path), p_class);
				return ERR_PARSE_ERROR;
			}

			Error err = ext_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
			if (err != OK) {
				push_error(vformat(R"(Could not resolve super class inheritance from "%s".)", p_class->extends_path), p_class);
				return err;
			}

#ifdef DEBUG_ENABLED
			if (!parser->_is_tool && ext_parser->get_parser()->_is_tool) {
				parser->push_warning(p_class->extends_start_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column, GDScriptWarning::MISSING_TOOL);
			}
#endif // DEBUG_ENABLED

			base = ext_parser->get_parser()->head->self_type;
		} else {
			if (p_class->extends.is_empty()) {
				push_error("Could not resolve an empty super class path.", p_class);
				return ERR_PARSE_ERROR;
			}
			GDScriptParser::IdentifierNode *id = p_class->extends[extends_index++];
			const StringName &name = id->name;
			base.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

			if (ScriptServer::is_global_class(name)) {
				const String base_path = ScriptServer::get_global_class_path(name);

				if (GDScript::is_canonically_equal_paths(base_path, parser->script_path)) {
					base = parser->head->self_type;
				} else if (base_path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
					Ref<GDScriptParserRef> base_parser = parser->get_depended_parser_for(base_path);
					if (base_parser.is_null()) {
						push_error(vformat(R"(Could not resolve super class "%s".)", name), id);
						return ERR_PARSE_ERROR;
					}

					Error err = base_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
					if (err != OK) {
						push_error(vformat(R"(Could not resolve super class inheritance from "%s".)", name), id);
						return err;
					}

#ifdef DEBUG_ENABLED
					if (!parser->_is_tool && base_parser->get_parser()->_is_tool) {
						parser->push_warning(p_class->extends_start_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column, GDScriptWarning::MISSING_TOOL);
					}
#endif // DEBUG_ENABLED

					base = base_parser->get_parser()->head->self_type;
				} else {
					push_error(vformat(R"(Global class %s is not a GDScript.)", name), id);
					return ERR_PARSE_ERROR;
				}
			} else if (ProjectSettings::get_singleton()->has_autoload(name) && ProjectSettings::get_singleton()->get_autoload(name).is_singleton) {
				const ProjectSettings::AutoloadInfo &info = ProjectSettings::get_singleton()->get_autoload(name);
				if (!info.path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
					push_error(vformat(R"(Singleton %s is not a GDScript.)", info.name), id);
					return ERR_PARSE_ERROR;
				}

				Ref<GDScriptParserRef> info_parser = parser->get_depended_parser_for(info.path);
				if (info_parser.is_null()) {
					push_error(vformat(R"(Could not parse singleton from "%s".)", info.path), id);
					return ERR_PARSE_ERROR;
				}

				Error err = info_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
				if (err != OK) {
					push_error(vformat(R"(Could not resolve super class inheritance from "%s".)", name), id);
					return err;
				}

#ifdef DEBUG_ENABLED
				if (!parser->_is_tool && info_parser->get_parser()->_is_tool) {
					parser->push_warning(p_class->extends_start_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column, GDScriptWarning::MISSING_TOOL);
				}
#endif // DEBUG_ENABLED

				base = info_parser->get_parser()->head->self_type;
			} else if (class_exists(name)) {
				if (Engine::get_singleton()->has_singleton(name)) {
					push_error(vformat(R"(Cannot inherit native class "%s" because it is an engine singleton.)", name), id);
					return ERR_PARSE_ERROR;
				}
				base.kind = GDScriptParser::DataType::NATIVE;
				base.builtin_type = Variant::OBJECT;
				base.native_type = name;
			} else {
				// Look for other classes in script.
				bool found = false;
				List<GDScriptParser::ClassNode *> script_classes;
				get_class_node_current_scope_classes(p_class, &script_classes, id);
				// Classes can't inherit from their own members or themselves.
				script_classes.erase(p_class);
				for (GDScriptParser::ClassNode *look_class : script_classes) {
					if (look_class->identifier && look_class->identifier->name == name) {
						if (!look_class->self_type.is_set()) {
							RETURN_IF_ERROR(resolve_class_inheritance(look_class, id));
						}
						base = look_class->self_type;
						found = true;
						break;
					}
					if (look_class->has_member(name)) {
						resolve_class_member(look_class, name, id);
						GDScriptParser::ClassNode::Member member = look_class->get_member(name);
						GDScriptParser::DataType member_datatype = member.get_datatype();

						switch (member.type) {
							case GDScriptParser::ClassNode::Member::CLASS:
								break; // OK.
							case GDScriptParser::ClassNode::Member::CONSTANT:
								if (member_datatype.kind == GDScriptParser::DataType::SCRIPT) {
									push_error(vformat(R"(%s is not a GDScript.)", name), id);
									return ERR_PARSE_ERROR;
								}
								if (member_datatype.kind != GDScriptParser::DataType::CLASS) {
									push_error(vformat(R"(Constant "%s" is not a preloaded script or class.)", name), id);
									return ERR_PARSE_ERROR;
								}
								break;
							default:
								push_error(vformat(R"(Cannot use %s "%s" in extends chain.)", member.get_type_name(), name), id);
								return ERR_PARSE_ERROR;
						}

						if (member_datatype.class_type == p_class) {
							if (p_class->extends.size() == 1) {
								push_error("Cyclic inheritance.", id);
							} else {
								push_error("Classes can not inherit from their own members.", id);
							}
							return ERR_PARSE_ERROR;
						}

						base = member_datatype;
						found = true;
						break;
					}
				}

				if (!found) {
					push_error(vformat(R"(Could not find base class "%s".)", name), id);
					return ERR_PARSE_ERROR;
				}
			}
		}

		for (int index = extends_index; index < p_class->extends.size(); index++) {
			GDScriptParser::IdentifierNode *id = p_class->extends[index];

			if (base.kind != GDScriptParser::DataType::CLASS) {
				push_error(vformat(R"(Cannot get nested types for extension from non-GDScript type "%s".)", base.to_string()), id);
				return ERR_PARSE_ERROR;
			}

			reduce_identifier_from_base(id, &base);
			GDScriptParser::DataType id_type = id->type_constraint;

			if (!id_type.is_set()) {
				push_error(vformat(R"(Could not find nested type "%s".)", id->name), id);
				return ERR_PARSE_ERROR;
			} else if (id_type.kind != GDScriptParser::DataType::CLASS) {
				if (id_type.kind == GDScriptParser::DataType::SCRIPT) {
					push_error(vformat(R"(%s is not a GDScript.)", id->name), id);
				} else {
					push_error(vformat(R"(Identifier "%s" is not a preloaded script or class.)", id->name), id);
				}
				return ERR_PARSE_ERROR;
			} else if (id_type.class_type == p_class) {
				if (index == p_class->extends.size() - 1) {
					push_error("Cyclic inheritance.", id);
				} else {
					push_error("Classes can not inherit from their own members.", id);
				}
				return ERR_PARSE_ERROR;
			}

			base = id_type;
		}

		result = base;
	}

	if (!result.is_set() || result.has_no_type()) {
		// TODO: More specific error messages.
		push_error(vformat(R"(Could not resolve inheritance for class "%s".)", p_class->identifier == nullptr ? "<main>" : p_class->identifier->name), p_class);
		return ERR_PARSE_ERROR;
	}

	// Check for cyclic inheritance.
	const GDScriptParser::ClassNode *base_class = result.class_type;
	while (base_class) {
		if (base_class->fqcn == p_class->fqcn) {
			push_error("Cyclic inheritance.", p_class);
			return ERR_PARSE_ERROR;
		}
		base_class = base_class->base_type.class_type;
	}

	p_class->base_type = result;
	class_type.native_type = result.native_type;
	p_class->self_type = class_type;

	// Apply annotations.
	for (GDScriptParser::AnnotationNode *&E : p_class->annotations) {
		resolve_annotation(E);
		E->apply(parser, p_class, p_class->outer);
	}

	parser->current_class = previous_class;

	return OK;
}

Error GDScriptAnalyzer::resolve_class_inheritance(GDScriptParser::ClassNode *p_class, bool p_recursive) {
	RETURN_IF_ERROR(resolve_class_inheritance(p_class));

	Error err = OK;
	if (p_recursive) {
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type == GDScriptParser::ClassNode::Member::CLASS) {
				const Error inner_err = resolve_class_inheritance(member.m_class, true);
				if (inner_err != OK && err == OK) {
					err = inner_err;
				}
			}
		}
	}

	return err;
}

// Whether a member variable is an exported property that `ExtractExportableVars[...]` makes a key for:
// any `@export*` annotation, except `@export_tool_button` (an editor button, not data).
// The annotations are checked by name too, since they're only applied once the variable is resolved
// (and it may still be resolving, e.g. with a cyclic reference).
bool GDScriptAnalyzer::is_struct_extractable_export(const GDScriptParser::VariableNode *p_variable) {
	bool exported = p_variable->exported;
	for (const GDScriptParser::AnnotationNode *annotation : p_variable->annotations) {
		if (annotation->name == SNAME("@export_tool_button")) {
			return false;
		}
		if (String(annotation->name).begins_with("@export")) {
			exported = true;
		}
	}
	return exported;
}

// The names of the (non-static) member variables of a GDScript class, including inherited ones, in declaration order (base
// classes first), like the keys of `make_struct_type_from_class()`. The variables aren't resolved, so this can be used while
// one of them is being resolved (see `KeysOf[MyClass]`).
Vector<Variant> GDScriptAnalyzer::get_class_variable_names(const GDScriptParser::ClassNode *p_class) {
	List<const GDScriptParser::ClassNode *> class_chain;
	for (const GDScriptParser::ClassNode *klass = p_class; klass != nullptr;) {
		class_chain.push_front(klass);
		klass = klass->base_type.kind == GDScriptParser::DataType::CLASS ? klass->base_type.class_type : nullptr;
	}
	Vector<Variant> names;
	for (const GDScriptParser::ClassNode *klass : class_chain) {
		for (uint32_t i = 0; i < klass->members.size(); i++) {
			if (klass->members[i].type != GDScriptParser::ClassNode::Member::VARIABLE || klass->members[i].variable->is_static) {
				continue;
			}
			const String name = klass->members[i].variable->identifier->name;
			if (!names.has(name)) {
				names.push_back(name);
			}
		}
	}
	return names;
}

// Struct type with a key for each (non-static) member variable of a GDScript class, including inherited ones.
// Variables without a default value are required keys, variables with one are optional. Used by `StructFromClass[...]` and `StructRef`.
// With `p_exported_only` (`ExtractExportableVars[...]`), only `@export` variables become keys, and all of them are required,
// since an exported property always has a value (like a snapshot of what the Inspector shows).
GDScriptParser::DataType GDScriptAnalyzer::make_struct_type_from_class(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source, bool p_exported_only) {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = Variant::DICTIONARY;
	result.is_struct = true;

	// Base classes first, so that the keys follow the declaration order.
	List<GDScriptParser::ClassNode *> class_chain;
	for (GDScriptParser::ClassNode *klass = p_class; klass != nullptr;) {
		class_chain.push_front(klass);
		klass = klass->base_type.kind == GDScriptParser::DataType::CLASS ? klass->base_type.class_type : nullptr;
	}
	for (GDScriptParser::ClassNode *klass : class_chain) {
		for (uint32_t i = 0; i < klass->members.size(); i++) {
			if (klass->members[i].type != GDScriptParser::ClassNode::Member::VARIABLE || klass->members[i].variable->is_static) {
				continue;
			}
			if (p_exported_only && !is_struct_extractable_export(klass->members[i].variable)) {
				continue;
			}
			resolve_class_member(klass, i, p_source);
			const GDScriptParser::VariableNode *variable = klass->members[i].variable;
			GDScriptParser::DataType key_type = variable->type_constraint;
			if (!key_type.is_set() || !key_type.is_hard_type() || key_type.is_resolving()) {
				key_type = GDScriptParser::DataType::get_variant_type();
			}
			key_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			key_type.is_constant = false;
			key_type.is_read_only = false;
			const bool optional = !p_exported_only && variable->initializer != nullptr; // Has a default value, so it can be left out.
			const int existing = result.find_struct_key(variable->identifier->name);
			if (existing >= 0) {
				result.struct_key_types.write[existing] = key_type;
				result.struct_key_optional.write[existing] = optional;
			} else {
				result.add_struct_key(variable->identifier->name, key_type, optional);
			}
		}
	}
	return result;
}

// A value of `List[...]`: a constant expression (`StringName` values become `String`).
bool GDScriptAnalyzer::reduce_value_list_value(GDScriptParser::ExpressionNode *p_value, Variant &r_value) {
	reduce_expression(p_value);
	if (!p_value->is_constant) {
		// Array and dictionary literals are never marked constant when reduced, so fold them here.
		bool is_reduced = false;
		constant_required_depth++;
		const Variant value = make_expression_reduced_value(p_value, is_reduced);
		constant_required_depth--;
		if (!is_reduced) {
			push_error(R"(The values of "List" must be constant expressions.)", p_value);
			return false;
		}
		p_value->is_constant = true;
		p_value->reduced_value = value;
	}
	Variant value = p_value->reduced_value;
	if (value.get_type() == Variant::OBJECT) {
		push_error(R"(Objects cannot be values of "List".)", p_value);
		return false;
	}
	if (value.get_type() == Variant::STRING_NAME) {
		value = value.operator String();
	}
	r_value = value;
	return true;
}

// The type of `List[...]` with these values: the common built-in type of the values, or `Variant` if they differ.
GDScriptParser::DataType GDScriptAnalyzer::make_value_list_type(const Vector<Variant> &p_values) {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.is_value_list = true;
	result.value_list_values = p_values;

	bool same_type = !p_values.is_empty();
	const Variant::Type common_type = p_values.is_empty() ? Variant::NIL : p_values[0].get_type();
	for (const Variant &value : p_values) {
		if (value.get_type() != common_type) {
			same_type = false;
			break;
		}
	}
	if (same_type && common_type != Variant::NIL) {
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = common_type;
	} else {
		result.kind = GDScriptParser::DataType::VARIANT;
	}
	return result;
}

// `KeysOf[Source]`: a `List[...]` with the names of an enum (`KeysOf[MyEnum]`), the keys of a struct type (`KeysOf[MyStruct]`,
// including optional keys), or the keys of a constant dictionary (`KeysOf[MY_CONSTANT]`, also the elements of a constant array).
// With `p_values` it's `ValuesOf[Source]`: a `List[...]` with the values of an enum (`ValuesOf[MyEnum]`), or the values of a constant
// dictionary or the elements of a constant array (`ValuesOf[MY_CONSTANT]`).
// Both also accept a variable initialized with a constant dictionary or array literal (`var foo = { a = 1 }`): its initial value is used.
// Returns an unset type (after reporting an error) on failure.
GDScriptParser::DataType GDScriptAnalyzer::resolve_keys_of_type(GDScriptParser::TypeNode *p_type, bool p_values) {
	const char *name = p_values ? "ValuesOf" : "KeysOf";
	const String expected = p_values ? String(R"("ValuesOf" expects an enum, a constant dictionary or array, or a variable initialized with one)") : String(R"("KeysOf" expects an enum, a struct type, a GDScript class or a constant dictionary)");
	GDScriptParser::TypeNode *argument = p_type->get_container_type_or_null(0);
	if (argument == nullptr) {
		return GDScriptParser::DataType(); // Error already reported by the parser.
	}

	Vector<Variant> values;
	GDScriptParser::DataType source_type;
	bool has_source_type = false;
	String source_name;

	// `KeysOf[Infer[a]]` at a call (see `resolve_infer_parameter_template()`): a constant dictionary or array argument gives its
	// keys or values. Any other argument (an enum, a struct value) is used by its type, below.
	bool from_argument_value = false;
	if (argument->is_infer && infer_substitution_types != nullptr && argument->infer_parameter_index >= 0) {
		const GDScriptParser::DataType *argument_type = infer_substitution_types->getptr(argument->infer_parameter_index);
		const Variant *argument_value = infer_substitution_values != nullptr ? infer_substitution_values->getptr(argument->infer_parameter_index) : nullptr;
		const bool is_container_value = argument_value != nullptr && (argument_value->get_type() == Variant::DICTIONARY || argument_value->get_type() == Variant::ARRAY);
		if (is_container_value && (argument_type == nullptr || argument_type->kind != GDScriptParser::DataType::ENUM)) {
			from_argument_value = true;
			source_name = GDScriptParser::type_node_to_string(argument);
			if (argument_value->get_type() == Variant::DICTIONARY) {
				const Dictionary dictionary = *argument_value;
				for (const KeyValue<Variant, Variant> &E : dictionary) {
					values.push_back(p_values ? E.value : E.key);
				}
			} else {
				const Array array = *argument_value;
				for (const Variant &element : array) {
					values.push_back(element);
				}
			}
		}
	}

	const bool is_name = !argument->type_chain.is_empty() && argument->container_types.is_empty() && !argument->is_struct && argument->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_NONE && !argument->is_value_list && !argument->is_callable_signature && !argument->is_nested_container && !argument->is_infer && !argument->is_infer_value && !argument->is_type_of && !argument->is_self_type;
	if (from_argument_value) {
		// Values collected above.
	} else if (is_name) {
		// A name (`MyEnum`, `MY_CONSTANT`, `Other.MyEnum`, `Other.MY_CONSTANT`): can be a constant value, not only a type.
		GDScriptParser::IdentifierNode *identifier = argument->type_chain[0];
		reduce_identifier(identifier, true);
		GDScriptParser::IdentifierNode *last_identifier = identifier;
		GDScriptParser::DataType name_type = identifier->type_constraint;
		bool is_constant = identifier->is_constant;
		Variant value = identifier->reduced_value;
		source_name = identifier->name;
		for (uint32_t i = 1; i < argument->type_chain.size(); i++) {
			if (!name_type.is_set() || name_type.kind == GDScriptParser::DataType::UNRESOLVED) {
				break;
			}
			GDScriptParser::IdentifierNode *member = argument->type_chain[i];
			GDScriptParser::DataType base = name_type;
			reduce_identifier_from_base(member, &base);
			source_name += "." + String(member->name);
			name_type = member->type_constraint;
			last_identifier = member;
			is_constant = member->is_constant;
			value = member->reduced_value;
			if (!name_type.is_set() || name_type.kind == GDScriptParser::DataType::UNRESOLVED) {
				push_error(vformat(R"(Cannot find member "%s" in base "%s".)", member->name, type_from_metatype(base).to_string()), member);
				return GDScriptParser::DataType();
			}
		}
		if (!name_type.is_set() || name_type.kind == GDScriptParser::DataType::UNRESOLVED) {
			return GDScriptParser::DataType(); // Error already reported.
		}
		const bool is_class_value = name_type.kind == GDScriptParser::DataType::CLASS && name_type.class_type != nullptr;
		const bool is_struct_value = !is_constant && !name_type.is_meta_type && (name_type.is_struct_type() || is_class_value) && !p_values;
		if (is_struct_value) {
			// `KeysOf[foo]` with `var foo: Struct[{ ... }]` or `var foo: MyClass` (a variable, parameter or member of a struct type
			// or of a GDScript class): the keys of its type.
			source_type = name_type;
			has_source_type = true;
		} else if (!is_constant && !name_type.is_meta_type && last_identifier->variable_source != nullptr && (last_identifier->source == GDScriptParser::IdentifierNode::MEMBER_VARIABLE || last_identifier->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE || last_identifier->source == GDScriptParser::IdentifierNode::STATIC_VARIABLE)) {
			// A variable initialized with a constant dictionary or array literal: use its initial value.
			GDScriptParser::ExpressionNode *initializer = last_identifier->variable_source->initializer;
			if (initializer != nullptr && (initializer->type == GDScriptParser::Node::DICTIONARY || initializer->type == GDScriptParser::Node::ARRAY)) {
				bool is_reduced = initializer->is_constant;
				Variant initial_value = initializer->reduced_value;
				if (!is_reduced) {
					constant_required_depth++;
					initial_value = make_expression_reduced_value(initializer, is_reduced);
					constant_required_depth--;
				}
				if (is_reduced) {
					is_constant = true;
					value = initial_value;
				}
			}
		}
		if (is_struct_value) {
			// Source type set above.
		} else if (name_type.is_meta_type) {
			source_type = type_from_metatype(name_type);
			has_source_type = true;
		} else if (is_constant && value.get_type() == Variant::DICTIONARY) {
			const Dictionary dictionary = value;
			for (const KeyValue<Variant, Variant> &E : dictionary) {
				values.push_back(p_values ? E.value : E.key);
			}
		} else if (is_constant && value.get_type() == Variant::ARRAY) {
			const Array array = value;
			for (const Variant &element : array) {
				values.push_back(element);
			}
		} else {
			push_error(vformat(R"(%s, but "%s" is %s of type "%s".)", expected, source_name, is_constant ? "a constant" : "a value", name_type.to_string()), argument);
			return GDScriptParser::DataType();
		}
	} else {
		source_type = type_from_metatype(resolve_datatype(argument));
		if (!source_type.is_set() || (source_type.is_variant() && !source_type.is_hard_type())) {
			return GDScriptParser::DataType(); // Error already reported.
		}
		has_source_type = true;
		source_name = source_type.to_string();
	}

	if (has_source_type) {
		if (source_type.kind == GDScriptParser::DataType::ENUM) {
			for (const KeyValue<StringName, int64_t> &E : source_type.enum_values) {
				if (p_values) {
					values.push_back(E.value);
				} else {
					values.push_back(String(E.key));
				}
			}
		} else if (source_type.is_struct_type() && !p_values) {
			for (int i = 0; i < source_type.struct_keys.size(); i++) {
				values.push_back(source_type.get_struct_key_value(i));
			}
		} else if (source_type.kind == GDScriptParser::DataType::CLASS && source_type.class_type != nullptr && !p_values) {
			// `KeysOf[MyClass]`: the names of its (non-static) member variables, like `KeysOf[StructFromClass[MyClass]]`.
			// Only the names are needed, so the variables aren't resolved: a variable of the class can use the keys in its own
			// type (`var flags: Record[KeysOf[MyClass], bool]`, also through a type alias) without a cyclic reference.
			values = get_class_variable_names(source_type.class_type);
		} else if (source_type.is_value_list_type()) {
			values = source_type.value_list_values;
		} else {
			push_error(vformat(R"(%s, but got "%s".)", expected, source_type.to_string()), argument);
			return GDScriptParser::DataType();
		}
	}

	Vector<Variant> unique_values;
	for (const Variant &value : values) {
		if (value.get_type() == Variant::OBJECT) {
			push_error(vformat(R"("%s" cannot use "%s" because it contains objects.)", name, source_name), argument);
			return GDScriptParser::DataType();
		}
		const Variant normalized = value.get_type() == Variant::STRING_NAME ? Variant(value.operator String()) : value;
		if (!GDScriptParser::DataType::value_list_has(unique_values, normalized)) {
			unique_values.push_back(normalized);
		}
	}
	if (unique_values.is_empty()) {
		push_error(vformat(R"("%s" needs at least one value, but "%s" has none.)", name, source_name), argument);
		return GDScriptParser::DataType();
	}
	return make_value_list_type(unique_values);
}

// `FunctionArgType[function]`: `Callable[...]` with the argument types of a function (`foo`, `Other.foo`, `some_lambda_constant`),
// like `Parameters<typeof foo>` in TypeScript. Arguments with a default value stay optional. The return type isn't included.
// Returns an unset type (after reporting an error) on failure.
// Also used by `ExtractArg[function][index]` (the messages name the utility type that is used).
GDScriptParser::DataType GDScriptAnalyzer::resolve_function_arg_type(GDScriptParser::TypeNode *p_type) {
	const bool is_extract_arg = p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_EXTRACT_ARG;
	const String utility_name = is_extract_arg ? "ExtractArg" : "FunctionArgType";
	const String expected = vformat(R"("%s" expects a function)", utility_name);
	GDScriptParser::TypeNode *argument = p_type->get_container_type_or_null(0);
	if (argument == nullptr) {
		return GDScriptParser::DataType(); // Error already reported by the parser.
	}
	const bool is_name = !argument->type_chain.is_empty() && argument->container_types.is_empty() && !argument->is_struct && argument->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_NONE && !argument->is_value_list && !argument->is_callable_signature && !argument->is_nested_container && !argument->is_self_type;
	if (!is_name) {
		push_error(vformat(R"(%s name, like "%s[my_function]%s".)", expected, utility_name, is_extract_arg ? "[0]" : ""), argument);
		return GDScriptParser::DataType();
	}

	GDScriptParser::IdentifierNode *identifier = argument->type_chain[0];
	reduce_identifier(identifier, true);
	GDScriptParser::DataType function_type = identifier->type_constraint;
	String function_name = identifier->name;
	for (uint32_t i = 1; i < argument->type_chain.size(); i++) {
		if (!function_type.is_set() || function_type.kind == GDScriptParser::DataType::UNRESOLVED) {
			break;
		}
		GDScriptParser::IdentifierNode *member = argument->type_chain[i];
		GDScriptParser::DataType base = function_type;
		reduce_identifier_from_base(member, &base);
		function_name += "." + String(member->name);
		function_type = member->type_constraint;
		if (!function_type.is_set() || function_type.kind == GDScriptParser::DataType::UNRESOLVED) {
			push_error(vformat(R"(Cannot find member "%s" in base "%s".)", member->name, type_from_metatype(base).to_string()), member);
			return GDScriptParser::DataType();
		}
	}
	if (!function_type.is_set() || function_type.kind == GDScriptParser::DataType::UNRESOLVED) {
		return GDScriptParser::DataType(); // Error already reported.
	}
	if (function_type.is_meta_type || !function_type.is_typed_callable_type()) {
		push_error(vformat(R"(%s, but "%s" is "%s".)", expected, function_name, function_type.is_meta_type ? String("a type") : function_type.to_string()), argument);
		return GDScriptParser::DataType();
	}

	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = Variant::CALLABLE;
	result.is_typed_callable = true;
	result.callable_arg_types = function_type.callable_arg_types;
	result.callable_default_arg_count = function_type.callable_default_arg_count;
	result.callable_is_vararg = function_type.callable_is_vararg;
	return result;
}

// `ExtractArg[function][index]`: the type of the argument at `index` of a function (`foo`, `Other.foo`, `some_lambda_constant`),
// like `Parameters<typeof foo>[index]` in TypeScript. The index is a constant integer expression. An untyped argument gives
// `Variant`. Returns an unset type (after reporting an error) on failure.
GDScriptParser::DataType GDScriptAnalyzer::resolve_extract_arg_type(GDScriptParser::TypeNode *p_type) {
	const GDScriptParser::DataType callable_type = resolve_function_arg_type(p_type);
	if (!callable_type.is_set() || p_type->extract_arg_index == nullptr) {
		return GDScriptParser::DataType(); // Error already reported.
	}

	GDScriptParser::ExpressionNode *index = p_type->extract_arg_index;
	reduce_expression(index);
	if (!index->is_constant || index->reduced_value.get_type() != Variant::INT) {
		push_error(R"(The argument index of "ExtractArg" must be a constant integer, like "ExtractArg[my_function][0]".)", index);
		return GDScriptParser::DataType();
	}

	const int64_t arg_index = index->reduced_value;
	const int64_t arg_count = callable_type.callable_arg_types.size();
	if (arg_index < 0 || arg_index >= arg_count) {
		const GDScriptParser::TypeNode *function_node = p_type->get_container_type_or_null(0);
		String function_name;
		for (uint32_t i = 0; function_node != nullptr && i < function_node->type_chain.size(); i++) {
			function_name += (i > 0 ? "." : "") + String(function_node->type_chain[i]->name);
		}
		if (arg_count == 0) {
			push_error(vformat(R"(Cannot extract argument %d of "%s", which has no arguments.)", arg_index, function_name), index);
		} else {
			push_error(vformat(R"(Argument index %d is out of range for "%s", which has %d argument%s (valid indices: 0 to %d).)", arg_index, function_name, arg_count, arg_count == 1 ? "" : "s", arg_count - 1), index);
		}
		return GDScriptParser::DataType();
	}

	GDScriptParser::DataType result = callable_type.callable_arg_types[arg_index];
	if (!result.is_set() || result.kind == GDScriptParser::DataType::UNRESOLVED) {
		result = GDScriptParser::DataType();
		result.kind = GDScriptParser::DataType::VARIANT; // Untyped argument.
	}
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.is_meta_type = false;
	result.is_constant = false;
	result.is_read_only = false;
	return result;
}

// `TypeOf[value]`: the type of a variable, constant, parameter, member or struct key, like `typeof value` in TypeScript.
// The value is an identifier, optionally followed by attributes (`node.position`, `config.key`, `Other.CONSTANT`).
// Untyped variables give `Variant`, struct keys give their declared type. Functions give their typed callable type.
// Returns an unset type (after reporting an error) on failure.
GDScriptParser::DataType GDScriptAnalyzer::resolve_type_of(GDScriptParser::TypeNode *p_type) {
	static constexpr const char *expected = R"("TypeOf" expects a variable, constant, parameter or member name, like "TypeOf[my_variable]")";
	GDScriptParser::ExpressionNode *argument = p_type->type_of_expression;
	if (argument == nullptr) {
		return GDScriptParser::DataType(); // Error already reported by the parser.
	}

	// Only `self`, identifiers and attribute chains (`foo`, `foo.bar`, `self.foo`): no calls, operators or literals.
	const GDScriptParser::ExpressionNode *node = argument;
	while (true) {
		if (node->type == GDScriptParser::Node::IDENTIFIER || node->type == GDScriptParser::Node::SELF) {
			break;
		}
		if (node->type == GDScriptParser::Node::SUBSCRIPT) {
			const GDScriptParser::SubscriptNode *subscript = static_cast<const GDScriptParser::SubscriptNode *>(node);
			if (subscript->is_attribute && !subscript->is_optional && subscript->base != nullptr) {
				node = subscript->base;
				continue;
			}
		}
		push_error(vformat(R"(%s.)", expected), argument);
		return GDScriptParser::DataType();
	}

	// A type annotation doesn't access the value: members can be used in static functions too,
	// and a local variable without a value yet doesn't give an "unassigned variable" warning.
	GDScriptParser::VariableNode *unassigned_local = nullptr;
	if (node->type == GDScriptParser::Node::IDENTIFIER) {
		const GDScriptParser::IdentifierNode *root = static_cast<const GDScriptParser::IdentifierNode *>(node);
		if (root->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE && root->variable_source != nullptr && root->variable_source->assignments == 0) {
			unassigned_local = root->variable_source;
			unassigned_local->assignments++;
		}
	}
	const bool previous_static_context = static_context;
	static_context = false;
	reduce_expression(argument);
	static_context = previous_static_context;
	if (unassigned_local != nullptr) {
		unassigned_local->assignments--;
	}

	GDScriptParser::DataType value_type = argument->type_constraint;
	if (!value_type.is_set() || value_type.kind == GDScriptParser::DataType::UNRESOLVED) {
		return GDScriptParser::DataType(); // Error already reported.
	}
	if (value_type.is_meta_type) {
		push_error(vformat(R"(%s, but "%s" is a type. Use the type directly.)", expected, type_from_metatype(value_type).to_string()), argument);
		return GDScriptParser::DataType();
	}

	const int key_index = get_struct_key_index(argument);
	if (key_index >= 0) {
		// Struct key: its declared type (an optional key isn't nullable in the struct type itself).
		const GDScriptParser::DataType struct_type = static_cast<GDScriptParser::SubscriptNode *>(argument)->base->type_constraint;
		if (struct_type.is_struct_type() && key_index < struct_type.struct_key_types.size()) {
			value_type = struct_type.struct_key_types[key_index];
		}
	} else if (!value_type.is_hard_type() && !argument->is_constant) {
		// Untyped variable (`var foo = 1`): its declared type is `Variant`.
		value_type = GDScriptParser::DataType::get_variant_type();
	}

	if (value_type.kind == GDScriptParser::DataType::BUILTIN && value_type.builtin_type == Variant::NIL) {
		push_error(R"("TypeOf" cannot be used on a value of type "null".)", argument);
		return GDScriptParser::DataType();
	}

	value_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	value_type.is_constant = false;
	value_type.is_read_only = false;
	value_type.is_meta_type = false;
	return value_type;
}

static bool get_literal_struct_key_name(const GDScriptParser::DictionaryNode *p_dictionary, const GDScriptParser::ExpressionNode *p_key, StringName &r_key);

// `func foo(value) -> Infer[value]`: the declared return type of the function. Inside the function it's a `Variant`
// (any value can be returned), and each call is typed from the argument passed for `value` (see `resolve_infer_call_type()`).
GDScriptParser::DataType GDScriptAnalyzer::resolve_infer_return_type(GDScriptParser::FunctionNode *p_function) {
	GDScriptParser::DataType result;
	result.kind = GDScriptParser::DataType::VARIANT;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

	GDScriptParser::TypeNode *type = p_function->return_type;
	GDScriptParser::ExpressionNode *argument = type->infer_expression;
	if (argument == nullptr) {
		return result; // Error already reported by the parser.
	}
	if (argument->type != GDScriptParser::Node::IDENTIFIER) {
		push_error(R"("Infer" expects the name of a parameter of the function, like "func foo(value) -> Infer[value]".)", argument);
		return result;
	}

	const StringName name = static_cast<GDScriptParser::IdentifierNode *>(argument)->name;
	for (uint32_t i = 0; i < p_function->parameters.size(); i++) {
		GDScriptParser::ParameterNode *parameter = p_function->parameters[i];
		if (parameter == nullptr || parameter->identifier == nullptr || parameter->identifier->name != name) {
			continue;
		}
		parameter->usages++; // The return type depends on it: no "unused parameter" warning.
		argument->type_constraint = parameter->type_constraint; // For hover tooltips.
		result.infer_parameter_index = (int)i;
		result.infer_parameter_name = name;
		return result;
	}

	if (p_function->rest_parameter != nullptr && p_function->rest_parameter->identifier != nullptr && p_function->rest_parameter->identifier->name == name) {
		push_error(vformat(R"("Infer" cannot use the rest parameter "%s". Use a regular parameter instead.)", name), argument);
	} else if (p_function->identifier != nullptr) {
		push_error(vformat(R"*("Infer" expects the name of a parameter of the function, but "%s" is not a parameter of "%s()".)*", name, p_function->identifier->name), argument);
	} else {
		push_error(vformat(R"("Infer" expects the name of a parameter of the function, but "%s" is not a parameter of this function.)", name), argument);
	}
	return result;
}

// `-> Infer[source[key]]`, `-> Array[Infer[...]]`, `-> KeysOf[Infer[a]]`: a return type with `Infer[source[key]]`, or with
// `Infer` nested in it (a plain `-> Infer[a]` is `resolve_infer_return_type()`). Like a template parameter type (see
// `resolve_infer_parameter_template_type()`), it's erased inside the function (any value of the erased type can be
// returned), and each call is typed by resolving it again with the arguments it refers to. Any parameter can be used.
// Returns `false` if the return type has no `Infer`/`Infer[source[key]]`.
bool GDScriptAnalyzer::resolve_infer_return_template(GDScriptParser::FunctionNode *p_function) {
	p_function->return_infer_template = nullptr;
	p_function->return_infer_template_class = nullptr;
	p_function->return_infer_template_parameters.clear();
	GDScriptParser::TypeNode *type = p_function->return_type;
	LocalVector<GDScriptParser::TypeNode *> infer_nodes;
	collect_infer_type_nodes(type, infer_nodes);
	if (infer_nodes.is_empty()) {
		return false;
	}

	const int return_index = (int)p_function->parameters.size(); // After all the parameters: any of them can be used.
	bool is_valid = true;
	Vector<int> referenced;
	for (GDScriptParser::TypeNode *infer_node : infer_nodes) {
		const int index = resolve_infer_parameter_reference(p_function, return_index, infer_node);
		if (index < 0) {
			is_valid = false;
			continue;
		}
		if (!referenced.has(index)) {
			referenced.push_back(index);
		}
		const int source_index = infer_node->is_infer_value ? infer_node->infer_value_source_parameter_index : -1;
		if (source_index >= 0 && !referenced.has(source_index)) {
			referenced.push_back(source_index);
		}
	}

	const GDScriptParser::DataType erased_type = make_infer_erased_type(type);
	type->is_infer_template = true;
	type->infer_erased_type = erased_type;
	p_function->return_type_constraint = type_from_metatype(erased_type);
	if (is_valid) {
		// With an invalid reference, the return type stays erased (the error is already reported).
		p_function->return_infer_template = type;
		p_function->return_infer_template_class = parser->current_class;
		p_function->return_infer_template_parameters = referenced;
		p_function->return_type_constraint.infer_return_template_function = p_function;
	}
	return true;
}

// `Infer[name]` in the type of the parameter at `p_index`: returns the index of the parameter `name`, which must come before it.
// Marks `p_type` as validated (`infer_parameter_index`), or as already reported (-2) so `resolve_datatype()` doesn't report it again.
int GDScriptAnalyzer::resolve_infer_parameter_reference(GDScriptParser::FunctionNode *p_function, int p_index, GDScriptParser::TypeNode *p_type) {
	if (p_type->is_infer_value) {
		return resolve_infer_value_reference(p_function, p_index, p_type);
	}
	p_type->infer_parameter_index = -2;
	GDScriptParser::ExpressionNode *argument = p_type->infer_expression;
	if (argument == nullptr) {
		return -1; // Error already reported by the parser.
	}
	if (argument->type != GDScriptParser::Node::IDENTIFIER) {
		if (p_index >= (int)p_function->parameters.size()) {
			// In the return type (see `resolve_infer_return_template()`).
			push_error(R"*("Infer" expects the name of a parameter of the function, like "func foo(value) -> Array[Infer[value]]".)*", argument);
		} else {
			push_error(vformat(R"*("Infer" in the type of parameter "%s" expects the name of an earlier parameter, like "func foo(a, b: Array[Infer[a]])".)*", p_function->parameters[p_index]->identifier->name), argument);
		}
		return -1;
	}
	const int index = find_earlier_infer_parameter(p_function, p_index, argument, "Infer");
	if (index >= 0) {
		p_type->infer_parameter_index = index;
	}
	return index;
}

// The parameter named by `p_argument` (an identifier) for `Infer`/`Infer[source[key]]` (`p_type_name`) in the type of the parameter at
// `p_index`. It must be a regular parameter that comes before it. Returns its index, or -1 after reporting an error.
// In the return type, `p_index` is the number of parameters, so any parameter can be used.
int GDScriptAnalyzer::find_earlier_infer_parameter(GDScriptParser::FunctionNode *p_function, int p_index, GDScriptParser::ExpressionNode *p_argument, const char *p_type_name) {
	const StringName name = static_cast<GDScriptParser::IdentifierNode *>(p_argument)->name;
	for (int i = 0; i < (int)p_function->parameters.size(); i++) {
		GDScriptParser::ParameterNode *parameter = p_function->parameters[i];
		if (parameter == nullptr || parameter->identifier == nullptr || parameter->identifier->name != name) {
			continue;
		}
		if (i >= p_index) {
			const StringName parameter_name = p_function->parameters[p_index]->identifier->name;
			if (i == p_index) {
				push_error(vformat(R"("%s" in the type of parameter "%s" cannot refer to the parameter itself. Use an earlier parameter.)", p_type_name, parameter_name), p_argument);
			} else {
				push_error(vformat(R"("%s" in the type of parameter "%s" can only refer to an earlier parameter, but "%s" comes after it.)", p_type_name, parameter_name, name), p_argument);
			}
			return -1;
		}
		parameter->usages++; // A parameter type depends on it: no "unused parameter" warning.
		p_argument->type_constraint = parameter->type_constraint; // For hover tooltips.
		return i;
	}

	if (p_function->rest_parameter != nullptr && p_function->rest_parameter->identifier != nullptr && p_function->rest_parameter->identifier->name == name) {
		push_error(vformat(R"("%s" cannot use the rest parameter "%s". Use a regular parameter instead.)", p_type_name, name), p_argument);
	} else if (p_function->identifier != nullptr) {
		push_error(vformat(R"*("%s" expects the name of a parameter of the function, but "%s" is not a parameter of "%s()".)*", p_type_name, name, p_function->identifier->name), p_argument);
	} else {
		push_error(vformat(R"("%s" expects the name of a parameter of the function, but "%s" is not a parameter of this function.)", p_type_name, name), p_argument);
	}
	return -1;
}

// The `source[key]` of `Infer[source[key]]`: `key` must be a name, and `source` only `self`, an identifier or an attribute chain
// (`foo`, `Other.Foo`, `self.foo`). Returns null after reporting an error (`p_expected` describes the valid form).
GDScriptParser::SubscriptNode *GDScriptAnalyzer::get_infer_value_subscript(GDScriptParser::TypeNode *p_type, const char *p_expected) {
	GDScriptParser::ExpressionNode *argument = p_type->infer_value_expression;
	if (argument == nullptr) {
		return nullptr; // Error already reported by the parser.
	}
	GDScriptParser::SubscriptNode *subscript = argument->type == GDScriptParser::Node::SUBSCRIPT ? static_cast<GDScriptParser::SubscriptNode *>(argument) : nullptr;
	if (subscript == nullptr || subscript->is_attribute || subscript->is_optional || subscript->base == nullptr || subscript->index == nullptr || subscript->index->type != GDScriptParser::Node::IDENTIFIER) {
		push_error(vformat(R"(%s.)", p_expected), argument);
		return nullptr;
	}

	const GDScriptParser::ExpressionNode *node = subscript->base;
	while (true) {
		if (node->type == GDScriptParser::Node::IDENTIFIER || node->type == GDScriptParser::Node::SELF) {
			return subscript;
		}
		if (node->type == GDScriptParser::Node::SUBSCRIPT) {
			const GDScriptParser::SubscriptNode *attribute = static_cast<const GDScriptParser::SubscriptNode *>(node);
			if (attribute->is_attribute && !attribute->is_optional && attribute->base != nullptr) {
				node = attribute->base;
				continue;
			}
		}
		push_error(vformat(R"(%s.)", p_expected), subscript->base);
		return nullptr;
	}
}

// The struct type of a `source` that isn't a parameter (see `get_infer_value_subscript()`): a struct type (`Foo`, `Other.Foo`),
// a GDScript class (`MyClass`, or `self`), used like `StructFromClass[MyClass]` (then also given in `r_class`), or a variable,
// constant or member of one of them. Returns an unset type after reporting an error.
GDScriptParser::DataType GDScriptAnalyzer::resolve_infer_value_source(GDScriptParser::TypeNode *p_type, GDScriptParser::SubscriptNode *p_subscript, const char *p_expected, GDScriptParser::ClassNode *&r_class) {
	r_class = nullptr;
	// A type annotation doesn't access the value (like `TypeOf`): members can be used in static functions too.
	// Names are reduced directly (like in `KeysOf`), so a type alias (`type Settings = Struct[...]`) gives its type
	// instead of the "cannot be used as a value" error of `reduce_expression()`.
	const bool previous_static_context = static_context;
	static_context = false;
	const int error_count = parser->errors.size();
	if (p_subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
		reduce_identifier(static_cast<GDScriptParser::IdentifierNode *>(p_subscript->base), true);
	} else if (p_subscript->base->type == GDScriptParser::Node::SUBSCRIPT) {
		reduce_subscript(static_cast<GDScriptParser::SubscriptNode *>(p_subscript->base), true);
	} else {
		reduce_expression(p_subscript->base);
	}
	static_context = previous_static_context;
	GDScriptParser::DataType source_type = p_subscript->base->type_constraint;
	if (!source_type.is_set() || source_type.kind == GDScriptParser::DataType::UNRESOLVED || parser->errors.size() > error_count) {
		return GDScriptParser::DataType(); // Error already reported (like an undeclared identifier, typed as `Variant`).
	}
	source_type = type_from_metatype(source_type);
	if (source_type.kind == GDScriptParser::DataType::CLASS && source_type.class_type != nullptr) {
		// `Infer[self[key]]`, `Infer[MyClass[key]]`: the member variables of the class.
		r_class = source_type.class_type;
		source_type = make_struct_type_from_class(source_type.class_type, p_subscript->base);
	}
	if (!source_type.is_struct_type()) {
		push_error(vformat(R"(%s, but "%s" is "%s".)", p_expected, GDScriptParser::type_node_to_string(p_type).trim_prefix("Infer[").get_slice("[", 0), source_type.to_string()), p_subscript->base);
		r_class = nullptr;
		return GDScriptParser::DataType();
	}
	return source_type;
}

// `value: Infer[source[key]]` in the type of the parameter at `p_index`: `source` is a struct type (`Foo`, `Other.Foo`), a
// GDScript class (`MyClass`, or `self` for the current class), or a variable, constant or member of one of them (`foo`, `self.foo`),
// and `key` an earlier parameter. A class is used like `StructFromClass[MyClass]`: its member variables are the keys. Stores the struct type in
// `infer_value_source_type`, and returns the index of `key` (marked like `Infer` references, see `resolve_infer_parameter_reference()`).
int GDScriptAnalyzer::resolve_infer_value_reference(GDScriptParser::FunctionNode *p_function, int p_index, GDScriptParser::TypeNode *p_type) {
	static constexpr const char *expected = R"*("Infer[source[key]]" expects a struct or a class (value or type, or "self") indexed by a parameter, like "func foo(key: KeysOf[Foo], value: Infer[Foo[key]])")*";
	p_type->infer_parameter_index = -2;
	GDScriptParser::SubscriptNode *subscript = get_infer_value_subscript(p_type, expected);
	if (subscript == nullptr) {
		return -1;
	}

	const int index = find_earlier_infer_parameter(p_function, p_index, subscript->index, "Infer");
	if (index < 0) {
		return -1;
	}

	p_type->infer_value_source_parameter_index = -1;
	if (subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
		// `Infer[target[key]]` with a parameter `target` (usually a `Variant`): the source is the argument passed for it
		// at each call, so the function works on any struct or object (see `resolve_infer_value_type()`).
		const StringName source_name = static_cast<GDScriptParser::IdentifierNode *>(subscript->base)->name;
		bool is_parameter = false;
		for (const GDScriptParser::ParameterNode *parameter : p_function->parameters) {
			is_parameter = is_parameter || (parameter != nullptr && parameter->identifier != nullptr && parameter->identifier->name == source_name);
		}
		if (is_parameter) {
			const int source_index = find_earlier_infer_parameter(p_function, p_index, subscript->base, "Infer");
			if (source_index < 0) {
				return -1;
			}
			p_type->infer_value_source_parameter_index = source_index;
			p_type->infer_value_source_type = GDScriptParser::DataType();
			p_type->infer_value_source_class = nullptr;
			p_type->infer_parameter_index = index;
			return index;
		}
	}

	GDScriptParser::ClassNode *source_class = nullptr;
	const GDScriptParser::DataType source_type = resolve_infer_value_source(p_type, subscript, expected, source_class);
	if (!source_type.is_set()) {
		return -1;
	}
	p_type->infer_value_source_type = source_type;
	p_type->infer_value_source_class = source_class;
	p_type->infer_parameter_index = index;
	return index;
}

// At a call (see `resolve_infer_parameter_template()`): the type of `Infer[source[key]]` from the argument passed for `key`.
// - A constant key gives the declared type of that key of the struct (an error if it isn't a key).
// - A key typed as a `List`/`KeysOf` (or an enum, for int keys) gives the type shared by all of its keys. If they don't share a
//   type, it's `Variant`.
// - Any other key gives `Variant` (the key itself is checked by the type of its own parameter).
// With a parameter as source (`Infer[target[key]]`), the struct is the type of the argument passed for it: a struct (or a
// dictionary literal), or the member variables of a GDScript object. Any other argument (`Variant`, `Dictionary`) gives `Variant`.
GDScriptParser::DataType GDScriptAnalyzer::resolve_infer_value_type(GDScriptParser::TypeNode *p_type) {
	GDScriptParser::DataType variant_type = GDScriptParser::DataType::get_variant_type();
	variant_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	GDScriptParser::DataType source_type = p_type->infer_value_source_type;
	const GDScriptParser::ClassNode *source_class = p_type->infer_value_source_class;
	if (p_type->infer_value_source_parameter_index >= 0) {
		const GDScriptParser::DataType *argument_type = infer_substitution_types != nullptr ? infer_substitution_types->getptr(p_type->infer_value_source_parameter_index) : nullptr;
		if (argument_type == nullptr) {
			return variant_type;
		}
		source_type = type_from_metatype(*argument_type);
		if (source_type.kind == GDScriptParser::DataType::CLASS && source_type.class_type != nullptr) {
			source_class = source_type.class_type;
			source_type = make_struct_type_from_class(source_type.class_type, p_type);
		}
		if (!source_type.is_struct_type()) {
			return variant_type; // The keys aren't known statically.
		}
	}
	const int parameter_index = p_type->infer_parameter_index;
	const Variant *argument_value = infer_substitution_values != nullptr ? infer_substitution_values->getptr(parameter_index) : nullptr;
	const GDScriptParser::DataType *argument_type = infer_substitution_types != nullptr ? infer_substitution_types->getptr(parameter_index) : nullptr;
	return get_struct_value_type_at_key(source_type, source_class, argument_value, argument_type, p_type, true);
}

// The type of the value of the struct `p_source_type` at a key given as `p_key_value` (if constant) or typed as `p_key_type`
// (see `resolve_infer_value_type()` for the rules). A constant key that isn't in the struct is reported on `p_error_node` if
// `p_report_missing_constant` (keys of a `List`/`KeysOf`/enum always are). `p_source_class` is the class the struct comes from, if any.
GDScriptParser::DataType GDScriptAnalyzer::get_struct_value_type_at_key(const GDScriptParser::DataType &p_source_type, const GDScriptParser::ClassNode *p_source_class, const Variant *p_key_value, const GDScriptParser::DataType *p_key_type, const GDScriptParser::Node *p_error_node, bool p_report_missing_constant) {
	GDScriptParser::DataType variant_type = GDScriptParser::DataType::get_variant_type();
	variant_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	const GDScriptParser::DataType &source_type = p_source_type;
	const GDScriptParser::ClassNode *source_class = p_source_class;

	Vector<Variant> keys;
	String keys_name;
	if (p_key_value != nullptr && (p_key_value->get_type() == Variant::STRING || p_key_value->get_type() == Variant::STRING_NAME || p_key_value->get_type() == Variant::INT)) {
		keys.push_back(p_key_value->get_type() == Variant::STRING_NAME ? Variant(p_key_value->operator String()) : *p_key_value);
	} else if (p_key_type != nullptr && p_key_type->is_value_list_type()) {
		keys = p_key_type->value_list_values;
		keys_name = p_key_type->to_string();
	} else if (p_key_type != nullptr && p_key_type->kind == GDScriptParser::DataType::ENUM && !p_key_type->is_meta_type && source_type.has_int_struct_keys()) {
		for (const KeyValue<StringName, int64_t> &E : p_key_type->enum_values) {
			keys.push_back(E.value);
		}
		keys_name = p_key_type->to_string();
	}
	if (keys.is_empty()) {
		return variant_type;
	}

	GDScriptParser::DataType common_type;
	for (int i = 0; i < keys.size(); i++) {
		const int key_index = source_type.find_struct_key_value(keys[i]);
		if (key_index < 0) {
			if (keys_name.is_empty()) {
				if (p_report_missing_constant) {
					push_error(vformat(R"(Key %s does not exist in struct type "%s".)", keys[i].get_construct_string(), source_type.to_string()), p_error_node);
				}
			} else {
				push_error(vformat(R"(Key %s of "%s" does not exist in struct type "%s".)", keys[i].get_construct_string(), keys_name, source_type.to_string()), p_error_node);
			}
			return variant_type;
		}
		// The declared type of the key (an optional key isn't nullable in the struct type itself).
		const GDScriptParser::DataType key_type = source_type.struct_key_types[key_index];
		if (i == 0) {
			common_type = key_type;
		} else if (key_type.to_string_expanded() != common_type.to_string_expanded()) {
			return variant_type; // The keys don't share a type.
		}
	}
	if (!common_type.is_set() || common_type.has_no_type()) {
		return variant_type;
	}
	common_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	common_type.is_constant = false;
	common_type.is_read_only = false;
	if (source_class != nullptr) {
		// The value can be typed as a class from a script this one doesn't depend on (`var config: Config` in the source
		// class): load its parser through the source class, like for the type of a member accessed on it (see
		// `resolve_class_member()`), so members can be looked up on the value.
		ensure_cached_external_parser_for_class(source_class, nullptr, "Trying to resolve Infer value type", p_error_node);
		ensure_cached_external_parsers_for_type(common_type, source_class, "Trying to resolve Infer value type", p_error_node);
	}
	return common_type;
}

// Every `Infer[...]` in a type (container types and utility type arguments, struct key types, callable return types).
void GDScriptAnalyzer::collect_infer_type_nodes(GDScriptParser::TypeNode *p_type, LocalVector<GDScriptParser::TypeNode *> &r_nodes) {
	if (p_type == nullptr) {
		return;
	}
	if (p_type->is_infer || p_type->is_infer_value) {
		if (p_type->infer_struct_key == StringName() && p_type->infer_callable_arg_index < 0) {
			// `Infer` with a key of its struct (`infer_struct_key`) is typed by struct literals, and `Infer[argN]` in a
			// `Callable[...]` type (`infer_callable_arg_index`) by the arguments of each `call()`, not by the arguments.
			r_nodes.push_back(p_type);
		}
		return;
	}
	for (GDScriptParser::TypeNode *element : p_type->container_types) {
		collect_infer_type_nodes(element, r_nodes);
	}
	for (GDScriptParser::TypeNode::StructField &field : p_type->struct_fields) {
		collect_infer_type_nodes(field.type, r_nodes);
	}
	collect_infer_type_nodes(p_type->callable_return_type, r_nodes);
}

// Saves and clears the cached resolved types of a type and its nested types (`r_saved` pairs), or restores them.
static void clear_resolved_types(GDScriptParser::TypeNode *p_type, LocalVector<Pair<GDScriptParser::TypeNode *, GDScriptParser::DataType>> &r_saved) {
	if (p_type == nullptr) {
		return;
	}
	r_saved.push_back(Pair<GDScriptParser::TypeNode *, GDScriptParser::DataType>(p_type, p_type->resolved_type));
	p_type->resolved_type = GDScriptParser::DataType();
	for (GDScriptParser::TypeNode *element : p_type->container_types) {
		clear_resolved_types(element, r_saved);
	}
	for (GDScriptParser::TypeNode::StructField &field : p_type->struct_fields) {
		clear_resolved_types(field.type, r_saved);
	}
	clear_resolved_types(p_type->callable_return_type, r_saved);
}

// The type of a template parameter or return type inside the function: `Dictionary` for struct types, `Array`, `Callable`, or
// `Variant` (as a meta type).
GDScriptParser::DataType GDScriptAnalyzer::make_infer_erased_type(const GDScriptParser::TypeNode *p_type) {
	GDScriptParser::DataType erased_type;
	erased_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	erased_type.is_meta_type = true;
	erased_type.kind = GDScriptParser::DataType::BUILTIN;
	const StringName base_name = p_type->type_chain.is_empty() ? StringName() : p_type->type_chain[0]->name;
	const bool is_struct_like = p_type->is_struct || (p_type->struct_modifier != GDScriptParser::TypeNode::STRUCT_MODIFIER_NONE && p_type->struct_modifier != GDScriptParser::TypeNode::STRUCT_MODIFIER_KEYS_OF && p_type->struct_modifier != GDScriptParser::TypeNode::STRUCT_MODIFIER_VALUES_OF && p_type->struct_modifier != GDScriptParser::TypeNode::STRUCT_MODIFIER_FUNCTION_ARG_TYPE && p_type->struct_modifier != GDScriptParser::TypeNode::STRUCT_MODIFIER_EXTRACT_ARG);
	if (is_struct_like || base_name == SNAME("Dictionary") || base_name == SNAME("NestedDictionary")) {
		erased_type.builtin_type = Variant::DICTIONARY;
	} else if (base_name == SNAME("Array") || base_name == SNAME("NestedArray")) {
		erased_type.builtin_type = Variant::ARRAY;
	} else if (base_name == SNAME("Callable") || p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_FUNCTION_ARG_TYPE) {
		erased_type.builtin_type = Variant::CALLABLE;
	} else {
		erased_type = GDScriptParser::DataType();
		erased_type.kind = GDScriptParser::DataType::VARIANT;
		erased_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		erased_type.is_meta_type = true;
	}
	return erased_type;
}

// `d: DictionaryWithKeys[KeysOf[Infer[a]], int]`: `Infer` nested in utility types, struct keys and so on. Inside the function, the
// parameter has a plain type (`Dictionary` for struct types, `Array`, `Callable`, or `Variant`); at each call, the whole type is
// resolved again with the argument types (see `resolve_infer_parameter_template()`).
void GDScriptAnalyzer::resolve_infer_parameter_template_type(GDScriptParser::FunctionNode *p_function, int p_index, const LocalVector<GDScriptParser::TypeNode *> &p_infer_nodes) {
	GDScriptParser::ParameterNode *parameter = p_function->parameters[p_index];
	GDScriptParser::TypeNode *type = parameter->datatype_specifier;

	bool is_valid = true;
	Vector<int> referenced;
	for (GDScriptParser::TypeNode *infer_node : p_infer_nodes) {
		const int index = resolve_infer_parameter_reference(p_function, p_index, infer_node);
		if (index < 0) {
			is_valid = false;
		} else if (!referenced.has(index)) {
			referenced.push_back(index);
		}
		// `Infer[target[key]]`: the argument for `target` is needed at each call too.
		const int source_index = infer_node->is_infer_value && index >= 0 ? infer_node->infer_value_source_parameter_index : -1;
		if (source_index >= 0 && !referenced.has(source_index)) {
			referenced.push_back(source_index);
		}
	}

	const GDScriptParser::DataType erased_type = make_infer_erased_type(type);
	type->is_infer_template = true;
	type->infer_erased_type = erased_type;

	if (is_valid) {
		// With an invalid reference, the type stays erased (the error is already reported).
		parameter->infer_template = type;
		parameter->infer_template_class = parser->current_class;
		parameter->infer_template_parameters = referenced;
	}
}

// At a call: the type of a parameter declared with `Infer` nested in its type (see `resolve_infer_parameter_template_type()`),
// resolved with the types (and constant dictionary/array values) of the arguments it refers to. An error while resolving it
// (`ValuesOf[Infer[a]]` with a non-constant dictionary) is reported on `p_error_node`, and gives the erased type.
GDScriptParser::DataType GDScriptAnalyzer::resolve_infer_parameter_template(const GDScriptParser::ParameterNode *p_parameter, const HashMap<int, GDScriptParser::DataType> &p_argument_types, const HashMap<int, Variant> &p_argument_values, const GDScriptParser::Node *p_error_node) {
	return resolve_infer_template(p_parameter->infer_template, p_parameter->infer_template_class, vformat(R"(the argument for parameter "%s")", p_parameter->identifier->name), p_argument_types, p_argument_values, p_error_node);
}

// A template type (parameter or return type) resolved with the given argument types and values. `p_description` names what it
// types in error messages ("the argument for parameter ..." or "the return value").
GDScriptParser::DataType GDScriptAnalyzer::resolve_infer_template(GDScriptParser::TypeNode *p_type, GDScriptParser::ClassNode *p_class, const String &p_description, const HashMap<int, GDScriptParser::DataType> &p_argument_types, const HashMap<int, Variant> &p_argument_values, const GDScriptParser::Node *p_error_node) {
	GDScriptParser::TypeNode *type = p_type;
	GDScriptParser::DataType erased_type = type_from_metatype(type->infer_erased_type);

	const HashMap<int, GDScriptParser::DataType> *previous_types = infer_substitution_types;
	const HashMap<int, Variant> *previous_values = infer_substitution_values;
	GDScriptParser::ClassNode *previous_class = parser->current_class;
	infer_substitution_types = &p_argument_types;
	infer_substitution_values = &p_argument_values;
	if (p_class != nullptr) {
		parser->current_class = p_class;
	}
	LocalVector<Pair<GDScriptParser::TypeNode *, GDScriptParser::DataType>> saved_types;
	clear_resolved_types(type, saved_types);
	const int error_count = parser->errors.size();

	GDScriptParser::DataType result = type_from_metatype(resolve_datatype(type));

	for (Pair<GDScriptParser::TypeNode *, GDScriptParser::DataType> &saved : saved_types) {
		saved.first->resolved_type = saved.second;
	}
	parser->current_class = previous_class;
	infer_substitution_types = previous_types;
	infer_substitution_values = previous_values;

	if (parser->errors.size() > error_count) {
		const String reason = parser->errors.get(error_count).message;
		while (parser->errors.size() > error_count) {
			parser->errors.pop_back();
		}
		push_error(vformat(R"*(Cannot type %s (%s) from the other arguments: %s)*", p_description, GDScriptParser::type_node_to_string(type), reason), p_error_node);
		return erased_type;
	}
	if (!result.is_set() || result.has_no_type()) {
		return erased_type;
	}
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.is_constant = false;
	result.is_read_only = false;
	return result;
}

// `func foo(a, b: Infer[a], c: Array[Infer[a]], d: Dictionary[String, Infer[a]])`: `Infer[param]` in the type of the
// parameter at `p_index`, as the whole type or as an element type of `Array`/`Dictionary`. Records which arguments give
// its types at each call (see `apply_infer_parameter_types()`). `Infer` anywhere else in the type is an error from `resolve_datatype()`.
void GDScriptAnalyzer::resolve_infer_parameter_types(GDScriptParser::FunctionNode *p_function, int p_index) {
	GDScriptParser::ParameterNode *parameter = p_function->parameters[p_index];
	parameter->infer_parameter_index = -1;
	parameter->infer_element_parameter_indices.clear();
	parameter->infer_template = nullptr;
	parameter->infer_template_class = nullptr;
	parameter->infer_template_parameters.clear();
	GDScriptParser::TypeNode *type = parameter->datatype_specifier;
	if (type == nullptr) {
		return;
	}
	if (type->is_infer) {
		parameter->infer_parameter_index = resolve_infer_parameter_reference(p_function, p_index, type);
		return;
	}

	LocalVector<GDScriptParser::TypeNode *> infer_nodes;
	collect_infer_type_nodes(type, infer_nodes);
	if (infer_nodes.is_empty()) {
		return;
	}
	bool has_nested_infer = false;
	for (const GDScriptParser::TypeNode *infer_node : infer_nodes) {
		bool is_direct_element = false;
		for (const GDScriptParser::TypeNode *element : type->container_types) {
			// `Array[Infer[...]]` is resolved at each call like nested types (only `Infer` has the element type path).
			is_direct_element = is_direct_element || (element == infer_node && !infer_node->is_infer_value);
		}
		has_nested_infer = has_nested_infer || !is_direct_element;
	}
	if (has_nested_infer) {
		resolve_infer_parameter_template_type(p_function, p_index, infer_nodes);
		return;
	}

	const bool is_plain_container = type->type_chain.size() == 1 && !type->container_types.is_empty() && !type->is_nested_container && !type->is_struct && type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_NONE && !type->is_value_list && !type->is_callable_signature;
	if (!is_plain_container || (type->type_chain[0]->name != SNAME("Array") && type->type_chain[0]->name != SNAME("Dictionary"))) {
		// `Callable[Infer[a]]`, `Partial[Infer[a]]`, ...: resolved at each call too.
		resolve_infer_parameter_template_type(p_function, p_index, infer_nodes);
		return;
	}
	bool has_infer = false;
	Vector<int> indices;
	for (GDScriptParser::TypeNode *element : type->container_types) {
		int index = -1;
		if (element != nullptr && element->is_infer) {
			index = resolve_infer_parameter_reference(p_function, p_index, element);
			has_infer = has_infer || index >= 0;
		}
		indices.push_back(index);
	}
	if (has_infer) {
		parameter->infer_element_parameter_indices = indices;
	}
}

// At a call, gives the parameter types declared with `Infer[param]` (see `resolve_infer_parameter_types()`) the type of the
// argument passed for `param` (see `infer_type_from_call_argument()`): `foo(1, [2])` with `b: Array[Infer[a]]` checks `[2]`
// as an `Array[int]`. An element type that can't be inferred (`Variant`) stays untyped. Returns the indices of the changed types.
HashSet<int> GDScriptAnalyzer::apply_infer_parameter_types(GDScriptParser::CallNode *p_call, List<GDScriptParser::DataType> &r_par_types) {
	HashSet<int> changed;
	bool has_infer = false;
	for (const GDScriptParser::DataType &type : r_par_types) {
		if (type.is_infer_return_type() || !type.infer_element_parameter_indices.is_empty() || type.infer_template_parameter != nullptr) {
			has_infer = true;
			break;
		}
	}
	if (!has_infer) {
		return changed;
	}

	List<GDScriptParser::DataType> declared_types; // Before substitution, for missing arguments (`infer_type_from_call_argument()`).
	for (const GDScriptParser::DataType &type : r_par_types) {
		declared_types.push_back(type);
	}
	HashMap<int, GDScriptParser::DataType> inferred_types;
	const auto get_inferred_type = [&](int p_parameter) -> GDScriptParser::DataType {
		if (!inferred_types.has(p_parameter)) {
			GDScriptParser::DataType argument_type;
			if (p_parameter < (int)p_call->arguments.size() && p_call->arguments[p_parameter] != nullptr) {
				argument_type = p_call->arguments[p_parameter]->type_constraint;
			}
			inferred_types[p_parameter] = infer_type_from_call_argument(p_call, p_parameter, declared_types, argument_type);
		}
		return inferred_types[p_parameter];
	};

	int index = 0;
	for (GDScriptParser::DataType &type : r_par_types) {
		if (type.infer_template_parameter != nullptr) {
			// `d: DictionaryWithKeys[KeysOf[Infer[a]], int]`: the whole type resolved again with the arguments.
			const GDScriptParser::ParameterNode *parameter = type.infer_template_parameter;
			GDScriptParser::DataType erased_type = type;
			erased_type.infer_template_parameter = nullptr;
			type = erased_type;
			const bool is_default = index >= (int)p_call->arguments.size() || p_call->arguments[index] == nullptr;
			if (is_default && parameter->initializer == nullptr) {
				index++;
				continue;
			}
			HashMap<int, GDScriptParser::DataType> argument_types;
			HashMap<int, Variant> argument_values;
			bool has_unknown_type = false;
			for (int parameter_index : parameter->infer_template_parameters) {
				const GDScriptParser::DataType argument_type = get_inferred_type(parameter_index);
				has_unknown_type = has_unknown_type || argument_type.is_variant();
				argument_types[parameter_index] = argument_type;
				if (parameter_index < (int)p_call->arguments.size() && p_call->arguments[parameter_index] != nullptr) {
					const GDScriptParser::ExpressionNode *argument = p_call->arguments[parameter_index];
					// Constant dictionaries and arrays for `KeysOf[Infer[a]]`/`ValuesOf[Infer[a]]`, constant keys for `Infer[source[key]]`.
					const Variant::Type value_type = argument->reduced_value.get_type();
					if (argument->is_constant && (value_type == Variant::DICTIONARY || value_type == Variant::ARRAY || value_type == Variant::STRING || value_type == Variant::STRING_NAME || value_type == Variant::INT)) {
						argument_values[parameter_index] = argument->reduced_value;
					}
				}
			}
			if (has_unknown_type) {
				// An argument without a known type can't give the type: only the erased type is checked.
			} else if (is_default) {
				// Left out: the default value must fit the type for this call too.
				check_infer_default_argument(p_call, parameter, resolve_infer_parameter_template(parameter, argument_types, argument_values, p_call));
			} else {
				type = resolve_infer_parameter_template(parameter, argument_types, argument_values, p_call->arguments[index]);
				changed.insert(index);
			}
		} else if (type.is_infer_return_type()) {
			// `b: Infer[a]`: the type of the argument for `a`.
			type = get_inferred_type(type.infer_parameter_index);
			changed.insert(index);
		} else if (!type.infer_element_parameter_indices.is_empty()) {
			// `b: Array[Infer[a]]`: element types from the arguments.
			const Vector<int> element_parameters = type.infer_element_parameter_indices;
			type.infer_element_parameter_indices.clear();
			for (int element = 0; element < element_parameters.size(); element++) {
				if (element_parameters[element] < 0) {
					continue;
				}
				GDScriptParser::DataType element_type = get_inferred_type(element_parameters[element]);
				if (element_type.is_variant()) {
					continue; // Not known: stays untyped.
				}
				element_type.is_constant = false;
				element_type.is_read_only = false;
				type.set_container_element_type(element, element_type);
			}
			changed.insert(index);
		}
		index++;
	}
	return changed;
}

// `func foo(a, ...rest: Array[Infer[a]])`: links the element type of the rest parameter to the regular parameter `a`
// (`ParameterNode::infer_element_parameter_indices`, one element). Inside the function, `rest` stays an untyped `Array`,
// since the extra arguments are packed untyped; each call checks them (see `validate_infer_rest_arguments()`).
// Any other use of `Infer` in the type of the rest parameter is an error from `resolve_datatype()`.
void GDScriptAnalyzer::resolve_infer_rest_parameter_type(GDScriptParser::FunctionNode *p_function) {
	GDScriptParser::ParameterNode *parameter = p_function->rest_parameter;
	parameter->infer_element_parameter_indices.clear();
	GDScriptParser::TypeNode *type = parameter->datatype_specifier;
	if (type == nullptr || type->type_chain.size() != 1 || type->type_chain[0]->name != SNAME("Array") || type->container_types.size() != 1) {
		return;
	}
	GDScriptParser::TypeNode *element = type->container_types[0];
	if (element == nullptr || !element->is_infer) {
		return;
	}
	if (element->infer_expression != nullptr && element->infer_expression->type != GDScriptParser::Node::IDENTIFIER) {
		element->infer_parameter_index = -2; // Reported here, not again by `resolve_datatype()`.
		push_error(R"*("Infer" in the type of the rest parameter expects the name of a regular parameter, like "func foo(a, ...rest: Array[Infer[a]])".)*", element->infer_expression);
		return;
	}
	// All the regular parameters come before the rest parameter: any of them can be used.
	const int index = resolve_infer_parameter_reference(p_function, (int)p_function->parameters.size(), element);
	if (index >= 0) {
		parameter->infer_element_parameter_indices.push_back(index);
	}
}

// At a call to `func foo(a, ...rest: Array[Infer[a]])`: every argument after the regular ones must fit the type of the
// argument passed for `a` (see `infer_type_from_call_argument()`), like an argument for a parameter of that type. Array and
// dictionary literals are typed by it. A type that can't be inferred (`Variant`) accepts anything.
void GDScriptAnalyzer::validate_infer_rest_arguments(GDScriptParser::CallNode *p_call, const GDScriptParser::FunctionNode *p_function, const List<GDScriptParser::DataType> &p_par_types, const GDScriptParser::DataType &p_unconverted_argument_type) {
	const GDScriptParser::ParameterNode *rest = p_function->rest_parameter;
	if (rest == nullptr || rest->infer_element_parameter_indices.is_empty() || rest->infer_element_parameter_indices[0] < 0) {
		return;
	}
	const int first = (int)p_function->parameters.size();
	if ((int)p_call->arguments.size() <= first) {
		return;
	}
	GDScriptParser::DataType element_type = infer_type_from_call_argument(p_call, rest->infer_element_parameter_indices[0], p_par_types, p_unconverted_argument_type);
	if (!element_type.is_set() || !element_type.is_hard_type() || element_type.is_variant()) {
		return;
	}
	element_type.is_constant = false;
	element_type.is_read_only = false;
	element_type.is_meta_type = false;

	for (int i = first; i < (int)p_call->arguments.size(); i++) {
		GDScriptParser::ExpressionNode *argument = p_call->arguments[i];
		if (argument == nullptr) {
			continue;
		}
		if (argument->type == GDScriptParser::Node::ARRAY && element_type.has_container_element_type(0)) {
			update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode *>(argument), element_type.get_container_element_type(0));
		} else if (argument->type == GDScriptParser::Node::DICTIONARY && element_type.is_struct_type()) {
			update_struct_literal(static_cast<GDScriptParser::DictionaryNode *>(argument), element_type);
		} else if (argument->type == GDScriptParser::Node::DICTIONARY && element_type.has_container_element_types()) {
			update_dictionary_literal_element_type(static_cast<GDScriptParser::DictionaryNode *>(argument), element_type.get_container_element_type_or_variant(0), element_type.get_container_element_type_or_variant(1));
		}
		if (argument->is_constant) {
			update_const_expression_builtin_type(argument, element_type, "pass");
		}
		const GDScriptParser::DataType arg_type = argument->type_constraint;

		if (arg_type.is_variant() || !arg_type.is_hard_type()) {
#ifdef DEBUG_ENABLED
			mark_node_unsafe(argument);
			parser->push_warning(argument, GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "function", p_call->function_name, element_type.to_string(), arg_type.to_string_strict());
#endif // DEBUG_ENABLED
		} else if (!is_type_compatible(element_type, arg_type, true)) {
			if (is_struct_mismatch(element_type, arg_type) || !is_type_compatible(arg_type, element_type)) {
				String struct_reason;
				if (is_struct_mismatch(element_type, arg_type)) {
					is_struct_compatible(element_type, arg_type, &struct_reason);
					struct_reason = " " + struct_reason;
				}
				push_error(vformat(R"*(Invalid argument for "%s()" function: argument %d should be "%s" but is "%s".%s)*",
								   p_call->function_name, i + 1, element_type.to_string(), arg_type.to_string(), struct_reason),
						argument);
#ifdef DEBUG_ENABLED
			} else {
				// Supertypes are acceptable for dynamic compliance, but it's unsafe.
				mark_node_unsafe(p_call);
				parser->push_warning(argument, GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "function", p_call->function_name, element_type.to_string(), arg_type.to_string_strict());
#endif // DEBUG_ENABLED
			}
#ifdef DEBUG_ENABLED
		} else if (element_type.kind == GDScriptParser::DataType::BUILTIN && element_type.builtin_type == Variant::INT && arg_type.kind == GDScriptParser::DataType::BUILTIN && arg_type.builtin_type == Variant::FLOAT) {
			parser->push_warning(argument, GDScriptWarning::NARROWING_CONVERSION, p_call->function_name);
#endif // DEBUG_ENABLED
		} else if (is_struct_assignment_unsafe(element_type, arg_type)) {
			mark_node_unsafe(argument); // The struct shape is validated when the function is called.
		}
	}
}

// A parameter with `Infer` nested in its type (see `resolve_infer_parameter_template_type()`) left out at a call: its default
// value must fit the type from the other arguments, so it can only be left out where the default makes sense.
// `func tr(key: KeysOf[Map], values: Infer[Map[key]] = {})` can be called as `tr("TITLE")` when `Map.TITLE` is
// `Struct[{}]`, but `tr("GREETING")` is an error when `Map.GREETING` is `Struct[{ name: String }]`.
void GDScriptAnalyzer::check_infer_default_argument(const GDScriptParser::CallNode *p_call, const GDScriptParser::ParameterNode *p_parameter, const GDScriptParser::DataType &p_type) {
	const GDScriptParser::ExpressionNode *initializer = p_parameter->initializer;
	if (initializer == nullptr || !p_type.is_set() || !p_type.is_hard_type() || p_type.is_variant()) {
		return;
	}
	// The keys of a dictionary default value (a literal, or a constant).
	LocalVector<Variant> keys;
	bool has_keys = false;
	if (initializer->type == GDScriptParser::Node::DICTIONARY) {
		const GDScriptParser::DictionaryNode *dictionary = static_cast<const GDScriptParser::DictionaryNode *>(initializer);
		has_keys = true;
		for (const GDScriptParser::DictionaryNode::Pair &element : dictionary->elements) {
			if (element.key == nullptr) {
				continue;
			}
			if (dictionary->style != GDScriptParser::DictionaryNode::LUA_TABLE && element.key->type == GDScriptParser::Node::IDENTIFIER) {
				keys.push_back(static_cast<const GDScriptParser::IdentifierNode *>(element.key)->name);
			} else if (element.key->is_constant) {
				keys.push_back(element.key->reduced_value);
			} else {
				has_keys = false; // A key only known at runtime.
				break;
			}
		}
	} else if (initializer->is_constant && initializer->reduced_value.get_type() == Variant::DICTIONARY) {
		has_keys = true;
		for (const Variant &key : Dictionary(initializer->reduced_value).keys()) {
			keys.push_back(key);
		}
	}

	String reason;
	if (p_type.is_struct_type() && has_keys) {
		HashSet<StringName> names;
		for (const Variant &key : keys) {
			const Variant::Type key_type = key.get_type();
			const bool is_name = key_type == Variant::STRING || key_type == Variant::STRING_NAME;
			if (!is_name || !p_type.struct_keys.has(StringName(key))) {
				reason = vformat(R"(key "%s" does not exist in it)", key);
				break;
			}
			names.insert(key);
		}
		for (int i = 0; i < p_type.struct_keys.size() && reason.is_empty(); i++) {
			if (!p_type.struct_key_optional[i] && !names.has(p_type.struct_keys[i])) {
				reason = vformat(R"(missing required key %s)", p_type.get_struct_key_text(i));
			}
		}
	} else if (initializer->type_constraint.is_hard_type() && !initializer->type_constraint.is_variant() && !is_type_compatible(p_type, initializer->type_constraint, true)) {
		reason = vformat(R"(the default value is "%s")", initializer->type_constraint.to_string());
	}
	if (!reason.is_empty()) {
		push_error(vformat(R"*(Missing argument for parameter "%s" of "%s()": its default value doesn't fit "%s", its type for this call (%s).)*", p_parameter->identifier->name, p_call->function_name, p_type.to_string(), reason), p_call);
	}
}

// Type of a call to a function declared with `-> Infer[param]`, from the argument passed for `param`
// (see `infer_type_from_call_argument()`).
GDScriptParser::DataType GDScriptAnalyzer::resolve_infer_call_type(const GDScriptParser::DataType &p_return_type, GDScriptParser::CallNode *p_call, const List<GDScriptParser::DataType> &p_par_types, const GDScriptParser::DataType &p_unconverted_argument_type) {
	GDScriptParser::DataType result = infer_type_from_call_argument(p_call, p_return_type.infer_parameter_index, p_par_types, p_unconverted_argument_type);
	result.is_coroutine = p_return_type.is_coroutine;
	return result;
}

// `Infer[param]` (in a return type or a parameter type): the type of the argument passed for the parameter at `p_index`:
// - An enum (`foo(MyEnum)`) gives the type of its values (`MyEnum`).
// - A dictionary literal with name keys gives the struct type inferred from it, like `inferType()` (`foo({ a = 1 })` is a `Struct[{ a: int }]`).
// - An array literal whose elements share a type gives a typed array, a lambda its full signature (`Callable[Args][Return]`).
// - Any other argument gives its own type (`Variant` if it isn't known). Without an argument, it's the type of the parameter.
GDScriptParser::DataType GDScriptAnalyzer::infer_type_from_call_argument(GDScriptParser::CallNode *p_call, int p_index, const List<GDScriptParser::DataType> &p_par_types, const GDScriptParser::DataType &p_unconverted_argument_type) {
	const int index = p_index;
	GDScriptParser::DataType result;

	GDScriptParser::ExpressionNode *argument = index < (int)p_call->arguments.size() ? p_call->arguments[index] : nullptr;
	if (argument == nullptr) {
		// Default value: the declared type of the parameter.
		if (index < p_par_types.size()) {
			result = p_par_types.get(index);
		}
		if (!result.is_set() || !result.is_hard_type()) {
			result = GDScriptParser::DataType::get_variant_type();
		}
	} else {
		// `validate_call_arg()` gives a constant argument the type of its parameter. When the value wasn't converted
		// (same built-in type), the type from before is kept: an enum, a constant struct or a typed array passed for a
		// `Dictionary` or `Array` parameter would otherwise become a plain `Dictionary` or `Array`. When the value was
		// converted (`1` passed for a `float` parameter is `1.0`), the converted type is the one the function receives.
		const GDScriptParser::DataType &converted_type = argument->type_constraint;
		const bool keeps_unconverted_type = p_unconverted_argument_type.is_set() && p_unconverted_argument_type.is_hard_type() && p_unconverted_argument_type.builtin_type == converted_type.builtin_type;
		const GDScriptParser::DataType argument_type = keeps_unconverted_type ? p_unconverted_argument_type : converted_type;
		if (argument_type.kind == GDScriptParser::DataType::ENUM && argument_type.is_meta_type) {
			// `foo(MyEnum)`: the values of the enum.
			result = type_from_metatype(argument_type);
		} else if (argument->type == GDScriptParser::Node::DICTIONARY && !argument_type.is_struct_type() && !argument_type.has_container_element_types()) {
			GDScriptParser::DictionaryNode *dictionary = static_cast<GDScriptParser::DictionaryNode *>(argument);
			bool has_struct_keys = !dictionary->elements.is_empty();
			for (const GDScriptParser::DictionaryNode::Pair &element : dictionary->elements) {
				StringName key;
				if (!get_literal_struct_key_name(dictionary, element.key, key)) {
					has_struct_keys = false;
					break;
				}
			}
			if (has_struct_keys) {
				// Validates the literal against the inferred type and turns bare identifier keys into key names.
				update_struct_literal(dictionary, infer_struct_type_from_literal(dictionary));
			}
			result = dictionary->type_constraint;
		} else if (argument->type == GDScriptParser::Node::ARRAY && !argument_type.has_container_element_type(0)) {
			result = infer_literal_value_type(argument);
			if (result.has_container_element_type(0)) {
				// The array must be typed at runtime too.
				update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode *>(argument), result.get_container_element_type(0));
				result = argument->type_constraint;
			}
		} else if (argument->type == GDScriptParser::Node::LAMBDA) {
			result = infer_function_type(argument);
		} else {
			result = argument_type;
		}
	}

	if (!result.is_set() || result.has_no_type() || !result.is_hard_type() || result.is_meta_type || result.is_pseudo_type || (result.kind == GDScriptParser::DataType::BUILTIN && result.builtin_type == Variant::NIL)) {
		result = GDScriptParser::DataType::get_variant_type();
	}
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.is_constant = false;
	result.is_read_only = false;
	result.is_coroutine = false;
	result.infer_parameter_index = -1;
	result.infer_parameter_name = StringName();
	result.infer_element_parameter_indices.clear();
	return result;
}

// `DictionaryWithKeys[...]` only accepts its own keys. A constant index is checked like any struct key, and a `List`/`KeysOf`
// index must only contain its keys. Any other typed index (`var key := "33"`, a `String` parameter) could be any value,
// so it's an error. A variable whose initial value is a constant that isn't a key reports that value.
// Returns true if an error was reported.
bool GDScriptAnalyzer::report_invalid_dictionary_with_keys_index(GDScriptParser::SubscriptNode *p_subscript, const GDScriptParser::DataType &p_base_type) {
	GDScriptParser::ExpressionNode *index = p_subscript->index;
	if (index == nullptr || p_subscript->is_optional) {
		return false; // `value?.[key]` gives `null` for an unknown key.
	}
	if (index->type == GDScriptParser::Node::IDENTIFIER) {
		const GDScriptParser::IdentifierNode *identifier = static_cast<const GDScriptParser::IdentifierNode *>(index);
		if (identifier->source == GDScriptParser::IdentifierNode::LOCAL_ITERATOR) {
			return false; // `for key in dictionary`: the keys of a dictionary, checked at runtime.
		}
		const bool is_variable = identifier->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE || identifier->source == GDScriptParser::IdentifierNode::MEMBER_VARIABLE || identifier->source == GDScriptParser::IdentifierNode::STATIC_VARIABLE;
		if (is_variable && identifier->variable_source != nullptr && identifier->variable_source->initializer != nullptr && identifier->variable_source->initializer->is_constant) {
			const Variant initial_value = identifier->variable_source->initializer->reduced_value;
			if (p_base_type.find_struct_key_value(initial_value) < 0) {
				push_error(vformat(R"(Key %s (the value of "%s") does not exist in struct type "%s".)", initial_value.get_construct_string(), identifier->name, p_base_type.to_string()), index);
				return true;
			}
		}
	}
	const GDScriptParser::DataType &index_type = index->type_constraint;
	if (!index_type.is_set() || !index_type.is_hard_type() || index_type.is_variant()) {
		return false; // Untyped: checked at runtime.
	}
	String keys;
	for (int i = 0; i < p_base_type.struct_keys.size(); i++) {
		keys += (i > 0 ? ", " : "") + p_base_type.get_struct_key_text(i);
	}
	push_error(vformat(R"(Cannot use a value of type "%s" as a key of "%s", which only accepts its keys (%s). Use a constant key, or type the key as "List[%s]" or "KeysOf[...]".)", index_type.to_string(), p_base_type.to_string(), keys, keys), index);
	return true;
}

// Collects the return statements of a function body (not of nested lambdas).
static void collect_return_nodes(const GDScriptParser::SuiteNode *p_suite, LocalVector<const GDScriptParser::ReturnNode *> &r_returns) {
	if (p_suite == nullptr) {
		return;
	}
	for (const GDScriptParser::Node *statement : p_suite->statements) {
		if (statement == nullptr) {
			continue;
		}
		switch (statement->type) {
			case GDScriptParser::Node::RETURN:
				r_returns.push_back(static_cast<const GDScriptParser::ReturnNode *>(statement));
				break;
			case GDScriptParser::Node::IF: {
				const GDScriptParser::IfNode *if_node = static_cast<const GDScriptParser::IfNode *>(statement);
				collect_return_nodes(if_node->true_block, r_returns);
				collect_return_nodes(if_node->false_block, r_returns);
			} break;
			case GDScriptParser::Node::FOR:
				collect_return_nodes(static_cast<const GDScriptParser::ForNode *>(statement)->loop, r_returns);
				break;
			case GDScriptParser::Node::WHILE:
				collect_return_nodes(static_cast<const GDScriptParser::WhileNode *>(statement)->loop, r_returns);
				break;
			case GDScriptParser::Node::MATCH: {
				const GDScriptParser::MatchNode *match = static_cast<const GDScriptParser::MatchNode *>(statement);
				for (const GDScriptParser::MatchBranchNode *branch : match->branches) {
					if (branch != nullptr) {
						collect_return_nodes(branch->block, r_returns);
					}
				}
			} break;
			default:
				break;
		}
	}
}

// `inferType(func(...): ...)`: the full signature of a lambda (or function reference) as a typed callable.
// Untyped parameters with a default value are typed as the default value (`arg = 1.0` is a `float`).
// Without a return type annotation, the return type is inferred from the `return` statements: their common type,
// `Variant` if they differ, and none (`Callable[int]`) if the function doesn't return a value.
// Returns an unset type (after reporting an error) on failure.
GDScriptParser::DataType GDScriptAnalyzer::infer_function_type(GDScriptParser::ExpressionNode *p_function) {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = Variant::CALLABLE;

	if (p_function->type != GDScriptParser::Node::LAMBDA) {
		// A function reference keeps its signature, but `call()` on the result is typed as its return type.
		const GDScriptParser::DataType &function_type = p_function->type_constraint;
		result.is_typed_callable = true;
		result.callable_arg_types = function_type.callable_arg_types;
		result.callable_default_arg_count = function_type.callable_default_arg_count;
		result.callable_is_vararg = function_type.callable_is_vararg;
		if (function_type.has_typed_callable_return_type()) {
			result.callable_return_type = function_type.callable_return_type;
		}
		return result;
	}

	GDScriptParser::LambdaNode *lambda = static_cast<GDScriptParser::LambdaNode *>(p_function);
	GDScriptParser::FunctionNode *function = lambda->function;
	if (function == nullptr) {
		return GDScriptParser::DataType();
	}

	// Arguments (before the body is resolved, since captured variables are then added as extra parameters).
	result.is_typed_callable = true;
	for (const GDScriptParser::ParameterNode *parameter : function->parameters) {
		GDScriptParser::DataType parameter_type = parameter->type_constraint;
		if (!parameter_type.is_hard_type() && parameter->initializer != nullptr) {
			const GDScriptParser::DataType &default_type = parameter->initializer->type_constraint;
			if (default_type.is_hard_type() && !default_type.is_variant() && !(default_type.kind == GDScriptParser::DataType::BUILTIN && default_type.builtin_type == Variant::NIL)) {
				parameter_type = default_type;
			}
		}
		if (!parameter_type.is_set()) {
			parameter_type = GDScriptParser::DataType::get_variant_type();
		}
		parameter_type.is_constant = false;
		parameter_type.is_read_only = false;
		set_callable_arg_infer_from_parameter(parameter_type, parameter);
		result.callable_arg_types.push_back(parameter_type);
		if (parameter->initializer != nullptr) {
			result.callable_default_arg_count++;
		}
	}
	result.callable_is_vararg = function->is_vararg();

	if (function->return_type != nullptr) {
		// Annotated return type.
		GDScriptParser::DataType return_type = function->return_type_constraint;
		return_type.is_constant = false;
		return_type.is_read_only = false;
		return_type.is_coroutine = false;
		result.set_callable_return_type(return_type);
		return result;
	}

	// The return statements are only typed once the body is resolved (usually after the current statement).
	resolve_lambda_body(lambda);

	LocalVector<const GDScriptParser::ReturnNode *> returns;
	collect_return_nodes(function->body, returns);
	bool has_value = false;
	bool has_null = false;
	bool has_unknown = false;
	bool has_different_types = false;
	GDScriptParser::DataType common_type;
	for (const GDScriptParser::ReturnNode *return_node : returns) {
		if (return_node->return_value == nullptr) {
			has_null = true;
			continue;
		}
		const GDScriptParser::DataType &type = return_node->return_type;
		if (type.kind == GDScriptParser::DataType::BUILTIN && type.builtin_type == Variant::NIL) {
			has_null = true; // `return null`.
			continue;
		}
		if (!type.is_hard_type() || type.is_variant()) {
			has_unknown = true;
			continue;
		}
		if (!has_value) {
			common_type = type;
			has_value = true;
		} else if (!(common_type == type && is_type_compatible(common_type, type) && is_type_compatible(type, common_type))) {
			has_different_types = true;
		}
	}
	if (!has_value && !has_unknown) {
		return result; // No value returned: no return type.
	}
	GDScriptParser::DataType return_type;
	if (has_unknown || has_different_types || (has_null && common_type.kind == GDScriptParser::DataType::BUILTIN)) {
		// Different types, or a built-in type that can also be `null`: any value.
		return_type = GDScriptParser::DataType::get_variant_type();
		return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	} else {
		return_type = common_type;
	}
	return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	return_type.is_constant = false;
	return_type.is_read_only = false;
	return_type.is_coroutine = false;
	result.set_callable_return_type(return_type);
	return result;
}

bool GDScriptAnalyzer::is_nested_container_type_name(const GDScriptParser::TypeNode *p_type) {
	if (p_type == nullptr || p_type->type_chain.size() != 1) {
		return false;
	}
	const StringName &name = p_type->type_chain[0]->name;
	if (name != SNAME("NestedArray") && name != SNAME("NestedDictionary")) {
		return false;
	}
	// Without brackets, a user class with the same name wins.
	return p_type->is_nested_container || !ScriptServer::is_global_class(name);
}

// Container element types are invariant. With `NestedArray`/`NestedDictionary`, element types can be typed collections themselves,
// so their own element types must match too (`Array[int]` and `Array[String]` elements are different).
bool GDScriptAnalyzer::is_container_element_type_equal(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source) {
	if (p_target != p_source) {
		return false;
	}
	if (p_target.kind != GDScriptParser::DataType::BUILTIN || p_source.kind != GDScriptParser::DataType::BUILTIN) {
		return true;
	}
	if (p_target.builtin_type != Variant::ARRAY && p_target.builtin_type != Variant::DICTIONARY) {
		return true;
	}
	if (!p_target.has_container_element_types() && !p_source.has_container_element_types()) {
		return true;
	}
	const int count = MAX(p_target.get_container_element_type_count(), p_source.get_container_element_type_count());
	for (int i = 0; i < count; i++) {
		const GDScriptParser::DataType target_element = p_target.get_container_element_type_or_variant(i);
		const GDScriptParser::DataType source_element = p_source.get_container_element_type_or_variant(i);
		if (target_element.is_variant() != source_element.is_variant()) {
			return false;
		}
		if (!is_container_element_type_equal(target_element, source_element)) {
			return false;
		}
	}
	return true;
}

GDScriptParser::DataType GDScriptAnalyzer::resolve_datatype(GDScriptParser::TypeNode *p_type) {
	GDScriptParser::DataType bad_type;
	bad_type.kind = GDScriptParser::DataType::VARIANT;
	bad_type.type_source = GDScriptParser::DataType::INFERRED;

	if (p_type == nullptr) {
		return bad_type;
	}

	if (p_type->is_infer_template && infer_substitution_types == nullptr) {
		// `d: DictionaryWithKeys[KeysOf[Infer[a]], int]` inside the function: see `resolve_infer_parameter_types()`.
		return p_type->infer_erased_type;
	}

	if (p_type->resolved_type.is_resolving()) {
		push_error(R"(Could not resolve datatype: Cyclic reference.)", p_type);
		return bad_type;
	}

	if (!p_type->resolved_type.has_no_type()) {
		return p_type->resolved_type;
	}

	GDScriptParser::DataType resolving_datatype;
	resolving_datatype.kind = GDScriptParser::DataType::RESOLVING;
	p_type->resolved_type = resolving_datatype;

	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

	if (p_type->is_self_type) {
		// `self` as a type: the current class (the class of the function, for types resolved again at each call).
		result = parser->current_class->self_type;
		result.is_meta_type = true;
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		result.is_constant = false;
		result.is_read_only = false;
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->type_chain.is_empty()) {
		// void.
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::NIL;
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->is_struct) {
		// `Struct[{ key: Type, optional_key?: Type }]`. At runtime it's a plain `Dictionary`.
		if (p_type->resolved_type.is_set() && p_type->resolved_type.is_struct_type()) {
			return p_type->resolved_type; // Already resolved: don't check (and report errors for) default values again.
		}
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::DICTIONARY;
		result.is_struct = true;
		for (const GDScriptParser::TypeNode::StructField &field : p_type->struct_fields) {
			if (field.is_spread) {
				// `...Other`: copy the keys of another struct type. Later keys override earlier ones.
				const GDScriptParser::DataType spread_type = type_from_metatype(resolve_datatype(field.type));
				if (!spread_type.is_struct_type()) {
					if (spread_type.is_set() && !spread_type.is_variant()) {
						push_error(vformat(R"(Only struct types can be spread with "...", but "%s" is "%s".)", field.type->type_chain.is_empty() ? String() : String(field.type->type_chain[0]->name), spread_type.to_string_expanded()), field.type);
					}
					continue;
				}
				for (int i = 0; i < spread_type.struct_keys.size(); i++) {
					const int existing = result.find_struct_key_value(spread_type.get_struct_key_value(i));
					Variant default_value;
					const bool has_default = spread_type.get_struct_key_default(i, default_value);
					if (existing >= 0) {
						result.struct_key_types.write[existing] = spread_type.struct_key_types[i];
						result.struct_key_optional.write[existing] = spread_type.struct_key_optional[i];
						result.set_struct_key_default(existing, has_default, default_value);
					} else {
						result.add_struct_key(spread_type.struct_keys[i], spread_type.struct_key_types[i], spread_type.struct_key_optional[i], has_default, default_value, spread_type.get_struct_key_value(i));
					}
				}
				continue;
			}
			GDScriptParser::DataType field_type;
			if (field.type != nullptr) {
				field_type = type_from_metatype(resolve_datatype(field.type));
				if (field_type.kind == GDScriptParser::DataType::BUILTIN && field_type.builtin_type == Variant::NIL) {
					push_error(vformat(R"(Struct key "%s" cannot be of type "void" or "null".)", field.name), field.type);
					field_type = GDScriptParser::DataType::get_variant_type();
				}
			}
			Variant default_value;
			const bool has_default = field.default_value != nullptr && resolve_struct_key_default(field, field_type, default_value);
			if (!field_type.is_set()) {
				field_type = GDScriptParser::DataType::get_variant_type(); // Invalid default value (already reported).
			}
			field_type.is_constant = false;
			field_type.is_read_only = false;
			field_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			const int existing = result.find_struct_key(field.name);
			if (existing >= 0) {
				// Overrides a key from a spread struct.
				result.struct_key_types.write[existing] = field_type;
				result.struct_key_optional.write[existing] = field.optional;
				result.set_struct_key_default(existing, has_default, default_value);
			} else {
				result.add_struct_key(field.name, field_type, field.optional, has_default, default_value);
			}
		}
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->is_value_list) {
		// `List["foo", "bar", 1]`: only these (constant) values are accepted.
		Vector<Variant> values;
		for (GDScriptParser::ExpressionNode *value_node : p_type->value_list_values) {
			Variant value;
			if (!reduce_value_list_value(value_node, value)) {
				continue; // Error already reported.
			}
			if (GDScriptParser::DataType::value_list_has(values, value)) {
				push_error(vformat(R"(Value %s is already in the list.)", value.get_construct_string()), value_node);
				continue;
			}
			values.push_back(value);
		}
		if (values.is_empty()) {
			return bad_type; // Error already reported.
		}
		result = make_value_list_type(values);
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->is_bound_callable || (p_type->type_chain.size() == 1 && p_type->type_chain[0]->name == SNAME("BoundCallable") && p_type->container_types.is_empty() && !ScriptServer::is_global_class(SNAME("BoundCallable")))) {
		// `BoundCallable` / `BoundCallable[ReturnType]`: the result of `bind_strict()`, a callable that only accepts `call()` without arguments.
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::CALLABLE;
		result.is_typed_callable = true;
		result.is_bound_callable = true;
		if (p_type->callable_return_type != nullptr) {
			GDScriptParser::DataType return_type = type_from_metatype(resolve_datatype(p_type->callable_return_type));
			return_type.is_constant = false;
			return_type.is_read_only = false;
			result.set_callable_return_type(return_type);
		}
		p_type->resolved_type = result;
		return result;
	}

	if ((p_type->is_infer || p_type->is_infer_value) && p_type->infer_struct_key != StringName()) {
		// `Struct[{ key: ..., value: Infer[key] }]` / `Infer[Source[key]]`: a `Variant` that remembers the key, typed by each
		// struct literal from the value it gives for `key` (see `resolve_struct_key_infer_type()`).
		result.kind = GDScriptParser::DataType::VARIANT;
		result.is_meta_type = true;
		result.infer_struct_key = p_type->infer_struct_key;
		if (p_type->is_infer_value) {
			static constexpr const char *expected = R"*("Infer[Source[key]]" with a key of the struct expects a struct or a class (value or type, or "self") as "Source", like "Struct[{ name: KeysOf[Foo], value: Infer[Foo[name]] }]")*";
			GDScriptParser::SubscriptNode *subscript = get_infer_value_subscript(p_type, expected);
			GDScriptParser::ClassNode *source_class = nullptr;
			const GDScriptParser::DataType source_type = subscript != nullptr ? resolve_infer_value_source(p_type, subscript, expected, source_class) : GDScriptParser::DataType();
			if (!source_type.is_set()) {
				result.infer_struct_key = StringName(); // Error already reported: a plain `Variant`.
			} else {
				result.infer_struct_source.push_back(source_type);
			}
		}
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->is_infer && p_type->infer_callable_arg_index >= 0) {
		// `Callable[int, Infer[arg1]]`: a `Variant` here; the `Callable[...]` type records which argument it refers to
		// (the parser reports invalid references).
		GDScriptParser::DataType variant_type;
		variant_type.kind = GDScriptParser::DataType::VARIANT;
		variant_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		variant_type.is_meta_type = true;
		return variant_type;
	}

	if (p_type->is_infer) {
		if (infer_substitution_types != nullptr && p_type->infer_parameter_index >= 0) {
			// At a call (see `resolve_infer_parameter_template()`): the type of the argument.
			const GDScriptParser::DataType *argument_type = infer_substitution_types->getptr(p_type->infer_parameter_index);
			GDScriptParser::DataType substituted = argument_type != nullptr ? *argument_type : GDScriptParser::DataType::get_variant_type();
			substituted.is_meta_type = true;
			return substituted;
		}
		if (p_type->infer_parameter_index != -1) {
			// `func foo(a, b: Array[Infer[a]])`: validated by `resolve_infer_parameter_types()`. Inside the function, it's a
			// `Variant` (so `Array[Infer[a]]` is an untyped `Array`); each call gets the type of the argument.
			GDScriptParser::DataType variant_type;
			variant_type.kind = GDScriptParser::DataType::VARIANT;
			variant_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			variant_type.is_meta_type = true;
			return variant_type;
		}
		// `Infer[param]` as the return type of a function is handled by `resolve_function_signature()`.
		push_error(R"*("Infer" can only be used as the return type of a function or in the type of a parameter, like "func foo(value) -> Infer[value]" or "func foo(a, b: Array[Infer[a]])".)*", p_type);
		return bad_type;
	}

	if (p_type->is_infer_value) {
		if (infer_substitution_types != nullptr && p_type->infer_parameter_index >= 0) {
			// At a call (see `resolve_infer_parameter_template()`): the type of the value at the key passed as argument.
			result = resolve_infer_value_type(p_type);
			result.is_meta_type = true;
			p_type->resolved_type = result;
			return result;
		}
		if (p_type->infer_parameter_index != -1) {
			// Validated (or already reported) by `resolve_infer_parameter_types()`. Inside the function, it's a `Variant`.
			result.kind = GDScriptParser::DataType::VARIANT;
			result.is_meta_type = true;
			p_type->resolved_type = result;
			return result;
		}
		push_error(R"*("Infer" can only be used as the return type of a function or in the type of a parameter, like "func foo(key: KeysOf[Foo], value: Infer[Foo[key]])" or "func get_value(key: KeysOf[Foo]) -> Infer[Foo[key]]".)*", p_type);
		p_type->resolved_type = bad_type;
		return bad_type;
	}

	if (p_type->is_type_of) {
		// `TypeOf[value]`: the type of a variable, constant, parameter, member or struct key.
		result = resolve_type_of(p_type);
		if (!result.is_set()) {
			return bad_type; // Error already reported.
		}
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_EXTRACT_ARG) {
		// `ExtractArg[function][index]`: the type of one argument of the function.
		result = resolve_extract_arg_type(p_type);
		if (!result.is_set()) {
			return bad_type; // Error already reported.
		}
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_FUNCTION_ARG_TYPE) {
		// `FunctionArgType[function]`: a typed callable with the argument types of the function.
		result = resolve_function_arg_type(p_type);
		if (!result.is_set()) {
			return bad_type; // Error already reported.
		}
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_VALUES_OF) {
		// `ValuesOf[Source]`: a `List[...]` of the values of an enum, or of a constant dictionary or array.
		result = resolve_keys_of_type(p_type, true);
		if (!result.is_set()) {
			return bad_type; // Error already reported.
		}
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_KEYS_OF) {
		// `KeysOf[Source]`: a `List[...]` of the names of an enum, the keys of a struct type, or the keys of a constant dictionary.
		result = resolve_keys_of_type(p_type);
		if (!result.is_set()) {
			return bad_type; // Error already reported.
		}
		p_type->resolved_type = result;
		return result;
	}

	if (p_type->struct_modifier != GDScriptParser::TypeNode::STRUCT_MODIFIER_NONE) {
		GDScriptParser::TypeNode *argument = p_type->get_container_type_or_null(0);
		if (argument == nullptr) {
			return bad_type; // Error already reported by the parser.
		}
		const GDScriptParser::DataType argument_type = type_from_metatype(resolve_datatype(argument));
		if (!argument_type.is_set() || (argument_type.is_variant() && !argument_type.is_hard_type())) {
			return bad_type; // Error already reported.
		}

		if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_DICTIONARY_WITH_KEYS || p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_RECORD) {
			// `DictionaryWithKeys[ListType, ValueType]`: a struct type with a required key (of type `ValueType`) for each value
			// of the list, so dictionaries must have all of them.
			// `Record[ListType, ValueType]`: the same with optional keys, so dictionaries can have any of them (but no other key).
			// Like `Record<K, V>` in TypeScript.
			const bool is_record = p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_RECORD;
			const char *modifier_name = is_record ? "Record" : "DictionaryWithKeys";
			Vector<Variant> keys;
			if (argument_type.is_value_list_type()) {
				keys = argument_type.value_list_values;
			} else {
				push_error(vformat(R"("%s" expects a list of keys (like "List["a", "b"]" or "KeysOf[...]") as first argument, but got "%s".)", modifier_name, argument_type.to_string()), argument);
				return bad_type;
			}
			GDScriptParser::TypeNode *value_type_node = p_type->get_container_type_or_null(1);
			if (value_type_node == nullptr) {
				return bad_type; // Error already reported by the parser.
			}
			GDScriptParser::DataType value_type = type_from_metatype(resolve_datatype(value_type_node));
			if (!value_type.is_set()) {
				value_type = GDScriptParser::DataType::get_variant_type();
			} else if (value_type.kind == GDScriptParser::DataType::BUILTIN && value_type.builtin_type == Variant::NIL) {
				push_error(vformat(R"(The value type of "%s" cannot be "void" or "null".)", modifier_name), value_type_node);
				value_type = GDScriptParser::DataType::get_variant_type();
			}
			value_type.is_constant = false;
			value_type.is_read_only = false;
			value_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

			result.kind = GDScriptParser::DataType::BUILTIN;
			result.builtin_type = Variant::DICTIONARY;
			result.is_struct = true;
			for (const Variant &key : keys) {
				if (key.get_type() == Variant::INT) {
					// Int key: its name is the number, but only an int value matches it.
					if (result.find_struct_key_value(key) >= 0) {
						continue;
					}
					result.add_struct_key(StringName(String::num_int64(key.operator int64_t())), value_type, is_record, false, Variant(), key);
					continue;
				}
				if (key.get_type() != Variant::STRING && key.get_type() != Variant::STRING_NAME) {
					push_error(vformat(R"("%s" only supports string and int keys, but %s is "%s".)", modifier_name, key.get_construct_string(), Variant::get_type_name(key.get_type())), argument);
					return bad_type;
				}
				result.add_struct_key(StringName(key.operator String()), value_type, is_record);
			}
			GDScriptParser::DataType keys_source = argument_type;
			keys_source.is_constant = false;
			keys_source.is_read_only = false;
			result.dictionary_with_keys_source.push_back(keys_source);
			result.dictionary_with_keys_source.push_back(value_type);
			result.dictionary_with_keys_is_record = is_record;
			p_type->resolved_type = result;
			return result;
		}

		if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_STRUCT_TO_VARIANT) {
			// `StructToVariant[StructType]`: the same keys (with the same optionality), but every value is `Variant`.
			if (!argument_type.is_struct_type()) {
				push_error(vformat(R"("StructToVariant" expects a struct type, but got "%s".)", argument_type.to_string()), argument);
				return bad_type;
			}
			GDScriptParser::DataType variant_type = GDScriptParser::DataType::get_variant_type();
			variant_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result = argument_type;
			result.alias_name = StringName();
			result.dictionary_with_keys_source.clear();
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.is_constant = false;
			result.is_read_only = false;
			result.struct_is_exact = false;
			for (int i = 0; i < result.struct_key_types.size(); i++) {
				result.struct_key_types.write[i] = variant_type;
			}
		} else if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_PICK) {
			// `Pick[StructType, { key, other }]`: the struct type with only the listed keys (like `Pick<T, K>` in TypeScript).
			// The picked keys keep their type, optionality and default value.
			if (!argument_type.is_struct_type()) {
				push_error(vformat(R"("Pick" expects a struct type, but got "%s".)", argument_type.to_string()), argument);
				return bad_type;
			}
			HashSet<StringName> picked;
			for (const GDScriptParser::TypeNode::StructModifierKey &picked_key : p_type->struct_modifier_excluded_keys) {
				if (argument_type.find_struct_key(picked_key.name) < 0) {
					push_error(vformat(R"(Key "%s" does not exist in struct type "%s".)", picked_key.name, argument_type.to_string()), picked_key.key_node);
					continue;
				}
				picked.insert(picked_key.name);
			}
			result = argument_type;
			result.alias_name = StringName();
			result.dictionary_with_keys_source.clear();
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.is_constant = false;
			result.is_read_only = false;
			result.clear_struct();
			result.is_struct = true; // Even if no key is picked (`Struct[{}]`).
			result.struct_is_exact = argument_type.struct_is_exact;
			for (int i = 0; i < argument_type.struct_keys.size(); i++) {
				if (!picked.has(argument_type.struct_keys[i])) {
					continue;
				}
				result.add_struct_key(argument_type.struct_keys[i], argument_type.struct_key_types[i], argument_type.struct_key_optional[i], argument_type.struct_key_has_default[i], argument_type.struct_key_defaults[i], argument_type.get_struct_key_value(i));
			}
		} else if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_OMIT) {
			// `Omit[StructType, { key, other }]`: the struct type without the listed keys (like `Omit<T, K>` in TypeScript).
			// The other keys keep their type, optionality and default value.
			if (!argument_type.is_struct_type()) {
				push_error(vformat(R"("Omit" expects a struct type, but got "%s".)", argument_type.to_string()), argument);
				return bad_type;
			}
			HashSet<StringName> omitted;
			for (const GDScriptParser::TypeNode::StructModifierKey &omitted_key : p_type->struct_modifier_excluded_keys) {
				if (argument_type.find_struct_key(omitted_key.name) < 0) {
					push_error(vformat(R"(Key "%s" does not exist in struct type "%s".)", omitted_key.name, argument_type.to_string()), omitted_key.key_node);
					continue;
				}
				omitted.insert(omitted_key.name);
			}
			result = argument_type;
			result.alias_name = StringName();
			result.dictionary_with_keys_source.clear();
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.is_constant = false;
			result.is_read_only = false;
			result.clear_struct();
			result.is_struct = true; // Even if every key is omitted (`Struct[{}]`).
			result.struct_is_exact = argument_type.struct_is_exact;
			for (int i = 0; i < argument_type.struct_keys.size(); i++) {
				if (omitted.has(argument_type.struct_keys[i])) {
					continue;
				}
				result.add_struct_key(argument_type.struct_keys[i], argument_type.struct_key_types[i], argument_type.struct_key_optional[i], argument_type.struct_key_has_default[i], argument_type.struct_key_defaults[i], argument_type.get_struct_key_value(i));
			}
		} else if (p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_PARTIAL || p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_REQUIRED) {
			// `Partial[StructType]`: same keys, all optional (like `Partial<T>` in TypeScript).
			// `Required[StructType]`: same keys, all required (like `Required<T>` in TypeScript).
			// With a second argument (`Partial[StructType, { key, other }]`), the listed keys keep their own optionality.
			const bool is_partial = p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_PARTIAL;
			const char *modifier_name = is_partial ? "Partial" : "Required";
			if (!argument_type.is_struct_type()) {
				push_error(vformat(R"("%s" expects a struct type, but got "%s".)", modifier_name, argument_type.to_string()), argument);
				return bad_type;
			}
			result = argument_type;
			result.alias_name = StringName();
			result.dictionary_with_keys_source.clear();
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.is_constant = false;
			result.is_read_only = false;
			result.struct_is_exact = false;

			Vector<bool> is_excluded;
			is_excluded.resize(result.struct_keys.size());
			is_excluded.fill(false);
			for (const GDScriptParser::TypeNode::StructModifierKey &excluded_key : p_type->struct_modifier_excluded_keys) {
				const int key_index = result.find_struct_key(excluded_key.name);
				if (key_index < 0) {
					push_error(vformat(R"(Key "%s" does not exist in struct type "%s".)", excluded_key.name, argument_type.to_string()), excluded_key.key_node);
					continue;
				}
				is_excluded.write[key_index] = true;
			}
			for (int i = 0; i < result.struct_key_optional.size(); i++) {
				if (!is_excluded[i]) {
					result.struct_key_optional.write[i] = is_partial;
				}
			}
		} else {
			// `StructFromClass[ClassType]`: a key for each (non-static) member variable of a GDScript class,
			// including inherited ones. Variables without a default value are required, the others are optional.
			// `ExtractExportableVars[ClassType]`: a required key for each `@export` variable of a GDScript class, including inherited ones.
			const bool exported_only = p_type->struct_modifier == GDScriptParser::TypeNode::STRUCT_MODIFIER_EXTRACT_EXPORTABLE_VARS;
			const char *modifier_name = exported_only ? "ExtractExportableVars" : "StructFromClass";
			if (argument_type.kind != GDScriptParser::DataType::CLASS || argument_type.class_type == nullptr) {
				push_error(vformat(R"("%s" expects a GDScript class (e.g. a class extending "Resource"), but got "%s".)", modifier_name, argument_type.to_string()), argument);
				return bad_type;
			}
			result = make_struct_type_from_class(argument_type.class_type, p_type, exported_only);
		}

		p_type->resolved_type = result;
		return result;
	}

	const GDScriptParser::IdentifierNode *first_id = p_type->type_chain[0];
	StringName first = first_id->name;
	bool type_found = false;

	if (first_id->suite && first_id->suite->has_local(first)) {
		const GDScriptParser::SuiteNode::Local &local = first_id->suite->get_local(first);
		if (local.type == GDScriptParser::SuiteNode::Local::CONSTANT) {
			result = local.get_datatype();
			if (!result.is_set()) {
				// Don't try to resolve it as the constant can be declared below.
				push_error(vformat(R"(Local constant "%s" is not resolved at this point.)", first), first_id);
				return bad_type;
			}
			if (result.is_meta_type) {
				type_found = true;
			} else if (Ref<Script>(local.constant->initializer->reduced_value).is_valid()) {
				Ref<GDScript> gdscript = local.constant->initializer->reduced_value;
				if (gdscript.is_valid()) {
					Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(gdscript->get_script_path());
					if (ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED) != OK) {
						push_error(vformat(R"(Could not parse script from "%s".)", gdscript->get_script_path()), first_id);
						return bad_type;
					}
					result = ref->get_parser()->head->self_type;
				} else {
					result = make_script_meta_type(local.constant->initializer->reduced_value);
				}
				type_found = true;
			} else {
				push_error(vformat(R"(Local constant "%s" is not a valid type.)", first), first_id);
				return bad_type;
			}
		} else {
			push_error(vformat(R"(Local %s "%s" cannot be used as a type.)", local.get_name(), first), first_id);
			return bad_type;
		}
	}

	if (!type_found) {
		if (first == SNAME("Variant")) {
			if (p_type->type_chain.size() == 2) {
				// May be nested enum.
				const StringName enum_name = p_type->type_chain[1]->name;
				const StringName qualified_name = String(first) + ENUM_SEPARATOR + String(p_type->type_chain[1]->name);
				if (CoreConstants::is_global_enum(qualified_name)) {
					result = make_global_enum_type(enum_name, first, true);
					return result;
				} else {
					push_error(vformat(R"(Name "%s" is not a nested type of "Variant".)", enum_name), p_type->type_chain[1]);
					return bad_type;
				}
			} else if (p_type->type_chain.size() > 2) {
				push_error(R"(Variant only contains enum types, which do not have nested types.)", p_type->type_chain[2]);
				return bad_type;
			}
			result.kind = GDScriptParser::DataType::VARIANT;
		} else if (GDScriptParser::get_builtin_type(first) < Variant::VARIANT_MAX || is_nested_container_type_name(p_type)) {
			// Built-in types. `NestedArray` and `NestedDictionary` are `Array` and `Dictionary` that allow nested typed collections.
			const bool is_nested_container = is_nested_container_type_name(p_type);
			const Variant::Type builtin_type = is_nested_container ? (first == SNAME("NestedArray") ? Variant::ARRAY : Variant::DICTIONARY) : GDScriptParser::get_builtin_type(first);

			if (p_type->type_chain.size() == 2) {
				// May be nested enum.
				const StringName enum_name = p_type->type_chain[1]->name;
				if (Variant::has_enum(builtin_type, enum_name)) {
					result = make_builtin_enum_type(enum_name, builtin_type, true);
					return result;
				} else {
					push_error(vformat(R"(Name "%s" is not a nested type of "%s".)", enum_name, first), p_type->type_chain[1]);
					return bad_type;
				}
			} else if (p_type->type_chain.size() > 2) {
				push_error(R"(Built-in types only contain enum types, which do not have nested types.)", p_type->type_chain[2]);
				return bad_type;
			}

			result.kind = GDScriptParser::DataType::BUILTIN;
			result.builtin_type = builtin_type;
			result.is_nested_container = is_nested_container;

			if (builtin_type == Variant::ARRAY) {
				GDScriptParser::DataType container_type = type_from_metatype(resolve_datatype(p_type->get_container_type_or_null(0)));
				if (container_type.kind != GDScriptParser::DataType::VARIANT) {
					container_type.is_constant = false;
					result.set_container_element_type(0, container_type);
				}
			}
			if (builtin_type == Variant::CALLABLE && p_type->is_callable_signature) {
				// `Callable[int, String]`: the signature is only checked statically, at runtime it's a plain `Callable`.
				result.is_typed_callable = true;
				for (GDScriptParser::TypeNode *argument_type_node : p_type->container_types) {
					GDScriptParser::DataType argument_type = type_from_metatype(resolve_datatype(argument_type_node));
					argument_type.is_constant = false;
					argument_type.is_read_only = false;
					if (argument_type_node != nullptr && argument_type_node->is_infer && argument_type_node->infer_callable_arg_index >= 0 && argument_type_node->infer_callable_arg_index < result.callable_arg_types.size()) {
						// `Callable[int, Infer[arg1]]`: each `call()` types it from the argument passed for `arg1`
						// (see `apply_infer_parameter_types()`), like `Infer[param]` in a function.
						set_callable_arg_infer(argument_type, argument_type_node->infer_callable_arg_index);
					}
					result.callable_arg_types.push_back(argument_type);
				}
				if (p_type->callable_return_type != nullptr) {
					// `Callable[int, String][bool]`: `call()` returns this type, and assigned functions must return it.
					GDScriptParser::DataType return_type = type_from_metatype(resolve_datatype(p_type->callable_return_type));
					return_type.is_constant = false;
					return_type.is_read_only = false;
					result.set_callable_return_type(return_type);
				}
			}
			if (builtin_type == Variant::DICTIONARY) {
				GDScriptParser::DataType key_type = type_from_metatype(resolve_datatype(p_type->get_container_type_or_null(0)));
				if (key_type.kind != GDScriptParser::DataType::VARIANT) {
					key_type.is_constant = false;
					result.set_container_element_type(0, key_type);
				}
				GDScriptParser::DataType value_type = type_from_metatype(resolve_datatype(p_type->get_container_type_or_null(1)));
				if (value_type.kind != GDScriptParser::DataType::VARIANT) {
					value_type.is_constant = false;
					result.set_container_element_type(1, value_type);
				}
			}
		} else if (class_exists(first)) {
			// Native engine classes.
			result.kind = GDScriptParser::DataType::NATIVE;
			result.builtin_type = Variant::OBJECT;
			result.native_type = first;
		} else if (ScriptServer::is_global_class(first)) {
			if (GDScript::is_canonically_equal_paths(parser->script_path, ScriptServer::get_global_class_path(first))) {
				result = parser->head->self_type;
			} else {
				const String path = ScriptServer::get_global_class_path(first);
				if (path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
					Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(path);
					if (ref.is_null() || ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED) != OK) {
						push_error(vformat(R"(Could not parse global class "%s" from "%s".)", first, ScriptServer::get_global_class_path(first)), p_type);
						return bad_type;
					}
					result = ref->get_parser()->head->self_type;
				} else {
					result = make_script_meta_type(ResourceLoader::load(path, "Script"));
				}
			}
		} else if (ProjectSettings::get_singleton()->has_autoload(first) && ProjectSettings::get_singleton()->get_autoload(first).is_singleton) {
			const ProjectSettings::AutoloadInfo &autoload = ProjectSettings::get_singleton()->get_autoload(first);
			String script_path;
			if (ResourceLoader::get_resource_type(autoload.path) == "PackedScene") {
				// Try to get script from scene if possible.
				if (GDScriptLanguage::get_singleton()->has_any_global_constant(autoload.name)) {
					Variant constant = GDScriptLanguage::get_singleton()->get_any_global_constant(autoload.name);
					Node *node = Object::cast_to<Node>(constant);
					if (node != nullptr) {
						Ref<GDScript> scr = node->get_script();
						if (scr.is_valid()) {
							script_path = scr->get_script_path();
						}
					}
				}
			} else if (ResourceLoader::get_resource_type(autoload.path) == "GDScript") {
				script_path = autoload.path;
			}
			if (script_path.is_empty()) {
				return bad_type;
			}
			Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(script_path);
			if (ref.is_null()) {
				push_error(vformat(R"(The referenced autoload "%s" (from "%s") could not be loaded.)", first, script_path), p_type);
				return bad_type;
			}
			if (ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED) != OK) {
				push_error(vformat(R"(Could not parse singleton "%s" from "%s".)", first, script_path), p_type);
				return bad_type;
			}
			result = ref->get_parser()->head->self_type;
		} else if (ClassDB::has_enum(parser->current_class->base_type.native_type, first)) {
			// Native enum in current class.
			result = make_native_enum_type(first, parser->current_class->base_type.native_type);
		} else if (CoreConstants::is_global_enum(first)) {
			if (p_type->type_chain.size() > 1) {
				push_error(R"(Enums cannot contain nested types.)", p_type->type_chain[1]);
				return bad_type;
			}
			result = make_global_enum_type(first, StringName());
		} else {
			// Classes in current scope.
			List<GDScriptParser::ClassNode *> script_classes;
			bool found = false;
			get_class_node_current_scope_classes(parser->current_class, &script_classes, p_type);
			for (GDScriptParser::ClassNode *script_class : script_classes) {
				if (found) {
					break;
				}

				if (script_class->identifier && script_class->identifier->name == first) {
					result = script_class->self_type;
					break;
				}
				if (script_class->members_indices.has(first)) {
					resolve_class_member(script_class, first, p_type);

					GDScriptParser::ClassNode::Member member = script_class->get_member(first);
					switch (member.type) {
						case GDScriptParser::ClassNode::Member::CLASS:
							result = member.get_datatype();
							found = true;
							break;
						case GDScriptParser::ClassNode::Member::ENUM:
							result = member.get_datatype();
							found = true;
							break;
						case GDScriptParser::ClassNode::Member::CONSTANT:
							if (member.get_datatype().is_meta_type) {
								result = member.get_datatype();
								found = true;
								break;
							} else if (member.constant->is_type_alias) {
								return bad_type; // Unresolvable type alias (e.g. cyclic), the error was already reported.
							} else if (Ref<Script>(member.constant->initializer->reduced_value).is_valid()) {
								Ref<GDScript> gdscript = member.constant->initializer->reduced_value;
								if (gdscript.is_valid()) {
									Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(gdscript->get_script_path());
									if (ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED) != OK) {
										push_error(vformat(R"(Could not parse script from "%s".)", gdscript->get_script_path()), p_type);
										return bad_type;
									}
									result = ref->get_parser()->head->self_type;
								} else {
									result = make_script_meta_type(member.constant->initializer->reduced_value);
								}
								found = true;
								break;
							}
							[[fallthrough]];
						default:
							push_error(vformat(R"("%s" is a %s, so it can't be used as a type.)", first, member.get_type_name()), p_type);
							return bad_type;
					}
				}
			}
		}
	}

	if (!result.is_set()) {
		push_error(vformat(R"(Could not find type "%s" in the current scope.)", first), p_type);
		return bad_type;
	}

	// `Foo.key`: the type of a key of a struct type (like `Foo["key"]` in TypeScript). Can be chained (`Foo.key.nested`).
	// The struct type can also be qualified (`Inner.Foo.key`, `External.Foo.key`, `GlobalClass.Foo.key`):
	// `struct_key_start` is the index of the first key in the type chain (0 when the chain has no struct keys).
	uint32_t struct_key_start = 0;
	if (p_type->type_chain.size() > 1 && type_from_metatype(result).is_struct_type()) {
		struct_key_start = 1;
	} else if (p_type->type_chain.size() > 1) {
		if (result.kind == GDScriptParser::DataType::CLASS) {
			for (uint32_t i = 1; i < p_type->type_chain.size(); i++) {
				GDScriptParser::DataType base = result;
				reduce_identifier_from_base(p_type->type_chain[i], &base);
				result = p_type->type_chain[i]->type_constraint;
				if (!result.is_set()) {
					push_error(vformat(R"(Could not find type "%s" under base "%s".)", p_type->type_chain[i]->name, base.to_string()), p_type->type_chain[i]);
					return bad_type;
				} else if (!result.is_meta_type || !result.is_constant) {
					push_error(vformat(R"(Member "%s" under base "%s" is not a valid type.)", p_type->type_chain[i]->name, base.to_string()), p_type->type_chain[i]);
					return bad_type;
				}
				if (i + 1 < p_type->type_chain.size() && type_from_metatype(result).is_struct_type()) {
					// `Inner.Foo.key`: the rest of the chain are keys of the struct type.
					struct_key_start = i + 1;
					break;
				}
			}
		} else if (result.kind == GDScriptParser::DataType::NATIVE) {
			// Only enums allowed for native.
			if (ClassDB::has_enum(result.native_type, p_type->type_chain[1]->name)) {
				if (p_type->type_chain.size() > 2) {
					push_error(R"(Enums cannot contain nested types.)", p_type->type_chain[2]);
					return bad_type;
				} else {
					result = make_native_enum_type(p_type->type_chain[1]->name, result.native_type);
				}
			} else {
				push_error(vformat(R"(Could not find type "%s" in "%s".)", p_type->type_chain[1]->name, first), p_type->type_chain[1]);
				return bad_type;
			}
		} else {
			push_error(vformat(R"(Could not find nested type "%s" under base "%s".)", p_type->type_chain[1]->name, result.to_string()), p_type->type_chain[1]);
			return bad_type;
		}
	}

	if (struct_key_start > 0) {
		GDScriptParser::DataType key_type = type_from_metatype(result);
		for (uint32_t i = struct_key_start; i < p_type->type_chain.size(); i++) {
			const StringName key = p_type->type_chain[i]->name;
			if (!key_type.is_struct_type()) {
				push_error(vformat(R"(Cannot get the type of key "%s" because "%s" is not a struct type.)", key, key_type.to_string()), p_type->type_chain[i]);
				return bad_type;
			}
			const int key_index = key_type.find_struct_key(key);
			if (key_index < 0) {
				push_error(vformat(R"(Key "%s" does not exist in struct type "%s".)", key, key_type.to_string()), p_type->type_chain[i]);
				return bad_type;
			}
			key_type = key_type.struct_key_types[key_index];
		}
		key_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		key_type.is_constant = false;
		key_type.is_read_only = false;
		result = key_type;
	}

	if (p_type->is_callable_signature) {
		if (result.kind != GDScriptParser::DataType::BUILTIN || result.builtin_type != Variant::CALLABLE) {
			push_error(R"(Only "Callable" can specify argument types.)", p_type);
			return bad_type;
		}
	} else if (!p_type->container_types.is_empty()) {
		if (result.builtin_type == Variant::ARRAY) {
			if (p_type->container_types.size() != 1) {
				push_error(R"(Typed arrays require exactly one collection element type.)", p_type);
				return bad_type;
			}
		} else if (result.builtin_type == Variant::DICTIONARY) {
			if (p_type->container_types.size() != 2) {
				push_error(R"(Typed dictionaries require exactly two collection element types.)", p_type);
				return bad_type;
			}
		} else {
			push_error(R"(Only arrays and dictionaries can specify collection element types.)", p_type);
			return bad_type;
		}
	}

	p_type->resolved_type = result;
	return result;
}

void GDScriptAnalyzer::resolve_class_member(GDScriptParser::ClassNode *p_class, const StringName &p_name, const GDScriptParser::Node *p_source) {
	ERR_FAIL_COND(!p_class->has_member(p_name));
	resolve_class_member(p_class, p_class->members_indices[p_name], p_source);
}

void GDScriptAnalyzer::resolve_class_member(GDScriptParser::ClassNode *p_class, uint32_t p_index, const GDScriptParser::Node *p_source) {
	ERR_FAIL_UNSIGNED_INDEX(p_index, p_class->members.size());

	GDScriptParser::ClassNode::Member &member = p_class->members[p_index];
	if (p_source == nullptr && parser->has_class(p_class)) {
		p_source = member.get_source_node();
	}

	Ref<GDScriptParserRef> parser_ref = ensure_cached_external_parser_for_class(p_class, nullptr, "Trying to resolve class member", p_source);
	Finally finally([&]() {
		ensure_cached_external_parsers_for_type(member.get_datatype(), p_class, "Trying to resolve datatype of class member", p_source);
	});

	if (member.get_datatype().is_resolving()) {
		if (member.type == GDScriptParser::ClassNode::Member::CONSTANT && member.constant->is_type_alias) {
			push_error(vformat(R"(Type alias "%s" refers to itself (directly or through other type aliases).)", member.get_name()), p_source);
			return;
		}
		push_error(vformat(R"(Could not resolve member "%s": Cyclic reference.)", member.get_name()), p_source);
		return;
	}

	if (member.get_datatype().is_set()) {
		return;
	}

	// If it's already resolving, that's ok.
	if (!p_class->base_type.is_resolving()) {
		Error err = resolve_class_inheritance(p_class);
		if (err) {
			return;
		}
	}

	if (!parser->has_class(p_class)) {
		if (parser_ref.is_null()) {
			// Error already pushed.
			return;
		}

		Error err = parser_ref->raise_status(GDScriptParserRef::PARSED);
		if (err) {
			push_error(vformat(R"(Could not parse script "%s": %s (While resolving external class member "%s").)", p_class->self_type.script_path, error_names[err], member.get_name()), p_source);
			return;
		}

		GDScriptAnalyzer *other_analyzer = parser_ref->get_analyzer();
		GDScriptParser *other_parser = parser_ref->get_parser();

		int error_count = other_parser->errors.size();
		other_analyzer->resolve_class_member(p_class, p_index);
		if (other_parser->errors.size() > error_count) {
			push_error(vformat(R"(Could not resolve external class member "%s".)", member.get_name()), p_source);
			return;
		}

		return;
	}

	GDScriptParser::ClassNode *previous_class = parser->current_class;
	parser->current_class = p_class;

	GDScriptParser::DataType resolving_datatype;
	resolving_datatype.kind = GDScriptParser::DataType::RESOLVING;

	{
#ifdef DEBUG_ENABLED
		GDScriptParser::Node *member_node = member.get_source_node();
		if (member_node && member_node->type != GDScriptParser::Node::ANNOTATION) {
			// Apply @warning_ignore annotations before resolving member.
			for (GDScriptParser::AnnotationNode *&E : member_node->annotations) {
				if (E->name == SNAME("@warning_ignore")) {
					resolve_annotation(E);
					E->apply(parser, member.variable, p_class);
				}
			}
		}
#endif // DEBUG_ENABLED
		switch (member.type) {
			case GDScriptParser::ClassNode::Member::VARIABLE: {
				bool previous_static_context = static_context;
				static_context = member.variable->is_static;

				check_class_member_name_conflict(p_class, member.variable->identifier->name, member.variable);

				member.variable->type_constraint = resolving_datatype;
				resolve_variable(member.variable, false);
				resolve_pending_lambda_bodies();

				// Apply annotations.
				for (GDScriptParser::AnnotationNode *&E : member.variable->annotations) {
					if (E->name != SNAME("@warning_ignore")) {
						resolve_annotation(E);
						E->apply(parser, member.variable, p_class);
					}
				}

				static_context = previous_static_context;

#ifdef DEBUG_ENABLED
				if (member.variable->exported && member.variable->onready) {
					parser->push_warning(member.variable, GDScriptWarning::ONREADY_WITH_EXPORT);
				}
				if (member.variable->initializer) {
					// Check if it is call to get_node() on self (using shorthand $ or not), so we can check if @onready is needed.
					// This could be improved by traversing the expression fully and checking the presence of get_node at any level.
					if (!member.variable->is_static && !member.variable->onready && member.variable->initializer && (member.variable->initializer->type == GDScriptParser::Node::GET_NODE || member.variable->initializer->type == GDScriptParser::Node::CALL || member.variable->initializer->type == GDScriptParser::Node::CAST)) {
						GDScriptParser::Node *expr = member.variable->initializer;
						if (expr->type == GDScriptParser::Node::CAST) {
							expr = static_cast<GDScriptParser::CastNode *>(expr)->operand;
						}
						bool is_get_node = expr->type == GDScriptParser::Node::GET_NODE;
						bool is_using_shorthand = is_get_node;
						if (!is_get_node && expr->type == GDScriptParser::Node::CALL) {
							is_using_shorthand = false;
							GDScriptParser::CallNode *call = static_cast<GDScriptParser::CallNode *>(expr);
							if (call->function_name == SNAME("get_node")) {
								switch (call->get_callee_type()) {
									case GDScriptParser::Node::IDENTIFIER: {
										is_get_node = true;
									} break;
									case GDScriptParser::Node::SUBSCRIPT: {
										GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(call->callee);
										is_get_node = subscript->is_attribute && subscript->base->type == GDScriptParser::Node::SELF;
									} break;
									default:
										break;
								}
							}
						}
						if (is_get_node) {
							String offending_syntax = "get_node()";
							if (is_using_shorthand) {
								GDScriptParser::GetNodeNode *get_node_node = static_cast<GDScriptParser::GetNodeNode *>(expr);
								offending_syntax = get_node_node->use_dollar ? "$" : "%";
							}
							parser->push_warning(member.variable, GDScriptWarning::GET_NODE_DEFAULT_WITHOUT_ONREADY, offending_syntax);
						}
					}
				}
#endif // DEBUG_ENABLED
			} break;
			case GDScriptParser::ClassNode::Member::CONSTANT: {
				check_class_member_name_conflict(p_class, member.constant->identifier->name, member.constant);
				member.constant->type_constraint = resolving_datatype;
				resolve_constant(member.constant, false);

				// Apply annotations.
				for (GDScriptParser::AnnotationNode *&E : member.constant->annotations) {
					resolve_annotation(E);
					E->apply(parser, member.constant, p_class);
				}
			} break;
			case GDScriptParser::ClassNode::Member::SIGNAL: {
				check_class_member_name_conflict(p_class, member.signal->identifier->name, member.signal);

				member.signal->signal_type = resolving_datatype;

				// This is the _only_ way to declare a signal. Therefore, we can generate its
				// MethodInfo inline so it's a tiny bit more efficient.
				MethodInfo mi = MethodInfo(member.signal->identifier->name);

				for (GDScriptParser::ParameterNode *param : member.signal->parameters) {
					GDScriptParser::DataType param_type = type_from_metatype(resolve_datatype(param->datatype_specifier));
					param->type_constraint = param_type;
#ifdef DEBUG_ENABLED
					if (param->datatype_specifier == nullptr) {
						parser->push_warning(param, GDScriptWarning::UNTYPED_DECLARATION, "Parameter", param->identifier->name);
					}
#endif // DEBUG_ENABLED
					mi.arguments.push_back(param_type.to_property_info(param->identifier->name));
					// Signals do not support parameter default values.
				}
				member.signal->signal_type = make_signal_type(mi);
				member.signal->method_info = mi;

				// Apply annotations.
				for (GDScriptParser::AnnotationNode *&E : member.signal->annotations) {
					resolve_annotation(E);
					E->apply(parser, member.signal, p_class);
				}
			} break;
			case GDScriptParser::ClassNode::Member::ENUM: {
				check_class_member_name_conflict(p_class, member.m_enum->identifier->name, member.m_enum);

				member.m_enum->enum_type = resolving_datatype;
				GDScriptParser::DataType enum_type = make_class_enum_type(member.m_enum->identifier->name, p_class, parser->script_path, true);

				const GDScriptParser::EnumNode *prev_enum = current_enum;
				current_enum = member.m_enum;

				Dictionary dictionary;
				for (GDScriptParser::EnumNode::Value &element : member.m_enum->values) {
					if (element.custom_value) {
						reduce_expression(element.custom_value);
						if (!element.custom_value->is_constant) {
							push_error(R"(Enum values must be constant.)", element.custom_value);
						} else if (element.custom_value->reduced_value.get_type() != Variant::INT) {
							push_error(R"(Enum values must be integers.)", element.custom_value);
						} else {
							element.value = element.custom_value->reduced_value;
							element.resolved = true;
						}
					} else {
						if (element.index > 0) {
							element.value = element.parent_enum->values[element.index - 1].value + 1;
						} else {
							element.value = 0;
						}
						element.resolved = true;
					}

					enum_type.enum_values[element.identifier->name] = element.value;
					dictionary[String(element.identifier->name)] = element.value;

#ifdef DEBUG_ENABLED
					// Named enum identifiers do not shadow anything since you can only access them with `NamedEnum.ENUM_VALUE`.
					if (member.m_enum->identifier->name == StringName()) {
						is_shadowing(element.identifier, "enum member", false);
					}
#endif // DEBUG_ENABLED
				}

				current_enum = prev_enum;

				dictionary.make_read_only();
				member.m_enum->enum_type = enum_type;
				member.m_enum->dictionary = dictionary;

				// Apply annotations.
				for (GDScriptParser::AnnotationNode *&E : member.m_enum->annotations) {
					resolve_annotation(E);
					E->apply(parser, member.m_enum, p_class);
				}
			} break;
			case GDScriptParser::ClassNode::Member::FUNCTION:
				for (GDScriptParser::AnnotationNode *&E : member.function->annotations) {
					resolve_annotation(E);
					E->apply(parser, member.function, p_class);
				}
				resolve_function_signature(member.function, p_source);
				break;
			case GDScriptParser::ClassNode::Member::ENUM_VALUE: {
				member.enum_value.identifier->type_constraint = resolving_datatype;

				if (member.enum_value.custom_value) {
					check_class_member_name_conflict(p_class, member.enum_value.identifier->name, member.enum_value.custom_value);

					const GDScriptParser::EnumNode *prev_enum = current_enum;
					current_enum = member.enum_value.parent_enum;
					reduce_expression(member.enum_value.custom_value);
					current_enum = prev_enum;

					if (!member.enum_value.custom_value->is_constant) {
						push_error(R"(Enum values must be constant.)", member.enum_value.custom_value);
					} else if (member.enum_value.custom_value->reduced_value.get_type() != Variant::INT) {
						push_error(R"(Enum values must be integers.)", member.enum_value.custom_value);
					} else {
						member.enum_value.value = member.enum_value.custom_value->reduced_value;
						member.enum_value.resolved = true;
					}
				} else {
					check_class_member_name_conflict(p_class, member.enum_value.identifier->name, member.enum_value.parent_enum);

					if (member.enum_value.index > 0) {
						const GDScriptParser::EnumNode::Value &prev_value = member.enum_value.parent_enum->values[member.enum_value.index - 1];
						resolve_class_member(p_class, prev_value.identifier->name, member.enum_value.identifier);
						member.enum_value.value = prev_value.value + 1;
					} else {
						member.enum_value.value = 0;
					}
					member.enum_value.resolved = true;
				}

				// Also update the original references.
				member.enum_value.parent_enum->values[member.enum_value.index] = member.enum_value;

				member.enum_value.identifier->type_constraint = make_class_enum_type(UNNAMED_ENUM, p_class, parser->script_path, false);
			} break;
			case GDScriptParser::ClassNode::Member::CLASS:
				check_class_member_name_conflict(p_class, member.m_class->identifier->name, member.m_class);
				// If it's already resolving, that's ok.
				if (!member.m_class->base_type.is_resolving()) {
					resolve_class_inheritance(member.m_class, p_source);
				}
				break;
			case GDScriptParser::ClassNode::Member::GROUP:
				// No-op, but needed to silence warnings.
				break;
			case GDScriptParser::ClassNode::Member::UNDEFINED:
				ERR_PRINT("Trying to resolve undefined member.");
				break;
		}
	}

	parser->current_class = previous_class;
}

void GDScriptAnalyzer::resolve_class_interface(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source) {
	if (p_source == nullptr && parser->has_class(p_class)) {
		p_source = p_class;
	}

	Ref<GDScriptParserRef> parser_ref = ensure_cached_external_parser_for_class(p_class, nullptr, "Trying to resolve class interface", p_source);

	if (!p_class->resolved_interface) {
#ifdef DEBUG_ENABLED
		bool has_static_data = p_class->has_static_data;
#endif // DEBUG_ENABLED

		if (!parser->has_class(p_class)) {
			if (parser_ref.is_null()) {
				// Error already pushed.
				return;
			}

			Error err = parser_ref->raise_status(GDScriptParserRef::PARSED);
			if (err) {
				push_error(vformat(R"(Could not parse script "%s": %s.)", p_class->self_type.script_path, error_names[err]), p_source);
				return;
			}

			GDScriptAnalyzer *other_analyzer = parser_ref->get_analyzer();
			GDScriptParser *other_parser = parser_ref->get_parser();

			int error_count = other_parser->errors.size();
			other_analyzer->resolve_class_interface(p_class);
			if (other_parser->errors.size() > error_count) {
				push_error(vformat(R"(Could not resolve class "%s".)", p_class->fqcn), p_source);
				return;
			}

			return;
		}

		p_class->resolved_interface = true;

		if (resolve_class_inheritance(p_class) != OK) {
			return;
		}

		GDScriptParser::DataType base_type = p_class->base_type;
		if (base_type.kind == GDScriptParser::DataType::CLASS) {
			GDScriptParser::ClassNode *base_class = base_type.class_type;
			resolve_class_interface(base_class, p_class);
		}

		for (uint32_t i = 0; i < p_class->members.size(); i++) {
			resolve_class_member(p_class, i);

#ifdef DEBUG_ENABLED
			if (!has_static_data) {
				GDScriptParser::ClassNode::Member member = p_class->members[i];
				if (member.type == GDScriptParser::ClassNode::Member::CLASS) {
					has_static_data = member.m_class->has_static_data;
				}
			}
#endif // DEBUG_ENABLED
		}

#ifdef DEBUG_ENABLED
		if (!has_static_data && p_class->annotated_static_unload) {
			GDScriptParser::Node *static_unload = nullptr;
			for (GDScriptParser::AnnotationNode *node : p_class->annotations) {
				if (node->name == "@static_unload") {
					static_unload = node;
					break;
				}
			}
			parser->push_warning(static_unload ? static_unload : p_class, GDScriptWarning::REDUNDANT_STATIC_UNLOAD);
		}
#endif // DEBUG_ENABLED
	}
}

void GDScriptAnalyzer::resolve_class_interface(GDScriptParser::ClassNode *p_class, bool p_recursive) {
	resolve_class_interface(p_class);

	if (p_recursive) {
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type == GDScriptParser::ClassNode::Member::CLASS) {
				resolve_class_interface(member.m_class, true);
			}
		}
	}
}

void GDScriptAnalyzer::resolve_class_body(GDScriptParser::ClassNode *p_class, const GDScriptParser::Node *p_source) {
	if (p_source == nullptr && parser->has_class(p_class)) {
		p_source = p_class;
	}

	Ref<GDScriptParserRef> parser_ref = ensure_cached_external_parser_for_class(p_class, nullptr, "Trying to resolve class body", p_source);

	if (p_class->resolved_body) {
		return;
	}

	if (!parser->has_class(p_class)) {
		if (parser_ref.is_null()) {
			// Error already pushed.
			return;
		}

		Error err = parser_ref->raise_status(GDScriptParserRef::PARSED);
		if (err) {
			push_error(vformat(R"(Could not parse script "%s": %s.)", p_class->self_type.script_path, error_names[err]), p_source);
			return;
		}

		GDScriptAnalyzer *other_analyzer = parser_ref->get_analyzer();
		GDScriptParser *other_parser = parser_ref->get_parser();

		int error_count = other_parser->errors.size();
		other_analyzer->resolve_class_body(p_class);
		if (other_parser->errors.size() > error_count) {
			push_error(vformat(R"(Could not resolve class "%s".)", p_class->fqcn), p_source);
			return;
		}

		return;
	}

	p_class->resolved_body = true;

	GDScriptParser::ClassNode *previous_class = parser->current_class;
	parser->current_class = p_class;

	resolve_class_interface(p_class, p_source);

	GDScriptParser::DataType base_type = p_class->base_type;
	if (base_type.kind == GDScriptParser::DataType::CLASS) {
		GDScriptParser::ClassNode *base_class = base_type.class_type;
		resolve_class_body(base_class, p_class);
	}

	// Do functions, properties, and groups now.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type == GDScriptParser::ClassNode::Member::FUNCTION) {
			// Apply annotations.
			for (GDScriptParser::AnnotationNode *&E : member.function->annotations) {
				resolve_annotation(E);
				E->apply(parser, member.function, p_class);
			}
			resolve_function_body(member.function);
		} else if (member.type == GDScriptParser::ClassNode::Member::VARIABLE && member.variable->property != GDScriptParser::VariableNode::PROP_NONE) {
			if (member.variable->property == GDScriptParser::VariableNode::PROP_INLINE) {
				if (member.variable->getter != nullptr) {
					member.variable->getter->return_type = member.variable->datatype_specifier;
					member.variable->getter->return_type_constraint = member.get_datatype();

					resolve_function_body(member.variable->getter);
				}
				if (member.variable->setter != nullptr) {
					ERR_CONTINUE(member.variable->setter->parameters.is_empty());
					member.variable->setter->parameters[0]->datatype_specifier = member.variable->datatype_specifier;
					member.variable->setter->parameters[0]->type_constraint = member.get_datatype();

					resolve_function_body(member.variable->setter);
				}
			}
		} else if (member.type == GDScriptParser::ClassNode::Member::GROUP) {
			// Apply annotation (`@export_{category,group,subgroup}`).
			resolve_annotation(member.annotation);
			member.annotation->apply(parser, nullptr, p_class);
		}
	}

	// Check unused variables and datatypes of property getters and setters.
	for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
		if (member.type == GDScriptParser::ClassNode::Member::VARIABLE) {
#ifdef DEBUG_ENABLED
			if (member.variable->usages == 0 && String(member.variable->identifier->name).begins_with("_")) {
				parser->push_warning(member.variable->identifier, GDScriptWarning::UNUSED_PRIVATE_CLASS_VARIABLE, member.variable->identifier->name);
			}
#endif // DEBUG_ENABLED

			if (member.variable->property == GDScriptParser::VariableNode::PROP_SETGET) {
				GDScriptParser::FunctionNode *getter_function = nullptr;
				GDScriptParser::FunctionNode *setter_function = nullptr;

				bool has_valid_getter = false;
				bool has_valid_setter = false;

				if (member.variable->getter_pointer != nullptr) {
					if (p_class->has_function(member.variable->getter_pointer->name)) {
						getter_function = p_class->get_member(member.variable->getter_pointer->name).function;
					}

					if (getter_function == nullptr) {
						push_error(vformat(R"(Getter "%s" not found.)", member.variable->getter_pointer->name), member.variable);
					} else {
						GDScriptParser::DataType return_datatype = getter_function->return_type_constraint;
						if (getter_function->return_type != nullptr) {
							return_datatype = getter_function->return_type->resolved_type;
							return_datatype.is_meta_type = false;
						}
						return_datatype = return_datatype.as_hard_type();

						if (getter_function->parameters.size() != 0 || return_datatype.has_no_type()) {
							push_error(vformat(R"(Function "%s" cannot be used as getter because of its signature.)", getter_function->identifier->name), member.variable);
						} else if (!is_type_compatible(member.variable->type_constraint, return_datatype, true)) {
							push_error(vformat(R"(Function with return type "%s" cannot be used as getter for a property of type "%s".)", return_datatype.to_string(), member.variable->type_constraint.to_string()), member.variable);

						} else {
							has_valid_getter = true;
#ifdef DEBUG_ENABLED
							if (member.variable->type_constraint.builtin_type == Variant::INT && return_datatype.builtin_type == Variant::FLOAT) {
								parser->push_warning(member.variable, GDScriptWarning::NARROWING_CONVERSION);
							}
#endif // DEBUG_ENABLED
						}
					}
				}

				if (member.variable->setter_pointer != nullptr) {
					if (p_class->has_function(member.variable->setter_pointer->name)) {
						setter_function = p_class->get_member(member.variable->setter_pointer->name).function;
					}

					if (setter_function == nullptr) {
						push_error(vformat(R"(Setter "%s" not found.)", member.variable->setter_pointer->name), member.variable);

					} else if (setter_function->parameters.size() != 1) {
						push_error(vformat(R"(Function "%s" cannot be used as setter because of its signature.)", setter_function->identifier->name), member.variable);

					} else if (!is_type_compatible(member.variable->type_constraint, setter_function->parameters[0]->type_constraint, true)) {
						push_error(vformat(R"(Function with argument type "%s" cannot be used as setter for a property of type "%s".)", setter_function->parameters[0]->type_constraint.to_string(), member.variable->type_constraint.to_string()), member.variable);

					} else {
						has_valid_setter = true;

#ifdef DEBUG_ENABLED
						if (member.variable->type_constraint.builtin_type == Variant::FLOAT && setter_function->parameters[0]->type_constraint.builtin_type == Variant::INT) {
							parser->push_warning(member.variable, GDScriptWarning::NARROWING_CONVERSION);
						}
#endif // DEBUG_ENABLED
					}
				}

				if (member.variable->type_constraint.is_variant() && has_valid_getter && has_valid_setter) {
					if (!is_type_compatible(getter_function->return_type_constraint.as_hard_type(), setter_function->parameters[0]->type_constraint, true)) {
						push_error(vformat(R"(Getter with type "%s" cannot be used along with setter of type "%s".)", getter_function->return_type_constraint.to_string_strict(), setter_function->parameters[0]->type_constraint.to_string()), member.variable);
					}
				}
			}
		} else if (member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
#ifdef DEBUG_ENABLED
			if (member.signal->usages == 0) {
				parser->push_warning(member.signal->identifier, GDScriptWarning::UNUSED_SIGNAL, member.signal->identifier->name);
			}
#endif // DEBUG_ENABLED
		}
	}

	if (!pending_body_resolution_lambdas.is_empty()) {
		ERR_PRINT("GDScript bug (please report): Not all pending lambda bodies were resolved in time.");
		resolve_pending_lambda_bodies();
	}

	// Resolve base abstract class/method implementation requirements.
	if (!p_class->is_abstract) {
		HashSet<StringName> implemented_funcs;
		const GDScriptParser::ClassNode *base_class = p_class;
		while (base_class != nullptr) {
			if (!base_class->is_abstract && base_class != p_class) {
				break;
			}
			for (GDScriptParser::ClassNode::Member member : base_class->members) {
				if (member.type == GDScriptParser::ClassNode::Member::FUNCTION) {
					if (member.function->is_abstract) {
						if (base_class == p_class) {
							const String class_name = p_class->identifier == nullptr ? p_class->fqcn.get_file() : String(p_class->identifier->name);
							push_error(vformat(R"*(Class "%s" is not abstract but contains abstract methods. Mark the class as "@abstract" or remove "@abstract" from all methods in this class.)*", class_name), p_class);
							break;
						} else if (!implemented_funcs.has(member.function->identifier->name)) {
							const String class_name = p_class->identifier == nullptr ? p_class->fqcn.get_file() : String(p_class->identifier->name);
							const String base_class_name = base_class->identifier == nullptr ? base_class->fqcn.get_file() : String(base_class->identifier->name);
							push_error(vformat(R"*(Class "%s" must implement "%s.%s()" and other inherited abstract methods or be marked as "@abstract".)*", class_name, base_class_name, member.function->identifier->name), p_class, p_class->extends_start_line, p_class->extends_start_column, p_class->extends_end_line, p_class->extends_end_column);
							break;
						}
					} else {
						implemented_funcs.insert(member.function->identifier->name);
					}
				}
			}
			if (base_class->base_type.kind == GDScriptParser::DataType::CLASS) {
				base_class = base_class->base_type.class_type;
			} else if (base_class->base_type.kind == GDScriptParser::DataType::SCRIPT) {
				Ref<GDScriptParserRef> base_parser_ref = parser->get_depended_parser_for(base_class->base_type.script_path);
				ERR_BREAK(base_parser_ref.is_null());
				base_class = base_parser_ref->get_parser()->head;
			} else {
				break;
			}
		}
	}

	parser->current_class = previous_class;
}

void GDScriptAnalyzer::resolve_class_body(GDScriptParser::ClassNode *p_class, bool p_recursive) {
	resolve_class_body(p_class);

	if (p_recursive) {
		for (const GDScriptParser::ClassNode::Member &member : p_class->members) {
			if (member.type == GDScriptParser::ClassNode::Member::CLASS) {
				resolve_class_body(member.m_class, true);
			}
		}
	}
}

void GDScriptAnalyzer::resolve_node(GDScriptParser::Node *p_node, bool p_is_root) {
	ERR_FAIL_NULL_MSG(p_node, "Trying to resolve type of a null node.");

	switch (p_node->type) {
		case GDScriptParser::Node::NONE:
			break; // Unreachable.
		case GDScriptParser::Node::CLASS:
			// NOTE: Currently this route is never executed, `resolve_class_*()` is called directly.
			if (OK == resolve_class_inheritance(static_cast<GDScriptParser::ClassNode *>(p_node), true)) {
				resolve_class_interface(static_cast<GDScriptParser::ClassNode *>(p_node), true);
				resolve_class_body(static_cast<GDScriptParser::ClassNode *>(p_node), true);
			}
			break;
		case GDScriptParser::Node::CONSTANT:
			resolve_constant(static_cast<GDScriptParser::ConstantNode *>(p_node), true);
			break;
		case GDScriptParser::Node::FOR:
			resolve_for(static_cast<GDScriptParser::ForNode *>(p_node));
			break;
		case GDScriptParser::Node::IF:
			resolve_if(static_cast<GDScriptParser::IfNode *>(p_node));
			break;
		case GDScriptParser::Node::SUITE:
			resolve_suite(static_cast<GDScriptParser::SuiteNode *>(p_node));
			break;
		case GDScriptParser::Node::VARIABLE:
			resolve_variable(static_cast<GDScriptParser::VariableNode *>(p_node), true);
			break;
		case GDScriptParser::Node::WHILE:
			resolve_while(static_cast<GDScriptParser::WhileNode *>(p_node));
			break;
		case GDScriptParser::Node::ANNOTATION:
			resolve_annotation(static_cast<GDScriptParser::AnnotationNode *>(p_node));
			break;
		case GDScriptParser::Node::ASSERT:
			resolve_assert(static_cast<GDScriptParser::AssertNode *>(p_node));
			break;
		case GDScriptParser::Node::MATCH:
			resolve_match(static_cast<GDScriptParser::MatchNode *>(p_node));
			break;
		case GDScriptParser::Node::MATCH_BRANCH:
			resolve_match_branch(static_cast<GDScriptParser::MatchBranchNode *>(p_node), nullptr);
			break;
		case GDScriptParser::Node::PARAMETER:
			resolve_parameter(static_cast<GDScriptParser::ParameterNode *>(p_node));
			break;
		case GDScriptParser::Node::PATTERN:
			resolve_match_pattern(static_cast<GDScriptParser::PatternNode *>(p_node), nullptr);
			break;
		case GDScriptParser::Node::RETURN:
			resolve_return(static_cast<GDScriptParser::ReturnNode *>(p_node));
			break;
		case GDScriptParser::Node::TYPE:
			resolve_datatype(static_cast<GDScriptParser::TypeNode *>(p_node));
			break;
		// Resolving expression is the same as reducing them.
		case GDScriptParser::Node::ARRAY:
		case GDScriptParser::Node::ASSIGNMENT:
		case GDScriptParser::Node::AWAIT:
		case GDScriptParser::Node::BINARY_OPERATOR:
		case GDScriptParser::Node::CALL:
		case GDScriptParser::Node::CAST:
		case GDScriptParser::Node::DICTIONARY:
		case GDScriptParser::Node::GET_NODE:
		case GDScriptParser::Node::IDENTIFIER:
		case GDScriptParser::Node::LAMBDA:
		case GDScriptParser::Node::LITERAL:
		case GDScriptParser::Node::PRELOAD:
		case GDScriptParser::Node::SELF:
		case GDScriptParser::Node::SUBSCRIPT:
		case GDScriptParser::Node::TERNARY_OPERATOR:
		case GDScriptParser::Node::TYPE_TEST:
		case GDScriptParser::Node::UNARY_OPERATOR:
			reduce_expression(static_cast<GDScriptParser::ExpressionNode *>(p_node), p_is_root);
			break;
		case GDScriptParser::Node::BREAK:
		case GDScriptParser::Node::BREAKPOINT:
		case GDScriptParser::Node::CONTINUE:
		case GDScriptParser::Node::ENUM:
		case GDScriptParser::Node::FUNCTION:
		case GDScriptParser::Node::PASS:
		case GDScriptParser::Node::SIGNAL:
			// Nothing to do.
			break;
	}
}

void GDScriptAnalyzer::resolve_annotation(GDScriptParser::AnnotationNode *p_annotation) {
	ERR_FAIL_COND_MSG(!parser->valid_annotations.has(p_annotation->name), vformat(R"(Annotation "%s" not found to validate.)", p_annotation->name));

	if (p_annotation->is_resolved) {
		return;
	}
	p_annotation->is_resolved = true;

	const MethodInfo &annotation_info = parser->valid_annotations[p_annotation->name].info;

	for (uint32_t i = 0, j = 0; i < p_annotation->arguments.size(); i++) {
		GDScriptParser::ExpressionNode *argument = p_annotation->arguments[i];
		const PropertyInfo &argument_info = annotation_info.arguments[j];

		if (j + 1 < annotation_info.arguments.size()) {
			++j;
		}

		reduce_expression(argument);

		bool is_argument_value_reduced = false;
		Variant value = make_expression_reduced_value(argument, is_argument_value_reduced);
		if (!is_argument_value_reduced) {
			push_error(vformat(R"(Argument %d of annotation "%s" isn't a constant expression.)", i + 1, p_annotation->name), argument);
			return;
		}

		if (value.get_type() != argument_info.type) {
#ifdef DEBUG_ENABLED
			if (argument_info.type == Variant::INT && value.get_type() == Variant::FLOAT) {
				parser->push_warning(argument, GDScriptWarning::NARROWING_CONVERSION);
			}
#endif // DEBUG_ENABLED

			if (!Variant::can_convert_strict(value.get_type(), argument_info.type)) {
				push_error(vformat(R"(Invalid argument for annotation "%s": argument %d should be "%s" but is "%s".)", p_annotation->name, i + 1, Variant::get_type_name(argument_info.type), argument->type_constraint.to_string()), argument);
				return;
			}

			Variant converted_to;
			const Variant *converted_from = &value;
			Callable::CallError call_error;
			Variant::construct(argument_info.type, converted_to, &converted_from, 1, call_error);

			if (call_error.error != Callable::CallError::CALL_OK) {
				push_error(vformat(R"(Cannot convert argument %d of annotation "%s" from "%s" to "%s".)", i + 1, p_annotation->name, Variant::get_type_name(value.get_type()), Variant::get_type_name(argument_info.type)), argument);
				return;
			}

			value = converted_to;
		}

		p_annotation->resolved_arguments.push_back(value);
	}
}

void GDScriptAnalyzer::resolve_function_signature(GDScriptParser::FunctionNode *p_function, const GDScriptParser::Node *p_source, bool p_is_lambda) {
	if (p_source == nullptr) {
		p_source = p_function;
	}

	StringName function_name = p_function->identifier != nullptr ? p_function->identifier->name : StringName();

	if (p_function->return_type_constraint.is_resolving()) {
		push_error(vformat(R"(Could not resolve function "%s": Cyclic reference.)", function_name), p_source);
		return;
	}

	if (p_function->resolved_signature) {
		return;
	}
	p_function->resolved_signature = true;

	GDScriptParser::FunctionNode *previous_function = parser->current_function;
	parser->current_function = p_function;
	bool previous_static_context = static_context;
	if (p_is_lambda) {
		// For lambdas this is determined from the context, the `static` keyword is not allowed.
		p_function->is_static = static_context;
	} else {
		// For normal functions, this is determined in the parser by the `static` keyword.
		static_context = p_function->is_static;
	}

	MethodInfo method_info;
	method_info.name = function_name;
	if (p_function->is_static) {
		method_info.flags |= MethodFlags::METHOD_FLAG_STATIC;
	}

	GDScriptParser::DataType prev_datatype = p_function->return_type_constraint;

	GDScriptParser::DataType resolving_datatype;
	resolving_datatype.kind = GDScriptParser::DataType::RESOLVING;
	p_function->return_type_constraint = resolving_datatype;

#ifdef TOOLS_ENABLED
	int default_value_count = 0;
#endif // TOOLS_ENABLED

	for (uint32_t param_index = 0; param_index < p_function->parameters.size(); param_index++) {
		GDScriptParser::ParameterNode *param = p_function->parameters[param_index];
		resolve_infer_parameter_types(p_function, param_index);
		resolve_parameter(param);
		if (!param->infer_element_parameter_indices.is_empty()) {
			// `d: Dictionary[String, Infer[a]]`: see `ParameterNode::infer_call_site_type`.
			param->infer_call_site_type = param->type_constraint;
			param->type_constraint.container_element_types.clear();
		}
		method_info.arguments.push_back(param->type_constraint.to_property_info(param->identifier->name));
#ifdef DEBUG_ENABLED
		is_shadowing(param->identifier, "function parameter", true);
#endif // DEBUG_ENABLED

		if (param->initializer) {
#ifdef TOOLS_ENABLED
			default_value_count++;
#endif // TOOLS_ENABLED

			if (param->initializer->is_constant) {
				p_function->default_arg_values.push_back(param->initializer->reduced_value);
			} else {
				p_function->default_arg_values.push_back(Variant()); // Prevent shift.
			}
		}
	}

	if (p_function->is_vararg()) {
		resolve_infer_rest_parameter_type(p_function);
		resolve_parameter(p_function->rest_parameter);
		if (p_function->rest_parameter->datatype_specifier != nullptr) {
			GDScriptParser::DataType specified_type = p_function->rest_parameter->type_constraint;
			if (specified_type.kind != GDScriptParser::DataType::BUILTIN || specified_type.builtin_type != Variant::ARRAY) {
				push_error(vformat(R"(The rest parameter type must be "Array", but "%s" is specified.)", specified_type.to_string()), p_function->rest_parameter->datatype_specifier);
			} else if ((specified_type.has_container_element_type(0) && !specified_type.get_container_element_type(0).is_variant())) {
				push_error(R"(Typed arrays are currently not supported for the rest parameter.)", p_function->rest_parameter->datatype_specifier);
			}
		} else {
			GDScriptParser::DataType inferred_type;
			inferred_type.type_source = GDScriptParser::DataType::INFERRED;
			inferred_type.kind = GDScriptParser::DataType::BUILTIN;
			inferred_type.builtin_type = Variant::ARRAY;
			p_function->rest_parameter->type_constraint = inferred_type;
		}
		if (!p_function->rest_parameter->infer_element_parameter_indices.is_empty()) {
			// `...rest: Array[Infer[a]]`: an untyped `Array` inside the function (the extra arguments are packed untyped);
			// each call checks them against the type of the argument for `a` (see `validate_infer_rest_arguments()`).
			p_function->rest_parameter->infer_call_site_type = p_function->rest_parameter->type_constraint;
			p_function->rest_parameter->type_constraint.container_element_types.clear();
		}
#ifdef DEBUG_ENABLED
		is_shadowing(p_function->rest_parameter->identifier, "function parameter", true);
#endif // DEBUG_ENABLED
	}

	if (!p_is_lambda && function_name == GDScriptLanguage::get_singleton()->strings._init) {
		// Constructor.
		GDScriptParser::DataType return_type = parser->current_class->self_type;
		return_type.is_meta_type = false;
		p_function->return_type_constraint = return_type;
		if (p_function->return_type) {
			GDScriptParser::DataType declared_return = resolve_datatype(p_function->return_type);
			if (declared_return.kind != GDScriptParser::DataType::BUILTIN || declared_return.builtin_type != Variant::NIL) {
				push_error("Constructor cannot have an explicit return type.", p_function->return_type);
			}
		}
	} else if (!p_is_lambda && function_name == GDScriptLanguage::get_singleton()->strings._static_init) {
		// Static constructor.

		GDScriptParser::DataType return_type;
		return_type.kind = GDScriptParser::DataType::BUILTIN;
		return_type.builtin_type = Variant::NIL;
		return_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;

		p_function->return_type_constraint = return_type;

		if (p_function->return_type) {
			GDScriptParser::DataType declared_return = resolve_datatype(p_function->return_type);
			if (declared_return.kind != GDScriptParser::DataType::BUILTIN || declared_return.builtin_type != Variant::NIL) {
				push_error("Static constructor cannot have an explicit return type.", p_function->return_type);
			}
		}
	} else {
		if (p_function->return_type != nullptr && p_function->return_type->is_infer) {
			// `-> Infer[param]`: each call is typed from the argument passed for `param`.
			p_function->return_type_constraint = resolve_infer_return_type(p_function);
		} else if (p_function->return_type != nullptr && resolve_infer_return_template(p_function)) {
			// `-> Infer[source[key]]`: each call is typed by resolving the return type with the arguments.
		} else if (p_function->return_type != nullptr) {
			p_function->return_type_constraint = type_from_metatype(resolve_datatype(p_function->return_type));
		} else {
			// In case the function is not typed, we can safely assume it's a Variant, so it's okay to mark as "inferred" here.
			// It's not "undetected" to not mix up with unknown functions.
			GDScriptParser::DataType return_type;
			return_type.type_source = GDScriptParser::DataType::INFERRED;
			return_type.kind = GDScriptParser::DataType::VARIANT;
			p_function->return_type_constraint = return_type;
		}

#ifdef TOOLS_ENABLED
		// Check if the function signature matches the parent. If not it's an error since it breaks polymorphism.
		// Not for the constructor which can vary in signature.
		GDScriptParser::DataType base_type = parser->current_class->base_type;
		base_type.is_meta_type = false;
		GDScriptParser::DataType parent_return_type;
		List<GDScriptParser::DataType> parameters_types;
		int default_par_count = 0;
		BitField<MethodFlags> method_flags = {};
		StringName native_base;
		if (!p_is_lambda && get_function_signature(p_function, false, base_type, function_name, parent_return_type, parameters_types, default_par_count, method_flags, &native_base)) {
			bool valid = p_function->is_static == method_flags.has_flag(METHOD_FLAG_STATIC);

			if (p_function->return_type == nullptr) {
				// GH-118877. We decided to make an exception to maintain compatibility, since the problem can only be detected at runtime.
#ifdef DISABLE_DEPRECATED
				p_function->return_type_constraint = parent_return_type;
#else // !DISABLE_DEPRECATED
				if (function_name == GDScriptLanguage::get_singleton()->strings._get_property_list && method_flags.has_flag(METHOD_FLAG_VIRTUAL)) {
					GDScriptParser::DataType array_type;
					array_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
					array_type.kind = GDScriptParser::DataType::BUILTIN;
					array_type.builtin_type = Variant::ARRAY;

					p_function->return_type_constraint = array_type;
				} else {
					p_function->return_type_constraint = parent_return_type;
				}
#endif // DISABLE_DEPRECATED
			} else {
				// Check return type covariance.
				GDScriptParser::DataType return_type = p_function->return_type_constraint;
				if (return_type.is_variant()) {
					// `is_type_compatible()` returns `true` if one of the types is `Variant`.
					// Don't allow an explicitly specified `Variant` if the parent return type is narrower.
					valid = valid && parent_return_type.is_variant();
				} else if (return_type.kind == GDScriptParser::DataType::BUILTIN && return_type.builtin_type == Variant::NIL) {
					// `is_type_compatible()` returns `true` if target is an `Object` and source is `null`.
					// Don't allow `void` if the parent return type is a hard non-`void` type.
					if (parent_return_type.is_hard_type() && !(parent_return_type.kind == GDScriptParser::DataType::BUILTIN && parent_return_type.builtin_type == Variant::NIL)) {
						valid = false;
					}
				} else {
					valid = valid && is_type_compatible(parent_return_type, return_type);
				}
			}

			int parent_min_argc = parameters_types.size() - default_par_count;
			int parent_max_argc = (method_flags & METHOD_FLAG_VARARG) ? INT_MAX : parameters_types.size();
			int current_min_argc = p_function->parameters.size() - default_value_count;
			int current_max_argc = p_function->is_vararg() ? INT_MAX : p_function->parameters.size();

			// `[current_min_argc..current_max_argc]` must include `[parent_min_argc..parent_max_argc]`.
			valid = valid && current_min_argc <= parent_min_argc && parent_max_argc <= current_max_argc;

			if (valid) {
				uint32_t i = 0;
				for (const GDScriptParser::DataType &parent_par_type : parameters_types) {
					if (i >= p_function->parameters.size()) {
						break;
					}
					const GDScriptParser::DataType &current_par_type = p_function->parameters[i]->type_constraint;
					i++;
					// Check parameter type contravariance.
					if (parent_par_type.is_variant() && parent_par_type.is_hard_type()) {
						// `is_type_compatible()` returns `true` if one of the types is `Variant`.
						// Don't allow narrowing a hard `Variant`.
						valid = valid && current_par_type.is_variant();
					} else {
						valid = valid && is_type_compatible(current_par_type, parent_par_type);
					}
				}
			}

			if (!valid) {
				// Compute parent signature as a string to show in the error message.
				String parent_signature = String(function_name) + "(";
				int j = 0;
				for (const GDScriptParser::DataType &par_type : parameters_types) {
					if (j > 0) {
						parent_signature += ", ";
					}
					String parameter = par_type.to_string();
					if (parameter == "null") {
						parameter = "Variant";
					}
					parent_signature += parameter;
					if (j >= parameters_types.size() - default_par_count) {
						parent_signature += " = <default>";
					}

					j++;
				}
				if (method_flags & METHOD_FLAG_VARARG) {
					if (!parameters_types.is_empty()) {
						parent_signature += ", ";
					}
					parent_signature += "...";
				}
				parent_signature += ") -> ";

				const String return_type = parent_return_type.to_string_strict();
				if (return_type == "null") {
					parent_signature += "void";
				} else {
					parent_signature += return_type;
				}

				push_error(vformat(R"(The function signature doesn't match the parent. Parent signature is "%s".)", parent_signature), p_function);
			}
#ifdef DEBUG_ENABLED
			if (native_base != StringName()) {
				parser->push_warning(p_function, GDScriptWarning::NATIVE_METHOD_OVERRIDE, function_name, native_base);
			}
#endif // DEBUG_ENABLED
		}
#endif // TOOLS_ENABLED
	}

#ifdef DEBUG_ENABLED
	String function_visible_name = function_name;
	if (function_name == StringName()) {
		function_visible_name = p_is_lambda ? "<anonymous lambda>" : "<unknown function>";
	}
	if (p_function->return_type == nullptr) {
		parser->push_warning(p_function->start_line, p_function->start_column, p_function->header_end_line, p_function->header_end_column, GDScriptWarning::UNTYPED_DECLARATION, "Function", function_visible_name);
	}
#endif // DEBUG_ENABLED

	method_info.default_arguments.append_array(p_function->default_arg_values);
	method_info.return_val = p_function->return_type_constraint.to_property_info("");
	p_function->info = method_info;

	if (p_function->return_type_constraint.is_resolving()) {
		p_function->return_type_constraint = prev_datatype;
	}

	parser->current_function = previous_function;
	static_context = previous_static_context;
}

void GDScriptAnalyzer::resolve_function_body(GDScriptParser::FunctionNode *p_function, bool p_is_lambda) {
	if (p_function->resolved_body) {
		return;
	}
	p_function->resolved_body = true;

	if (p_function->body->statements.is_empty()) {
		// Non-abstract functions must have a body.
		if (p_function->source_lambda != nullptr) {
			push_error(R"(A lambda function must have a ":" followed by a body.)", p_function);
		} else if (!p_function->is_abstract) {
			push_error(R"(A function must either have a ":" followed by a body, or be marked as "@abstract".)", p_function);
		}
		return;
	} else {
		// Abstract functions must not have a body.
		if (p_function->is_abstract) {
			push_error(R"(An abstract function cannot have a body.)", p_function->body);
			return;
		}
	}

	GDScriptParser::FunctionNode *previous_function = parser->current_function;
	parser->current_function = p_function;

	bool previous_static_context = static_context;
	static_context = p_function->is_static;

	resolve_suite(p_function->body);
#ifdef DEBUG_ENABLED
	const StringName function_name = p_function->identifier != nullptr ? p_function->identifier->name : StringName();
	String function_visible_name = function_name;
	if (function_name == StringName()) {
		function_visible_name = p_is_lambda ? "<anonymous lambda>" : "<unknown function>";
	}

	for (const GDScriptParser::ParameterNode *const param : p_function->parameters) {
		if (param->usages == 0 && !String(param->identifier->name).begins_with("_")) {
			parser->push_warning(param->identifier, GDScriptWarning::UNUSED_PARAMETER, function_visible_name, param->identifier->name);
		}
	}

	if (p_function->is_vararg() && p_function->rest_parameter->usages == 0 && !String(p_function->rest_parameter->identifier->name).begins_with("_")) {
		parser->push_warning(p_function->rest_parameter->identifier, GDScriptWarning::UNUSED_PARAMETER, function_visible_name, p_function->rest_parameter->identifier->name);
	}

#endif //DEBUG_ENABLED

	if (!p_function->return_type_constraint.is_hard_type() && p_function->body->suite_type.is_set()) {
		// Use the suite inferred type if return isn't explicitly set.
		p_function->return_type_constraint = p_function->body->suite_type;
	} else if (p_function->return_type_constraint.is_hard_type() && (p_function->return_type_constraint.kind != GDScriptParser::DataType::BUILTIN || p_function->return_type_constraint.builtin_type != Variant::NIL)) {
		if (!p_function->body->has_return && (p_is_lambda || p_function->identifier->name != GDScriptLanguage::get_singleton()->strings._init)) {
			push_error(R"(Not all code paths return a value.)", p_function->return_type ? static_cast<GDScriptParser::Node *>(p_function->return_type) : static_cast<GDScriptParser::Node *>(p_function));
		}
	}

	parser->current_function = previous_function;
	static_context = previous_static_context;
}

void GDScriptAnalyzer::resolve_suite(GDScriptParser::SuiteNode *p_suite, bool p_is_root) {
	for (GDScriptParser::Node *stmt : p_suite->statements) {
		// Apply annotations.
		for (GDScriptParser::AnnotationNode *&E : stmt->annotations) {
			resolve_annotation(E);
			E->apply(parser, stmt, nullptr); // TODO: Provide `p_class`.
		}

		resolve_node(stmt, p_is_root);
		resolve_pending_lambda_bodies();

		// Decide the suite type. TODO: This could probably be simplified by doing this in `resolve_return` and applying it directly to `current_function`.

		GDScriptParser::DataType statement_type;
		switch (stmt->type) {
			case GDScriptParser::Node::IF: {
				if (GDScriptParser::SuiteNode *sub_suite = static_cast<GDScriptParser::IfNode *>(stmt)->true_block; sub_suite) {
					statement_type = sub_suite->suite_type;
					break;
				}
				continue;
			}
			case GDScriptParser::Node::FOR: {
				if (GDScriptParser::SuiteNode *sub_suite = static_cast<GDScriptParser::ForNode *>(stmt)->loop; sub_suite) {
					statement_type = sub_suite->suite_type;
					break;
				}
				continue;
			}
			case GDScriptParser::Node::WHILE: {
				if (GDScriptParser::SuiteNode *sub_suite = static_cast<GDScriptParser::WhileNode *>(stmt)->loop; sub_suite) {
					statement_type = sub_suite->suite_type;
					break;
				}
				continue;
			}
			case GDScriptParser::Node::RETURN: {
				statement_type = static_cast<GDScriptParser::ReturnNode *>(stmt)->return_type;
			} break;
			default:
				continue;
		}

		// Use return or nested suite type as this suite type.
		if (p_suite->suite_type.is_set() && (p_suite->suite_type != statement_type)) {
			// Mixed types.
			// TODO: This could use the common supertype instead.
			p_suite->suite_type.kind = GDScriptParser::DataType::VARIANT;
			p_suite->suite_type.type_source = GDScriptParser::DataType::UNDETECTED;
		} else {
			p_suite->suite_type = statement_type;
			p_suite->suite_type.type_source = GDScriptParser::DataType::INFERRED;
		}
	}
#ifdef DEBUG_ENABLED
	for (const GDScriptParser::SuiteNode::Local &local : p_suite->locals) {
		int usages = -1;
		GDScriptWarning::Code warning;
		const GDScriptParser::Node *node;

		switch (local.type) {
			case GDScriptParser::SuiteNode::Local::VARIABLE:
				usages = local.variable->usages;
				warning = GDScriptWarning::UNUSED_VARIABLE;
				node = local.variable;
				break;
			case GDScriptParser::SuiteNode::Local::CONSTANT:
				usages = local.constant->usages;
				warning = GDScriptWarning::UNUSED_LOCAL_CONSTANT;
				node = local.constant;
				break;
			default:
				continue;
		}
		if (usages == 0 && !String(local.name).begins_with("_")) {
			parser->push_warning(node, warning, local.name);
		}
	}

#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_assignable(GDScriptParser::AssignableNode *p_assignable, const char *p_kind) {
	GDScriptParser::DataType type;
	type.kind = GDScriptParser::DataType::VARIANT;

	bool is_constant = p_assignable->type == GDScriptParser::Node::CONSTANT;

#ifdef DEBUG_ENABLED
	if (p_assignable->identifier != nullptr && p_assignable->identifier->suite != nullptr && p_assignable->identifier->suite->parent_block != nullptr) {
		if (p_assignable->identifier->suite->parent_block->has_local(p_assignable->identifier->name)) {
			const GDScriptParser::SuiteNode::Local &local = p_assignable->identifier->suite->parent_block->get_local(p_assignable->identifier->name);
			parser->push_warning(p_assignable->identifier, GDScriptWarning::CONFUSABLE_LOCAL_DECLARATION, local.get_name(), p_assignable->identifier->name);
		}
	}
#endif // DEBUG_ENABLED

	GDScriptParser::DataType specified_type;
	bool has_specified_type = p_assignable->datatype_specifier != nullptr;
	if (has_specified_type) {
		specified_type = type_from_metatype(resolve_datatype(p_assignable->datatype_specifier));
		type = specified_type;
	}

	if (p_assignable->initializer != nullptr) {
		reduce_expression(p_assignable->initializer);

		if (p_assignable->initializer->type == GDScriptParser::Node::ARRAY) {
			GDScriptParser::ArrayNode *array = static_cast<GDScriptParser::ArrayNode *>(p_assignable->initializer);
			if (has_specified_type && specified_type.has_container_element_type(0)) {
				update_array_literal_element_type(array, specified_type.get_container_element_type(0));
			}
		} else if (p_assignable->initializer->type == GDScriptParser::Node::DICTIONARY || p_assignable->initializer->type == GDScriptParser::Node::CALL) {
			if (has_specified_type) {
				update_literal_for_expected_type(p_assignable->initializer, specified_type);
			}
		}

		if (is_constant && !p_assignable->initializer->is_constant) {
			bool is_initializer_value_reduced = false;
			constant_required_depth++;
			Variant initializer_value = make_expression_reduced_value(p_assignable->initializer, is_initializer_value_reduced);
			constant_required_depth--;
			if (is_initializer_value_reduced) {
				p_assignable->initializer->is_constant = true;
				p_assignable->initializer->reduced_value = initializer_value;
			} else {
				push_error(vformat(R"(Assigned value for %s "%s" isn't a constant expression.)", p_kind, p_assignable->identifier->name), p_assignable->initializer);
			}
		}

		if (has_specified_type && p_assignable->initializer->is_constant) {
			update_const_expression_builtin_type(p_assignable->initializer, specified_type, "assign");
		}
		GDScriptParser::DataType initializer_type = p_assignable->initializer->type_constraint;

		if (p_assignable->infer_datatype) {
			if (!initializer_type.is_set() || initializer_type.has_no_type() || !initializer_type.is_hard_type()) {
				push_error(vformat(R"(Cannot infer the type of "%s" %s because the value doesn't have a set type.)", p_assignable->identifier->name, p_kind), p_assignable->initializer);
			} else if (initializer_type.kind == GDScriptParser::DataType::BUILTIN && initializer_type.builtin_type == Variant::NIL && !is_constant) {
				push_error(vformat(R"(Cannot infer the type of "%s" %s because the value is "null".)", p_assignable->identifier->name, p_kind), p_assignable->initializer);
			}
#ifdef DEBUG_ENABLED
			if (initializer_type.is_hard_type() && initializer_type.is_variant()) {
				parser->push_warning(p_assignable, GDScriptWarning::INFERENCE_ON_VARIANT, p_kind);
			}
#endif // DEBUG_ENABLED
		} else {
			if (!initializer_type.is_set()) {
				push_error(vformat(R"(Could not resolve type for %s "%s".)", p_kind, p_assignable->identifier->name), p_assignable->initializer);
			}
		}

		if (!has_specified_type) {
			type = initializer_type;

			if (!type.is_set() || (type.is_hard_type() && type.kind == GDScriptParser::DataType::BUILTIN && type.builtin_type == Variant::NIL && !is_constant)) {
				type.kind = GDScriptParser::DataType::VARIANT;
			}

			if (p_assignable->infer_datatype || is_constant) {
				type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
			} else {
				type.type_source = GDScriptParser::DataType::INFERRED;
			}

			const bool is_infer_type_call = p_assignable->initializer->type == GDScriptParser::Node::CALL && static_cast<const GDScriptParser::CallNode *>(p_assignable->initializer)->function_name == SNAME("inferType") && !static_cast<const GDScriptParser::CallNode *>(p_assignable->initializer)->is_super && (static_cast<const GDScriptParser::CallNode *>(p_assignable->initializer)->callee == nullptr || static_cast<const GDScriptParser::CallNode *>(p_assignable->initializer)->callee->type == GDScriptParser::Node::IDENTIFIER);
			// A call to a function declared with `-> Infer[param]` keeps the signature too (`identity(func(a: int) -> int: ...)`).
			const bool is_infer_return_call = p_assignable->initializer->type == GDScriptParser::Node::CALL && static_cast<const GDScriptParser::CallNode *>(p_assignable->initializer)->is_infer_return;
			if (!is_constant && type.is_typed_callable && !type.is_bound_callable && !is_infer_type_call && !is_infer_return_call) { // `inferType(func ...)`, `Infer` calls and `BoundCallable` keep the signature on purpose.
				// A variable inferred from a lambda or function reference stays a plain `Callable`, so it can be
				// reassigned with a callable of any signature. Use `Callable[...]` to opt in to signature checks.
				type.clear_callable_signature();
			}
		} else if (!specified_type.is_variant() || specified_type.is_value_list_type()) {
			if ((initializer_type.is_variant() && !(initializer_type.is_value_list_type() && specified_type.is_value_list_type())) || !initializer_type.is_hard_type()) {
				mark_node_unsafe(p_assignable->initializer);
				p_assignable->use_conversion_assign = true;
				if (!initializer_type.is_variant() && !is_type_compatible(specified_type, initializer_type, true, p_assignable->initializer)) {
					downgrade_node_type_source(p_assignable->initializer);
				}
			} else if (!is_type_compatible(specified_type, initializer_type, true, p_assignable->initializer)) {
				if (!is_constant && !is_struct_mismatch(specified_type, initializer_type) && is_type_compatible(initializer_type, specified_type)) {
					mark_node_unsafe(p_assignable->initializer);
					p_assignable->use_conversion_assign = true;
				} else {
					String struct_reason;
					if (is_struct_mismatch(specified_type, initializer_type)) {
						is_struct_compatible(specified_type, initializer_type, &struct_reason);
						struct_reason = " " + struct_reason;
					}
					push_error(vformat(R"(Cannot assign a value of type %s to %s "%s" with specified type %s.%s)", initializer_type.to_string(), p_kind, p_assignable->identifier->name, specified_type.to_string(), struct_reason), p_assignable->initializer);
				}
			} else if (is_struct_assignment_unsafe(specified_type, initializer_type)) {
				mark_node_unsafe(p_assignable->initializer);
			} else if (specified_type.is_typed_callable_type()) {
				if (is_callable_return_unsafe(specified_type, initializer_type)) {
					mark_node_unsafe(p_assignable->initializer);
				}
				if (!initializer_type.is_typed_callable_type()) {
					// The signature of the assigned callable is unknown.
					mark_node_unsafe(p_assignable->initializer);
				} else if (p_assignable->type != GDScriptParser::Node::PARAMETER) {
					// `var foo: Callable[int, String] = func(a: int, b: String = "")`: the arguments that have a default value
					// in the assigned function can be omitted when calling (`foo.call(1)`).
					// Not for parameters, since their default value can be replaced by any compatible callable.
					const int optional_count = specified_type.callable_arg_types.size() - initializer_type.get_callable_required_arg_count();
					type.callable_default_arg_count = CLAMP(optional_count, specified_type.callable_default_arg_count, specified_type.callable_arg_types.size());
				}
			} else if ((specified_type.has_container_element_type(0) && !initializer_type.has_container_element_type(0)) || (specified_type.has_container_element_type(1) && !initializer_type.has_container_element_type(1))) {
				mark_node_unsafe(p_assignable->initializer);
#ifdef DEBUG_ENABLED
			} else if (specified_type.builtin_type == Variant::INT && initializer_type.builtin_type == Variant::FLOAT) {
				parser->push_warning(p_assignable->initializer, GDScriptWarning::NARROWING_CONVERSION);
#endif // DEBUG_ENABLED
			}
		}
	}

#ifdef DEBUG_ENABLED
	const bool is_parameter = p_assignable->type == GDScriptParser::Node::PARAMETER;
	if (!has_specified_type) {
		const String declaration_type = is_constant ? "Constant" : (is_parameter ? "Parameter" : "Variable");
		if (p_assignable->infer_datatype || is_constant) {
			// Do not produce the `INFERRED_DECLARATION` warning on type import because there is no way to specify the true type.
			// And removing the metatype makes it impossible to use the constant as a type hint (especially for enums).
			const bool is_type_import = is_constant && p_assignable->initializer != nullptr && p_assignable->initializer->type_constraint.is_meta_type;
			if (!is_type_import) {
				parser->push_warning(p_assignable, GDScriptWarning::INFERRED_DECLARATION, declaration_type, p_assignable->identifier->name);
			}
		} else {
			parser->push_warning(p_assignable, GDScriptWarning::UNTYPED_DECLARATION, declaration_type, p_assignable->identifier->name);
		}
	} else if (!is_parameter && specified_type.kind == GDScriptParser::DataType::ENUM && p_assignable->initializer == nullptr) {
		// Warn about enum variables without default value. Unless the enum defines the "0" value, then it's fine.
		bool has_zero_value = false;
		for (const KeyValue<StringName, int64_t> &kv : specified_type.enum_values) {
			if (kv.value == 0) {
				has_zero_value = true;
				break;
			}
		}
		if (!has_zero_value) {
			parser->push_warning(p_assignable, GDScriptWarning::ENUM_VARIABLE_WITHOUT_DEFAULT, p_assignable->identifier->name);
		}
	}
#endif // DEBUG_ENABLED

	type.is_constant = is_constant;
	type.is_read_only = false;
	p_assignable->type_constraint = type;
}

void GDScriptAnalyzer::resolve_variable(GDScriptParser::VariableNode *p_variable, bool p_is_local) {
	static constexpr const char *kind = "variable";
	resolve_assignable(p_variable, kind);

#ifdef DEBUG_ENABLED
	is_shadowing(p_variable->identifier, kind, p_is_local);
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_constant(GDScriptParser::ConstantNode *p_constant, bool p_is_local) {
	if (p_constant->is_type_alias) {
		// `type Name = Type`: the constant is the meta type of the aliased type.
		GDScriptParser::DataType aliased = type_from_metatype(resolve_datatype(p_constant->datatype_specifier));
		if (aliased.kind == GDScriptParser::DataType::BUILTIN && aliased.builtin_type == Variant::NIL) {
			push_error(vformat(R"(Type alias "%s" cannot be "void" or "null".)", p_constant->identifier->name), p_constant->datatype_specifier);
			aliased = GDScriptParser::DataType::get_variant_type();
		}
		aliased.alias_name = p_constant->identifier->name;
		aliased.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		aliased.is_meta_type = true;
		aliased.is_constant = true;
		aliased.is_read_only = false;
		p_constant->type_constraint = aliased;
		return;
	}

	static constexpr const char *kind = "constant";
	resolve_assignable(p_constant, kind);

#ifdef DEBUG_ENABLED
	is_shadowing(p_constant->identifier, kind, p_is_local);
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_parameter(GDScriptParser::ParameterNode *p_parameter) {
	static constexpr const char *kind = "parameter";
	resolve_assignable(p_parameter, kind);
}

void GDScriptAnalyzer::resolve_if(GDScriptParser::IfNode *p_if) {
	reduce_expression(p_if->condition);

	resolve_suite(p_if->true_block);

	if (p_if->false_block != nullptr) {
		resolve_suite(p_if->false_block);
	}
}

void GDScriptAnalyzer::resolve_for(GDScriptParser::ForNode *p_for) {
	GDScriptParser::DataType variable_type;
	GDScriptParser::DataType list_type;

	if (p_for->list) {
		reduce_expression(p_for->list);

		bool is_range = false;
		if (p_for->list->type == GDScriptParser::Node::CALL) {
			GDScriptParser::CallNode *call = static_cast<GDScriptParser::CallNode *>(p_for->list);
			if (call->get_callee_type() == GDScriptParser::Node::IDENTIFIER) {
				if (static_cast<GDScriptParser::IdentifierNode *>(call->callee)->name == "range") {
					if (call->arguments.is_empty()) {
						push_error(R"*(Invalid call for "range()" function. Expected at least 1 argument, none given.)*", call);
					} else if (call->arguments.size() > 3) {
						push_error(vformat(R"*(Invalid call for "range()" function. Expected at most 3 arguments, %d given.)*", call->arguments.size()), call);
					}
					is_range = true;
					variable_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
					variable_type.kind = GDScriptParser::DataType::BUILTIN;
					variable_type.builtin_type = Variant::INT;
				}
			}
		}

		list_type = p_for->list->type_constraint;

		if (!list_type.is_hard_type()) {
			mark_node_unsafe(p_for->list);
		}

		if (is_range) {
			// Already solved.
		} else if (list_type.is_variant()) {
			variable_type.kind = GDScriptParser::DataType::VARIANT;
			mark_node_unsafe(p_for->list);
		} else if (list_type.has_container_element_type(0)) {
			variable_type = list_type.get_container_element_type(0);
			variable_type.type_source = list_type.type_source;
		} else if (list_type.is_typed_container_type()) {
			variable_type = list_type.get_typed_container_type();
			variable_type.type_source = list_type.type_source;
		} else if (list_type.builtin_type == Variant::INT || list_type.builtin_type == Variant::FLOAT || list_type.builtin_type == Variant::STRING) {
			variable_type.type_source = list_type.type_source;
			variable_type.kind = GDScriptParser::DataType::BUILTIN;
			variable_type.builtin_type = list_type.builtin_type;
		} else if (list_type.builtin_type == Variant::VECTOR2I || list_type.builtin_type == Variant::VECTOR3I) {
			variable_type.type_source = list_type.type_source;
			variable_type.kind = GDScriptParser::DataType::BUILTIN;
			variable_type.builtin_type = Variant::INT;
		} else if (list_type.builtin_type == Variant::VECTOR2 || list_type.builtin_type == Variant::VECTOR3) {
			variable_type.type_source = list_type.type_source;
			variable_type.kind = GDScriptParser::DataType::BUILTIN;
			variable_type.builtin_type = Variant::FLOAT;
		} else if (list_type.builtin_type == Variant::OBJECT) {
			GDScriptParser::DataType return_type;
			List<GDScriptParser::DataType> par_types;
			int default_arg_count = 0;
			BitField<MethodFlags> method_flags = {};
			if (get_function_signature(p_for->list, false, list_type, CoreStringName(_iter_get), return_type, par_types, default_arg_count, method_flags)) {
				variable_type = return_type;
				variable_type.type_source = list_type.type_source;
			} else if (!list_type.is_hard_type()) {
				variable_type.kind = GDScriptParser::DataType::VARIANT;
			} else {
				push_error(vformat(R"(Unable to iterate on object of type "%s".)", list_type.to_string()), p_for->list);
			}
		} else if (list_type.builtin_type == Variant::ARRAY || list_type.builtin_type == Variant::DICTIONARY || !list_type.is_hard_type()) {
			variable_type.kind = GDScriptParser::DataType::VARIANT;
		} else {
			push_error(vformat(R"(Unable to iterate on value of type "%s".)", list_type.to_string()), p_for->list);
		}
	}

	if (p_for->variable) {
		if (p_for->datatype_specifier) {
			GDScriptParser::DataType specified_type = type_from_metatype(resolve_datatype(p_for->datatype_specifier));
			if (!specified_type.is_variant()) {
				if (variable_type.is_variant() || !variable_type.is_hard_type()) {
					mark_node_unsafe(p_for->variable);
					p_for->use_conversion_assign = true;
				} else if (!is_type_compatible(specified_type, variable_type, true, p_for->variable)) {
					if (is_type_compatible(variable_type, specified_type)) {
						mark_node_unsafe(p_for->variable);
						p_for->use_conversion_assign = true;
					} else {
						push_error(vformat(R"(Unable to iterate on value of type "%s" with variable of type "%s".)", list_type.to_string(), specified_type.to_string()), p_for->datatype_specifier);
					}
				} else if (!is_type_compatible(specified_type, variable_type)) {
					p_for->use_conversion_assign = true;
				}
				if (p_for->list) {
					if (p_for->list->type == GDScriptParser::Node::ARRAY) {
						update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode *>(p_for->list), specified_type);
					} else if (p_for->list->type == GDScriptParser::Node::DICTIONARY) {
						update_dictionary_literal_element_type(static_cast<GDScriptParser::DictionaryNode *>(p_for->list), specified_type, GDScriptParser::DataType::get_variant_type());
					}
				}
			}
			p_for->variable->type_constraint = specified_type;
		} else {
			p_for->variable->type_constraint = variable_type;
#ifdef DEBUG_ENABLED
			if (variable_type.is_hard_type()) {
				parser->push_warning(p_for->variable, GDScriptWarning::INFERRED_DECLARATION, R"("for" iterator variable)", p_for->variable->name);
			} else {
				parser->push_warning(p_for->variable, GDScriptWarning::UNTYPED_DECLARATION, R"("for" iterator variable)", p_for->variable->name);
			}
#endif // DEBUG_ENABLED
		}
	}

	resolve_suite(p_for->loop);
#ifdef DEBUG_ENABLED
	if (p_for->variable) {
		is_shadowing(p_for->variable, R"("for" iterator variable)", true);
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_while(GDScriptParser::WhileNode *p_while) {
	reduce_expression(p_while->condition);
	resolve_suite(p_while->loop);
}

void GDScriptAnalyzer::resolve_assert(GDScriptParser::AssertNode *p_assert) {
	reduce_expression(p_assert->condition);
	if (p_assert->message != nullptr) {
		reduce_expression(p_assert->message);
		if (!p_assert->message->type_constraint.has_no_type() && (p_assert->message->type_constraint.kind != GDScriptParser::DataType::BUILTIN || p_assert->message->type_constraint.builtin_type != Variant::STRING)) {
			push_error(R"(Expected string for assert error message.)", p_assert->message);
		}
	}

#ifdef DEBUG_ENABLED
	if (p_assert->condition->is_constant) {
		if (p_assert->condition->reduced_value.booleanize()) {
			parser->push_warning(p_assert->condition, GDScriptWarning::ASSERT_ALWAYS_TRUE);
		} else if (!(p_assert->condition->type == GDScriptParser::Node::LITERAL && static_cast<GDScriptParser::LiteralNode *>(p_assert->condition)->value.get_type() == Variant::BOOL)) {
			parser->push_warning(p_assert->condition, GDScriptWarning::ASSERT_ALWAYS_FALSE);
		}
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_match(GDScriptParser::MatchNode *p_match) {
	reduce_expression(p_match->test);

	for (GDScriptParser::MatchBranchNode *branch : p_match->branches) {
		resolve_match_branch(branch, p_match->test);
	}

	if (p_match->is_match_all) {
		check_match_all_keys(p_match); // Errors instead of the `ENUM_MATCH_NOT_EXHAUSTIVE` warning.
		return;
	}

#ifdef DEBUG_ENABLED
	check_enum_match_exhaustive(p_match);
#endif // DEBUG_ENABLED
}

// `match_all key:`: like `match`, but `key` must be typed as an enum or as a list of keys (`List[...]`, `KeysOf[...]`), and:
// - every key needs a branch (branches with a `when` guard don't count, since the guard can fail);
// - patterns must be constant keys: no other value, no wildcard (`_`), binding, array or dictionary pattern.
// Engine enums don't require their `*_MAX` sentinel value (like `TYPE_MAX`), as for `ENUM_MATCH_NOT_EXHAUSTIVE`.
void GDScriptAnalyzer::check_match_all_keys(const GDScriptParser::MatchNode *p_match) {
	if (p_match->test == nullptr) {
		return; // Error already reported by the parser.
	}
	const GDScriptParser::DataType &test_type = p_match->test->type_constraint;
	if (!test_type.is_set() || test_type.kind == GDScriptParser::DataType::UNRESOLVED) {
		return; // Error already reported.
	}

	// The keys, with their names for messages.
	Vector<Variant> keys;
	PackedStringArray key_names;
	const bool is_enum = test_type.kind == GDScriptParser::DataType::ENUM && !test_type.is_meta_type;
	if (is_enum && !test_type.enum_values.is_empty()) {
		const bool is_script_enum = test_type.class_type != nullptr || !test_type.script_path.is_empty();
		for (const KeyValue<StringName, int64_t> &E : test_type.enum_values) {
			const String value_name = E.key;
			if (keys.has(E.value) || (!is_script_enum && (value_name == "MAX" || value_name.ends_with("_MAX")))) {
				continue; // Several names can share a value.
			}
			keys.push_back(E.value);
			key_names.push_back(value_name);
		}
	} else if (test_type.is_value_list_type() && !test_type.is_meta_type) {
		for (const Variant &value : test_type.value_list_values) {
			keys.push_back(value.get_type() == Variant::STRING_NAME ? Variant(value.operator String()) : value);
			key_names.push_back(value.get_construct_string());
		}
	} else {
		const String name = p_match->test->type == GDScriptParser::Node::IDENTIFIER ? String(static_cast<GDScriptParser::IdentifierNode *>(p_match->test)->name) : String();
		const bool is_key_source = test_type.is_struct_type() || (test_type.kind == GDScriptParser::DataType::BUILTIN && test_type.builtin_type == Variant::DICTIONARY);
		if (test_type.kind == GDScriptParser::DataType::ENUM && test_type.is_meta_type && !name.is_empty()) {
			// `match_all Foo:` with `enum Foo { ... }`.
			push_error(vformat(R"*("match_all" expects a value of the enum, like "match_all value:" with "var value: %s", but "%s" is the enum itself.)*", name, name), p_match->test);
		} else if (is_key_source && !name.is_empty()) {
			// `match_all bar:` with a struct, or a constant dictionary.
			push_error(vformat(R"*("match_all" expects a key, like "match_all key:" with "var key: KeysOf[%s]", but "%s" holds the keys instead.)*", name, name), p_match->test);
		} else {
			push_error(vformat(R"*("match_all" expects a value typed as an enum or as a list of keys (like "KeysOf[...]" or "List[...]"), but the value is "%s".)*", test_type.to_string()), p_match->test);
		}
		return;
	}

	HashSet<int> handled_keys;
	for (const GDScriptParser::MatchBranchNode *branch : p_match->branches) {
		if (branch == nullptr) {
			continue;
		}
		for (const GDScriptParser::PatternNode *pattern : branch->patterns) {
			if (pattern == nullptr) {
				continue;
			}
			Variant value;
			bool has_value = false;
			switch (pattern->pattern_type) {
				case GDScriptParser::PatternNode::PT_LITERAL:
					if (pattern->literal != nullptr) {
						value = pattern->literal->value;
						has_value = true;
					}
					break;
				case GDScriptParser::PatternNode::PT_EXPRESSION:
					if (pattern->expression != nullptr && pattern->expression->is_constant) {
						value = pattern->expression->reduced_value;
						has_value = true;
					} else {
						push_error(R"("match_all" patterns must be constant keys, not variables.)", pattern);
						continue;
					}
					break;
				case GDScriptParser::PatternNode::PT_WILDCARD:
				case GDScriptParser::PatternNode::PT_BIND:
				case GDScriptParser::PatternNode::PT_REST:
					push_error(R"("match_all" can't have a wildcard ("_") or binding ("var") pattern: every key needs its own branch.)", pattern);
					continue;
				default:
					push_error(R"("match_all" patterns must be keys, not array or dictionary patterns.)", pattern);
					continue;
			}
			if (!has_value) {
				continue;
			}
			if (value.get_type() == Variant::STRING_NAME) {
				value = value.operator String();
			}

			int key_index = -1;
			for (int i = 0; i < keys.size(); i++) {
				if (keys[i].get_type() == value.get_type() && keys[i] == value) {
					key_index = i;
					break;
				}
			}
			if (key_index < 0) {
				if (is_enum && value.get_type() == Variant::STRING && test_type.enum_values.has(StringName(value.operator String()))) {
					// `"KEY_1"` instead of `Foo.KEY_1`.
					const String enum_name = test_type.enum_type != StringName() ? String(test_type.enum_type) + "." : String();
					push_error(vformat(R"(%s is the name of a value, not a value of the enum: use "%s%s".)", value.get_construct_string(), enum_name, value.operator String()), pattern);
				} else {
					push_error(vformat(R"(Unknown key %s for "match_all": the keys are %s.)", value.get_construct_string(), String(", ").join(key_names)), pattern);
				}
				continue;
			}
			if (branch->guard_body == nullptr) {
				handled_keys.insert(key_index);
			}
		}
	}

	PackedStringArray missing;
	for (int i = 0; i < keys.size(); i++) {
		if (!handled_keys.has(i)) {
			missing.push_back(key_names[i]);
		}
	}
	if (!missing.is_empty()) {
		push_error(vformat(R"(Missing %s in "match_all": %s.)", missing.size() == 1 ? "a branch for the key" : "branches for the keys", String(", ").join(missing)), p_match->test);
	}
}

#ifdef DEBUG_ENABLED
// `ENUM_MATCH_NOT_EXHAUSTIVE`: a `match` on a value typed as an enum must have a branch for each value of the enum,
// unless a branch without a guard matches anything (`_` or `var x`). Branches with a `when` guard don't count,
// since the guard can fail. Engine enums don't require their `*_MAX` sentinel value (like `TYPE_MAX`).
void GDScriptAnalyzer::check_enum_match_exhaustive(const GDScriptParser::MatchNode *p_match) {
	if (p_match->test == nullptr) {
		return;
	}
	const GDScriptParser::DataType &test_type = p_match->test->type_constraint;
	if (test_type.kind != GDScriptParser::DataType::ENUM || test_type.is_meta_type || !test_type.is_hard_type() || test_type.enum_values.is_empty()) {
		return;
	}

	HashSet<int64_t> handled_values;
	for (const GDScriptParser::MatchBranchNode *branch : p_match->branches) {
		if (branch == nullptr || branch->guard_body != nullptr) {
			continue;
		}
		for (const GDScriptParser::PatternNode *pattern : branch->patterns) {
			if (pattern == nullptr) {
				continue;
			}
			switch (pattern->pattern_type) {
				case GDScriptParser::PatternNode::PT_WILDCARD:
				case GDScriptParser::PatternNode::PT_BIND:
					return; // Matches every value.
				case GDScriptParser::PatternNode::PT_LITERAL:
					if (pattern->literal != nullptr && pattern->literal->value.get_type() == Variant::INT) {
						handled_values.insert(pattern->literal->value);
					}
					break;
				case GDScriptParser::PatternNode::PT_EXPRESSION:
					if (pattern->expression != nullptr && pattern->expression->is_constant && pattern->expression->reduced_value.get_type() == Variant::INT) {
						handled_values.insert(pattern->expression->reduced_value);
					}
					break;
				default:
					break;
			}
		}
	}

	const bool is_script_enum = test_type.class_type != nullptr || !test_type.script_path.is_empty();
	PackedStringArray missing;
	HashSet<int64_t> reported_values; // Several names can share a value.
	for (const KeyValue<StringName, int64_t> &E : test_type.enum_values) {
		if (handled_values.has(E.value) || reported_values.has(E.value)) {
			continue;
		}
		const String value_name = E.key;
		if (!is_script_enum && (value_name == "MAX" || value_name.ends_with("_MAX"))) {
			continue;
		}
		reported_values.insert(E.value);
		missing.push_back(value_name);
	}
	if (!missing.is_empty()) {
		parser->push_warning(p_match->test, GDScriptWarning::ENUM_MATCH_NOT_EXHAUSTIVE, test_type.to_string(), String(", ").join(missing));
	}
}
#endif // DEBUG_ENABLED

void GDScriptAnalyzer::resolve_match_branch(GDScriptParser::MatchBranchNode *p_match_branch, GDScriptParser::ExpressionNode *p_match_test) {
	// Apply annotations.
	for (GDScriptParser::AnnotationNode *&E : p_match_branch->annotations) {
		resolve_annotation(E);
		E->apply(parser, p_match_branch, nullptr); // TODO: Provide `p_class`.
	}

	for (GDScriptParser::PatternNode *pattern : p_match_branch->patterns) {
		resolve_match_pattern(pattern, p_match_test);
	}

	if (p_match_branch->guard_body) {
		resolve_suite(p_match_branch->guard_body, false);
	}

	resolve_suite(p_match_branch->block);

#ifdef DEBUG_ENABLED
	if (p_match_branch->patterns.size() == 1) {
		for (const KeyValue<StringName, GDScriptParser::IdentifierNode *> &E : p_match_branch->patterns[0]->binds) {
			if (E.value->usages == 0 && !String(E.value->name).begins_with("_")) {
				parser->push_warning(E.value, GDScriptWarning::UNUSED_VARIABLE, E.value->name);
			}
		}
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::resolve_match_pattern(GDScriptParser::PatternNode *p_match_pattern, GDScriptParser::ExpressionNode *p_match_test) {
	if (p_match_pattern == nullptr) {
		return;
	}

	switch (p_match_pattern->pattern_type) {
		case GDScriptParser::PatternNode::PT_LITERAL:
			if (p_match_pattern->literal) {
				reduce_literal(p_match_pattern->literal);
			}
			break;
		case GDScriptParser::PatternNode::PT_EXPRESSION:
			if (p_match_pattern->expression) {
				GDScriptParser::ExpressionNode *expr = p_match_pattern->expression;
				reduce_expression(expr);
				if (!expr->is_constant) {
					while (expr && expr->type == GDScriptParser::Node::SUBSCRIPT) {
						GDScriptParser::SubscriptNode *sub = static_cast<GDScriptParser::SubscriptNode *>(expr);
						if (!sub->is_attribute) {
							expr = nullptr;
						} else {
							expr = sub->base;
						}
					}
					if (!expr || expr->type != GDScriptParser::Node::IDENTIFIER) {
						push_error(R"(Expression in match pattern must be a constant expression, an identifier, or an attribute access ("A.B").)", expr);
					}
				}
			}
			break;
		case GDScriptParser::PatternNode::PT_BIND: {
			GDScriptParser::DataType result;
			if (p_match_test != nullptr) {
				result = p_match_test->type_constraint;
			} else {
				result.kind = GDScriptParser::DataType::VARIANT;
			}
			p_match_pattern->bind->type_constraint = result;
#ifdef DEBUG_ENABLED
			is_shadowing(p_match_pattern->bind, "pattern bind", true);
#endif // DEBUG_ENABLED
		} break;
		case GDScriptParser::PatternNode::PT_ARRAY:
			for (GDScriptParser::PatternNode *element_pattern : p_match_pattern->array) {
				resolve_match_pattern(element_pattern, nullptr);
			}
			break;
		case GDScriptParser::PatternNode::PT_DICTIONARY:
			for (const GDScriptParser::PatternNode::Pair &element_pattern : p_match_pattern->dictionary) {
				if (element_pattern.key) {
					reduce_expression(element_pattern.key);
					if (!element_pattern.key->is_constant) {
						push_error(R"(Expression in dictionary pattern key must be a constant.)", element_pattern.key);
					}
				}

				if (element_pattern.value_pattern) {
					resolve_match_pattern(element_pattern.value_pattern, nullptr);
				}
			}
			break;
		case GDScriptParser::PatternNode::PT_WILDCARD:
		case GDScriptParser::PatternNode::PT_REST:
			break;
	}
}

void GDScriptAnalyzer::resolve_return(GDScriptParser::ReturnNode *p_return) {
	const bool has_expected_type = parser->current_function != nullptr;
	const GDScriptParser::DataType expected_type = has_expected_type ? parser->current_function->return_type_constraint : GDScriptParser::DataType();

	GDScriptParser::DataType result;

	if (p_return->return_value == nullptr) {
		// Return type is `null` by default.
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::NIL;
		result.is_constant = true;
	} else {
		const bool is_void_function = has_expected_type && expected_type.is_hard_type() && expected_type.kind == GDScriptParser::DataType::BUILTIN && expected_type.builtin_type == Variant::NIL;
		const bool is_call = p_return->return_value->type == GDScriptParser::Node::CALL;
		if (is_void_function && is_call) {
			// Pretend the call is a root expression to allow those that are `void`.
			reduce_call(static_cast<GDScriptParser::CallNode *>(p_return->return_value), false, true);
		} else {
			reduce_expression(p_return->return_value);
		}
		if (is_void_function) {
			p_return->void_return = true;
			const GDScriptParser::DataType &return_type = p_return->return_value->type_constraint;
			if (is_call && !return_type.is_hard_type()) {
#ifdef DEBUG_ENABLED
				String function_name = parser->current_function->identifier ? parser->current_function->identifier->name.string() : String("<anonymous function>");
				String called_function_name = static_cast<GDScriptParser::CallNode *>(p_return->return_value)->function_name.string();
				parser->push_warning(p_return, GDScriptWarning::UNSAFE_VOID_RETURN, function_name, called_function_name);
#endif // DEBUG_ENABLED
				mark_node_unsafe(p_return);
			} else if (!is_call) {
				push_error("A void function cannot return a value.", p_return);
			}
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.kind = GDScriptParser::DataType::BUILTIN;
			result.builtin_type = Variant::NIL;
			result.is_constant = true;
		} else {
			if (has_expected_type) {
				update_literal_for_expected_type(p_return->return_value, expected_type);
			}
			if (has_expected_type && expected_type.is_hard_type() && p_return->return_value->is_constant) {
				update_const_expression_builtin_type(p_return->return_value, expected_type, "return");
			}
			result = p_return->return_value->type_constraint;
		}
	}

	if (has_expected_type && (!expected_type.is_variant() || expected_type.is_value_list_type()) && expected_type.is_hard_type()) {
		if ((result.is_variant() && !(result.is_value_list_type() && expected_type.is_value_list_type())) || !result.is_hard_type()) {
			p_return->use_conversion = true;
			mark_node_unsafe(p_return);
		} else if (!is_type_compatible(expected_type, result, true, p_return)) {
			if (!is_struct_mismatch(expected_type, result) && is_type_compatible(result, expected_type)) {
				p_return->use_conversion = true;
				mark_node_unsafe(p_return);
			} else {
				String struct_reason;
				if (is_struct_mismatch(expected_type, result)) {
					is_struct_compatible(expected_type, result, &struct_reason);
					struct_reason = " " + struct_reason;
				}
				push_error(vformat(R"(Cannot return value of type "%s" because the function return type is "%s".%s)", result.to_string(), expected_type.to_string(), struct_reason), p_return);
			}
		} else {
			if (is_struct_assignment_unsafe(expected_type, result)) {
				mark_node_unsafe(p_return);
			}
			if (!is_type_compatible(expected_type, result)) {
				p_return->use_conversion = true;
			}
#ifdef DEBUG_ENABLED
			if (expected_type.builtin_type == Variant::INT && result.builtin_type == Variant::FLOAT) {
				parser->push_warning(p_return, GDScriptWarning::NARROWING_CONVERSION);
			}
#endif // DEBUG_ENABLED
		}
	}

	p_return->return_type = result;
}

void GDScriptAnalyzer::reduce_expression(GDScriptParser::ExpressionNode *p_expression, bool p_is_root) {
	// This one makes some magic happen.

	if (p_expression == nullptr) {
		return;
	}

	if (p_expression->reduced) {
		// Don't do this more than once.
		return;
	}

	p_expression->reduced = true;

	switch (p_expression->type) {
		case GDScriptParser::Node::ARRAY:
			reduce_array(static_cast<GDScriptParser::ArrayNode *>(p_expression));
			break;
		case GDScriptParser::Node::ASSIGNMENT:
			reduce_assignment(static_cast<GDScriptParser::AssignmentNode *>(p_expression));
			break;
		case GDScriptParser::Node::AWAIT:
			reduce_await(static_cast<GDScriptParser::AwaitNode *>(p_expression));
			break;
		case GDScriptParser::Node::BINARY_OPERATOR:
			reduce_binary_op(static_cast<GDScriptParser::BinaryOpNode *>(p_expression));
			break;
		case GDScriptParser::Node::CALL:
			reduce_call(static_cast<GDScriptParser::CallNode *>(p_expression), false, p_is_root);
			break;
		case GDScriptParser::Node::CAST:
			reduce_cast(static_cast<GDScriptParser::CastNode *>(p_expression));
			break;
		case GDScriptParser::Node::DICTIONARY:
			reduce_dictionary(static_cast<GDScriptParser::DictionaryNode *>(p_expression));
			break;
		case GDScriptParser::Node::GET_NODE:
			reduce_get_node(static_cast<GDScriptParser::GetNodeNode *>(p_expression));
			break;
		case GDScriptParser::Node::IDENTIFIER:
			reduce_identifier(static_cast<GDScriptParser::IdentifierNode *>(p_expression));
			break;
		case GDScriptParser::Node::LAMBDA:
			reduce_lambda(static_cast<GDScriptParser::LambdaNode *>(p_expression));
			break;
		case GDScriptParser::Node::LITERAL:
			reduce_literal(static_cast<GDScriptParser::LiteralNode *>(p_expression));
			break;
		case GDScriptParser::Node::PRELOAD:
			reduce_preload(static_cast<GDScriptParser::PreloadNode *>(p_expression));
			break;
		case GDScriptParser::Node::SELF:
			reduce_self(static_cast<GDScriptParser::SelfNode *>(p_expression));
			break;
		case GDScriptParser::Node::SUBSCRIPT:
			reduce_subscript(static_cast<GDScriptParser::SubscriptNode *>(p_expression));
			break;
		case GDScriptParser::Node::TERNARY_OPERATOR:
			reduce_ternary_op(static_cast<GDScriptParser::TernaryOpNode *>(p_expression), p_is_root);
			break;
		case GDScriptParser::Node::TYPE_TEST:
			reduce_type_test(static_cast<GDScriptParser::TypeTestNode *>(p_expression));
			break;
		case GDScriptParser::Node::UNARY_OPERATOR:
			reduce_unary_op(static_cast<GDScriptParser::UnaryOpNode *>(p_expression));
			break;
		// Non-expressions. Here only to make sure new nodes aren't forgotten.
		case GDScriptParser::Node::NONE:
		case GDScriptParser::Node::ANNOTATION:
		case GDScriptParser::Node::ASSERT:
		case GDScriptParser::Node::BREAK:
		case GDScriptParser::Node::BREAKPOINT:
		case GDScriptParser::Node::CLASS:
		case GDScriptParser::Node::CONSTANT:
		case GDScriptParser::Node::CONTINUE:
		case GDScriptParser::Node::ENUM:
		case GDScriptParser::Node::FOR:
		case GDScriptParser::Node::FUNCTION:
		case GDScriptParser::Node::IF:
		case GDScriptParser::Node::MATCH:
		case GDScriptParser::Node::MATCH_BRANCH:
		case GDScriptParser::Node::PARAMETER:
		case GDScriptParser::Node::PASS:
		case GDScriptParser::Node::PATTERN:
		case GDScriptParser::Node::RETURN:
		case GDScriptParser::Node::SIGNAL:
		case GDScriptParser::Node::SUITE:
		case GDScriptParser::Node::TYPE:
		case GDScriptParser::Node::VARIABLE:
		case GDScriptParser::Node::WHILE:
			ERR_FAIL_MSG("Reaching unreachable case");
	}

	if (p_expression->is_optional_chain_root) {
		weaken_optional_chain_type(p_expression);
	}

	// Type aliases only exist at compile time, they can't be used as values.
	const GDScriptParser::IdentifierNode *alias_identifier = nullptr;
	if (p_expression->type == GDScriptParser::Node::IDENTIFIER) {
		alias_identifier = static_cast<GDScriptParser::IdentifierNode *>(p_expression);
	} else if (p_expression->type == GDScriptParser::Node::SUBSCRIPT && static_cast<GDScriptParser::SubscriptNode *>(p_expression)->is_attribute) {
		alias_identifier = static_cast<GDScriptParser::SubscriptNode *>(p_expression)->attribute;
	}
	if (alias_identifier && alias_identifier->source == GDScriptParser::IdentifierNode::MEMBER_CONSTANT && alias_identifier->constant_source && alias_identifier->constant_source->is_type_alias) {
		push_error(vformat(R"(Type alias "%s" cannot be used as a value, only as a type.)", alias_identifier->name), p_expression);
	}

	if (p_expression->type_constraint.kind == GDScriptParser::DataType::UNRESOLVED) {
		// Prevent `is_type_compatible()` errors for incomplete expressions.
		// The error can still occur if `reduce_*()` is called directly.
		GDScriptParser::DataType dummy;
		dummy.kind = GDScriptParser::DataType::VARIANT;
		p_expression->type_constraint = dummy;
	}
}

void GDScriptAnalyzer::reduce_array(GDScriptParser::ArrayNode *p_array) {
	for (GDScriptParser::ExpressionNode *element : p_array->elements) {
		reduce_expression(element);
	}

	// It's array in any case.
	GDScriptParser::DataType arr_type;
	arr_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	arr_type.kind = GDScriptParser::DataType::BUILTIN;
	arr_type.builtin_type = Variant::ARRAY;
	arr_type.is_constant = true;

	p_array->type_constraint = arr_type;
}

#ifdef DEBUG_ENABLED
static bool enum_has_value(const GDScriptParser::DataType p_type, int64_t p_value) {
	for (const KeyValue<StringName, int64_t> &E : p_type.enum_values) {
		if (E.value == p_value) {
			return true;
		}
	}
	return false;
}
#endif // DEBUG_ENABLED

void GDScriptAnalyzer::update_const_expression_builtin_type(GDScriptParser::ExpressionNode *p_expression, const GDScriptParser::DataType &p_type, const char *p_usage, bool p_is_cast) {
	if (p_type.is_value_list_type() && p_expression->is_constant) {
		// `List[...]`: the constant must be one of the accepted values. Checked before the early return below, since
		// a plain value of the same type compares equal to the list type.
		const Variant &value = p_expression->reduced_value;
		if (!p_type.has_value_list_value(value)) {
			push_error(vformat(R"(Cannot %s %s as "%s". Expected one of: %s.)", p_usage, value.get_construct_string(), p_type.to_string(), p_type.get_value_list_text()), p_expression);
			p_expression->type_constraint = p_type; // Avoid a second error.
			return;
		}
		if (value.get_type() == Variant::STRING_NAME) {
			p_expression->reduced_value = value.operator String(); // `&"foo"` becomes a `String`.
		}
		p_expression->type_constraint = p_type;
		return;
	}

	if (p_expression->type_constraint == p_type) {
		return;
	}
	if (p_type.kind != GDScriptParser::DataType::BUILTIN && p_type.kind != GDScriptParser::DataType::ENUM) {
		return;
	}

	GDScriptParser::DataType expression_type = p_expression->type_constraint;
	bool is_enum_cast = p_is_cast && p_type.kind == GDScriptParser::DataType::ENUM && p_type.is_meta_type == false && expression_type.builtin_type == Variant::INT;
	if (!is_enum_cast && !is_type_compatible(p_type, expression_type, true, p_expression)) {
		push_error(vformat(R"(Cannot %s a value of type "%s" as "%s".)", p_usage, expression_type.to_string(), p_type.to_string()), p_expression);
		return;
	}

	GDScriptParser::DataType value_type = type_from_variant(p_expression->reduced_value, p_expression);
	if (expression_type.is_variant() && !is_enum_cast && !is_type_compatible(p_type, value_type, true, p_expression)) {
		push_error(vformat(R"(Cannot %s a value of type "%s" as "%s".)", p_usage, value_type.to_string(), p_type.to_string()), p_expression);
		return;
	}

#ifdef DEBUG_ENABLED
	if (p_type.kind == GDScriptParser::DataType::ENUM && value_type.builtin_type == Variant::INT && !enum_has_value(p_type, p_expression->reduced_value)) {
		parser->push_warning(p_expression, GDScriptWarning::INT_AS_ENUM_WITHOUT_MATCH, p_usage, p_expression->reduced_value.stringify(), p_type.to_string());
	}
#endif // DEBUG_ENABLED

	if (value_type.builtin_type == p_type.builtin_type) {
		p_expression->type_constraint = p_type;
		return;
	}

	Variant converted_to;
	const Variant *converted_from = &p_expression->reduced_value;
	Callable::CallError call_error;
	Variant::construct(p_type.builtin_type, converted_to, &converted_from, 1, call_error);
	if (call_error.error) {
		push_error(vformat(R"(Failed to convert a value of type "%s" to "%s".)", value_type.to_string(), p_type.to_string()), p_expression);
		return;
	}

#ifdef DEBUG_ENABLED
	if (p_type.builtin_type == Variant::INT && value_type.builtin_type == Variant::FLOAT) {
		parser->push_warning(p_expression, GDScriptWarning::NARROWING_CONVERSION);
	}
#endif // DEBUG_ENABLED

	p_expression->reduced_value = converted_to;
	p_expression->type_constraint = p_type;
}

// When an array literal is stored (or passed as function argument) to a typed context, we then assume the array is typed.
// This function determines which type is that (if any).
void GDScriptAnalyzer::update_array_literal_element_type(GDScriptParser::ArrayNode *p_array, const GDScriptParser::DataType &p_element_type) {
	// Element types only have their own element types with `NestedArray[...]`/`NestedDictionary[...]` (like `NestedArray[Array[int]]`).
	// Nested literals are typed recursively.
	const GDScriptParser::DataType &expected_type = p_element_type;

	for (GDScriptParser::ExpressionNode *element_node : p_array->elements) {
		if (element_node->type == GDScriptParser::Node::DICTIONARY && expected_type.is_struct_type()) {
			update_struct_literal(static_cast<GDScriptParser::DictionaryNode *>(element_node), expected_type);
		} else if ((element_node->type == GDScriptParser::Node::ARRAY || element_node->type == GDScriptParser::Node::DICTIONARY) && expected_type.has_container_element_types()) {
			update_literal_for_expected_type(element_node, expected_type);
		}
		if (element_node->is_constant) {
			update_const_expression_builtin_type(element_node, expected_type, "include");
		}
		const GDScriptParser::DataType &actual_type = element_node->type_constraint;
		if (actual_type.has_no_type() || actual_type.is_variant() || !actual_type.is_hard_type()) {
			mark_node_unsafe(element_node);
			continue;
		}
		if (!is_type_compatible(expected_type, actual_type, true, p_array)) {
			if (!is_struct_mismatch(expected_type, actual_type) && is_type_compatible(actual_type, expected_type)) {
				mark_node_unsafe(element_node);
				continue;
			}
			push_error(vformat(R"(Cannot have an element of type "%s" in an array of type "Array[%s]".)", actual_type.to_string(), expected_type.to_string()), element_node);
			return;
		}
	}

	GDScriptParser::DataType array_type = p_array->type_constraint;
	array_type.set_container_element_type(0, expected_type);
	p_array->type_constraint = array_type;
}

// When a dictionary literal is stored (or passed as function argument) to a typed context, we then assume the dictionary is typed.
// This function determines which type is that (if any).
void GDScriptAnalyzer::update_dictionary_literal_element_type(GDScriptParser::DictionaryNode *p_dictionary, const GDScriptParser::DataType &p_key_element_type, const GDScriptParser::DataType &p_value_element_type) {
	// Element types only have their own element types with `NestedDictionary[...]` (like `NestedDictionary[String, Array[int]]`).
	// Nested literals are typed recursively.
	const GDScriptParser::DataType &expected_key_type = p_key_element_type;
	const GDScriptParser::DataType &expected_value_type = p_value_element_type;

	for (uint32_t i = 0; i < p_dictionary->elements.size(); i++) {
		GDScriptParser::ExpressionNode *key_element_node = p_dictionary->elements[i].key;
		if (key_element_node->type == GDScriptParser::Node::IDENTIFIER && expected_key_type.is_value_list_type() && p_dictionary->style == GDScriptParser::DictionaryNode::PYTHON_DICT) {
			// `Dictionary[List["foo", "bar"], int]`: an unknown name used as key (`{ foo: 1 }`) is the key name, like in a struct literal.
			GDScriptParser::IdentifierNode *identifier = static_cast<GDScriptParser::IdentifierNode *>(key_element_node);
			const PendingStructKey *pending = pending_struct_key_errors.getptr(identifier);
			if (pending != nullptr && pending->unresolved && expected_key_type.has_value_list_value(String(identifier->name))) {
				pending_struct_key_errors.erase(identifier);
				identifier->is_constant = true;
				identifier->reduced_value = String(identifier->name);
				identifier->type_constraint = expected_key_type;
			}
		}
		if (key_element_node->is_constant) {
			update_const_expression_builtin_type(key_element_node, expected_key_type, "include");
		}
		const GDScriptParser::DataType &actual_key_type = key_element_node->type_constraint;
		if (actual_key_type.has_no_type() || actual_key_type.is_variant() || !actual_key_type.is_hard_type()) {
			mark_node_unsafe(key_element_node);
		} else if (!is_type_compatible(expected_key_type, actual_key_type, true, p_dictionary)) {
			if (is_type_compatible(actual_key_type, expected_key_type)) {
				mark_node_unsafe(key_element_node);
			} else {
				push_error(vformat(R"(Cannot have a key of type "%s" in a dictionary of type "Dictionary[%s, %s]".)", actual_key_type.to_string(), expected_key_type.to_string(), expected_value_type.to_string()), key_element_node);
				return;
			}
		}

		GDScriptParser::ExpressionNode *value_element_node = p_dictionary->elements[i].value;
		if (value_element_node->type == GDScriptParser::Node::DICTIONARY && expected_value_type.is_struct_type()) {
			update_struct_literal(static_cast<GDScriptParser::DictionaryNode *>(value_element_node), expected_value_type);
		} else if ((value_element_node->type == GDScriptParser::Node::ARRAY || value_element_node->type == GDScriptParser::Node::DICTIONARY) && expected_value_type.has_container_element_types()) {
			update_literal_for_expected_type(value_element_node, expected_value_type);
		}
		if (value_element_node->is_constant) {
			update_const_expression_builtin_type(value_element_node, expected_value_type, "include");
		}
		const GDScriptParser::DataType &actual_value_type = value_element_node->type_constraint;
		if (actual_value_type.has_no_type() || actual_value_type.is_variant() || !actual_value_type.is_hard_type()) {
			mark_node_unsafe(value_element_node);
		} else if (!is_type_compatible(expected_value_type, actual_value_type, true, p_dictionary)) {
			if (!is_struct_mismatch(expected_value_type, actual_value_type) && is_type_compatible(actual_value_type, expected_value_type)) {
				mark_node_unsafe(value_element_node);
			} else {
				push_error(vformat(R"(Cannot have a value of type "%s" in a dictionary of type "Dictionary[%s, %s]".)", actual_value_type.to_string(), expected_key_type.to_string(), expected_value_type.to_string()), value_element_node);
				return;
			}
		}
	}

	GDScriptParser::DataType dictionary_type = p_dictionary->type_constraint;
	dictionary_type.set_container_element_type(0, expected_key_type);
	dictionary_type.set_container_element_type(1, expected_value_type);
	p_dictionary->type_constraint = dictionary_type;
}

// Makes array/dictionary literals typed according to the context they're used in (including struct literals).
void GDScriptAnalyzer::update_literal_for_expected_type(GDScriptParser::ExpressionNode *p_expression, const GDScriptParser::DataType &p_expected_type) {
	if (p_expression == nullptr || !p_expected_type.is_set() || !p_expected_type.is_hard_type()) {
		return;
	}
	if (p_expression->type == GDScriptParser::Node::ARRAY) {
		if (p_expected_type.builtin_type == Variant::ARRAY && p_expected_type.has_container_element_type(0)) {
			update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode *>(p_expression), p_expected_type.get_container_element_type(0));
		}
	} else if (p_expression->type == GDScriptParser::Node::DICTIONARY) {
		if (p_expected_type.is_struct_type()) {
			update_struct_literal(static_cast<GDScriptParser::DictionaryNode *>(p_expression), p_expected_type);
		} else if (p_expected_type.builtin_type == Variant::DICTIONARY && p_expected_type.has_container_element_types()) {
			update_dictionary_literal_element_type(static_cast<GDScriptParser::DictionaryNode *>(p_expression), p_expected_type.get_container_element_type_or_variant(0), p_expected_type.get_container_element_type_or_variant(1));
		}
	} else if (p_expression->type == GDScriptParser::Node::CALL && p_expected_type.is_struct_type()) {
		const GDScriptParser::CallNode *call = static_cast<const GDScriptParser::CallNode *>(p_expression);
		if (merge_objects_calls.has(call)) {
			check_merge_objects_excess_keys(call, p_expected_type);
		}
	}
}

// `var bar: Foo = mergeObjects(a, b)`: the result is a new dictionary, so like a dictionary literal (and like object literals
// in TypeScript), it can't have keys that the expected struct type doesn't have, even though struct types otherwise accept
// values with more keys. Missing and mismatched keys are reported by the usual type check.
void GDScriptAnalyzer::check_merge_objects_excess_keys(const GDScriptParser::CallNode *p_call, const GDScriptParser::DataType &p_expected_type) {
	const GDScriptParser::DataType &merged_type = p_call->type_constraint;
	if (!merged_type.is_struct_type()) {
		return;
	}
	for (int i = 0; i < merged_type.struct_keys.size(); i++) {
		const StringName &key = merged_type.struct_keys[i];
		const Variant key_value = merged_type.get_struct_key_value(i);
		if (p_expected_type.find_struct_key_value(key_value.get_type() == Variant::STRING_NAME ? Variant(key_value.operator String()) : key_value) >= 0) {
			continue;
		}
		// Report it on the key of a dictionary literal argument, if it comes from one (the last argument wins, like the values).
		const GDScriptParser::Node *error_node = p_call;
		for (int argument_index = p_call->arguments.size() - 1; argument_index >= 0 && error_node == p_call; argument_index--) {
			GDScriptParser::ExpressionNode *argument = p_call->arguments[argument_index];
			if (argument == nullptr) {
				continue;
			}
			if (argument->type == GDScriptParser::Node::DICTIONARY) {
				GDScriptParser::DictionaryNode *dictionary = static_cast<GDScriptParser::DictionaryNode *>(argument);
				for (const GDScriptParser::DictionaryNode::Pair &element : dictionary->elements) {
					StringName element_key;
					if (get_literal_struct_key_name(dictionary, element.key, element_key) && element_key == key) {
						error_node = element.key;
						break;
					}
				}
			} else if (argument->type_constraint.is_struct_type() && argument->type_constraint.find_struct_key(key) >= 0) {
				error_node = argument;
			}
		}
		push_error(vformat(R"(Key %s does not exist in struct type "%s".)", key_value.get_construct_string(), p_expected_type.to_string()), error_node);
	}
}

// The value given for `p_key` in a struct literal, against the type of that key (`p_expected_type`). Constant values are
// converted to it (setting `r_changed_constant_value` when the folded literal must be updated).
// Prepares the value of a struct literal key for the check against the key's type (`p_expected_type`): nested literals
// (structs, typed arrays and dictionaries) get that type, and constant values are converted to it, so a string literal
// can be a value of a `List[...]`/`KeysOf[...]` key (setting `r_changed_constant_value` when the folded literal must be updated).
void GDScriptAnalyzer::convert_struct_literal_value(GDScriptParser::ExpressionNode *p_value, const GDScriptParser::DataType &p_expected_type, bool &r_changed_constant_value) {
	update_literal_for_expected_type(p_value, p_expected_type);
	if (p_value->is_constant && p_expected_type.is_hard_type() && (p_expected_type.is_value_list_type() || is_type_compatible(p_expected_type, p_value->type_constraint, true))) {
		GDScriptParser::DataType before = p_value->type_constraint;
		update_const_expression_builtin_type(p_value, p_expected_type, "assign");
		r_changed_constant_value = r_changed_constant_value || before.builtin_type != p_value->type_constraint.builtin_type;
	}
}

void GDScriptAnalyzer::check_struct_literal_value(const StringName &p_key, GDScriptParser::ExpressionNode *p_value, const GDScriptParser::DataType &p_expected_type, bool &r_changed_constant_value) {
	convert_struct_literal_value(p_value, p_expected_type, r_changed_constant_value);

	const GDScriptParser::DataType &actual_type = p_value->type_constraint;
	if (p_expected_type.is_variant()) {
		return;
	}
	if (!actual_type.is_set() || actual_type.has_no_type() || actual_type.is_variant() || !actual_type.is_hard_type()) {
		mark_node_unsafe(p_value);
		return;
	}
	if (!is_type_compatible(p_expected_type, actual_type, true, p_value)) {
		String reason;
		if (p_expected_type.is_struct_type() && actual_type.is_struct_type()) {
			is_struct_compatible(p_expected_type, actual_type, &reason);
			reason = " " + reason;
		}
		push_error(vformat(R"(Cannot assign a value of type "%s" to key "%s" of type "%s".%s)", actual_type.to_string(), p_key, p_expected_type.to_string(), reason), p_value);
	} else if (is_struct_assignment_unsafe(p_expected_type, actual_type) || (p_expected_type.has_container_element_types() && !actual_type.has_container_element_types())) {
		mark_node_unsafe(p_value);
	}
}

// The type of a key of `p_struct_type` declared as `Infer[key]` / `Infer[Source[key]]` (`p_declared_type`, see
// `GDScriptParser::DataType::infer_struct_key`) in a struct literal, from the value it gives for `key` (`p_key_value`, null if
// not given):
// - `Infer[key]`: the type of that value.
// - `Infer[Source[key]]`: the type of `Source` at that key, like `Infer[Source[param]]` with the argument (see
//   `resolve_infer_value_type()`): a constant key gives its type, a key typed as a `List`/`KeysOf` the type its keys share.
// Anything else (like a key typed `String` that isn't constant) is `Variant`: the value isn't checked.
GDScriptParser::DataType GDScriptAnalyzer::resolve_struct_key_infer_type(const GDScriptParser::DataType &p_struct_type, const GDScriptParser::DataType &p_declared_type, const GDScriptParser::ExpressionNode *p_key_value) {
	GDScriptParser::DataType variant_type = GDScriptParser::DataType::get_variant_type();
	variant_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	if (p_key_value == nullptr) {
		return variant_type;
	}
	const GDScriptParser::DataType &value_type = p_key_value->type_constraint;
	if (p_declared_type.infer_struct_source.is_empty()) {
		if (!value_type.is_set() || value_type.has_no_type() || value_type.is_variant() || !value_type.is_hard_type()) {
			return variant_type;
		}
		GDScriptParser::DataType result = value_type;
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		result.is_meta_type = false;
		result.is_constant = false;
		result.is_read_only = false;
		return result;
	}

	const Variant *key_value = p_key_value->is_constant ? &p_key_value->reduced_value : nullptr;
	// A constant that isn't one of the values of the key's own `List` type (like `KeysOf[Foo]`) is already reported.
	bool report_missing = true;
	const int key_index = p_struct_type.find_struct_key(p_declared_type.infer_struct_key);
	if (key_value != nullptr && key_index >= 0 && p_struct_type.struct_key_types[key_index].is_value_list_type()) {
		const Variant list_value = key_value->get_type() == Variant::STRING_NAME ? Variant(key_value->operator String()) : *key_value;
		report_missing = GDScriptParser::DataType::value_list_has(p_struct_type.struct_key_types[key_index].value_list_values, list_value);
	}
	return get_struct_value_type_at_key(p_declared_type.infer_struct_source[0], nullptr, key_value, &value_type, p_key_value, report_missing);
}

// When a dictionary literal is used where a `Struct[...]` is expected, validate its keys and values against the struct shape.
// Bare identifier keys (`{ name: "Bob" }`) are interpreted as key names, like in TypeScript.
void GDScriptAnalyzer::update_struct_literal(GDScriptParser::DictionaryNode *p_dictionary, const GDScriptParser::DataType &p_struct_type) {
	HashMap<StringName, GDScriptParser::ExpressionNode *> found_keys;
	HashMap<StringName, GDScriptParser::ExpressionNode *> found_values;
	LocalVector<Pair<StringName, GDScriptParser::ExpressionNode *>> infer_keys; // Keys typed `Infer[other_key]`.
	bool changed_constant_value = false;

	for (uint32_t i = 0; i < p_dictionary->elements.size(); i++) {
		GDScriptParser::ExpressionNode *key_node = p_dictionary->elements[i].key;
		GDScriptParser::ExpressionNode *value_node = p_dictionary->elements[i].value;
		if (key_node == nullptr || value_node == nullptr) {
			continue;
		}

		StringName key;
		if (p_dictionary->style == GDScriptParser::DictionaryNode::LUA_TABLE) {
			key = key_node->reduced_value.operator StringName();
		} else if (key_node->type == GDScriptParser::Node::IDENTIFIER) {
			// TypeScript-like key name.
			GDScriptParser::IdentifierNode *identifier = static_cast<GDScriptParser::IdentifierNode *>(key_node);
			key = identifier->name;
			pending_struct_key_errors.erase(identifier);
			identifier->is_constant = true;
			identifier->reduced_value = key;
			GDScriptParser::DataType key_type;
			key_type.kind = GDScriptParser::DataType::BUILTIN;
			key_type.builtin_type = Variant::STRING_NAME;
			key_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			key_type.is_constant = true;
			identifier->type_constraint = key_type;
			changed_constant_value = true;
		} else if (key_node->is_constant && (key_node->reduced_value.get_type() == Variant::STRING || key_node->reduced_value.get_type() == Variant::STRING_NAME)) {
			key = key_node->reduced_value.operator StringName();
		} else if (key_node->is_constant && key_node->reduced_value.get_type() == Variant::INT && p_struct_type.has_int_struct_keys()) {
			// Int key of `DictionaryWithKeys[List[0, 1], Type]`.
			const int int_key_index = p_struct_type.find_struct_key_value(key_node->reduced_value);
			if (int_key_index < 0) {
				push_error(vformat(R"(Key %s does not exist in struct type "%s".)", key_node->reduced_value.get_construct_string(), p_struct_type.to_string()), key_node);
				continue;
			}
			key = p_struct_type.struct_keys[int_key_index];
			if (found_keys.has(key)) {
				continue;
			}
			found_keys[key] = key_node;
			const GDScriptParser::DataType &int_key_expected_type = p_struct_type.struct_key_types[int_key_index];
			convert_struct_literal_value(value_node, int_key_expected_type, changed_constant_value);
			const GDScriptParser::DataType &int_key_actual_type = value_node->type_constraint;
			if (int_key_expected_type.is_variant()) {
				continue;
			}
			if (!int_key_actual_type.is_set() || int_key_actual_type.has_no_type() || int_key_actual_type.is_variant() || !int_key_actual_type.is_hard_type()) {
				mark_node_unsafe(value_node);
			} else if (!is_type_compatible(int_key_expected_type, int_key_actual_type, true, value_node)) {
				push_error(vformat(R"(Cannot assign a value of type "%s" to key %s of type "%s".)", int_key_actual_type.to_string(), p_struct_type.get_struct_key_text(int_key_index), int_key_expected_type.to_string()), value_node);
			}
			continue;
		} else {
			push_error(vformat(R"(Keys of a literal for struct type "%s" must be names or constant strings.)", p_struct_type.to_string()), key_node);
			continue;
		}

		if (found_keys.has(key)) {
			if (p_dictionary->style == GDScriptParser::DictionaryNode::PYTHON_DICT && key_node->type == GDScriptParser::Node::IDENTIFIER) {
				push_error(vformat(R"(Key "%s" was already used in this dictionary (at line %d).)", key, found_keys[key]->start_line), key_node);
			}
			continue;
		}
		found_keys[key] = key_node;

		const int key_index = p_struct_type.find_struct_key(key);
		if (key_index < 0) {
			push_error(vformat(R"(Key "%s" does not exist in struct type "%s".)", key, p_struct_type.to_string()), key_node);
			continue;
		}

		const GDScriptParser::DataType &expected_type = p_struct_type.struct_key_types[key_index];
		found_values[key] = value_node;
		if (expected_type.infer_struct_key != StringName()) {
			// `value: Infer[key]`: checked once the value for `key` is (whatever their order in the literal).
			infer_keys.push_back(Pair<StringName, GDScriptParser::ExpressionNode *>(key, value_node));
			continue;
		}
		check_struct_literal_value(key, value_node, expected_type, changed_constant_value);
	}

	for (const Pair<StringName, GDScriptParser::ExpressionNode *> &infer_key : infer_keys) {
		const GDScriptParser::DataType &declared_type = p_struct_type.struct_key_types[p_struct_type.find_struct_key(infer_key.first)];
		GDScriptParser::ExpressionNode *const *source_value = found_values.getptr(declared_type.infer_struct_key);
		const GDScriptParser::DataType expected_type = resolve_struct_key_infer_type(p_struct_type, declared_type, source_value != nullptr ? *source_value : nullptr);
		check_struct_literal_value(infer_key.first, infer_key.second, expected_type, changed_constant_value);
	}

	for (int i = 0; i < p_struct_type.struct_keys.size(); i++) {
		if (!p_struct_type.struct_key_optional[i] && !found_keys.has(p_struct_type.struct_keys[i])) {
			push_error(vformat(R"(Missing required key %s for struct type "%s".)", p_struct_type.get_struct_key_text(i), p_struct_type.to_string()), p_dictionary);
		}
	}

	GDScriptParser::DataType struct_type = p_struct_type;
	struct_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	struct_type.is_constant = p_dictionary->type_constraint.is_constant;
	struct_type.is_read_only = false;
	p_dictionary->type_constraint = struct_type;

	if (changed_constant_value && p_dictionary->is_constant) {
		// Keys or values changed, so the folded value is outdated.
		bool is_reduced = false;
		Variant value = make_dictionary_reduced_value(p_dictionary, is_reduced);
		p_dictionary->is_constant = is_reduced;
		p_dictionary->reduced_value = is_reduced ? value : Variant();
	}
}

// Key name of a dictionary literal element, if it can be a struct key (same rules as `update_struct_literal()`).
static bool get_literal_struct_key_name(const GDScriptParser::DictionaryNode *p_dictionary, const GDScriptParser::ExpressionNode *p_key, StringName &r_key) {
	if (p_key == nullptr) {
		return false;
	}
	if (p_dictionary->style == GDScriptParser::DictionaryNode::LUA_TABLE) {
		r_key = p_key->reduced_value.operator StringName();
		return true;
	}
	if (p_key->type == GDScriptParser::Node::IDENTIFIER) {
		r_key = static_cast<const GDScriptParser::IdentifierNode *>(p_key)->name;
		return true;
	}
	if (p_key->is_constant && (p_key->reduced_value.get_type() == Variant::STRING || p_key->reduced_value.get_type() == Variant::STRING_NAME)) {
		r_key = p_key->reduced_value.operator StringName();
		return true;
	}
	return false;
}

// Two inferred types are the same if they match exactly, including container element types and struct keys.
static bool is_same_inferred_type(const GDScriptParser::DataType &p_a, const GDScriptParser::DataType &p_b) {
	return p_a == p_b && p_a.to_string() == p_b.to_string();
}

// Type of a value in a literal passed to `inferType()`. Nested dictionary literals become struct types,
// and array literals whose elements all have the same type become typed arrays.
GDScriptParser::DataType GDScriptAnalyzer::infer_literal_value_type(GDScriptParser::ExpressionNode *p_value) {
	if (p_value == nullptr) {
		return GDScriptParser::DataType::get_variant_type();
	}

	if (p_value->type == GDScriptParser::Node::DICTIONARY) {
		return infer_struct_type_from_literal(static_cast<GDScriptParser::DictionaryNode *>(p_value));
	}

	if (p_value->type == GDScriptParser::Node::ARRAY) {
		GDScriptParser::ArrayNode *array = static_cast<GDScriptParser::ArrayNode *>(p_value);
		GDScriptParser::DataType array_type;
		array_type.kind = GDScriptParser::DataType::BUILTIN;
		array_type.builtin_type = Variant::ARRAY;
		array_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

		GDScriptParser::DataType element_type;
		bool is_uniform = !array->elements.is_empty();
		Vector<GDScriptParser::DataType> element_types;
		for (GDScriptParser::ExpressionNode *element : array->elements) {
			const GDScriptParser::DataType type = infer_literal_value_type(element);
			element_types.push_back(type);
			if (!is_uniform) {
				continue;
			}
			if (element == nullptr || element->type == GDScriptParser::Node::ARRAY || type.is_variant() || !type.is_hard_type()) {
				is_uniform = false; // Nested typed collections are not supported.
			} else if (element_types.size() == 1) {
				element_type = type;
			} else if (!is_same_inferred_type(element_type, type)) {
				is_uniform = false;
			}
		}

		if (is_uniform) {
			array_type.set_container_element_type(0, element_type);
		} else {
			// The array stays untyped, so its dictionary elements won't be updated as struct literals by the parent.
			// Do it here, so that their bare identifier keys are still valid.
			for (uint32_t i = 0; i < array->elements.size(); i++) {
				GDScriptParser::ExpressionNode *element = array->elements[i];
				if (element != nullptr && element->type == GDScriptParser::Node::DICTIONARY && element_types[(int)i].is_struct_type()) {
					update_struct_literal(static_cast<GDScriptParser::DictionaryNode *>(element), element_types[i]);
				}
			}
		}
		return array_type;
	}

	GDScriptParser::DataType type = p_value->type_constraint;
	if (!type.is_set() || type.has_no_type() || !type.is_hard_type() || type.is_variant() || type.is_meta_type || type.is_pseudo_type || (type.kind == GDScriptParser::DataType::BUILTIN && type.builtin_type == Variant::NIL)) {
		return GDScriptParser::DataType::get_variant_type();
	}
	type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	type.is_constant = false;
	type.is_read_only = false;
	type.is_coroutine = false;
	return type;
}

// Struct type with a required key for each element of a dictionary literal, typed after its value.
// Elements whose key can't be a struct key are skipped here and reported by `update_struct_literal()`.
GDScriptParser::DataType GDScriptAnalyzer::infer_struct_type_from_literal(GDScriptParser::DictionaryNode *p_dictionary) {
	GDScriptParser::DataType result;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = Variant::DICTIONARY;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.is_struct = true;

	for (const GDScriptParser::DictionaryNode::Pair &element : p_dictionary->elements) {
		StringName key;
		if (!get_literal_struct_key_name(p_dictionary, element.key, key) || result.find_struct_key(key) >= 0) {
			continue; // Invalid and duplicate keys are reported by `update_struct_literal()`.
		}
		result.add_struct_key(key, infer_literal_value_type(element.value), false);
	}
	return result;
}

// `inferType(value)`: returns `value` unchanged, typed as the struct inferred from the dictionary literal
// (`inferType({ a: 1, b: ["x"] })` is a `Struct[{ a: int, b: Array[String] }]`). A value that already has a struct type keeps it.
// A lambda or function reference is typed as its full signature (`inferType(func(a: int): return 1)` is a `Callable[int][int]`).
GDScriptParser::DataType GDScriptAnalyzer::reduce_infer_type_call(GDScriptParser::CallNode *p_call) {
	GDScriptParser::DataType result;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = Variant::DICTIONARY;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

	if (p_call->arguments.size() != 1) {
		if (p_call->arguments.is_empty()) {
			push_error(R"*(Too few arguments for "inferType()" call. Expected at least 1 but received 0.)*", p_call);
		} else {
			push_error(vformat(R"*(Too many arguments for "inferType()" call. Expected at most 1 but received %d.)*", p_call->arguments.size()), p_call);
		}
		return result;
	}

	GDScriptParser::ExpressionNode *argument = p_call->arguments[0];
	if (argument == nullptr) {
		return result;
	}

	if (argument->type == GDScriptParser::Node::DICTIONARY) {
		GDScriptParser::DictionaryNode *dictionary = static_cast<GDScriptParser::DictionaryNode *>(argument);
		// Validates the literal against the inferred type and turns bare identifier keys into key names.
		update_struct_literal(dictionary, infer_struct_type_from_literal(dictionary));
		result = dictionary->type_constraint;
	} else if (const GDScriptParser::DataType argument_type = get_non_null_type(argument); argument_type.is_struct_type()) {
		// An optional struct key or an optional chain (`inferType(data?.on_hit)`) is typed as its value when it isn't `null`.
		result = argument_type;
	} else if (argument->type == GDScriptParser::Node::LAMBDA || (argument_type.is_typed_callable_type() && argument_type.is_hard_type())) {
		// `inferType(func(a: int): return 1)`: the full signature of the function, `Callable[int][int]`.
		const GDScriptParser::DataType function_type = infer_function_type(argument);
		if (!function_type.is_set()) {
			return result;
		}
		result = function_type;
	} else {
		push_error(vformat(R"*(Cannot infer a type for "inferType()": expected a dictionary literal, a struct value or a function, but got "%s".)*", argument_type.to_string_strict()), argument);
		return result;
	}

	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.is_constant = false;
	result.is_read_only = false;
	return result;
}

// Type of an argument of `mergeObjects()`. A dictionary literal whose keys are all names or constant strings
// is typed as the struct inferred from it (like `inferType()`), any other argument keeps its own type.
GDScriptParser::DataType GDScriptAnalyzer::reduce_object_argument(GDScriptParser::ExpressionNode *p_argument) {
	if (p_argument == nullptr) {
		return GDScriptParser::DataType::get_variant_type();
	}
	if (p_argument->type == GDScriptParser::Node::DICTIONARY) {
		GDScriptParser::DictionaryNode *dictionary = static_cast<GDScriptParser::DictionaryNode *>(p_argument);
		bool has_struct_keys = true;
		for (const GDScriptParser::DictionaryNode::Pair &element : dictionary->elements) {
			StringName key;
			if (!get_literal_struct_key_name(dictionary, element.key, key)) {
				has_struct_keys = false;
				break;
			}
		}
		if (has_struct_keys) {
			update_struct_literal(dictionary, infer_struct_type_from_literal(dictionary));
		}
	}
	return p_argument->type_constraint;
}

// `mergeObjects(defaults, overrides)`: a new dictionary with the keys of both, where values from `overrides` win.
// Both arguments must be structs (or dictionary literals with name keys, typed like with `inferType()`),
// and the result is a struct with the keys of both:
// - A key only in one of them keeps its type and optionality.
// - A key required in `overrides` always comes from it, so it has the type from `overrides`.
// - A key optional in `overrides` may come from either, so both types must match. It's required if `defaults` has it required.
GDScriptParser::DataType GDScriptAnalyzer::reduce_merge_objects_call(GDScriptParser::CallNode *p_call) {
	GDScriptParser::DataType result;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = Variant::DICTIONARY;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;

	if (p_call->arguments.size() != 2) {
		if (p_call->arguments.size() < 2) {
			push_error(vformat(R"*(Too few arguments for "mergeObjects()" call. Expected at least 2 but received %d.)*", p_call->arguments.size()), p_call);
		} else {
			push_error(vformat(R"*(Too many arguments for "mergeObjects()" call. Expected at most 2 but received %d.)*", p_call->arguments.size()), p_call);
		}
		return result;
	}

	GDScriptParser::DataType argument_types[2];
	bool valid_arguments = true;
	for (int i = 0; i < 2; i++) {
		argument_types[i] = reduce_object_argument(p_call->arguments[i]);
		const GDScriptParser::DataType &type = argument_types[i];
		if (!type.is_struct_type()) {
			// Both arguments must be structs, so the keys (and the type of the result) are known.
			String hint;
			if (p_call->arguments[i]->type == GDScriptParser::Node::DICTIONARY) {
				hint = " A dictionary literal is a struct only if all its keys are names or constant strings.";
			} else if (type.kind == GDScriptParser::DataType::BUILTIN && type.builtin_type == Variant::DICTIONARY) {
				hint = R"*( Use a struct type (like "Struct[{ key: Type }]") or "inferType()".)*";
			}
			push_error(vformat(R"*(Invalid argument for "mergeObjects()" function: argument %d should be a struct but is "%s".%s)*", i + 1, type.is_hard_type() ? type.to_string() : String("Variant"), hint), p_call->arguments[i]);
			valid_arguments = false;
			continue;
		}
#ifdef DEBUG_ENABLED
		if (!type.is_hard_type()) {
			// A struct type known from an untyped value: the shape is only checked at runtime.
			mark_node_unsafe(p_call->arguments[i]);
			parser->push_warning(p_call->arguments[i], GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "function", p_call->function_name, type.to_string(), type.to_string_strict());
		}
#endif // DEBUG_ENABLED
	}
	if (!valid_arguments) {
		return result;
	}

	const GDScriptParser::DataType &defaults = argument_types[0];
	const GDScriptParser::DataType &overrides = argument_types[1];

	result.is_struct = true;
	for (int i = 0; i < defaults.struct_keys.size(); i++) {
		GDScriptParser::DataType key_type = defaults.struct_key_types[i];
		key_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		Variant default_value;
		const bool has_default = defaults.get_struct_key_default(i, default_value);
		result.add_struct_key(defaults.struct_keys[i], key_type, defaults.struct_key_optional[i], has_default, default_value, defaults.get_struct_key_value(i));
	}
	for (int i = 0; i < overrides.struct_keys.size(); i++) {
		const StringName &key = overrides.struct_keys[i];
		GDScriptParser::DataType key_type = overrides.struct_key_types[i];
		key_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		const bool optional = overrides.struct_key_optional[i];
		Variant override_default;
		const bool override_has_default = overrides.get_struct_key_default(i, override_default);
		const int existing = result.find_struct_key(key);
		if (existing < 0) {
			result.add_struct_key(key, key_type, optional, override_has_default, override_default);
			continue;
		}
		if (override_has_default && !result.has_struct_key_default(existing)) {
			result.set_struct_key_default(existing, true, override_default); // Used if the key is missing in both.
		}
		if (!optional) {
			result.struct_key_types.write[existing] = key_type;
			result.struct_key_optional.write[existing] = false;
			continue;
		}
		// The value may come from either argument.
		const GDScriptParser::DataType &default_type = result.struct_key_types[existing];
		if (default_type.is_variant() || key_type.is_variant()) {
			result.struct_key_types.write[existing] = GDScriptParser::DataType::get_variant_type();
		} else if (!is_same_inferred_type(default_type, key_type)) {
			push_error(vformat(R"*(Cannot merge key "%s": it is "%s" in the default object but "%s" in the object to merge.)*", key, default_type.to_string(), key_type.to_string()), p_call->arguments[1]);
			result.struct_key_types.write[existing] = GDScriptParser::DataType::get_variant_type();
		}
	}
	return result;
}

// Path used by `load_file()`: relative paths are prefixed with "res://", like with `load()`. Empty if `p_path` is empty.
static String get_load_file_path(const String &p_path) {
	if (p_path.is_empty()) {
		return String();
	}
	return (p_path.is_relative_path() ? "res://" + p_path : p_path).simplify_path();
}

// `load_file(path)`: loads the resource at runtime, exactly like `load()`. If `path` is a constant string, the file must exist
// (reported in the editor before running, like with `preload()`), and the call is typed like `preload()` would be:
// with the class of the resource (`PackedScene`, `Texture2D`, ...), its script class, or as the script class itself for scripts.
// Nothing is loaded during analysis: the type is read from the file.
// Relative paths are prefixed with "res://", like with `load()`. A non-constant path is only checked at runtime.
GDScriptParser::DataType GDScriptAnalyzer::reduce_load_file_call(GDScriptParser::CallNode *p_call, const GDScriptParser::DataType &p_default_type) {
	if (p_call->arguments.size() != 1 || p_call->arguments[0] == nullptr) {
		return p_default_type; // Argument count already reported.
	}
	GDScriptParser::ExpressionNode *path_node = p_call->arguments[0];
	if (!path_node->is_constant || (path_node->reduced_value.get_type() != Variant::STRING && path_node->reduced_value.get_type() != Variant::STRING_NAME)) {
		return p_default_type;
	}

	const String path = get_load_file_path(path_node->reduced_value);
	if (path.is_empty()) {
		push_error(R"*(Invalid argument for "load_file()" function: the path is empty.)*", path_node);
		return p_default_type;
	}

	if (!ResourceLoader::exists(path)) {
		Ref<FileAccess> file_check = FileAccess::create(FileAccess::ACCESS_RESOURCES);
		if (file_check->file_exists(path)) {
			push_error(vformat(R"(File "%s" has no resource loaders (unrecognized file extension).)", path), path_node);
		} else {
			push_error(vformat(R"(File "%s" does not exist.)", path), path_node);
		}
		return p_default_type;
	}

	// The resource is only loaded at runtime (like `load()`): loading it here would also load its dependencies
	// (like the scripts used by a scene), which can be the script being analyzed or not loadable yet.
	// Its type is read from the file instead, giving the same type `preload()` would.
	const String res_type = ResourceLoader::get_resource_type(path);
	if (res_type == "GDScript") {
		// Typed as the script class, like `preload()`. The script is only parsed (shallow), not loaded.
		Error err = OK;
		Ref<GDScript> script = get_depended_shallow_script(path, err);
		if (err != OK || script.is_null()) {
			return p_default_type; // Errors in that script are reported there (and at runtime).
		}
		GDScriptParser::DataType result = type_from_variant(script, p_call);
		ensure_cached_external_parser_for_class(result.class_type, nullptr, "Trying to resolve load_file", p_call);
		result.is_constant = false; // Loaded at runtime.
		result.is_read_only = false;
		return result;
	}

	// A resource with a custom script class (`class_name MyResource extends Resource`) is typed as that class.
	const String script_class = ResourceLoader::get_resource_script_class(path);
	if (!script_class.is_empty() && ScriptServer::is_global_class(script_class)) {
		GDScriptParser::DataType result = type_from_metatype(make_global_class_meta_type(script_class, p_call));
		if (result.is_set() && result.kind != GDScriptParser::DataType::VARIANT) {
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.is_constant = false;
			result.is_read_only = false;
			return result;
		}
	}

	if (!res_type.is_empty() && ClassDB::class_exists(res_type) && ClassDB::is_parent_class(res_type, Resource::get_class_static())) {
		GDScriptParser::DataType result;
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		result.kind = GDScriptParser::DataType::NATIVE;
		result.builtin_type = Variant::OBJECT;
		result.native_type = res_type;
		return result;
	}
	return p_default_type;
}

// `load_file(path)` where a constant is required (`const SHADER = load_file("res://shader.gdshader")`): the resource
// is loaded when the script is analyzed, like with `preload()`, so the constant has its value. Elsewhere it's only
// loaded at runtime (see `reduce_load_file_call()`).
Variant GDScriptAnalyzer::make_load_file_reduced_value(GDScriptParser::CallNode *p_call, bool &r_is_reduced) {
	if (p_call->arguments.size() != 1 || p_call->arguments[0] == nullptr) {
		r_is_reduced = true; // Argument count already reported.
		return Variant();
	}
	const GDScriptParser::ExpressionNode *path_node = p_call->arguments[0];
	if (!path_node->is_constant || (path_node->reduced_value.get_type() != Variant::STRING && path_node->reduced_value.get_type() != Variant::STRING_NAME)) {
		return Variant(); // Not a constant expression.
	}
	const String path = get_load_file_path(path_node->reduced_value);
	if (path.is_empty() || !ResourceLoader::exists(path)) {
		r_is_reduced = true; // Already reported by `reduce_load_file_call()`.
		return Variant();
	}

	// Same as `preload()`. GDScript files are loaded separately to permit cyclic references,
	// as `ResourceLoader::load()` detects and rejects those.
	Ref<Resource> resource;
	const String res_type = ResourceLoader::get_resource_type(path);
	if (res_type == "GDScript") {
		Error err = OK;
		Ref<GDScript> script = get_depended_shallow_script(path, err);
		if (err == OK) {
			resource = script;
		}
	} else {
		Error err = OK;
		resource = ResourceLoader::load(path, res_type, ResourceFormatLoader::CACHE_MODE_REUSE, &err);
		if (err == ERR_BUSY) {
			resource = ResourceLoader::ensure_resource_ref_override_for_outer_load(path, res_type);
		}
	}
	if (resource.is_null()) {
		push_error(vformat(R"(Could not load resource file "%s" for a constant.)", path), path_node);
	}
	r_is_reduced = true;
	return resource;
}

// Whether `p_expression` has its type for sure, or `null`: a hard type, or a struct key read (`a.b`, `a?.b`, `a["b"]`) whose
// base is too. A key read is only weak because of `null` (a missing optional key, or a `null` link in an optional chain),
// so `parseOptional()` can use the declared type of the key it reads.
bool GDScriptAnalyzer::is_struct_read_only_nullable(const GDScriptParser::ExpressionNode *p_expression) {
	if (p_expression == nullptr) {
		return false;
	}
	if (p_expression->type_constraint.is_hard_type() || p_expression->optional_chain_type_source != GDScriptParser::DataType::UNDETECTED) {
		return true;
	}
	if (get_struct_key_index(p_expression) < 0) {
		return false;
	}
	return is_struct_read_only_nullable(static_cast<const GDScriptParser::SubscriptNode *>(p_expression)->base);
}

// The type of `p_expression` when it isn't `null`. Some reads have a weak type only because they can give `null`:
// - An optional struct key (`data.key` with `key?: int`), also through optional keys and optional chains
//   (`data.payload?.id` with `payload?: Struct[...]`): the declared key type (see `is_struct_read_only_nullable()`).
// - An optional chain (`dict?.[key]` with `dict: Dictionary[int, int]`, `node?.get_child_count()`): the type it had
//   before being made weak (see `weaken_optional_chain_type()`).
// For those, returns that type as a hard type and sets `r_can_be_null`. Otherwise, returns the type of `p_expression` as is.
GDScriptParser::DataType GDScriptAnalyzer::get_non_null_type(const GDScriptParser::ExpressionNode *p_expression, bool *r_can_be_null) {
	if (r_can_be_null) {
		*r_can_be_null = false;
	}
	GDScriptParser::DataType type = p_expression->type_constraint;
	if (type.is_meta_type) {
		return type;
	}

	const int key_index = get_struct_key_index(p_expression);
	if (key_index >= 0) {
		const GDScriptParser::ExpressionNode *base = static_cast<const GDScriptParser::SubscriptNode *>(p_expression)->base;
		const GDScriptParser::DataType &struct_type = base->type_constraint;
		const bool can_be_null = struct_type.struct_key_optional[key_index] || !type.is_hard_type();
		if (can_be_null && is_struct_read_only_nullable(base)) {
			if (r_can_be_null) {
				*r_can_be_null = true;
			}
			type = struct_type.struct_key_types[key_index];
			type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			return type;
		}
	}

	if (p_expression->optional_chain_type_source != GDScriptParser::DataType::UNDETECTED && !type.is_hard_type()) {
		if (r_can_be_null) {
			*r_can_be_null = true;
		}
		type.type_source = p_expression->optional_chain_type_source;
	}
	return type;
}

// A `load_file()` call (the global function, not a method with the same name).
bool GDScriptAnalyzer::is_load_file_call(const GDScriptParser::CallNode *p_call) {
	return p_call != nullptr && !p_call->is_super && p_call->callee != nullptr && p_call->callee->type == GDScriptParser::Node::IDENTIFIER && p_call->function_name == SNAME("load_file") && GDScriptUtilityFunctions::function_exists(p_call->function_name);
}

// `parseOptional(value, default_value)`: `value if value != null else default_value`.
// The type of `value` decides the type of the call, and `default_value` must have that same type:
// - It must be assignable to it without a conversion (a subtype is fine, `int` for a `float` isn't),
//   except for constants that convert without loss (`2` for a `float` becomes `2.0`, a string for a `List` type).
// - `null` is only allowed if `value` is an object.
// - If `value` is untyped (or `Variant`), there's nothing to check and the call is untyped too.
// - If `value` reads an optional struct key (`data.key` with `key?: int`), its declared type is used:
//   reading it alone gives a weak type since a missing key is `null`, but that's the case `default_value` covers,
//   so the call has the key's type as a hard type (`var count := parseOptional(data.count, 0)` is an `int`).
//   Same through optional keys and optional chains (`parseOptional(data.payload?.id, 0)` with `payload?: Struct[...]`):
//   any missing link gives `null` too (see `is_struct_read_only_nullable()`).
// - Same for any other optional chain (`parseOptional(counts?.[id], 0)` with `counts: Dictionary[int, int]` is an `int`):
//   its type is only weak because the chain can give `null` (see `get_non_null_type()`).
// With two constants, the call is evaluated during analysis.
GDScriptParser::DataType GDScriptAnalyzer::reduce_parse_optional_call(GDScriptParser::CallNode *p_call) {
	static const StringName function_name = SNAME("parseOptional");

	if (p_call->arguments.size() != 2) {
		if (p_call->arguments.size() < 2) {
			push_error(vformat(R"*(Too few arguments for "%s()" call. Expected at least 2 but received %d.)*", function_name, p_call->arguments.size()), p_call);
		} else {
			push_error(vformat(R"*(Too many arguments for "%s()" call. Expected at most 2 but received %d.)*", function_name, p_call->arguments.size()), p_call->arguments[2]);
		}
		return GDScriptParser::DataType::get_variant_type();
	}

	GDScriptParser::ExpressionNode *value = p_call->arguments[0];
	GDScriptParser::ExpressionNode *default_value = p_call->arguments[1];
	if (value == nullptr || default_value == nullptr) {
		return GDScriptParser::DataType::get_variant_type();
	}

	if (value->type_constraint.is_meta_type) {
		push_error(vformat(R"*(Invalid argument for "%s()" function: argument 1 should be a value but is the type "%s".)*", function_name, value->type_constraint.to_string()), value);
		return GDScriptParser::DataType::get_variant_type();
	}

	// An optional struct key or an optional chain: use the type it has when it isn't `null` instead of the weak read type,
	// since `null` is the case `default_value` covers.
	bool value_is_optional_key = false;
	GDScriptParser::DataType value_type = get_non_null_type(value, &value_is_optional_key);

	const bool value_is_null = value->is_constant && value->reduced_value.get_type() == Variant::NIL;
	const bool value_is_object = value_type.kind == GDScriptParser::DataType::NATIVE || value_type.kind == GDScriptParser::DataType::SCRIPT || value_type.kind == GDScriptParser::DataType::CLASS || (value_type.kind == GDScriptParser::DataType::BUILTIN && value_type.builtin_type == Variant::OBJECT);
	GDScriptParser::DataType result = value_type;

	if (value_is_null) {
		// `parseOptional(null, x)` is always `x`.
		result = default_value->type_constraint;
	} else if (value_type.is_set() && value_type.is_hard_type() && !value_type.is_variant()) {
		// Literals are typed from the first argument, like in an assignment (`parseOptional(ids, [])` with `ids: Array[int]`).
		update_literal_for_expected_type(default_value, value_type);
		const GDScriptParser::DataType &initial_default_type = default_value->type_constraint;
		if (default_value->is_constant && (value_type.is_value_list_type() || (value_type.kind == GDScriptParser::DataType::BUILTIN && value_type.builtin_type == Variant::FLOAT && initial_default_type.kind == GDScriptParser::DataType::BUILTIN && initial_default_type.builtin_type == Variant::INT))) {
			update_const_expression_builtin_type(default_value, value_type, "pass");
		}
		const GDScriptParser::DataType default_type = default_value->type_constraint;
		const bool default_is_null = default_value->is_constant && default_value->reduced_value.get_type() == Variant::NIL;

		if (default_is_null) {
			if (!value_is_object) {
				push_error(vformat(R"*(Invalid argument for "%s()" function: argument 2 cannot be "null" because argument 1 is "%s". It must be of the same type.)*", function_name, value_type.to_string()), default_value);
			}
		} else if (!default_type.is_set() || !default_type.is_hard_type() || default_type.is_variant()) {
#ifdef DEBUG_ENABLED
			// Can't be checked statically, so this is unsafe.
			mark_node_unsafe(default_value);
			parser->push_warning(default_value, GDScriptWarning::UNSAFE_CALL_ARGUMENT, "2", "function", function_name, value_type.to_string(), default_type.to_string_strict());
#endif // DEBUG_ENABLED
			if (value_is_object || value_is_optional_key) {
				// An object or a missing optional key can be `null`, so the result may be the unchecked default value:
				// keep the type for completion, but not as a hard type (assigning it is checked at runtime).
				result.type_source = GDScriptParser::DataType::INFERRED;
			}
		} else if (!is_type_compatible(value_type, default_type, false, default_value)) {
			String struct_reason;
			if (is_struct_mismatch(value_type, default_type)) {
				is_struct_compatible(value_type, default_type, &struct_reason);
				struct_reason = " " + struct_reason;
			}
			push_error(vformat(R"*(Invalid argument for "%s()" function: argument 2 should be "%s" (the type of argument 1) but is "%s".%s)*", function_name, value_type.to_string(), default_type.to_string(), struct_reason), default_value);
		} else if (is_struct_assignment_unsafe(value_type, default_type)) {
			// The struct shape is validated at runtime.
			mark_node_unsafe(default_value);
		}
	}

	if (!result.is_set()) {
		result = GDScriptParser::DataType::get_variant_type();
	}
	result.is_constant = false;
	result.is_read_only = false;

	if (value->is_constant && default_value->is_constant) {
		bool valid = false;
		Variant is_not_null;
		Variant::evaluate(Variant::OP_NOT_EQUAL, value->reduced_value, Variant(), is_not_null, valid);
		p_call->is_constant = true;
		p_call->reduced_value = (!valid || is_not_null.booleanize()) ? value->reduced_value : default_value->reduced_value;
	}
	return result;
}

// `Callable[int, Infer[arg1]]` (or a function with `b: Infer[a]`): makes `r_type` (an argument type) a `Variant` that each
// `call()` types from the argument passed at `p_index` (see `apply_infer_parameter_types()`). Shown as `Infer[arg<p_index + 1>]`.
void GDScriptAnalyzer::set_callable_arg_infer(GDScriptParser::DataType &r_type, int p_index) {
	r_type = GDScriptParser::DataType::get_variant_type();
	r_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	r_type.infer_parameter_index = p_index;
	r_type.infer_parameter_name = vformat("arg%d", p_index + 1);
}

// The argument type of a function parameter declared with `Infer` (`b: Infer[a]`, `b: Array[Infer[a]]`, `value: Infer[Foo[key]]`) in
// the signature of the function as a callable (`inferType(func(a, b: Infer[a]): ...)` is a `Callable[Variant, Infer[arg1]]`): each
// `call()` types it from the arguments, like a call to the function (see `apply_infer_parameter_types()`).
void GDScriptAnalyzer::set_callable_arg_infer_from_parameter(GDScriptParser::DataType &r_type, const GDScriptParser::ParameterNode *p_parameter) {
	if (p_parameter->infer_parameter_index >= 0) {
		set_callable_arg_infer(r_type, p_parameter->infer_parameter_index);
		return;
	}
	if (!p_parameter->infer_element_parameter_indices.is_empty()) {
		r_type = p_parameter->infer_call_site_type; // With the declared element types (see `ParameterNode::infer_call_site_type`).
		r_type.is_constant = false;
		r_type.is_read_only = false;
		r_type.infer_element_parameter_indices = p_parameter->infer_element_parameter_indices;
	}
	if (p_parameter->infer_template != nullptr) {
		r_type.infer_template_parameter = p_parameter; // Resolved again with the arguments of each call.
	}
}

// Type of the argument at `p_index` of a typed callable, with `Infer[argN]` replaced by the type of the argument it refers to
// (itself possibly `Infer[...]`, followed to the first argument that isn't).
const GDScriptParser::DataType &GDScriptAnalyzer::get_callable_arg_type(const GDScriptParser::DataType &p_callable, int p_index) {
	int index = p_index;
	while (p_callable.callable_arg_types[index].is_infer_return_type() && p_callable.callable_arg_types[index].infer_parameter_index < index) {
		index = p_callable.callable_arg_types[index].infer_parameter_index;
	}
	return p_callable.callable_arg_types[index];
}

// Structural typing: `p_source` can be used as `p_target` if it has every required key of `p_target`
// with compatible types. Extra keys in `p_source` are allowed, unless `p_target` is exact.
// Typed callables (`Callable[int, String]`).
// A callable value is compatible with a typed callable when it can be called with the arguments the typed callable allows:
// it must accept every declared argument (and the declared argument types), and must not require more arguments
// than the ones that can't be omitted.
bool GDScriptAnalyzer::is_callable_signature_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, String *r_reason) {
	if (p_target.is_bound_callable && !p_source.is_bound_callable) {
		// `BoundCallable` only holds the result of `bind_strict()` (all its arguments are bound).
		if (r_reason) {
			*r_reason = R"*(Only the result of "bind_strict()" can be a "BoundCallable".)*";
		}
		return false;
	}
	const int target_count = p_target.callable_arg_types.size();
	const int target_min_count = p_target.get_callable_required_arg_count();
	const int source_count = p_source.callable_arg_types.size();
	const int source_required_count = p_source.get_callable_required_arg_count();

	if (source_required_count > target_min_count) {
		if (r_reason) {
			*r_reason = vformat(R"(The function requires %d argument(s), but "%s" can be called with only %d.)", source_required_count, p_target.to_string(), target_min_count);
			if (p_target.callable_default_arg_count > 0) {
				*r_reason += vformat(R"( The last %d argument(s) are optional, since they have default values.)", p_target.callable_default_arg_count);
			}
		}
		return false;
	}
	if (!p_source.callable_is_vararg && (source_count < target_count || p_target.callable_is_vararg)) {
		if (r_reason) {
			if (p_target.callable_is_vararg) {
				*r_reason = vformat(R"(The function accepts at most %d argument(s), but "%s" can be called with any number of arguments.)", source_count, p_target.to_string());
			} else {
				*r_reason = vformat(R"(The function accepts at most %d argument(s), but "%s" is called with %d.)", source_count, p_target.to_string(), target_count);
			}
		}
		return false;
	}

	const int checked_count = MIN(target_count, source_count);
	for (int i = 0; i < checked_count; i++) {
		// `Callable[int, Infer[arg1]]`: the argument has the type of the argument it refers to.
		const GDScriptParser::DataType &target_argument = get_callable_arg_type(p_target, i);
		const GDScriptParser::DataType &source_parameter = p_source.callable_arg_types[i];
		if (!target_argument.is_set() || !source_parameter.is_set() || !target_argument.is_hard_type() || !source_parameter.is_hard_type() || target_argument.is_variant() || source_parameter.is_variant()) {
			continue; // Untyped on either side: checked at runtime.
		}
		// Parameters are contravariant: the function parameter must accept the declared argument type.
		if (!check_type_compatibility(source_parameter, target_argument, true)) {
			if (r_reason) {
				*r_reason = vformat(R"(Parameter %d of the function is "%s", which cannot receive "%s".)", i + 1, source_parameter.to_string(), target_argument.to_string());
			}
			return false;
		}
	}

	return is_callable_return_compatible(p_target, p_source, r_reason);
}

static bool is_void_datatype(const GDScriptParser::DataType &p_type) {
	return p_type.is_hard_type() && p_type.kind == GDScriptParser::DataType::BUILTIN && p_type.builtin_type == Variant::NIL;
}

// Return type of typed callables (`Callable[int][bool]`). Return types are covariant: the function must return the declared type
// (or a subtype). A `void` return type accepts any function, since the returned value is never used.
// A function without a return type is an error, since `call()` is typed as the declared return type.
// A `Variant` return type (or an unknown one, like from `Callable[int]`) is accepted, but unsafe (see `is_callable_return_unsafe()`).
bool GDScriptAnalyzer::is_callable_return_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, String *r_reason) {
	if (!p_target.has_typed_callable_return_type() || is_void_datatype(p_target.get_callable_return_type())) {
		return true;
	}
	const GDScriptParser::DataType target_return = p_target.get_callable_return_type();
	const String target_return_name = target_return.to_string();
	const GDScriptParser::DataType source_return = p_source.get_callable_return_type();
	if (!source_return.is_set() || !source_return.is_hard_type()) {
		if (r_reason) {
			*r_reason = vformat(R"(The function has no return type, but "%s" must return "%s". Add "-> %s" to the function.)", p_target.to_string(), target_return_name, target_return_name);
		}
		return false;
	}
	if (source_return.is_variant()) {
		return true; // Checked at runtime.
	}
	if (is_void_datatype(source_return)) {
		if (r_reason) {
			*r_reason = vformat(R"(The function returns "void", but "%s" must return "%s".)", p_target.to_string(), target_return_name);
		}
		return false;
	}
	if (!check_type_compatibility(target_return, source_return, true)) {
		if (r_reason) {
			*r_reason = vformat(R"(The function returns "%s", but "%s" must return "%s".)", source_return.to_string(), p_target.to_string(), target_return_name);
		}
		return false;
	}
	return true;
}

// A callable whose return type is `Variant` or unknown, assigned to a typed callable with a return type: what `call()` returns
// can't be checked statically (it's checked at runtime when `call()` returns).
bool GDScriptAnalyzer::is_callable_return_unsafe(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source) {
	if (!p_target.is_typed_callable_type() || !p_target.has_typed_callable_return_type() || is_void_datatype(p_target.get_callable_return_type())) {
		return false;
	}
	return !p_source.is_typed_callable_type() || p_source.get_callable_return_type().is_variant();
}

// `call()` (or `callv()`) on a hard typed callable with a return type (`Callable[int][bool]`): the call is typed as the return type.
bool GDScriptAnalyzer::is_typed_callable_return_call(const GDScriptParser::CallNode *p_call) {
	if (p_call == nullptr || p_call->is_super || p_call->callee == nullptr || p_call->callee->type != GDScriptParser::Node::SUBSCRIPT) {
		return false;
	}
	if (p_call->function_name != SNAME("call") && p_call->function_name != SNAME("callv")) {
		return false;
	}
	const GDScriptParser::SubscriptNode *subscript = static_cast<const GDScriptParser::SubscriptNode *>(p_call->callee);
	if (!subscript->is_attribute || subscript->base == nullptr) {
		return false;
	}
	if (subscript->base->type == GDScriptParser::Node::LAMBDA) {
		// `(func() -> int: ...).call()`: keep the untyped result, like a direct function reference.
		return false;
	}
	const GDScriptParser::DataType &base_type = subscript->base->type_constraint;
	if (base_type.method_info.name != StringName()) {
		// A direct function reference (`foo.call()`, `self.foo.call()`, `print.call()`). Its signature is only used to check assignments to typed callables:
		// the result stays untyped, as in `Callable.call()`, so the result of a `void` function can still be read (`null`) and coroutines can be awaited.
		return false;
	}
	return base_type.is_typed_callable_type() && base_type.is_hard_type() && base_type.has_typed_callable_return_type();
}

void GDScriptAnalyzer::set_callable_signature_from_function(GDScriptParser::DataType &r_type, const GDScriptParser::FunctionNode *p_function) {
	r_type.clear_callable_signature();
	if (p_function == nullptr) {
		return;
	}
	r_type.is_typed_callable = true;
	for (const GDScriptParser::ParameterNode *parameter : p_function->parameters) {
		GDScriptParser::DataType parameter_type = parameter->type_constraint;
		parameter_type.is_constant = false;
		parameter_type.is_read_only = false;
		set_callable_arg_infer_from_parameter(parameter_type, parameter);
		r_type.callable_arg_types.push_back(parameter_type);
		if (parameter->initializer != nullptr) {
			r_type.callable_default_arg_count++;
		}
	}
	r_type.callable_is_vararg = p_function->is_vararg();
	// A function without a return type has a non-hard `Variant` return type, which is kept as "unknown".
	GDScriptParser::DataType return_type = p_function->return_type_constraint;
	return_type.is_constant = false;
	return_type.is_read_only = false;
	return_type.is_coroutine = false;
	r_type.set_callable_return_type(return_type);
}

void GDScriptAnalyzer::set_callable_signature_from_method_info(GDScriptParser::DataType &r_type, const MethodInfo &p_info, const GDScriptParser::Node *p_source) const {
	r_type.clear_callable_signature();
	r_type.is_typed_callable = true;
	for (const PropertyInfo &argument : p_info.arguments) {
		r_type.callable_arg_types.push_back(type_from_property(argument, true, p_source));
	}
	r_type.callable_default_arg_count = MIN(p_info.default_arguments.size(), r_type.callable_arg_types.size());
	r_type.callable_is_vararg = (p_info.flags & METHOD_FLAG_VARARG) != 0;
	r_type.set_callable_return_type(type_from_property(p_info.return_val, false, p_source));
}

bool GDScriptAnalyzer::is_value_list_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, String *r_reason) {
	for (const Variant &value : p_source.value_list_values) {
		if (!p_target.has_value_list_value(value)) {
			if (r_reason) {
				*r_reason = vformat(R"(Value %s is not one of: %s.)", value.get_construct_string(), p_target.get_value_list_text());
			}
			return false;
		}
	}
	return true;
}

bool GDScriptAnalyzer::is_struct_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, String *r_reason) {
	if (p_target.is_typed_callable_type() && p_source.is_typed_callable_type()) {
		return is_callable_signature_compatible(p_target, p_source, r_reason);
	}
	if (p_target.is_value_list_type()) {
		if (p_source.is_value_list_type()) {
			return is_value_list_compatible(p_target, p_source, r_reason);
		}
		if (r_reason) {
			*r_reason = vformat(R"(Expected one of: %s.)", p_target.get_value_list_text());
		}
		return false;
	}
	for (int i = 0; i < p_target.struct_keys.size(); i++) {
		const StringName &key = p_target.struct_keys[i];
		const bool target_optional = p_target.struct_key_optional[i];
		const int source_index = p_source.find_struct_key_value(p_target.get_struct_key_value(i));
		if (source_index < 0) {
			if (!target_optional) {
				if (r_reason) {
					*r_reason = vformat(R"(Key "%s" is required but missing.)", key);
				}
				return false;
			}
			continue;
		}
		if (!target_optional && p_source.struct_key_optional[source_index]) {
			if (r_reason) {
				*r_reason = vformat(R"(Key "%s" is required but optional in the source type.)", key);
			}
			return false;
		}
		const GDScriptParser::DataType &target_type = p_target.struct_key_types[i];
		const GDScriptParser::DataType &source_type = p_source.struct_key_types[source_index];
		if (!check_type_compatibility(target_type, source_type, true)) {
			if (r_reason) {
				*r_reason = vformat(R"(Key "%s" is "%s" but should be "%s".)", key, source_type.to_string(), target_type.to_string());
			}
			return false;
		}
	}
	if (p_target.struct_is_exact) {
		for (int i = 0; i < p_source.struct_keys.size(); i++) {
			if (p_target.find_struct_key_value(p_source.get_struct_key_value(i)) < 0) {
				if (r_reason) {
					*r_reason = vformat(R"(Key "%s" does not exist in the target type.)", p_source.struct_keys[i]);
				}
				return false;
			}
		}
	}
	return true;
}

// A non-struct dictionary (or a struct-typed container element vs untyped one) assigned to a struct must be checked at runtime.
bool GDScriptAnalyzer::is_struct_assignment_unsafe(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source) {
	if (p_target.is_struct_type() && !p_source.is_struct_type()) {
		return true;
	}
	for (int i = 0; i < p_target.container_element_types.size(); i++) {
		if (p_target.container_element_types[i].is_struct_type() && !(i < p_source.container_element_types.size() && p_source.container_element_types[i].is_struct_type())) {
			return true;
		}
	}
	return false;
}

// Two struct types (or two callable signatures, or two `List` types) that are not compatible must not be treated
// as a "maybe compatible" downcast. `is_struct_compatible()` gives the reason for all of them.
bool GDScriptAnalyzer::is_struct_mismatch(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source) {
	if (p_target.is_value_list_type() && (p_source.is_value_list_type() || (p_source.is_set() && p_source.kind != GDScriptParser::DataType::VARIANT && !p_target.can_value_list_have_type(p_source)))) {
		// `List[...]`: another list with other values, or a type that none of the values has.
		return true;
	}
	return (p_target.is_struct_type() && p_source.is_struct_type()) || (p_target.is_typed_callable_type() && p_source.is_typed_callable_type());
}

// Default value of a struct key (`key = value` or `key: Type = value`). It must be a constant expression.
// Without a type, the key is typed as the value (a dictionary literal with name keys is typed as a struct, like with `inferType()`).
// With a type, the value must be compatible with it (a constant `int` for a `float` is converted).
// Sets `r_type` if it was inferred. Returns `false` (after reporting an error) if the default value can't be used.
bool GDScriptAnalyzer::resolve_struct_key_default(const GDScriptParser::TypeNode::StructField &p_field, GDScriptParser::DataType &r_type, Variant &r_default) {
	GDScriptParser::ExpressionNode *expression = p_field.default_value;
	reduce_expression(expression);

	if (r_type.is_set()) {
		update_literal_for_expected_type(expression, r_type);
	} else if (expression->type == GDScriptParser::Node::DICTIONARY) {
		reduce_object_argument(expression); // `key = { x = 0, y = 0 }`: a struct, if the keys are names.
	}

	if (!expression->is_constant) {
		// Array and dictionary literals (`key: Other = {}`, `key: Other = { a = 1 }`, `tags: Array[String] = []`) are
		// never marked constant when reduced, so fold them here, like the initializer of a `const`.
		bool is_reduced = false;
		constant_required_depth++;
		const Variant value = make_expression_reduced_value(expression, is_reduced);
		constant_required_depth--;
		if (!is_reduced) {
			push_error(vformat(R"(The default value of struct key "%s" must be a constant expression.)", p_field.name), expression);
			return false;
		}
		expression->is_constant = true;
		expression->reduced_value = value;
	}

	GDScriptParser::DataType value_type = expression->type_constraint;
	if (!r_type.is_set()) {
		if (!value_type.is_set() || value_type.is_variant() || (value_type.kind == GDScriptParser::DataType::BUILTIN && value_type.builtin_type == Variant::NIL)) {
			push_error(vformat(R"(Cannot infer the type of struct key "%s" from its default value. Add a type: "%s: Type = ...".)", p_field.name, p_field.name), expression);
			return false;
		}
		r_type = value_type;
	} else if (!r_type.is_variant()) {
		const bool is_null = expression->reduced_value.get_type() == Variant::NIL;
		const bool type_is_object = r_type.kind == GDScriptParser::DataType::NATIVE || r_type.kind == GDScriptParser::DataType::SCRIPT || r_type.kind == GDScriptParser::DataType::CLASS;
		if (is_null ? !type_is_object : !is_type_compatible(r_type, value_type, true, expression)) {
			push_error(vformat(R"(Cannot use a value of type "%s" as the default value of struct key "%s" of type "%s".)", is_null ? String("null") : value_type.to_string(), p_field.name, r_type.to_string()), expression);
			return false;
		}
		if (!is_null) {
			update_const_expression_builtin_type(expression, r_type, "use"); // `2` becomes `2.0` for a `float`.
		}
	}

	r_default = expression->reduced_value;
	return true;
}

// Type of `value.key` when reading a struct key. Optional keys give `null` when missing, so unless the declared type
// can hold `null` (objects, `Variant`) or the key has a default value, the result is a "weak" type: still known for
// completion and key checks, but checked at runtime when assigned to a typed variable.
GDScriptParser::DataType GDScriptAnalyzer::get_struct_key_read_type(const GDScriptParser::DataType &p_struct_type, int p_key_index) {
	GDScriptParser::DataType result = p_struct_type.struct_key_types[p_key_index];
	bool is_hard = p_struct_type.is_hard_type();
	if (p_struct_type.struct_key_optional[p_key_index] && !p_struct_type.has_struct_key_default(p_key_index)) {
		const bool is_nullable = result.kind == GDScriptParser::DataType::VARIANT || result.kind == GDScriptParser::DataType::NATIVE || result.kind == GDScriptParser::DataType::SCRIPT || result.kind == GDScriptParser::DataType::CLASS;
		is_hard = is_hard && is_nullable;
	}
	result.type_source = is_hard ? GDScriptParser::DataType::ANNOTATED_EXPLICIT : GDScriptParser::DataType::INFERRED;
	result.is_constant = false;
	result.is_read_only = false;
	return result;
}

// If `p_expression` is a struct key access (`value.key` or `value["key"]`), returns the key index in the struct type, or -1.
int GDScriptAnalyzer::get_struct_key_index(const GDScriptParser::ExpressionNode *p_expression) {
	if (p_expression == nullptr || p_expression->type != GDScriptParser::Node::SUBSCRIPT) {
		return -1;
	}
	const GDScriptParser::SubscriptNode *subscript = static_cast<const GDScriptParser::SubscriptNode *>(p_expression);
	if (subscript->base == nullptr || !subscript->base->type_constraint.is_struct_type()) {
		return -1;
	}
	if (subscript->is_attribute) {
		return subscript->attribute ? subscript->base->type_constraint.find_struct_key(subscript->attribute->name) : -1;
	}
	if (subscript->index && subscript->index->is_constant && (subscript->index->reduced_value.get_type() == Variant::STRING || subscript->index->reduced_value.get_type() == Variant::STRING_NAME)) {
		return subscript->base->type_constraint.find_struct_key(subscript->index->reduced_value.operator StringName());
	}
	return -1;
}

void GDScriptAnalyzer::flush_pending_struct_key_errors() {
	for (const KeyValue<GDScriptParser::IdentifierNode *, PendingStructKey> &E : pending_struct_key_errors) {
		for (const GDScriptParser::ParserError &error : E.value.errors) {
			parser->errors.push_back(error);
		}
#ifdef DEBUG_ENABLED
		for (const GDScriptParser::PendingWarning &warning : E.value.warnings) {
			parser->pending_warnings.push_back(warning);
		}
#endif // DEBUG_ENABLED

		// Not used as a key name: the key is an expression after all, so its use of `self` stands.
		for (GDScriptParser::LambdaNode *lambda : E.value.self_lambdas) {
			lambda->use_self = true;
		}
	}
	pending_struct_key_errors.clear();
}

void GDScriptAnalyzer::reduce_assignment(GDScriptParser::AssignmentNode *p_assignment) {
	reduce_expression(p_assignment->assigned_value);

#ifdef DEBUG_ENABLED
	// Increment assignment count for local variables.
	// Before we reduce the assignee because we don't want to warn about not being assigned when performing the assignment.
	if (p_assignment->assignee->type == GDScriptParser::Node::IDENTIFIER) {
		GDScriptParser::IdentifierNode *id = static_cast<GDScriptParser::IdentifierNode *>(p_assignment->assignee);
		if (id->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE && id->variable_source) {
			id->variable_source->assignments++;
			id->variable_source->usages--;
		} else if (id->source == GDScriptParser::IdentifierNode::FUNCTION_PARAMETER && id->parameter_source) {
			id->parameter_source->usages--;
		}
	}
#endif // DEBUG_ENABLED

	reduce_expression(p_assignment->assignee);

#ifdef DEBUG_ENABLED
	{
		bool is_subscript = false;
		GDScriptParser::ExpressionNode *base = p_assignment->assignee;
		while (base && base->type == GDScriptParser::Node::SUBSCRIPT) {
			is_subscript = true;
			base = static_cast<GDScriptParser::SubscriptNode *>(base)->base;
		}
		if (base && base->type == GDScriptParser::Node::IDENTIFIER) {
			GDScriptParser::IdentifierNode *id = static_cast<GDScriptParser::IdentifierNode *>(base);
			if (current_lambda && current_lambda->captures_indices.has(id->name)) {
				bool need_warn = false;
				if (is_subscript) {
					const GDScriptParser::DataType &id_type = id->type_constraint;
					if (id_type.is_hard_type()) {
						switch (id_type.kind) {
							case GDScriptParser::DataType::BUILTIN:
								need_warn = !Variant::is_type_shared(id_type.builtin_type);
								break;
							case GDScriptParser::DataType::ENUM:
								need_warn = true;
								break;
							default:
								break;
						}
					}
				} else {
					need_warn = true;
				}
				if (need_warn) {
					parser->push_warning(p_assignment, GDScriptWarning::CONFUSABLE_CAPTURE_REASSIGNMENT, id->name);
				}
			}
		}
	}

	warn_confusable_temporary_modification(p_assignment);
#endif // DEBUG_ENABLED

	if (p_assignment->assigned_value == nullptr || p_assignment->assignee == nullptr) {
		return;
	}

	GDScriptParser::DataType assignee_type = p_assignment->assignee->type_constraint;
	{
		// Reading an optional struct key may give `null`, but writing to it must still match the declared type.
		const int key_index = get_struct_key_index(p_assignment->assignee);
		if (key_index >= 0) {
			const GDScriptParser::DataType &struct_type = static_cast<GDScriptParser::SubscriptNode *>(p_assignment->assignee)->base->type_constraint;
			assignee_type = struct_type.struct_key_types[key_index];
			assignee_type.type_source = struct_type.is_hard_type() ? GDScriptParser::DataType::ANNOTATED_EXPLICIT : GDScriptParser::DataType::INFERRED;
			assignee_type.is_constant = false;
			assignee_type.is_read_only = false;
		}
	}

	if (assignee_type.is_constant) {
		push_error("Cannot assign a new value to a constant.", p_assignment->assignee);
		return;
	} else if (p_assignment->assignee->type == GDScriptParser::Node::SUBSCRIPT && static_cast<GDScriptParser::SubscriptNode *>(p_assignment->assignee)->base->is_constant) {
		const GDScriptParser::DataType &base_type = static_cast<GDScriptParser::SubscriptNode *>(p_assignment->assignee)->base->type_constraint;
		if (base_type.kind != GDScriptParser::DataType::SCRIPT && base_type.kind != GDScriptParser::DataType::CLASS) { // Static variables.
			push_error("Cannot assign a new value to a constant.", p_assignment->assignee);
			return;
		}
	} else if (assignee_type.is_read_only) {
		push_error("Cannot assign a new value to a read-only property.", p_assignment->assignee);
		return;
	} else if (p_assignment->assignee->type == GDScriptParser::Node::SUBSCRIPT) {
		GDScriptParser::SubscriptNode *sub = static_cast<GDScriptParser::SubscriptNode *>(p_assignment->assignee);
		while (sub) {
			const GDScriptParser::DataType &base_type = sub->base->type_constraint;
			if (base_type.is_hard_type() && base_type.is_read_only) {
				if (base_type.kind == GDScriptParser::DataType::BUILTIN && !Variant::is_type_shared(base_type.builtin_type)) {
					push_error("Cannot assign a new value to a read-only property.", p_assignment->assignee);
					return;
				}
			} else {
				break;
			}
			if (sub->base->type == GDScriptParser::Node::SUBSCRIPT) {
				sub = static_cast<GDScriptParser::SubscriptNode *>(sub->base);
			} else {
				sub = nullptr;
			}
		}
	}

	// Check if assigned value is an array/dictionary literal, so we can make it a typed container too if appropriate.
	if (p_assignment->operation == GDScriptParser::AssignmentNode::OP_NONE) {
		update_literal_for_expected_type(p_assignment->assigned_value, assignee_type);
	}

	if (p_assignment->operation == GDScriptParser::AssignmentNode::OP_NONE && assignee_type.is_hard_type() && p_assignment->assigned_value->is_constant) {
		update_const_expression_builtin_type(p_assignment->assigned_value, assignee_type, "assign");
	}

	GDScriptParser::DataType assigned_value_type = p_assignment->assigned_value->type_constraint;

	bool assignee_is_variant = assignee_type.is_variant() && !assignee_type.is_value_list_type(); // A mixed `List[...]` is checked.
	bool assignee_is_hard = assignee_type.is_hard_type();
	bool assigned_is_variant = assigned_value_type.is_variant();
	bool assigned_is_hard = assigned_value_type.is_hard_type();
	bool compatible = true;
	bool downgrades_assignee = false;
	bool downgrades_assigned = false;
	GDScriptParser::DataType op_type = assigned_value_type;
	if (p_assignment->operation != GDScriptParser::AssignmentNode::OP_NONE && !op_type.is_variant()) {
		op_type = get_operation_type(p_assignment->variant_op, assignee_type, assigned_value_type, compatible, p_assignment->assigned_value);

		if (assignee_is_variant) {
			// variant assignee
			mark_node_unsafe(p_assignment);
		} else if (!compatible) {
			// incompatible hard types and non-variant assignee
			mark_node_unsafe(p_assignment);
			if (assigned_is_variant) {
				// incompatible hard non-variant assignee and hard variant assigned
				p_assignment->use_conversion_assign = true;
			} else {
				// incompatible hard non-variant types
				push_error(vformat(R"(Invalid operands "%s" and "%s" for assignment operator.)", assignee_type.to_string(), assigned_value_type.to_string()), p_assignment);
			}
		} else if (op_type.type_source == GDScriptParser::DataType::UNDETECTED && !assigned_is_variant) {
			// incompatible non-variant types (at least one weak)
			downgrades_assignee = !assignee_is_hard;
			downgrades_assigned = !assigned_is_hard;
		}
	}
	p_assignment->type_constraint = op_type;

	if (assignee_is_variant) {
		if (!assignee_is_hard) {
			// weak variant assignee
			mark_node_unsafe(p_assignment);
		}
	} else {
		if (assignee_is_hard && !assigned_is_hard) {
			// hard non-variant assignee and weak assigned
			mark_node_unsafe(p_assignment);
			p_assignment->use_conversion_assign = true;
			downgrades_assigned = downgrades_assigned || (!assigned_is_variant && !is_type_compatible(assignee_type, op_type, true, p_assignment->assigned_value));
		} else if (compatible) {
			if (op_type.is_variant() && !(op_type.is_value_list_type() && assignee_type.is_value_list_type())) {
				// non-variant assignee and variant result
				mark_node_unsafe(p_assignment);
				if (assignee_is_hard) {
					// hard non-variant assignee and variant result
					p_assignment->use_conversion_assign = true;
				} else {
					// weak non-variant assignee and variant result
					downgrades_assignee = true;
				}
			} else if (!is_type_compatible(assignee_type, op_type, assignee_is_hard, p_assignment->assigned_value)) {
				// non-variant assignee and incompatible result
				mark_node_unsafe(p_assignment);
				if (assignee_is_hard) {
					if (!is_struct_mismatch(assignee_type, op_type) && is_type_compatible(op_type, assignee_type)) {
						// hard non-variant assignee and maybe compatible result
						p_assignment->use_conversion_assign = true;
					} else {
						// hard non-variant assignee and incompatible result
						String struct_reason;
						if (is_struct_mismatch(assignee_type, op_type)) {
							is_struct_compatible(assignee_type, op_type, &struct_reason);
							struct_reason = " " + struct_reason;
						}
						push_error(vformat(R"(Value of type "%s" cannot be assigned to a variable of type "%s".%s)", assigned_value_type.to_string(), assignee_type.to_string(), struct_reason), p_assignment->assigned_value);
					}
				} else {
					// weak non-variant assignee and incompatible result
					downgrades_assignee = true;
				}
			} else if (is_struct_assignment_unsafe(assignee_type, op_type) || (assignee_type.has_container_element_type(0) && !op_type.has_container_element_type(0)) || (assignee_type.has_container_element_type(1) && !op_type.has_container_element_type(1)) || (assignee_type.is_typed_callable_type() && !op_type.is_typed_callable_type()) || is_callable_return_unsafe(assignee_type, op_type)) {
				// Typed assignee and untyped result.
				mark_node_unsafe(p_assignment);
			}
		}
	}

	if (downgrades_assignee) {
		downgrade_node_type_source(p_assignment->assignee);
	}
	if (downgrades_assigned) {
		downgrade_node_type_source(p_assignment->assigned_value);
	}

#ifdef DEBUG_ENABLED
	if (assignee_type.is_hard_type() && assignee_type.builtin_type == Variant::INT && assigned_value_type.builtin_type == Variant::FLOAT) {
		parser->push_warning(p_assignment->assigned_value, GDScriptWarning::NARROWING_CONVERSION);
	}
	// Check for assignment with operation before assignment.
	if (p_assignment->operation != GDScriptParser::AssignmentNode::OP_NONE && p_assignment->assignee->type == GDScriptParser::Node::IDENTIFIER) {
		GDScriptParser::IdentifierNode *id = static_cast<GDScriptParser::IdentifierNode *>(p_assignment->assignee);
		// Use == 1 here because this assignment was already counted in the beginning of the function.
		if (id->source == GDScriptParser::IdentifierNode::LOCAL_VARIABLE && id->variable_source && id->variable_source->assignments == 1) {
			parser->push_warning(p_assignment, GDScriptWarning::UNASSIGNED_VARIABLE_OP_ASSIGN, id->name, Variant::get_operator_name(p_assignment->variant_op));
		}
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::reduce_await(GDScriptParser::AwaitNode *p_await) {
	if (p_await->to_await == nullptr) {
		GDScriptParser::DataType await_type;
		await_type.kind = GDScriptParser::DataType::VARIANT;
		p_await->type_constraint = await_type;
		return;
	}

	if (p_await->to_await->type == GDScriptParser::Node::CALL) {
		reduce_call(static_cast<GDScriptParser::CallNode *>(p_await->to_await), true);
	} else {
		reduce_expression(p_await->to_await);
	}

	GDScriptParser::DataType await_type = p_await->to_await->type_constraint;
	// We cannot infer the type of the result of waiting for a signal.
	if (await_type.is_hard_type() && await_type.kind == GDScriptParser::DataType::BUILTIN && await_type.builtin_type == Variant::SIGNAL) {
		await_type.kind = GDScriptParser::DataType::VARIANT;
		await_type.type_source = GDScriptParser::DataType::UNDETECTED;
	} else if (p_await->to_await->is_constant) {
		p_await->is_constant = p_await->to_await->is_constant;
		p_await->reduced_value = p_await->to_await->reduced_value;
	}
	await_type.is_coroutine = false;
	p_await->type_constraint = await_type;

#ifdef DEBUG_ENABLED
	GDScriptParser::DataType to_await_type = p_await->to_await->type_constraint;
	// The function stored in a typed callable (`Callable[][void]`) may be a coroutine.
	const bool is_typed_callable_call = p_await->to_await->type == GDScriptParser::Node::CALL && is_typed_callable_return_call(static_cast<const GDScriptParser::CallNode *>(p_await->to_await));
	if (!to_await_type.is_coroutine && !to_await_type.is_variant() && to_await_type.builtin_type != Variant::SIGNAL && !is_typed_callable_call) {
		parser->push_warning(p_await, GDScriptWarning::REDUNDANT_AWAIT);
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::reduce_binary_op(GDScriptParser::BinaryOpNode *p_binary_op) {
	reduce_expression(p_binary_op->left_operand);
	reduce_expression(p_binary_op->right_operand);

	GDScriptParser::DataType left_type;
	if (p_binary_op->left_operand) {
		left_type = p_binary_op->left_operand->type_constraint;
	}
	GDScriptParser::DataType right_type;
	if (p_binary_op->right_operand) {
		right_type = p_binary_op->right_operand->type_constraint;
	}

	if (!left_type.is_set() || !right_type.is_set()) {
		return;
	}

#ifdef DEBUG_ENABLED
	if (p_binary_op->variant_op == Variant::OP_DIVIDE &&
			(left_type.builtin_type == Variant::INT ||
					left_type.builtin_type == Variant::VECTOR2I ||
					left_type.builtin_type == Variant::VECTOR3I ||
					left_type.builtin_type == Variant::VECTOR4I) &&
			(right_type.builtin_type == Variant::INT ||
					right_type.builtin_type == left_type.builtin_type)) {
		parser->push_warning(p_binary_op, GDScriptWarning::INTEGER_DIVISION);
	}
#endif // DEBUG_ENABLED

	if (p_binary_op->left_operand->is_constant &&
			p_binary_op->right_operand->is_constant &&
			!p_binary_op->left_operand->reduced_value.is_shared() &&
			!p_binary_op->right_operand->reduced_value.is_shared()) {
		p_binary_op->is_constant = true;
		if (p_binary_op->variant_op < Variant::OP_MAX) {
			bool valid = false;
			Variant::evaluate(p_binary_op->variant_op, p_binary_op->left_operand->reduced_value, p_binary_op->right_operand->reduced_value, p_binary_op->reduced_value, valid);
			if (!valid) {
				if (p_binary_op->reduced_value.get_type() == Variant::STRING) {
					push_error(vformat(R"(%s in operator %s.)", p_binary_op->reduced_value, Variant::get_operator_name(p_binary_op->variant_op)), p_binary_op);
				} else {
					push_error(vformat(R"(Invalid operands to operator %s, %s and %s.)",
									   Variant::get_operator_name(p_binary_op->variant_op),
									   Variant::get_type_name(p_binary_op->left_operand->reduced_value.get_type()),
									   Variant::get_type_name(p_binary_op->right_operand->reduced_value.get_type())),
							p_binary_op);
				}
			}
		} else {
			ERR_PRINT("Parser bug: unknown binary operation.");
		}
		p_binary_op->type_constraint = type_from_variant(p_binary_op->reduced_value, p_binary_op);

		return;
	}

	GDScriptParser::DataType result;

	if ((p_binary_op->variant_op == Variant::OP_EQUAL || p_binary_op->variant_op == Variant::OP_NOT_EQUAL) &&
			((left_type.kind == GDScriptParser::DataType::BUILTIN && left_type.builtin_type == Variant::NIL) || (right_type.kind == GDScriptParser::DataType::BUILTIN && right_type.builtin_type == Variant::NIL))) {
		// "==" and "!=" operators always return a boolean when comparing to null.
		result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::BOOL;
	} else if (p_binary_op->variant_op == Variant::OP_MODULE && left_type.builtin_type == Variant::STRING) {
		// The modulo operator (%) on string acts as formatting and will always return a string.
		result.type_source = left_type.type_source;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::STRING;
	} else if (left_type.is_variant() || right_type.is_variant()) {
		// Cannot infer type because one operand can be anything.
		result.kind = GDScriptParser::DataType::VARIANT;
		mark_node_unsafe(p_binary_op);
	} else if (p_binary_op->variant_op < Variant::OP_MAX) {
		bool valid = false;
		result = get_operation_type(p_binary_op->variant_op, left_type, right_type, valid, p_binary_op);
		if (!valid) {
			push_error(vformat(R"(Invalid operands "%s" and "%s" for "%s" operator.)", left_type.to_string(), right_type.to_string(), Variant::get_operator_name(p_binary_op->variant_op)), p_binary_op);
		} else if (!result.is_hard_type()) {
			mark_node_unsafe(p_binary_op);
		}
	} else {
		ERR_PRINT("Parser bug: unknown binary operation.");
	}

	p_binary_op->type_constraint = result;
}

#ifdef SUGGEST_GODOT4_RENAMES
const char *get_rename_from_map(const char *map[][2], String key) {
	for (int index = 0; map[index][0]; index++) {
		if (map[index][0] == key) {
			return map[index][1];
		}
	}
	return nullptr;
}

// Checks if an identifier/function name has been renamed in Godot 4, uses ProjectConverter3To4 for rename map.
// Returns the new name if found, nullptr otherwise.
const char *check_for_renamed_identifier(String identifier, GDScriptParser::Node::Type type) {
	switch (type) {
		case GDScriptParser::Node::IDENTIFIER: {
			// Check properties
			const char *result = get_rename_from_map(RenamesMap3To4::gdscript_properties_renames, identifier);
			if (result) {
				return result;
			}
			// Check enum values
			result = get_rename_from_map(RenamesMap3To4::enum_renames, identifier);
			if (result) {
				return result;
			}
			// Check color constants
			result = get_rename_from_map(RenamesMap3To4::color_renames, identifier);
			if (result) {
				return result;
			}
			// Check type names
			result = get_rename_from_map(RenamesMap3To4::class_renames, identifier);
			if (result) {
				return result;
			}
			return get_rename_from_map(RenamesMap3To4::builtin_types_renames, identifier);
		}
		case GDScriptParser::Node::CALL: {
			const char *result = get_rename_from_map(RenamesMap3To4::gdscript_function_renames, identifier);
			if (result) {
				return result;
			}
			// Built-in Types are mistaken for function calls when the built-in type is not found.
			// Check built-in types if function rename not found
			return get_rename_from_map(RenamesMap3To4::builtin_types_renames, identifier);
		}
		// Signal references don't get parsed through the GDScriptAnalyzer. No support for signal rename hints.
		default:
			// No rename found, return null
			return nullptr;
	}
}
#endif // SUGGEST_GODOT4_RENAMES

void GDScriptAnalyzer::reduce_call(GDScriptParser::CallNode *p_call, bool p_is_await, bool p_is_root) {
	bool all_is_constant = true;
	HashMap<int, GDScriptParser::ArrayNode *> arrays; // For array literal to potentially type when passing.
	HashMap<int, GDScriptParser::DictionaryNode *> dictionaries; // Same, but for dictionaries.
	HashMap<int, GDScriptParser::CallNode *> merge_calls; // `mergeObjects()` results, checked like dictionary literals.
	for (uint32_t i = 0; i < p_call->arguments.size(); i++) {
		reduce_expression(p_call->arguments[i]);
		if (p_call->arguments[i]->type == GDScriptParser::Node::ARRAY) {
			arrays[i] = static_cast<GDScriptParser::ArrayNode *>(p_call->arguments[i]);
		} else if (p_call->arguments[i]->type == GDScriptParser::Node::DICTIONARY) {
			dictionaries[i] = static_cast<GDScriptParser::DictionaryNode *>(p_call->arguments[i]);
		} else if (p_call->arguments[i]->type == GDScriptParser::Node::CALL && merge_objects_calls.has(static_cast<GDScriptParser::CallNode *>(p_call->arguments[i]))) {
			merge_calls[i] = static_cast<GDScriptParser::CallNode *>(p_call->arguments[i]);
		}
		all_is_constant = all_is_constant && p_call->arguments[i]->is_constant;
	}

	GDScriptParser::Node::Type callee_type = p_call->get_callee_type();
	GDScriptParser::DataType call_type;

	if (!p_call->is_super && callee_type == GDScriptParser::Node::IDENTIFIER) {
		// Call to name directly.
		StringName function_name = p_call->function_name;

		if (function_name == SNAME("Object")) {
			push_error(R"*(Invalid constructor "Object()", use "Object.new()" instead.)*", p_call);
			p_call->type_constraint = call_type;
			return;
		}

		Variant::Type builtin_type = GDScriptParser::get_builtin_type(function_name);
		if (builtin_type < Variant::VARIANT_MAX) {
			// Is a builtin constructor.
			call_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			call_type.kind = GDScriptParser::DataType::BUILTIN;
			call_type.builtin_type = builtin_type;

			// Reference types are not suited for compile-time construction.
			// Because in this case they would be the same reference in all constructed values.
			if (all_is_constant && !Variant::is_type_shared(builtin_type)) {
				// A workaround for GH-89357.
				if (builtin_type == Variant::COLOR && !p_call->arguments.is_empty() && p_call->arguments[0]->reduced_value.get_type() == Variant::STRING) {
					const String code = p_call->arguments[0]->reduced_value;
					if (!Color::html_is_valid(code) && Color::find_named_color(code) == -1) {
						push_error(vformat(R"(Invalid color code "%s".)", code), p_call->arguments[0]);
						p_call->type_constraint = call_type;
						return;
					}
				}

				// Construct here.
				Vector<const Variant *> args;
				for (const GDScriptParser::ExpressionNode *arg : p_call->arguments) {
					args.push_back(&(arg->reduced_value));
				}

				Callable::CallError err;
				Variant value;
				Variant::construct(builtin_type, value, (const Variant **)args.ptr(), args.size(), err);

				switch (err.error) {
					case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
						push_error(vformat(R"*(Invalid argument for "%s()" constructor: argument %d should be "%s" but is "%s".)*", Variant::get_type_name(builtin_type), err.argument + 1,
										   Variant::get_type_name(Variant::Type(err.expected)), p_call->arguments[err.argument]->type_constraint.to_string()),
								p_call->arguments[err.argument]);
						break;
					case Callable::CallError::CALL_ERROR_INVALID_METHOD: {
						String signature = Variant::get_type_name(builtin_type) + "(";
						for (uint32_t i = 0; i < p_call->arguments.size(); i++) {
							if (i > 0) {
								signature += ", ";
							}
							signature += p_call->arguments[i]->type_constraint.to_string();
						}
						signature += ")";
						push_error(vformat(R"(No constructor of "%s" matches the signature "%s".)", Variant::get_type_name(builtin_type), signature), p_call->callee);
					} break;
					case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
						push_error(vformat(R"*(Too many arguments for "%s()" constructor. Received %d but expected %d.)*", Variant::get_type_name(builtin_type), p_call->arguments.size(), err.expected), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
						push_error(vformat(R"*(Too few arguments for "%s()" constructor. Received %d but expected %d.)*", Variant::get_type_name(builtin_type), p_call->arguments.size(), err.expected), p_call);
						break;
					case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
					case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
						break; // Can't happen in a builtin constructor.
					case Callable::CallError::CALL_OK:
						p_call->is_constant = true;
						p_call->reduced_value = value;
						break;
				}
			} else {
				// If there's one argument, try to use copy constructor (those aren't explicitly defined).
				if (p_call->arguments.size() == 1) {
					GDScriptParser::DataType arg_type = p_call->arguments[0]->type_constraint;
					if (arg_type.is_hard_type() && !arg_type.is_variant()) {
						if (arg_type.kind == GDScriptParser::DataType::BUILTIN && arg_type.builtin_type == builtin_type) {
							// Okay.
							p_call->type_constraint = call_type;
							return;
						}
					} else {
#ifdef DEBUG_ENABLED
						mark_node_unsafe(p_call);
						// Constructors support overloads.
						Vector<String> types;
						for (int i = 0; i < Variant::VARIANT_MAX; i++) {
							if (i != builtin_type && Variant::can_convert_strict((Variant::Type)i, builtin_type)) {
								types.push_back(Variant::get_type_name((Variant::Type)i));
							}
						}
						String expected_types = function_name;
						if (types.size() == 1) {
							expected_types += "\" or \"" + types[0];
						} else if (types.size() >= 2) {
							for (int i = 0; i < types.size() - 1; i++) {
								expected_types += "\", \"" + types[i];
							}
							expected_types += "\", or \"" + types[types.size() - 1];
						}
						parser->push_warning(p_call->arguments[0], GDScriptWarning::UNSAFE_CALL_ARGUMENT, "1", "constructor", function_name, expected_types, "Variant");
#endif // DEBUG_ENABLED
						p_call->type_constraint = call_type;
						return;
					}
				}

				List<MethodInfo> constructors;
				Variant::get_constructor_list(builtin_type, &constructors);
				bool match = false;

				for (const MethodInfo &info : constructors) {
					if (p_call->arguments.size() < info.arguments.size() - info.default_arguments.size()) {
						continue;
					}
					if (p_call->arguments.size() > info.arguments.size()) {
						continue;
					}

					bool types_match = true;

					for (uint32_t i = 0; i < p_call->arguments.size(); ++i) {
						GDScriptParser::DataType par_type = type_from_property(info.arguments[i], true, p_call);
						GDScriptParser::DataType arg_type = p_call->arguments[i]->type_constraint;
						if (!is_type_compatible(par_type, arg_type, true)) {
							types_match = false;
							break;
#ifdef DEBUG_ENABLED
						} else {
							if (par_type.builtin_type == Variant::INT && arg_type.builtin_type == Variant::FLOAT && builtin_type != Variant::INT) {
								parser->push_warning(p_call, GDScriptWarning::NARROWING_CONVERSION, function_name);
							}
#endif // DEBUG_ENABLED
						}
					}

					if (types_match) {
						for (uint32_t i = 0; i < p_call->arguments.size(); ++i) {
							GDScriptParser::DataType par_type = type_from_property(info.arguments[i], true, p_call);
							if (p_call->arguments[i]->is_constant) {
								update_const_expression_builtin_type(p_call->arguments[i], par_type, "pass");
							}
#ifdef DEBUG_ENABLED
							if (!(par_type.is_variant() && par_type.is_hard_type())) {
								GDScriptParser::DataType arg_type = p_call->arguments[i]->type_constraint;
								if (arg_type.is_variant() || !arg_type.is_hard_type()) {
									mark_node_unsafe(p_call);
									parser->push_warning(p_call->arguments[i], GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "constructor", function_name, par_type.to_string(), arg_type.to_string_strict());
								}
							}
#endif // DEBUG_ENABLED
						}
						match = true;
						call_type = type_from_property(info.return_val, false, p_call);
						break;
					}
				}

				if (!match) {
					String signature = Variant::get_type_name(builtin_type) + "(";
					for (uint32_t i = 0; i < p_call->arguments.size(); i++) {
						if (i > 0) {
							signature += ", ";
						}
						signature += p_call->arguments[i]->type_constraint.to_string();
					}
					signature += ")";
					push_error(vformat(R"(No constructor of "%s" matches the signature "%s".)", Variant::get_type_name(builtin_type), signature), p_call);
				}
			}

#ifdef DEBUG_ENABLED
			// Consider `Signal(self, "my_signal")` as an implicit use of the signal.
			if (builtin_type == Variant::SIGNAL && p_call->arguments.size() >= 2) {
				const GDScriptParser::ExpressionNode *object_arg = p_call->arguments[0];
				if (object_arg && object_arg->type == GDScriptParser::Node::SELF) {
					const GDScriptParser::ExpressionNode *signal_arg = p_call->arguments[1];
					if (signal_arg && signal_arg->is_constant) {
						const StringName &signal_name = signal_arg->reduced_value;
						if (parser->current_class->has_member(signal_name)) {
							const GDScriptParser::ClassNode::Member &member = parser->current_class->get_member(signal_name);
							if (member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
								member.signal->usages++;
							}
						}
					}
				}
			}
#endif // DEBUG_ENABLED

			p_call->type_constraint = call_type;
			return;
		} else if (function_name == SNAME("inferType") && GDScriptUtilityFunctions::function_exists(function_name)) {
			// `inferType({ ... })`: the result is typed as a struct inferred from the dictionary literal.
			p_call->type_constraint = reduce_infer_type_call(p_call);
			return;
		} else if (function_name == SNAME("mergeObjects") && GDScriptUtilityFunctions::function_exists(function_name)) {
			// `mergeObjects(defaults, overrides)`: merging two structs gives a struct with the keys of both.
			p_call->type_constraint = reduce_merge_objects_call(p_call);
			if (p_call->type_constraint.is_struct_type()) {
				merge_objects_calls.insert(p_call); // Checked like a literal against an expected struct type.
			}
			return;
		} else if (function_name == SNAME("load_file") && GDScriptUtilityFunctions::function_exists(function_name)) {
			// `load_file(path)`: like `load()`, but a constant path must exist, and the result is typed like `preload()`.
			MethodInfo function_info = GDScriptUtilityFunctions::get_function_info(function_name);
			validate_call_arg(function_info, p_call);
			p_call->type_constraint = reduce_load_file_call(p_call, type_from_property(function_info.return_val, false, p_call));
			return;
		} else if (function_name == SNAME("parseOptional") && GDScriptUtilityFunctions::function_exists(function_name)) {
			// `parseOptional(value, default_value)`: typed as `value`, and `default_value` must have the same type.
			p_call->type_constraint = reduce_parse_optional_call(p_call);
			return;
		} else if (GDScriptUtilityFunctions::function_exists(function_name)) {
			MethodInfo function_info = GDScriptUtilityFunctions::get_function_info(function_name);

			if (!p_is_root && !p_is_await && function_info.return_val.type == Variant::NIL && ((function_info.return_val.usage & PROPERTY_USAGE_NIL_IS_VARIANT) == 0)) {
				push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", function_name), p_call);
			}

			if (all_is_constant && GDScriptUtilityFunctions::is_function_constant(function_name)) {
				// Can call on compilation.
				Vector<const Variant *> args;
				for (const GDScriptParser::ExpressionNode *arg : p_call->arguments) {
					args.push_back(&(arg->reduced_value));
				}

				Variant value;
				Callable::CallError err;
				GDScriptUtilityFunctions::get_function(function_name)(&value, (const Variant **)args.ptr(), args.size(), err);

				switch (err.error) {
					case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
						if (value.get_type() == Variant::STRING && !value.operator String().is_empty()) {
							push_error(vformat(R"*(Invalid argument for "%s()" function: %s)*", function_name, value), p_call->arguments[err.argument]);
						} else {
							// Do not use `type_from_property()` for expected type, since utility functions use their own checks.
							push_error(vformat(R"*(Invalid argument for "%s()" function: argument %d should be "%s" but is "%s".)*", function_name, err.argument + 1,
											   Variant::get_type_name((Variant::Type)err.expected), p_call->arguments[err.argument]->type_constraint.to_string()),
									p_call->arguments[err.argument]);
						}
						break;
					case Callable::CallError::CALL_ERROR_INVALID_METHOD:
						push_error(vformat(R"(Invalid call for function "%s".)", function_name), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
						push_error(vformat(R"*(Too many arguments for "%s()" call. Expected at most %d but received %d.)*", function_name, err.expected, p_call->arguments.size()), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
						push_error(vformat(R"*(Too few arguments for "%s()" call. Expected at least %d but received %d.)*", function_name, err.expected, p_call->arguments.size()), p_call);
						break;
					case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
					case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
						break; // Can't happen in a builtin constructor.
					case Callable::CallError::CALL_OK:
						p_call->is_constant = true;
						p_call->reduced_value = value;
						break;
				}
			} else {
				validate_call_arg(function_info, p_call);
			}
			p_call->type_constraint = type_from_property(function_info.return_val, false, p_call);
			return;
		} else if (Variant::has_utility_function(function_name)) {
			MethodInfo function_info = info_from_utility_func(function_name);

			if (!p_is_root && !p_is_await && function_info.return_val.type == Variant::NIL && ((function_info.return_val.usage & PROPERTY_USAGE_NIL_IS_VARIANT) == 0)) {
				push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", function_name), p_call);
			}

			if (all_is_constant && Variant::get_utility_function_type(function_name) == Variant::UTILITY_FUNC_TYPE_MATH) {
				// Can call on compilation.
				Vector<const Variant *> args;
				for (const GDScriptParser::ExpressionNode *arg : p_call->arguments) {
					args.push_back(&(arg->reduced_value));
				}

				Variant value;
				Callable::CallError err;
				Variant::call_utility_function(function_name, &value, (const Variant **)args.ptr(), args.size(), err);

				switch (err.error) {
					case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
						if (value.get_type() == Variant::STRING && !value.operator String().is_empty()) {
							push_error(vformat(R"*(Invalid argument for "%s()" function: %s)*", function_name, value), p_call->arguments[err.argument]);
						} else {
							// Do not use `type_from_property()` for expected type, since utility functions use their own checks.
							push_error(vformat(R"*(Invalid argument for "%s()" function: argument %d should be "%s" but is "%s".)*", function_name, err.argument + 1,
											   Variant::get_type_name((Variant::Type)err.expected), p_call->arguments[err.argument]->type_constraint.to_string()),
									p_call->arguments[err.argument]);
						}
						break;
					case Callable::CallError::CALL_ERROR_INVALID_METHOD:
						push_error(vformat(R"(Invalid call for function "%s".)", function_name), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
						push_error(vformat(R"*(Too many arguments for "%s()" call. Expected at most %d but received %d.)*", function_name, err.expected, p_call->arguments.size()), p_call);
						break;
					case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
						push_error(vformat(R"*(Too few arguments for "%s()" call. Expected at least %d but received %d.)*", function_name, err.expected, p_call->arguments.size()), p_call);
						break;
					case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
					case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
						break; // Can't happen in a builtin constructor.
					case Callable::CallError::CALL_OK:
						p_call->is_constant = true;
						p_call->reduced_value = value;
						break;
				}
			} else {
				validate_call_arg(function_info, p_call);
			}
			p_call->type_constraint = type_from_property(function_info.return_val, false, p_call);
			return;
		}
	}

	GDScriptParser::DataType base_type;
	call_type.kind = GDScriptParser::DataType::VARIANT;
	bool is_self = false;

	if (p_call->is_super) {
		base_type = parser->current_class->base_type;
		base_type.is_meta_type = false;
		is_self = true;

		if (p_call->callee == nullptr && current_lambda != nullptr) {
			push_error("Cannot use `super()` inside a lambda.", p_call);
		}
	} else if (callee_type == GDScriptParser::Node::IDENTIFIER) {
		base_type = parser->current_class->self_type;
		base_type.is_meta_type = false;
		is_self = true;
	} else if (callee_type == GDScriptParser::Node::SUBSCRIPT) {
		GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(p_call->callee);
		if (subscript->base == nullptr) {
			// Invalid syntax, error already set on parser.
			p_call->type_constraint = call_type;
			mark_node_unsafe(p_call);
			return;
		}
		if (!subscript->is_attribute) {
			// Invalid call. Error already sent in parser.
			// TODO: Could check if Callable here.
			p_call->type_constraint = call_type;
			mark_node_unsafe(p_call);
			return;
		}
		if (subscript->attribute == nullptr) {
			// Invalid call. Error already sent in parser.
			p_call->type_constraint = call_type;
			mark_node_unsafe(p_call);
			return;
		}

		GDScriptParser::IdentifierNode *base_id = nullptr;
		if (subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
			base_id = static_cast<GDScriptParser::IdentifierNode *>(subscript->base);
		}
		if (base_id && GDScriptParser::get_builtin_type(base_id->name) < Variant::VARIANT_MAX) {
			base_type = make_builtin_meta_type(GDScriptParser::get_builtin_type(base_id->name));
		} else {
			reduce_expression(subscript->base);
			base_type = subscript->base->type_constraint;
			is_self = subscript->base->type == GDScriptParser::Node::SELF;
		}

#ifdef DEBUG_ENABLED
		warn_confusable_temporary_modification(subscript);
#endif // DEBUG_ENABLED
	} else {
		// Invalid call. Error already sent in parser.
		// TODO: Could check if Callable here too.
		p_call->type_constraint = call_type;
		mark_node_unsafe(p_call);
		return;
	}

	int default_arg_count = 0;
	BitField<MethodFlags> method_flags = {};
	GDScriptParser::DataType return_type;
	List<GDScriptParser::DataType> par_types;

	bool is_constructor = (base_type.is_meta_type || (p_call->callee && p_call->callee->type == GDScriptParser::Node::IDENTIFIER)) && p_call->function_name == SNAME("new");

	if (is_constructor) {
		if (Engine::get_singleton()->has_singleton(base_type.native_type)) {
			push_error(vformat(R"(Cannot construct native class "%s" because it is an engine singleton.)", base_type.native_type), p_call);
			p_call->type_constraint = call_type;
			return;
		}
		if ((base_type.kind == GDScriptParser::DataType::CLASS && base_type.class_type->is_abstract) || (base_type.kind == GDScriptParser::DataType::SCRIPT && base_type.script_type.is_valid() && base_type.script_type->is_abstract())) {
			push_error(vformat(R"(Cannot construct abstract class "%s".)", base_type.to_string()), p_call);
		}
	}

	GDScriptParser::FunctionNode *signature_function = nullptr; // For `...rest: Array[Infer[a]]` (see `validate_infer_rest_arguments()`).
	if (get_function_signature(p_call, is_constructor, base_type, p_call->function_name, return_type, par_types, default_arg_count, method_flags, nullptr, &signature_function)) {
		p_call->is_static = method_flags.has_flag(METHOD_FLAG_STATIC);
		bool is_vararg = method_flags.has_flag(METHOD_FLAG_VARARG);

		if (base_type.is_typed_callable_type() && base_type.is_hard_type() && (p_call->function_name == SNAME("call") || p_call->function_name == SNAME("call_deferred"))) {
			// `Callable[int, String]`: check the arguments against the declared signature instead of the vararg `Callable.call()`.
			par_types.clear();
			for (const GDScriptParser::DataType &argument_type : base_type.callable_arg_types) {
				par_types.push_back(argument_type);
			}
			default_arg_count = base_type.callable_default_arg_count;
			is_vararg = base_type.callable_is_vararg;
		}
		if (base_type.is_typed_callable_type() && base_type.is_hard_type() && p_call->function_name == SNAME("bind_strict")) {
			// `foo.bind_strict(...)`: like `bind()`, but the bound arguments are checked against the signature: every required
			// argument must be bound (optional ones may be), with the right types, and no extra argument.
			// The result takes no argument: calling it with more would shift the bound arguments.
			par_types.clear();
			for (const GDScriptParser::DataType &argument_type : base_type.callable_arg_types) {
				par_types.push_back(argument_type);
			}
			default_arg_count = base_type.callable_default_arg_count;
			is_vararg = base_type.callable_is_vararg;

			return_type = GDScriptParser::DataType();
			return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			return_type.kind = GDScriptParser::DataType::BUILTIN;
			return_type.builtin_type = Variant::CALLABLE;
			return_type.is_typed_callable = true;
			return_type.is_bound_callable = true; // `BoundCallable`.
			if (base_type.has_typed_callable_return_type()) {
				return_type.callable_return_type = base_type.callable_return_type;
			}
		}
		if (base_type.is_typed_callable_type() && base_type.is_bound_callable && base_type.is_hard_type() && (p_call->function_name == SNAME("call") || p_call->function_name == SNAME("call_deferred")) && !p_call->arguments.is_empty()) {
			push_error(vformat(R"*(Cannot pass arguments to "%s()" on a "BoundCallable", since all its arguments are already bound.)*", p_call->function_name), p_call->arguments[0]);
			is_vararg = true; // Avoid a second "too many arguments" error.
		}
		if (base_type.is_typed_callable_type() && base_type.is_bound_callable && base_type.is_hard_type() && p_call->function_name != SNAME("call") && p_call->function_name != SNAME("call_deferred")) {
			// A `BoundCallable` already has all its arguments: it can only be called (without arguments).
			static const StringName rejected[] = { SNAME("callv"), SNAME("bind"), SNAME("bindv"), SNAME("bind_strict"), SNAME("unbind"), SNAME("rpc"), SNAME("rpc_id") };
			for (const StringName &name : rejected) {
				if (p_call->function_name == name) {
					push_error(vformat(R"*(Cannot use "%s()" on a "BoundCallable", since all its arguments are already bound. Call it with "call()" instead.)*", name), p_call);
					break;
				}
			}
		}
		if (is_typed_callable_return_call(p_call)) {
			// `Callable[int][bool]`: `call()` returns the declared return type (checked at runtime by the compiled code).
			return_type = base_type.get_callable_return_type();
			return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			return_type.is_constant = false;
			return_type.is_read_only = false;
		}
		// If the method is implemented in the class hierarchy, the virtual/abstract flag will not be set for that `MethodInfo` and the search stops there.
		// Virtual/abstract check only possible for super calls because class hierarchy is known. Objects may have scripts attached we don't know of at compile-time.
		if (p_call->is_super) {
			if (method_flags.has_flag(METHOD_FLAG_VIRTUAL)) {
				push_error(vformat(R"*(Cannot call the parent class' virtual function "%s()" because it hasn't been defined.)*", p_call->function_name), p_call);
			} else if (method_flags.has_flag(METHOD_FLAG_VIRTUAL_REQUIRED)) {
				push_error(vformat(R"*(Cannot call the parent class' abstract function "%s()" because it hasn't been defined.)*", p_call->function_name), p_call);
			}
		}

		// If the function requires typed arrays we must make literals be typed.
		for (const KeyValue<int, GDScriptParser::ArrayNode *> &E : arrays) {
			int index = E.key;
			if (index < par_types.size() && par_types.get(index).is_hard_type() && par_types.get(index).has_container_element_type(0)) {
				update_array_literal_element_type(E.value, par_types.get(index).get_container_element_type(0));
			}
		}
		for (const KeyValue<int, GDScriptParser::CallNode *> &E : merge_calls) {
			if (E.key < par_types.size() && par_types.get(E.key).is_hard_type() && par_types.get(E.key).is_struct_type()) {
				check_merge_objects_excess_keys(E.value, par_types.get(E.key));
			}
		}
		for (const KeyValue<int, GDScriptParser::DictionaryNode *> &E : dictionaries) {
			int index = E.key;
			if (index < par_types.size() && par_types.get(index).is_hard_type() && par_types.get(index).is_struct_type()) {
				update_struct_literal(E.value, par_types.get(index));
			} else if (index < par_types.size() && par_types.get(index).is_hard_type() && par_types.get(index).has_container_element_types()) {
				GDScriptParser::DataType key = par_types.get(index).get_container_element_type_or_variant(0);
				GDScriptParser::DataType value = par_types.get(index).get_container_element_type_or_variant(1);
				update_dictionary_literal_element_type(E.value, key, value);
			}
		}
		// `func foo(a, b: Array[Infer[a]])`: parameter types that use `Infer[param]` get the types of the arguments passed
		// for those parameters, then array and dictionary literals passed for them are typed like above.
		const HashSet<int> inferred_parameters = apply_infer_parameter_types(p_call, par_types);
		for (const KeyValue<int, GDScriptParser::ArrayNode *> &E : arrays) {
			if (inferred_parameters.has(E.key) && par_types.get(E.key).has_container_element_type(0)) {
				update_array_literal_element_type(E.value, par_types.get(E.key).get_container_element_type(0));
			}
		}
		for (const KeyValue<int, GDScriptParser::DictionaryNode *> &E : dictionaries) {
			if (!inferred_parameters.has(E.key)) {
				continue;
			}
			const GDScriptParser::DataType &inferred_type = par_types.get(E.key);
			if (inferred_type.is_struct_type()) {
				update_struct_literal(E.value, inferred_type);
			} else if (inferred_type.has_container_element_types()) {
				update_dictionary_literal_element_type(E.value, inferred_type.get_container_element_type_or_variant(0), inferred_type.get_container_element_type_or_variant(1));
			}
		}
		// `-> Infer[param]`: the type of the argument before `validate_call_arg()`, which gives constant arguments
		// the type of their parameter when the value doesn't need a conversion (an enum passed for a `Dictionary`
		// parameter would become a plain `Dictionary`).
		GDScriptParser::DataType infer_unconverted_argument_type;
		if (return_type.is_infer_return_type() && return_type.infer_parameter_index < (int)p_call->arguments.size() && p_call->arguments[return_type.infer_parameter_index] != nullptr) {
			infer_unconverted_argument_type = p_call->arguments[return_type.infer_parameter_index]->type_constraint;
		}

		// `...rest: Array[Infer[a]]`: like above, the type of the argument for `a` before `validate_call_arg()`.
		GDScriptParser::DataType rest_unconverted_argument_type;
		const bool has_infer_rest = signature_function != nullptr && signature_function->is_vararg() && !signature_function->rest_parameter->infer_element_parameter_indices.is_empty();
		if (has_infer_rest) {
			const int source_index = signature_function->rest_parameter->infer_element_parameter_indices[0];
			if (source_index < (int)p_call->arguments.size() && p_call->arguments[source_index] != nullptr) {
				rest_unconverted_argument_type = p_call->arguments[source_index]->type_constraint;
			}
		}

		validate_call_arg(par_types, default_arg_count, is_vararg, p_call);
		if (has_infer_rest) {
			validate_infer_rest_arguments(p_call, signature_function, par_types, rest_unconverted_argument_type);
		}

		if (base_type.kind == GDScriptParser::DataType::ENUM && base_type.is_meta_type) {
			// Enum type is treated as a dictionary value for function calls.
			base_type.is_meta_type = false;
		}

		if (is_self && static_context && !p_call->is_static) {
			// Get the parent function above any lambda.
			GDScriptParser::FunctionNode *parent_function = parser->current_function;
			while (parent_function && parent_function->source_lambda) {
				parent_function = parent_function->source_lambda->parent_function;
			}

			if (parent_function) {
				push_error(vformat(R"*(Cannot call non-static function "%s()" from the static function "%s()".)*", p_call->function_name, parent_function->identifier->name), p_call);
			} else {
				push_error(vformat(R"*(Cannot call non-static function "%s()" from a static variable initializer.)*", p_call->function_name), p_call);
			}
		} else if (!is_self && base_type.is_meta_type && !p_call->is_static) {
			base_type.is_meta_type = false; // For `to_string()`.
			push_error(vformat(R"*(Cannot call non-static function "%s()" on the class "%s" directly. Make an instance instead.)*", p_call->function_name, base_type.to_string()), p_call);
		} else if (is_self && !p_call->is_static) {
			mark_lambda_use_self();
		}

		if (!p_is_root && !p_is_await && return_type.is_hard_type() && return_type.kind == GDScriptParser::DataType::BUILTIN && return_type.builtin_type == Variant::NIL) {
			push_error(vformat(R"*(Cannot get return value of call to "%s()" because it returns "void".)*", p_call->function_name), p_call);
		}

#ifdef DEBUG_ENABLED
		// FIXME: No warning for built-in constructors and utilities due to early return.
		if (p_is_root && return_type.kind != GDScriptParser::DataType::UNRESOLVED && return_type.builtin_type != Variant::NIL &&
				!(p_call->is_super && p_call->function_name == GDScriptLanguage::get_singleton()->strings._init)) {
			parser->push_warning(p_call, GDScriptWarning::RETURN_VALUE_DISCARDED, p_call->function_name);
		}

		if (method_flags.has_flag(METHOD_FLAG_STATIC) && !is_constructor && !base_type.is_meta_type && !is_self) {
			String caller_type = base_type.to_string();

			parser->push_warning(p_call, GDScriptWarning::STATIC_CALLED_ON_INSTANCE, p_call->function_name, caller_type);
		}

		// Consider `emit_signal()`, `connect()`, and `disconnect()` as implicit uses of the signal.
		if (is_self && (p_call->function_name == SNAME("emit_signal") || p_call->function_name == SNAME("connect") || p_call->function_name == SNAME("disconnect")) && !p_call->arguments.is_empty()) {
			const GDScriptParser::ExpressionNode *signal_arg = p_call->arguments[0];
			if (signal_arg && signal_arg->is_constant) {
				const StringName &signal_name = signal_arg->reduced_value;
				if (parser->current_class->has_member(signal_name)) {
					const GDScriptParser::ClassNode::Member &member = parser->current_class->get_member(signal_name);
					if (member.type == GDScriptParser::ClassNode::Member::SIGNAL) {
						member.signal->usages++;
					}
				}
			}
		}
#endif // DEBUG_ENABLED

		if (return_type.is_infer_return_type()) {
			// `func foo(value) -> Infer[value]`: the call is typed from the argument passed for `value`.
			return_type = resolve_infer_call_type(return_type, p_call, par_types, infer_unconverted_argument_type);
			p_call->is_infer_return = !return_type.is_variant();
		} else if (return_type.infer_return_template_function != nullptr) {
			// `func get_value(key) -> Infer[foo[key]]`: the return type resolved with the arguments of this call.
			const GDScriptParser::FunctionNode *function = return_type.infer_return_template_function;
			GDScriptParser::DataType erased_type = return_type;
			erased_type.infer_return_template_function = nullptr;
			HashMap<int, GDScriptParser::DataType> argument_types;
			HashMap<int, Variant> argument_values;
			bool has_unknown_type = false;
			for (int parameter_index : function->return_infer_template_parameters) {
				GDScriptParser::DataType argument_type;
				const GDScriptParser::ExpressionNode *argument = parameter_index < (int)p_call->arguments.size() ? p_call->arguments[parameter_index] : nullptr;
				if (argument != nullptr) {
					argument_type = argument->type_constraint;
				}
				argument_type = infer_type_from_call_argument(p_call, parameter_index, par_types, argument_type);
				has_unknown_type = has_unknown_type || argument_type.is_variant();
				argument_types[parameter_index] = argument_type;
				if (argument != nullptr && argument->is_constant) {
					const Variant::Type value_type = argument->reduced_value.get_type();
					if (value_type == Variant::DICTIONARY || value_type == Variant::ARRAY || value_type == Variant::STRING || value_type == Variant::STRING_NAME || value_type == Variant::INT) {
						argument_values[parameter_index] = argument->reduced_value;
					}
				}
			}
			// An argument without a known type can't give the type: the call has the erased type.
			const bool is_coroutine = return_type.is_coroutine;
			return_type = has_unknown_type ? erased_type : resolve_infer_template(function->return_infer_template, function->return_infer_template_class, "the return value", argument_types, argument_values, p_call);
			return_type.infer_return_template_function = nullptr;
			return_type.is_coroutine = is_coroutine; // A function with `await` must still be awaited.
			p_call->is_infer_return = !return_type.is_variant();
		}

		call_type = return_type;
	} else {
		bool found = false;

		// Enums do not have functions other than the built-in dictionary ones.
		if (base_type.kind == GDScriptParser::DataType::ENUM && base_type.is_meta_type) {
			if (base_type.builtin_type == Variant::DICTIONARY) {
				push_error(vformat(R"*(Enums only have Dictionary built-in methods. Function "%s()" does not exist for enum "%s".)*", p_call->function_name, base_type.enum_type), p_call->callee);
			} else {
				push_error(vformat(R"*(The native enum "%s" does not behave like Dictionary and does not have methods of its own.)*", base_type.enum_type), p_call->callee);
			}
		} else if (!p_call->is_super && callee_type != GDScriptParser::Node::NONE) { // Check if the name exists as something else.
			GDScriptParser::IdentifierNode *callee_id;
			if (callee_type == GDScriptParser::Node::IDENTIFIER) {
				callee_id = static_cast<GDScriptParser::IdentifierNode *>(p_call->callee);
			} else {
				// Can only be attribute.
				callee_id = static_cast<GDScriptParser::SubscriptNode *>(p_call->callee)->attribute;
			}
			if (callee_id) {
				reduce_identifier_from_base(callee_id, &base_type);
				GDScriptParser::DataType callee_datatype = callee_id->type_constraint;
				if (callee_datatype.is_set() && !callee_datatype.is_variant()) {
					found = true;
					if (callee_datatype.builtin_type == Variant::CALLABLE) {
						push_error(vformat(R"*(Name "%s" is a Callable. You can call it with "%s.call()" instead.)*", p_call->function_name, p_call->function_name), p_call->callee);
					} else {
						push_error(vformat(R"*(Name "%s" called as a function but is a "%s".)*", p_call->function_name, callee_datatype.to_string()), p_call->callee);
					}
#ifdef DEBUG_ENABLED
				} else if (!is_self && !(base_type.is_hard_type() && base_type.kind == GDScriptParser::DataType::BUILTIN)) {
					parser->push_warning(p_call, GDScriptWarning::UNSAFE_METHOD_ACCESS, p_call->function_name, base_type.to_string());
					mark_node_unsafe(p_call);
#endif // DEBUG_ENABLED
				}
			}
		}
		if (!found && (is_self || (base_type.is_hard_type() && base_type.kind == GDScriptParser::DataType::BUILTIN))) {
			String base_name = is_self && !p_call->is_super ? "self" : base_type.to_string();
#ifdef SUGGEST_GODOT4_RENAMES
			String rename_hint;
			if (GLOBAL_GET_CACHED(bool, "debug/gdscript/warnings/renamed_in_godot_4_hint")) {
				const char *renamed_function_name = check_for_renamed_identifier(p_call->function_name, p_call->type);
				if (renamed_function_name) {
					rename_hint = " " + vformat(R"(Did you mean to use "%s"?)", String(renamed_function_name) + "()");
				}
			}
			push_error(vformat(R"*(Function "%s()" not found in base %s.%s)*", p_call->function_name, base_name, rename_hint), p_call->is_super ? p_call : p_call->callee);
#else
			push_error(vformat(R"*(Function "%s()" not found in base %s.)*", p_call->function_name, base_name), p_call->is_super ? p_call : p_call->callee);
#endif // SUGGEST_GODOT4_RENAMES
		} else if (!found && (!p_call->is_super && base_type.is_hard_type() && base_type.is_meta_type)) {
			push_error(vformat(R"*(Static function "%s()" not found in base "%s".)*", p_call->function_name, base_type.to_string()), p_call);
		}
	}

	if (call_type.is_coroutine && !p_is_await) {
		if (p_is_root) {
#ifdef DEBUG_ENABLED
			parser->push_warning(p_call, GDScriptWarning::MISSING_AWAIT);
#endif // DEBUG_ENABLED
		} else {
			push_error(vformat(R"*(Function "%s()" is a coroutine, so it must be called with "await".)*", p_call->function_name), p_call);
		}
	}

	// Emit an error if trying to call `self.free()`. While users can easily bypass this error, the risk is high enough to make this a hard error if we can detect it.
	if (p_call->function_name == CoreStringName(free_) && p_call->get_callee_type() == GDScriptParser::Node::SUBSCRIPT) {
		const GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(p_call->callee);
		if (subscript->base && subscript->base->type == GDScriptParser::Node::SELF) {
			push_error(R"*(Calling "self.free()" can lead to bugs and crashes. Consider using "queue_free()" instead.)*", p_call);
		}
	}

	p_call->type_constraint = call_type;
}

void GDScriptAnalyzer::reduce_cast(GDScriptParser::CastNode *p_cast) {
	reduce_expression(p_cast->operand);

	GDScriptParser::DataType cast_type = type_from_metatype(resolve_datatype(p_cast->cast_type));

	if (!cast_type.is_set()) {
		mark_node_unsafe(p_cast);
		return;
	}

	p_cast->type_constraint = cast_type;
	if (p_cast->operand->is_constant) {
		update_const_expression_builtin_type(p_cast->operand, cast_type, "cast", true);
		if (cast_type.is_variant() || p_cast->operand->type_constraint == cast_type) {
			p_cast->is_constant = true;
			p_cast->reduced_value = p_cast->operand->reduced_value;
		}
	}

	if (p_cast->operand->type == GDScriptParser::Node::ARRAY && cast_type.has_container_element_type(0)) {
		update_array_literal_element_type(static_cast<GDScriptParser::ArrayNode *>(p_cast->operand), cast_type.get_container_element_type(0));
	}

	if (p_cast->operand->type == GDScriptParser::Node::DICTIONARY && cast_type.is_struct_type()) {
		update_struct_literal(static_cast<GDScriptParser::DictionaryNode *>(p_cast->operand), cast_type);
	} else if (p_cast->operand->type == GDScriptParser::Node::DICTIONARY && cast_type.has_container_element_types()) {
		update_dictionary_literal_element_type(static_cast<GDScriptParser::DictionaryNode *>(p_cast->operand),
				cast_type.get_container_element_type_or_variant(0), cast_type.get_container_element_type_or_variant(1));
	}

	if (!cast_type.is_variant()) {
		GDScriptParser::DataType op_type = p_cast->operand->type_constraint;
		if (op_type.is_variant() || !op_type.is_hard_type()) {
			mark_node_unsafe(p_cast);
#ifdef DEBUG_ENABLED
			parser->push_warning(p_cast, GDScriptWarning::UNSAFE_CAST, cast_type.to_string());
#endif // DEBUG_ENABLED
		} else {
			bool valid = false;
			if (op_type.builtin_type == Variant::INT && cast_type.kind == GDScriptParser::DataType::ENUM) {
				mark_node_unsafe(p_cast);
				valid = true;
			} else if (op_type.kind == GDScriptParser::DataType::ENUM && cast_type.builtin_type == Variant::INT) {
				valid = true;
			} else if (op_type.kind == GDScriptParser::DataType::BUILTIN && cast_type.kind == GDScriptParser::DataType::BUILTIN) {
				valid = Variant::can_convert(op_type.builtin_type, cast_type.builtin_type);
			} else if (op_type.kind != GDScriptParser::DataType::BUILTIN && cast_type.kind != GDScriptParser::DataType::BUILTIN) {
				valid = is_type_compatible(cast_type, op_type) || is_type_compatible(op_type, cast_type);
			}

			if (!valid) {
				push_error(vformat(R"(Invalid cast. Cannot convert from "%s" to "%s".)", op_type.to_string(), cast_type.to_string()), p_cast->cast_type);
			}
		}
	}
}

void GDScriptAnalyzer::reduce_dictionary(GDScriptParser::DictionaryNode *p_dictionary) {
	HashMap<Variant, GDScriptParser::ExpressionNode *, HashMapHasherDefault, StringLikeVariantComparator> elements;

	for (const GDScriptParser::DictionaryNode::Pair &element : p_dictionary->elements) {
		if (p_dictionary->style == GDScriptParser::DictionaryNode::PYTHON_DICT) {
			if (element.key->type == GDScriptParser::Node::IDENTIFIER) {
				// May be a struct key name (`{ name: value }`), so defer errors until we know if the literal is used as a struct.
				const int error_count = parser->errors.size();
#ifdef DEBUG_ENABLED
				const int warning_count = parser->pending_warnings.size();
#endif // DEBUG_ENABLED

				// Enclosing lambdas not using `self` yet, so the mark from this key alone can be held back.
				LocalVector<GDScriptParser::LambdaNode *> lambdas_without_self;
				for (GDScriptParser::LambdaNode *lambda = current_lambda; lambda != nullptr; lambda = lambda->parent_lambda) {
					if (!lambda->use_self) {
						lambdas_without_self.push_back(lambda);
					}
				}
				reduce_expression(element.key);
				// Only defer diagnostics located on the key itself. Resolving the identifier may analyze other
				// members (e.g. a member variable with the same name), and their errors must not be lost.
				const GDScriptParser::Node *key_node = element.key;
				auto is_on_key = [key_node](int p_line, int p_column) {
					return p_line == key_node->start_line && p_column >= key_node->start_column && p_column <= key_node->end_column;
				};
				PendingStructKey deferred;
				bool has_deferred = false;
				for (GDScriptParser::LambdaNode *lambda : lambdas_without_self) {
					if (lambda->use_self) {
						lambda->use_self = false;
						deferred.self_lambdas.push_back(lambda);
					}
				}
				{
					List<GDScriptParser::ParserError>::Element *E = parser->errors.front();
					for (int i = 0; i < error_count && E; i++) {
						E = E->next();
					}
					while (E) {
						List<GDScriptParser::ParserError>::Element *next = E->next();
						if (is_on_key(E->get().start_line, E->get().start_column)) {
							deferred.errors.push_back(E->get());
							parser->errors.erase(E);
							has_deferred = true;
						}
						E = next;
					}
				}
#ifdef DEBUG_ENABLED
				{
					List<GDScriptParser::PendingWarning>::Element *E = parser->pending_warnings.front();
					for (int i = 0; i < warning_count && E; i++) {
						E = E->next();
					}
					while (E) {
						List<GDScriptParser::PendingWarning>::Element *next = E->next();
						if (is_on_key(E->get().start_line, E->get().start_column)) {
							deferred.warnings.push_back(E->get());
							parser->pending_warnings.erase(E);
							has_deferred = true;
						}
						E = next;
					}
				}
#endif // DEBUG_ENABLED
				deferred.unresolved = has_deferred;
				if (has_deferred || !deferred.self_lambdas.is_empty()) {
					pending_struct_key_errors[static_cast<GDScriptParser::IdentifierNode *>(element.key)] = deferred;
				}
			} else {
				reduce_expression(element.key);
			}
		}
		reduce_expression(element.value);

		if (element.key->is_constant) {
			if (elements.has(element.key->reduced_value)) {
				push_error(vformat(R"(Key "%s" was already used in this dictionary (at line %d).)", element.key->reduced_value, elements[element.key->reduced_value]->start_line), element.key);
			} else {
				elements[element.key->reduced_value] = element.value;
			}
		}
	}

	// It's dictionary in any case.
	GDScriptParser::DataType dict_type;
	dict_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	dict_type.kind = GDScriptParser::DataType::BUILTIN;
	dict_type.builtin_type = Variant::DICTIONARY;
	dict_type.is_constant = true;

	p_dictionary->type_constraint = dict_type;
}

void GDScriptAnalyzer::reduce_get_node(GDScriptParser::GetNodeNode *p_get_node) {
	GDScriptParser::DataType result;
	result.kind = GDScriptParser::DataType::VARIANT;

	if (!ClassDB::is_parent_class(parser->current_class->base_type.native_type, SNAME("Node"))) {
		push_error(vformat(R"*(Cannot use shorthand "get_node()" notation ("%c") on a class that isn't a node.)*", p_get_node->use_dollar ? '$' : '%'), p_get_node);
		p_get_node->type_constraint = result;
		return;
	}

	if (static_context) {
		push_error(vformat(R"*(Cannot use shorthand "get_node()" notation ("%c") in a static function.)*", p_get_node->use_dollar ? '$' : '%'), p_get_node);
		p_get_node->type_constraint = result;
		return;
	}

	mark_lambda_use_self();

	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.kind = GDScriptParser::DataType::NATIVE;
	result.builtin_type = Variant::OBJECT;
	result.native_type = SNAME("Node");
	p_get_node->type_constraint = result;
}

GDScriptParser::DataType GDScriptAnalyzer::make_global_class_meta_type(const StringName &p_class_name, const GDScriptParser::Node *p_source) const {
	GDScriptParser::DataType type;

	const String path = ScriptServer::get_global_class_path(p_class_name);
	if (path.has_extension(GDScriptLanguage::get_singleton()->get_extension())) {
		Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(path);
		if (ref.is_null()) {
			push_error(vformat(R"(Could not find script for class "%s".)", p_class_name), p_source);
			type.type_source = GDScriptParser::DataType::UNDETECTED;
			type.kind = GDScriptParser::DataType::VARIANT;
			return type;
		}

		Error err = ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
		if (err) {
			push_error(vformat(R"(Could not resolve class "%s", because of a parser error.)", p_class_name), p_source);
			type.type_source = GDScriptParser::DataType::UNDETECTED;
			type.kind = GDScriptParser::DataType::VARIANT;
			return type;
		}

		return ref->get_parser()->head->self_type;
	} else {
		return make_script_meta_type(ResourceLoader::load(path, "Script"));
	}
}

Ref<GDScriptParserRef> GDScriptAnalyzer::ensure_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, const GDScriptParser::ClassNode *p_from_class, const char *p_context, const GDScriptParser::Node *p_source) {
	// Delicate piece of code that intentionally doesn't use the GDScript cache or `get_depended_parser_for`.
	// Search dependencies for the parser that owns `p_class` and make a cache entry for it.
	// Required for how we store pointers to classes owned by other parser trees and need to call `resolve_class_member` and such on the same parser tree.
	// Since https://github.com/godotengine/godot/pull/94871 there can technically be multiple parsers for the same script in the same parser tree.
	// Even if unlikely, getting the wrong parser could lead to strange undefined behavior without errors.

	if (p_class == nullptr) {
		return nullptr;
	}

	if (HashMap<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>>::Iterator E = external_class_parser_cache.find(p_class)) {
		return E->value;
	}

	if (parser->has_class(p_class)) {
		return nullptr;
	}

	if (p_from_class == nullptr) {
		p_from_class = parser->head;
	}

	Ref<GDScriptParserRef> parser_ref;
	for (const GDScriptParser::ClassNode *look_class = p_from_class; look_class != nullptr; look_class = look_class->base_type.class_type) {
		if (parser->has_class(look_class)) {
			parser_ref = find_cached_external_parser_for_class(p_class, parser);
			if (parser_ref.is_valid()) {
				break;
			}
		}

		if (HashMap<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>>::Iterator E = external_class_parser_cache.find(look_class)) {
			parser_ref = find_cached_external_parser_for_class(p_class, E->value);
			if (parser_ref.is_valid()) {
				break;
			}
		}

		String look_class_script_path = look_class->self_type.script_path;
		if (HashMap<String, Ref<GDScriptParserRef>>::Iterator E = parser->depended_parsers.find(look_class_script_path)) {
			parser_ref = find_cached_external_parser_for_class(p_class, E->value);
			if (parser_ref.is_valid()) {
				break;
			}
		}
	}

	if (parser_ref.is_null()) {
		push_error(vformat(R"(Parser bug (please report): Could not find external parser for class "%s". (%s))", p_class->fqcn, p_context), p_source);
		// A null parser will be inserted into the cache, so this error won't spam for the same class.
		// This is ok, the values of external_class_parser_cache are not assumed to be valid references.
	}

	external_class_parser_cache.insert(p_class, parser_ref);
	return parser_ref;
}

// `ensure_cached_external_parser_for_class()` for every class `p_type` refers to: its own class, its container element
// types, its struct key types (`Struct[{ players: Dictionary[int, Player] }]`) and its typed callable signature, nested
// ones included. A script reading a value of that type through `p_from_class` (a member of it, or an `Infer` result)
// may not depend on those classes itself, but must be able to look up their members.
void GDScriptAnalyzer::ensure_cached_external_parsers_for_type(const GDScriptParser::DataType &p_type, const GDScriptParser::ClassNode *p_from_class, const char *p_context, const GDScriptParser::Node *p_source, int p_depth) {
	if (p_depth > 32) {
		return; // Recursive types are resolved lazily; nothing deeper can be new.
	}
	ensure_cached_external_parser_for_class(p_type.class_type, p_from_class, p_context, p_source);
	for (const GDScriptParser::DataType &element_type : p_type.container_element_types) {
		ensure_cached_external_parsers_for_type(element_type, p_from_class, p_context, p_source, p_depth + 1);
	}
	for (const GDScriptParser::DataType &key_type : p_type.struct_key_types) {
		ensure_cached_external_parsers_for_type(key_type, p_from_class, p_context, p_source, p_depth + 1);
	}
	for (const GDScriptParser::DataType &arg_type : p_type.callable_arg_types) {
		ensure_cached_external_parsers_for_type(arg_type, p_from_class, p_context, p_source, p_depth + 1);
	}
	for (const GDScriptParser::DataType &return_type : p_type.callable_return_type) {
		ensure_cached_external_parsers_for_type(return_type, p_from_class, p_context, p_source, p_depth + 1);
	}
}

Ref<GDScriptParserRef> GDScriptAnalyzer::find_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, const Ref<GDScriptParserRef> &p_dependant_parser) {
	if (p_dependant_parser.is_null()) {
		return nullptr;
	}

	if (HashMap<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>>::Iterator E = p_dependant_parser->get_analyzer()->external_class_parser_cache.find(p_class)) {
		if (E->value.is_valid()) {
			// Silently ensure it's parsed.
			E->value->raise_status(GDScriptParserRef::PARSED);
			if (E->value->get_parser()->has_class(p_class)) {
				return E->value;
			}
		}
	}

	if (p_dependant_parser->get_parser()->has_class(p_class)) {
		return p_dependant_parser;
	}

	// Silently ensure it's parsed.
	p_dependant_parser->raise_status(GDScriptParserRef::PARSED);
	return find_cached_external_parser_for_class(p_class, p_dependant_parser->get_parser());
}

Ref<GDScriptParserRef> GDScriptAnalyzer::find_cached_external_parser_for_class(const GDScriptParser::ClassNode *p_class, GDScriptParser *p_dependant_parser) {
	if (p_dependant_parser == nullptr) {
		return nullptr;
	}

	String script_path = p_class->self_type.script_path;
	if (HashMap<String, Ref<GDScriptParserRef>>::Iterator E = p_dependant_parser->depended_parsers.find(script_path)) {
		if (E->value.is_valid()) {
			// Silently ensure it's parsed.
			E->value->raise_status(GDScriptParserRef::PARSED);
			if (E->value->get_parser()->has_class(p_class)) {
				return E->value;
			}
		}
	}

	return nullptr;
}

Ref<GDScript> GDScriptAnalyzer::get_depended_shallow_script(const String &p_path, Error &r_error) {
	// To keep a local cache of the parser for resolving external nodes later.
	const String path = ResourceUID::ensure_path(p_path);
	parser->get_depended_parser_for(path);
	Ref<GDScript> scr = GDScriptCache::get_shallow_script(path, r_error, parser->script_path);
	return scr;
}

void GDScriptAnalyzer::reduce_identifier_from_base_set_class(GDScriptParser::IdentifierNode *p_identifier, GDScriptParser::DataType p_identifier_datatype) {
	ERR_FAIL_NULL(p_identifier);

	p_identifier->type_constraint = p_identifier_datatype;
	Error err = OK;
	Ref<GDScript> scr = get_depended_shallow_script(p_identifier_datatype.script_path, err);
	if (err) {
		push_error(vformat(R"(Error while getting cache for script "%s".)", p_identifier_datatype.script_path), p_identifier);
		return;
	}
	p_identifier->reduced_value = scr->find_class(p_identifier_datatype.class_type->fqcn);
	p_identifier->is_constant = true;
}

void GDScriptAnalyzer::reduce_identifier_from_base(GDScriptParser::IdentifierNode *p_identifier, GDScriptParser::DataType *p_base) {
	if (!p_identifier->type_constraint.has_no_type()) {
		return;
	}

	GDScriptParser::DataType base;
	if (p_base == nullptr) {
		base = type_from_metatype(parser->current_class->self_type);
	} else {
		base = *p_base;
	}

	StringName name = p_identifier->name;

	if (base.kind == GDScriptParser::DataType::ENUM) {
		if (base.is_meta_type) {
			if (base.enum_values.has(name)) {
				p_identifier->type_constraint = type_from_metatype(base);
				p_identifier->is_constant = true;
				p_identifier->reduced_value = base.enum_values[name];
				return;
			}

			// Enum does not have this value, return.
			return;
		} else {
			push_error(R"(Cannot get property from enum value.)", p_identifier);
			return;
		}
	}

	if (base.kind == GDScriptParser::DataType::BUILTIN) {
		if (base.is_meta_type) {
			bool valid = false;

			if (Variant::has_constant(base.builtin_type, name)) {
				valid = true;

				const Variant constant_value = Variant::get_constant_value(base.builtin_type, name);

				p_identifier->is_constant = true;
				p_identifier->reduced_value = constant_value;
				p_identifier->type_constraint = type_from_variant(constant_value, p_identifier);
			}

			if (!valid) {
				const StringName enum_name = Variant::get_enum_for_enumeration(base.builtin_type, name);
				if (enum_name != StringName()) {
					valid = true;

					p_identifier->is_constant = true;
					p_identifier->reduced_value = Variant::get_enum_value(base.builtin_type, enum_name, name);
					p_identifier->type_constraint = make_builtin_enum_type(enum_name, base.builtin_type, false);
				}
			}

			if (!valid && Variant::has_enum(base.builtin_type, name)) {
				valid = true;

				p_identifier->type_constraint = make_builtin_enum_type(name, base.builtin_type, true);
			}

			if (!valid && base.is_hard_type()) {
#ifdef SUGGEST_GODOT4_RENAMES
				String rename_hint;
				if (GLOBAL_GET_CACHED(bool, "debug/gdscript/warnings/renamed_in_godot_4_hint")) {
					const char *renamed_identifier_name = check_for_renamed_identifier(name, p_identifier->type);
					if (renamed_identifier_name) {
						rename_hint = " " + vformat(R"(Did you mean to use "%s"?)", renamed_identifier_name);
					}
				}
				push_error(vformat(R"(Cannot find member "%s" in base "%s".%s)", name, base.to_string(), rename_hint), p_identifier);
#else
				push_error(vformat(R"(Cannot find member "%s" in base "%s".)", name, base.to_string()), p_identifier);
#endif // SUGGEST_GODOT4_RENAMES
			}
		} else {
			switch (base.builtin_type) {
				case Variant::NIL: {
					if (base.is_hard_type()) {
						push_error(vformat(R"(Cannot get property "%s" on a null object.)", name), p_identifier);
					}
					return;
				}
				case Variant::DICTIONARY: {
					GDScriptParser::DataType dummy;
					dummy.kind = GDScriptParser::DataType::VARIANT;
					p_identifier->type_constraint = dummy;
					return;
				}
				default: {
					Callable::CallError temp;
					Variant dummy;
					Variant::construct(base.builtin_type, dummy, nullptr, 0, temp);
					List<PropertyInfo> properties;
					dummy.get_property_list(&properties);
					for (const PropertyInfo &prop : properties) {
						if (prop.name == name) {
							p_identifier->type_constraint = type_from_property(prop, false, p_identifier);
							return;
						}
					}
					if (Variant::has_builtin_method(base.builtin_type, name)) {
						p_identifier->type_constraint = make_callable_type(Variant::get_builtin_method_info(base.builtin_type, name));
						set_callable_signature_from_method_info(p_identifier->type_constraint, Variant::get_builtin_method_info(base.builtin_type, name), p_identifier);
						return;
					}
					if (base.is_hard_type()) {
#ifdef SUGGEST_GODOT4_RENAMES
						String rename_hint;
						if (GLOBAL_GET_CACHED(bool, "debug/gdscript/warnings/renamed_in_godot_4_hint")) {
							const char *renamed_identifier_name = check_for_renamed_identifier(name, p_identifier->type);
							if (renamed_identifier_name) {
								rename_hint = " " + vformat(R"(Did you mean to use "%s"?)", renamed_identifier_name);
							}
						}
						push_error(vformat(R"(Cannot find member "%s" in base "%s".%s)", name, base.to_string(), rename_hint), p_identifier);
#else
						push_error(vformat(R"(Cannot find member "%s" in base "%s".)", name, base.to_string()), p_identifier);
#endif // SUGGEST_GODOT4_RENAMES
					}
				}
			}
		}
		return;
	}

	GDScriptParser::ClassNode *base_class = base.class_type;
	List<GDScriptParser::ClassNode *> script_classes;
	bool is_base = true;

	if (base_class != nullptr) {
		get_class_node_current_scope_classes(base_class, &script_classes, p_identifier);
	}

	bool is_constructor = base.is_meta_type && p_identifier->name == SNAME("new");

	for (GDScriptParser::ClassNode *script_class : script_classes) {
		if (p_base == nullptr && script_class->identifier && script_class->identifier->name == name) {
			reduce_identifier_from_base_set_class(p_identifier, script_class->self_type);
			if (script_class->outer != nullptr) {
				p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CLASS;
			}
			return;
		}

		if (is_constructor) {
			name = "_init";
		}

		if (script_class->has_member(name)) {
			resolve_class_member(script_class, name, p_identifier);

			GDScriptParser::ClassNode::Member member = script_class->get_member(name);
			switch (member.type) {
				case GDScriptParser::ClassNode::Member::CONSTANT: {
					p_identifier->type_constraint = member.get_datatype();
					p_identifier->is_constant = true;
					p_identifier->reduced_value = member.constant->initializer->reduced_value;
					p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
					p_identifier->constant_source = member.constant;
					return;
				}

				case GDScriptParser::ClassNode::Member::ENUM_VALUE: {
					p_identifier->type_constraint = member.get_datatype();
					p_identifier->is_constant = true;
					p_identifier->reduced_value = member.enum_value.value;
					p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
					return;
				}

				case GDScriptParser::ClassNode::Member::ENUM: {
					p_identifier->type_constraint = member.get_datatype();
					p_identifier->is_constant = true;
					p_identifier->reduced_value = member.m_enum->dictionary;
					p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
					return;
				}

				case GDScriptParser::ClassNode::Member::VARIABLE: {
					if (is_base && (!base.is_meta_type || member.variable->is_static)) {
						p_identifier->type_constraint = member.get_datatype();
						p_identifier->source = member.variable->is_static ? GDScriptParser::IdentifierNode::STATIC_VARIABLE : GDScriptParser::IdentifierNode::MEMBER_VARIABLE;
						p_identifier->variable_source = member.variable;
						member.variable->usages += 1;
						return;
					}
				} break;

				case GDScriptParser::ClassNode::Member::SIGNAL: {
					if (is_base && !base.is_meta_type) {
						p_identifier->type_constraint = member.get_datatype();
						p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_SIGNAL;
						p_identifier->signal_source = member.signal;
						member.signal->usages += 1;
						return;
					}
				} break;

				case GDScriptParser::ClassNode::Member::FUNCTION: {
					if (is_base && (!base.is_meta_type || member.function->is_static || is_constructor)) {
						p_identifier->type_constraint = make_callable_type(member.function->info);
						if (member.function->resolved_signature) {
							set_callable_signature_from_function(p_identifier->type_constraint, member.function);
						} else {
							set_callable_signature_from_method_info(p_identifier->type_constraint, member.function->info, p_identifier);
							// The return type isn't known yet (the info of an unresolved function would make it look like `void`).
							p_identifier->type_constraint.callable_return_type.clear();
						}
						p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_FUNCTION;
						p_identifier->function_source = member.function;
						p_identifier->function_source_is_static = member.function->is_static;
						return;
					}
				} break;

				case GDScriptParser::ClassNode::Member::CLASS: {
					reduce_identifier_from_base_set_class(p_identifier, member.get_datatype());
					p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CLASS;
					return;
				}

				default: {
					// Do nothing
				}
			}
		}

		if (is_base) {
			is_base = script_class->base_type.class_type != nullptr;
			if (!is_base && p_base != nullptr) {
				break;
			}
		}
	}

	// Check non-GDScript scripts.
	Ref<Script> script_type = base.script_type;

	if (base_class == nullptr && script_type.is_valid()) {
		List<PropertyInfo> property_list;
		script_type->get_script_property_list(&property_list);

		for (const PropertyInfo &property_info : property_list) {
			if (property_info.name != p_identifier->name) {
				continue;
			}

			const GDScriptParser::DataType property_type = GDScriptAnalyzer::type_from_property(property_info, false, p_identifier);

			p_identifier->type_constraint = property_type;
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_VARIABLE;
			return;
		}

		MethodInfo method_info = script_type->get_method_info(p_identifier->name);

		if (method_info.name == p_identifier->name) {
			p_identifier->type_constraint = make_callable_type(method_info);
			set_callable_signature_from_method_info(p_identifier->type_constraint, method_info, p_identifier);
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_FUNCTION;
			p_identifier->function_source_is_static = method_info.flags & METHOD_FLAG_STATIC;
			return;
		}

		List<MethodInfo> signal_list;
		script_type->get_script_signal_list(&signal_list);

		for (const MethodInfo &signal_info : signal_list) {
			if (signal_info.name != p_identifier->name) {
				continue;
			}

			const GDScriptParser::DataType signal_type = make_signal_type(signal_info);

			p_identifier->type_constraint = signal_type;
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_SIGNAL;
			return;
		}

		HashMap<StringName, Variant> constant_map;
		script_type->get_constants(&constant_map);

		if (constant_map.has(p_identifier->name)) {
			Variant constant = constant_map.get(p_identifier->name);

			p_identifier->type_constraint = make_builtin_meta_type(constant.get_type());
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
			return;
		}
	}

	// Check native members. No need for native class recursion because Node exposes all Object's properties.
	const StringName &native = base.native_type;

	if (class_exists(native)) {
		if (is_constructor) {
			name = "_init";
		}

		MethodInfo method_info;
		if (ClassDB::has_property(native, name)) {
			StringName getter_name = ClassDB::get_property_getter(native, name);
			const MethodBind *getter = ClassDB::get_method(native, getter_name);
			if (getter != nullptr) {
				bool has_setter = ClassDB::get_property_setter(native, name) != StringName();
				GDScriptParser::DataType ptype = type_from_property(getter->get_return_info(), false, p_identifier);
				ptype.is_read_only = !has_setter;
				p_identifier->type_constraint = ptype;
				p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
			}
			return;
		}
		if (ClassDB::get_method_info(native, name, &method_info)) {
			// Method is callable.
			p_identifier->type_constraint = make_callable_type(method_info);
			set_callable_signature_from_method_info(p_identifier->type_constraint, method_info, p_identifier);
			p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
			return;
		}
		if (ClassDB::get_signal(native, name, &method_info)) {
			// Signal is a type too.
			p_identifier->type_constraint = make_signal_type(method_info);
			p_identifier->source = GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
			return;
		}
		if (ClassDB::has_enum(native, name)) {
			p_identifier->type_constraint = make_native_enum_type(name, native);
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;
			return;
		}
		bool valid = false;

		int64_t int_constant = ClassDB::get_integer_constant(native, name, &valid);
		if (valid) {
			p_identifier->is_constant = true;
			p_identifier->reduced_value = int_constant;
			p_identifier->source = GDScriptParser::IdentifierNode::MEMBER_CONSTANT;

			// Check whether this constant, which exists, belongs to an enum
			StringName enum_name = ClassDB::get_integer_constant_enum(native, name);
			if (enum_name != StringName()) {
				p_identifier->type_constraint = make_native_enum_type(enum_name, native, false);
			} else {
				p_identifier->type_constraint = type_from_variant(int_constant, p_identifier);
			}
		}
	}
}

void GDScriptAnalyzer::reduce_identifier(GDScriptParser::IdentifierNode *p_identifier, bool can_be_builtin) {
	// TODO: This is an opportunity to further infer types.

	// Check if we are inside an enum. This allows enum values to access other elements of the same enum.
	if (current_enum) {
		for (const GDScriptParser::EnumNode::Value &element : current_enum->values) {
			if (element.identifier->name == p_identifier->name) {
				StringName enum_name = current_enum->identifier ? current_enum->identifier->name : UNNAMED_ENUM;
				GDScriptParser::DataType type = make_class_enum_type(enum_name, parser->current_class, parser->script_path, false);
				if (element.parent_enum->identifier) {
					type.enum_type = element.parent_enum->identifier->name;
				}
				p_identifier->type_constraint = type;

				if (element.resolved) {
					p_identifier->is_constant = true;
					p_identifier->reduced_value = element.value;
				} else {
					push_error(R"(Cannot use another enum element before it was declared.)", p_identifier);
				}
				return; // Found anyway.
			}
		}
	}

	bool found_source = false;
	// Check if identifier is local.
	// If that's the case, the declaration already was solved before.
	switch (p_identifier->source) {
		case GDScriptParser::IdentifierNode::FUNCTION_PARAMETER:
			p_identifier->type_constraint = p_identifier->parameter_source->type_constraint;
			found_source = true;
			p_identifier->parameter_source->usages++;
			break;
		case GDScriptParser::IdentifierNode::LOCAL_CONSTANT:
			p_identifier->constant_source->usages++;
			[[fallthrough]];
		case GDScriptParser::IdentifierNode::MEMBER_CONSTANT:
			p_identifier->type_constraint = p_identifier->constant_source->type_constraint;
			p_identifier->is_constant = true;
			// TODO: Constant should have a value on the node itself.
			p_identifier->reduced_value = p_identifier->constant_source->initializer->reduced_value;
			found_source = true;
			break;
		case GDScriptParser::IdentifierNode::MEMBER_SIGNAL:
			p_identifier->signal_source->usages++;
			[[fallthrough]];
		case GDScriptParser::IdentifierNode::INHERITED_VARIABLE:
			mark_lambda_use_self();
			break;
		case GDScriptParser::IdentifierNode::MEMBER_VARIABLE:
			mark_lambda_use_self();
			[[fallthrough]];
		case GDScriptParser::IdentifierNode::LOCAL_VARIABLE:
			p_identifier->variable_source->usages++;
			[[fallthrough]];
		case GDScriptParser::IdentifierNode::STATIC_VARIABLE:
			p_identifier->type_constraint = p_identifier->variable_source->type_constraint;
			found_source = true;
#ifdef DEBUG_ENABLED
			if (p_identifier->variable_source && p_identifier->variable_source->assignments == 0 && !(p_identifier->type_constraint.is_hard_type() && p_identifier->type_constraint.kind == GDScriptParser::DataType::BUILTIN)) {
				parser->push_warning(p_identifier, GDScriptWarning::UNASSIGNED_VARIABLE, p_identifier->name);
			}
#endif // DEBUG_ENABLED
			break;
		case GDScriptParser::IdentifierNode::LOCAL_ITERATOR:
			p_identifier->type_constraint = p_identifier->bind_source->type_constraint;
			found_source = true;
			p_identifier->bind_source->usages++;
			break;
		case GDScriptParser::IdentifierNode::LOCAL_BIND: {
			GDScriptParser::DataType result = p_identifier->bind_source->type_constraint;
			result.is_constant = true;
			p_identifier->type_constraint = result;
			found_source = true;
			p_identifier->bind_source->usages++;
		} break;
		case GDScriptParser::IdentifierNode::UNDEFINED_SOURCE:
		case GDScriptParser::IdentifierNode::MEMBER_FUNCTION:
		case GDScriptParser::IdentifierNode::MEMBER_CLASS:
		case GDScriptParser::IdentifierNode::NATIVE_CLASS:
			break;
	}

#ifdef DEBUG_ENABLED
	if (!found_source && p_identifier->suite != nullptr && p_identifier->suite->has_local(p_identifier->name)) {
		parser->push_warning(p_identifier, GDScriptWarning::CONFUSABLE_LOCAL_USAGE, p_identifier->name);
	}
#endif // DEBUG_ENABLED

	// Not a local, so check members.

	if (!found_source) {
		reduce_identifier_from_base(p_identifier);
		if (p_identifier->source != GDScriptParser::IdentifierNode::UNDEFINED_SOURCE || p_identifier->type_constraint.is_set()) {
			// Found.
			found_source = true;
		}
	}

	if (found_source) {
		const bool source_is_instance_variable = p_identifier->source == GDScriptParser::IdentifierNode::MEMBER_VARIABLE || p_identifier->source == GDScriptParser::IdentifierNode::INHERITED_VARIABLE;
		const bool source_is_instance_function = p_identifier->source == GDScriptParser::IdentifierNode::MEMBER_FUNCTION && !p_identifier->function_source_is_static;
		const bool source_is_signal = p_identifier->source == GDScriptParser::IdentifierNode::MEMBER_SIGNAL;

		if (static_context && (source_is_instance_variable || source_is_instance_function || source_is_signal)) {
			// Get the parent function above any lambda.
			GDScriptParser::FunctionNode *parent_function = parser->current_function;
			while (parent_function && parent_function->source_lambda) {
				parent_function = parent_function->source_lambda->parent_function;
			}

			String source_type;
			if (source_is_instance_variable) {
				source_type = "non-static variable";
			} else if (source_is_instance_function) {
				source_type = "non-static function";
			} else { // source_is_signal
				source_type = "signal";
			}

			if (parent_function) {
				push_error(vformat(R"*(Cannot access %s "%s" from the static function "%s()".)*", source_type, p_identifier->name, parent_function->identifier->name), p_identifier);
			} else {
				push_error(vformat(R"*(Cannot access %s "%s" from a static variable initializer.)*", source_type, p_identifier->name), p_identifier);
			}
		}

		if (current_lambda != nullptr) {
			// If the identifier is a member variable (including the native class properties), member function, or a signal,
			// we consider the lambda to be using `self`, so we keep a reference to the current instance.
			if (source_is_instance_variable || source_is_instance_function || source_is_signal) {
				mark_lambda_use_self();
				return; // No need to capture.
			}

			switch (p_identifier->source) {
				case GDScriptParser::IdentifierNode::FUNCTION_PARAMETER:
				case GDScriptParser::IdentifierNode::LOCAL_VARIABLE:
				case GDScriptParser::IdentifierNode::LOCAL_ITERATOR:
				case GDScriptParser::IdentifierNode::LOCAL_BIND:
					break; // Need to capture.
				case GDScriptParser::IdentifierNode::UNDEFINED_SOURCE: // A global.
				case GDScriptParser::IdentifierNode::LOCAL_CONSTANT:
				case GDScriptParser::IdentifierNode::MEMBER_VARIABLE:
				case GDScriptParser::IdentifierNode::MEMBER_CONSTANT:
				case GDScriptParser::IdentifierNode::MEMBER_FUNCTION:
				case GDScriptParser::IdentifierNode::MEMBER_SIGNAL:
				case GDScriptParser::IdentifierNode::MEMBER_CLASS:
				case GDScriptParser::IdentifierNode::INHERITED_VARIABLE:
				case GDScriptParser::IdentifierNode::STATIC_VARIABLE:
				case GDScriptParser::IdentifierNode::NATIVE_CLASS:
					return; // No need to capture.
			}

			GDScriptParser::FunctionNode *function_test = current_lambda->function;
			// Make sure we aren't capturing variable in the same lambda.
			// This also add captures for nested lambdas.
			while (function_test != nullptr && function_test != p_identifier->source_function && function_test->source_lambda != nullptr && !function_test->source_lambda->captures_indices.has(p_identifier->name)) {
				function_test->source_lambda->captures_indices[p_identifier->name] = function_test->source_lambda->captures.size();
				function_test->source_lambda->captures.push_back(p_identifier);
				function_test = function_test->source_lambda->parent_function;
			}
		}

		return;
	}

	StringName name = p_identifier->name;
	p_identifier->source = GDScriptParser::IdentifierNode::UNDEFINED_SOURCE;

	// Not a local or a member, so check globals.

	Variant::Type builtin_type = GDScriptParser::get_builtin_type(name);
	if (builtin_type < Variant::VARIANT_MAX) {
		if (can_be_builtin) {
			p_identifier->type_constraint = make_builtin_meta_type(builtin_type);
			return;
		} else {
			push_error(R"(Builtin type cannot be used as a name on its own.)", p_identifier);
		}
	}

	if (class_exists(name)) {
		p_identifier->source = GDScriptParser::IdentifierNode::NATIVE_CLASS;
		p_identifier->type_constraint = make_native_meta_type(name);
		return;
	}

	if (ScriptServer::is_global_class(name)) {
		p_identifier->type_constraint = make_global_class_meta_type(name, p_identifier);
		return;
	}

	// Try singletons.
	// Do this before globals because this might be a singleton loading another one before it's compiled.
	if (ProjectSettings::get_singleton()->has_autoload(name)) {
		const ProjectSettings::AutoloadInfo &autoload = ProjectSettings::get_singleton()->get_autoload(name);
		if (autoload.is_singleton) {
			// Singleton exists, so it's at least a Node.
			GDScriptParser::DataType result;
			result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			result.kind = GDScriptParser::DataType::NATIVE;
			result.builtin_type = Variant::OBJECT;
			result.native_type = SNAME("Node");
			if (ResourceLoader::get_resource_type(autoload.path) == "GDScript") {
				Ref<GDScriptParserRef> single_parser = parser->get_depended_parser_for(autoload.path);
				if (single_parser.is_valid()) {
					Error err = single_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
					if (err == OK) {
						result = type_from_metatype(single_parser->get_parser()->head->self_type);
					}
				}
			} else if (ResourceLoader::get_resource_type(autoload.path) == "PackedScene") {
				if (GDScriptLanguage::get_singleton()->has_any_global_constant(name)) {
					Variant constant = GDScriptLanguage::get_singleton()->get_any_global_constant(name);
					Node *node = Object::cast_to<Node>(constant);
					if (node != nullptr) {
						Ref<GDScript> scr = node->get_script();
						if (scr.is_valid()) {
							Ref<GDScriptParserRef> single_parser = parser->get_depended_parser_for(scr->get_script_path());
							if (single_parser.is_valid()) {
								Error err = single_parser->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
								if (err == OK) {
									result = type_from_metatype(single_parser->get_parser()->head->self_type);
								}
							}
						}
					}
				}
			}
			result.is_constant = true;
			p_identifier->type_constraint = result;
			return;
		}
	}

	if (CoreConstants::is_global_constant(name)) {
		int index = CoreConstants::get_global_constant_index(name);
		StringName enum_name = CoreConstants::get_global_constant_enum(index);
		int64_t value = CoreConstants::get_global_constant_value(index);
		if (enum_name != StringName()) {
			p_identifier->type_constraint = make_global_enum_type(enum_name, StringName(), false);
		} else {
			p_identifier->type_constraint = type_from_variant(value, p_identifier);
		}
		p_identifier->is_constant = true;
		p_identifier->reduced_value = value;
		return;
	}

	if (GDScriptLanguage::get_singleton()->has_any_global_constant(name)) {
		Variant constant = GDScriptLanguage::get_singleton()->get_any_global_constant(name);
		p_identifier->type_constraint = type_from_variant(constant, p_identifier);
		p_identifier->is_constant = true;
		p_identifier->reduced_value = constant;
		return;
	}

	if (CoreConstants::is_global_enum(name)) {
		p_identifier->type_constraint = make_global_enum_type(name, StringName(), true);
		if (!can_be_builtin) {
			push_error(vformat(R"(Global enum "%s" cannot be used on its own.)", name), p_identifier);
		}
		return;
	}

	if (Variant::has_utility_function(name) || GDScriptUtilityFunctions::function_exists(name)) {
		p_identifier->is_constant = true;
		p_identifier->reduced_value = Callable(memnew(GDScriptUtilityCallable(name)));
		MethodInfo method_info;
		if (GDScriptUtilityFunctions::function_exists(name)) {
			method_info = GDScriptUtilityFunctions::get_function_info(name);
		} else {
			method_info = Variant::get_utility_function_info(name);
		}
		p_identifier->type_constraint = make_callable_type(method_info);
		set_callable_signature_from_method_info(p_identifier->type_constraint, method_info, p_identifier);
		return;
	}

	// Allow "Variant" here since it might be used for nested enums.
	if (can_be_builtin && name == SNAME("Variant")) {
		GDScriptParser::DataType variant;
		variant.kind = GDScriptParser::DataType::VARIANT;
		variant.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		variant.is_meta_type = true;
		variant.is_pseudo_type = true;
		p_identifier->type_constraint = variant;
		return;
	}

	// Not found.
#ifdef SUGGEST_GODOT4_RENAMES
	String rename_hint;
	if (GLOBAL_GET_CACHED(bool, "debug/gdscript/warnings/renamed_in_godot_4_hint")) {
		const char *renamed_identifier_name = check_for_renamed_identifier(name, p_identifier->type);
		if (renamed_identifier_name) {
			rename_hint = " " + vformat(R"(Did you mean to use "%s"?)", renamed_identifier_name);
		}
	}
	push_error(vformat(R"(Identifier "%s" not declared in the current scope.%s)", name, rename_hint), p_identifier);
#else
	push_error(vformat(R"(Identifier "%s" not declared in the current scope.)", name), p_identifier);
#endif // SUGGEST_GODOT4_RENAMES
	GDScriptParser::DataType dummy;
	dummy.kind = GDScriptParser::DataType::VARIANT;
	p_identifier->type_constraint = dummy; // Just so type is set to something.
}

void GDScriptAnalyzer::reduce_lambda(GDScriptParser::LambdaNode *p_lambda) {
	// Lambda is always a Callable.
	GDScriptParser::DataType lambda_type;
	lambda_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
	lambda_type.kind = GDScriptParser::DataType::BUILTIN;
	lambda_type.builtin_type = Variant::CALLABLE;
	p_lambda->type_constraint = lambda_type;

	if (p_lambda->function == nullptr) {
		return;
	}

	GDScriptParser::LambdaNode *previous_lambda = current_lambda;
	current_lambda = p_lambda;
	resolve_function_signature(p_lambda->function, p_lambda, true);
	current_lambda = previous_lambda;

	// The lambda signature is known, so it can be checked against typed callables (`Callable[int, String]`).
	set_callable_signature_from_function(lambda_type, p_lambda->function);
	p_lambda->type_constraint = lambda_type;

	pending_body_resolution_lambdas.push_back(p_lambda);
}

void GDScriptAnalyzer::reduce_literal(GDScriptParser::LiteralNode *p_literal) {
	p_literal->reduced_value = p_literal->value;
	p_literal->is_constant = true;

	p_literal->type_constraint = type_from_variant(p_literal->reduced_value, p_literal);
}

void GDScriptAnalyzer::reduce_preload(GDScriptParser::PreloadNode *p_preload) {
	if (!p_preload->path) {
		return;
	}

	reduce_expression(p_preload->path);

	if (!p_preload->path->is_constant) {
		push_error("Preloaded path must be a constant string.", p_preload->path);
		return;
	}

	if (!Variant::can_convert_strict(p_preload->path->reduced_value.get_type(), Variant::STRING)) {
		push_error("Preloaded path must be a constant string.", p_preload->path);
	} else {
		p_preload->resolved_path = p_preload->path->reduced_value;
		// TODO: Save this as script dependency.
		if (p_preload->resolved_path.is_relative_path()) {
			p_preload->resolved_path = parser->script_path.get_base_dir().path_join(p_preload->resolved_path);
		}
		p_preload->resolved_path = p_preload->resolved_path.simplify_path();
		if (!ResourceLoader::exists(p_preload->resolved_path)) {
			Ref<FileAccess> file_check = FileAccess::create(FileAccess::ACCESS_RESOURCES);

			if (file_check->file_exists(p_preload->resolved_path)) {
				push_error(vformat(R"(Preload file "%s" has no resource loaders (unrecognized file extension).)", p_preload->resolved_path), p_preload->path);
			} else {
				push_error(vformat(R"(Preload file "%s" does not exist.)", p_preload->resolved_path), p_preload->path);
			}
		} else {
			// TODO: Don't load if validating: use completion cache.

			// Must load GDScript separately to permit cyclic references
			// as ResourceLoader::load() detects and rejects those.
			const String &res_type = ResourceLoader::get_resource_type(p_preload->resolved_path);
			if (res_type == "GDScript") {
				Error err = OK;
				Ref<GDScript> res = get_depended_shallow_script(p_preload->resolved_path, err);
				p_preload->resource = res;
				if (err != OK) {
					push_error(vformat(R"(Could not preload resource script "%s".)", p_preload->resolved_path), p_preload->path);
				}
			} else {
				Error err = OK;
				p_preload->resource = ResourceLoader::load(p_preload->resolved_path, res_type, ResourceFormatLoader::CACHE_MODE_REUSE, &err);
				if (err == ERR_BUSY) {
					p_preload->resource = ResourceLoader::ensure_resource_ref_override_for_outer_load(p_preload->resolved_path, res_type);
				}
				if (p_preload->resource.is_null()) {
					push_error(vformat(R"(Could not preload resource file "%s".)", p_preload->resolved_path), p_preload->path);
				}
			}
		}
	}

	p_preload->is_constant = true;
	p_preload->reduced_value = p_preload->resource;
	p_preload->type_constraint = type_from_variant(p_preload->reduced_value, p_preload);

	// TODO: Not sure if this is necessary anymore.
	// 'type_from_variant()' should call 'resolve_class_inheritance()' which would call 'ensure_cached_external_parser_for_class()'
	// Better safe than sorry.
	ensure_cached_external_parser_for_class(p_preload->type_constraint.class_type, nullptr, "Trying to resolve preload", p_preload);
}

void GDScriptAnalyzer::reduce_self(GDScriptParser::SelfNode *p_self) {
	p_self->is_constant = false;
	p_self->type_constraint = type_from_metatype(parser->current_class->self_type);
	mark_lambda_use_self();
}

void GDScriptAnalyzer::reduce_subscript(GDScriptParser::SubscriptNode *p_subscript, bool p_can_be_pseudo_type) {
	if (p_subscript->base == nullptr) {
		return;
	}
	if (p_subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
		reduce_identifier(static_cast<GDScriptParser::IdentifierNode *>(p_subscript->base), true);
	} else if (p_subscript->base->type == GDScriptParser::Node::SUBSCRIPT) {
		reduce_subscript(static_cast<GDScriptParser::SubscriptNode *>(p_subscript->base), true);
	} else {
		reduce_expression(p_subscript->base);
	}

	GDScriptParser::DataType result_type;

	if (p_subscript->is_attribute) {
		if (p_subscript->attribute == nullptr) {
			return;
		}

		GDScriptParser::DataType base_type = p_subscript->base->type_constraint;
		bool valid = false;

		// If the base is a metatype, use the analyzer instead.
		if (p_subscript->base->is_constant && !base_type.is_meta_type) {
			// GH-92534. If the base is a GDScript, use the analyzer instead.
			bool base_is_gdscript = false;
			if (p_subscript->base->reduced_value.get_type() == Variant::OBJECT) {
				Ref<GDScript> gdscript = Object::cast_to<GDScript>(p_subscript->base->reduced_value.get_validated_object());
				if (gdscript.is_valid()) {
					base_is_gdscript = true;
					// Makes a metatype from a constant GDScript, since `base_type` is not a metatype.
					GDScriptParser::DataType base_type_meta = type_from_variant(gdscript, p_subscript);
					// First try to reduce the attribute from the metatype.
					reduce_identifier_from_base(p_subscript->attribute, &base_type_meta);
					GDScriptParser::DataType attr_type = p_subscript->attribute->type_constraint;
					if (attr_type.is_set()) {
						valid = !attr_type.is_pseudo_type || p_can_be_pseudo_type;
						result_type = attr_type;
						p_subscript->is_constant = p_subscript->attribute->is_constant;
						p_subscript->reduced_value = p_subscript->attribute->reduced_value;
					}
					if (!valid) {
						// If unsuccessful, reset and return to the normal route.
						p_subscript->attribute->type_constraint = GDScriptParser::DataType();
					}
				}
			}
			if (!base_is_gdscript) {
				// Just try to get it.
				Variant value = p_subscript->base->reduced_value.get_named(p_subscript->attribute->name, valid);
				if (valid) {
					p_subscript->is_constant = true;
					p_subscript->reduced_value = value;
					result_type = type_from_variant(value, p_subscript);
				}
			}
		}

		if (valid) {
			// Do nothing.
		} else if (base_type.is_struct_type()) {
			// Struct key access (`value.key`).
			const int key_index = base_type.find_struct_key(p_subscript->attribute->name);
			if (key_index >= 0) {
				valid = true;
				result_type = get_struct_key_read_type(base_type, key_index);
				p_subscript->attribute->type_constraint = result_type;
			} else {
				// Also with `value?.key`: optional chaining only skips a `null` value, the key must exist.
				push_error(vformat(R"(Key "%s" does not exist in struct type "%s".)", p_subscript->attribute->name, base_type.to_string()), p_subscript->attribute);
				valid = true; // Avoid a second error.
				result_type.kind = GDScriptParser::DataType::VARIANT;
			}
		} else if (base_type.is_variant() || !base_type.is_hard_type()) {
			valid = !base_type.is_pseudo_type || p_can_be_pseudo_type;
			result_type.kind = GDScriptParser::DataType::VARIANT;
			if (base_type.is_variant() && base_type.is_hard_type() && base_type.is_meta_type && base_type.is_pseudo_type) {
				// Special case: it may be a global enum with pseudo base (e.g. Variant.Type).
				String enum_name;
				if (p_subscript->base->type == GDScriptParser::Node::IDENTIFIER) {
					enum_name = String(static_cast<GDScriptParser::IdentifierNode *>(p_subscript->base)->name) + ENUM_SEPARATOR + String(p_subscript->attribute->name);
				}
				if (CoreConstants::is_global_enum(enum_name)) {
					result_type = make_global_enum_type(enum_name, StringName());
				} else {
					valid = false;
					mark_node_unsafe(p_subscript);
				}
			} else {
				mark_node_unsafe(p_subscript);
			}
		} else {
			reduce_identifier_from_base(p_subscript->attribute, &base_type);
			GDScriptParser::DataType attr_type = p_subscript->attribute->type_constraint;
			if (attr_type.is_set()) {
				if (base_type.builtin_type == Variant::DICTIONARY && base_type.has_container_element_types()) {
					Variant::Type key_type = base_type.get_container_element_type_or_variant(0).builtin_type;
					valid = key_type == Variant::NIL || key_type == Variant::STRING || key_type == Variant::STRING_NAME;
					if (base_type.has_container_element_type(1)) {
						result_type = base_type.get_container_element_type(1);
						result_type.type_source = base_type.type_source;
					} else {
						result_type.builtin_type = Variant::NIL;
						result_type.kind = GDScriptParser::DataType::VARIANT;
						result_type.type_source = GDScriptParser::DataType::UNDETECTED;
					}
				} else {
					valid = !attr_type.is_pseudo_type || p_can_be_pseudo_type;
					result_type = attr_type;
					p_subscript->is_constant = p_subscript->attribute->is_constant;
					p_subscript->reduced_value = p_subscript->attribute->reduced_value;
				}
			} else if (!base_type.is_meta_type || !base_type.is_constant) {
				valid = base_type.kind != GDScriptParser::DataType::BUILTIN;
#ifdef DEBUG_ENABLED
				if (valid) {
					parser->push_warning(p_subscript, GDScriptWarning::UNSAFE_PROPERTY_ACCESS, p_subscript->attribute->name, base_type.to_string());
				}
#endif // DEBUG_ENABLED
				result_type.kind = GDScriptParser::DataType::VARIANT;
				mark_node_unsafe(p_subscript);
			}
		}

		// `value?.member` is checked like `value.member`: optional chaining only skips a `null` value.
		if (!valid) {
			GDScriptParser::DataType attr_type = p_subscript->attribute->type_constraint;
			if (!p_can_be_pseudo_type && (attr_type.is_pseudo_type || result_type.is_pseudo_type)) {
				push_error(vformat(R"(Type "%s" in base "%s" cannot be used on its own.)", p_subscript->attribute->name, type_from_metatype(base_type).to_string()), p_subscript->attribute);
			} else {
				push_error(vformat(R"(Cannot find member "%s" in base "%s".)", p_subscript->attribute->name, type_from_metatype(base_type).to_string()), p_subscript->attribute);
			}
			result_type.kind = GDScriptParser::DataType::VARIANT;
		}
	} else {
		if (p_subscript->index == nullptr) {
			return;
		}
		reduce_expression(p_subscript->index);

		if (p_subscript->base->is_constant && p_subscript->index->is_constant) {
			// Just try to get it.
			bool valid = false;
			// TODO: Check if `p_subscript->base->reduced_value` is GDScript.
			Variant value = p_subscript->base->reduced_value.get(p_subscript->index->reduced_value, &valid);
			const GDScriptParser::DataType &constant_base_type = p_subscript->base->type_constraint;
			const int constant_key_index = (!valid && constant_base_type.is_struct_type() && (p_subscript->index->reduced_value.get_type() == Variant::STRING || p_subscript->index->reduced_value.get_type() == Variant::STRING_NAME)) ? constant_base_type.find_struct_key(p_subscript->index->reduced_value.operator StringName()) : -1;
			if (constant_key_index >= 0 && constant_base_type.struct_key_optional[constant_key_index]) {
				// Missing optional key of a constant struct: its default value, or `null`.
				Variant default_value;
				constant_base_type.get_struct_key_default(constant_key_index, default_value);
				p_subscript->is_constant = true;
				p_subscript->reduced_value = default_value;
				result_type = get_struct_key_read_type(constant_base_type, constant_key_index);
			} else if (!valid && p_subscript->is_optional) {
				// `CONSTANT?.[index]`: a missing key or index gives `null`.
				p_subscript->is_constant = true;
				p_subscript->reduced_value = Variant();
				result_type = type_from_variant(Variant(), p_subscript);
			} else if (!valid) {
				push_error(vformat(R"(Cannot get index "%s" from "%s".)", p_subscript->index->reduced_value, p_subscript->base->reduced_value), p_subscript->index);
				result_type.kind = GDScriptParser::DataType::VARIANT;
			} else {
				p_subscript->is_constant = true;
				p_subscript->reduced_value = value;
				result_type = type_from_variant(value, p_subscript);
			}
		} else {
			GDScriptParser::DataType base_type = p_subscript->base->type_constraint;
			GDScriptParser::DataType index_type = p_subscript->index->type_constraint;

			if (base_type.is_variant()) {
				result_type.kind = GDScriptParser::DataType::VARIANT;
				mark_node_unsafe(p_subscript);
			} else if (base_type.is_struct_type() && p_subscript->index->is_constant && (p_subscript->index->reduced_value.get_type() == Variant::STRING || p_subscript->index->reduced_value.get_type() == Variant::STRING_NAME)) {
				// Struct key access with a constant key (`value["key"]`).
				const StringName key = p_subscript->index->reduced_value.operator StringName();
				const int key_index = base_type.find_struct_key(key);
				if (key_index >= 0) {
					result_type = get_struct_key_read_type(base_type, key_index);
				} else {
					// Also with `value?.["key"]`: optional chaining only skips a `null` value, the key must exist.
					push_error(vformat(R"(Key "%s" does not exist in struct type "%s".)", key, base_type.to_string()), p_subscript->index);
					result_type.kind = GDScriptParser::DataType::VARIANT;
				}
			} else if (base_type.is_struct_type() && base_type.has_int_struct_keys() && p_subscript->index->is_constant && p_subscript->index->reduced_value.get_type() == Variant::INT) {
				// Int key access of `DictionaryWithKeys[List[0, 1], Type]` with a constant key (`value[0]`).
				const int key_index = base_type.find_struct_key_value(p_subscript->index->reduced_value);
				if (key_index >= 0) {
					result_type = get_struct_key_read_type(base_type, key_index);
				} else {
					push_error(vformat(R"(Key %s does not exist in struct type "%s".)", p_subscript->index->reduced_value.get_construct_string(), base_type.to_string()), p_subscript->index);
					result_type.kind = GDScriptParser::DataType::VARIANT;
				}
			} else if (base_type.is_struct_type() && index_type.is_hard_type() && ((index_type.is_value_list_type() && ((index_type.kind == GDScriptParser::DataType::BUILTIN && index_type.builtin_type == Variant::STRING) || base_type.has_int_struct_keys())) || (index_type.kind == GDScriptParser::DataType::ENUM && !index_type.is_meta_type && base_type.has_int_struct_keys()))) {
				// Struct access with a `KeysOf`/`List` key of strings (`value[key]`), or an enum-typed key for int keys
				// (`DictionaryWithKeys[ValuesOf[MyEnum], T]` indexed with a `MyEnum` variable or parameter, whose possible
				// values are the values of the enum). Every accepted key must exist in the struct.
				// If all of them have the same type, the result has it. It is a hard type (`var value := struct[key]` infers it)
				// when every key reads as one, like a constant key: required keys, or optional ones with a default or a nullable type.
				// Otherwise it is a weak type: known for completion, but checked at runtime when assigned to a typed variable.
				Vector<Variant> index_keys;
				if (index_type.kind == GDScriptParser::DataType::ENUM) {
					for (const KeyValue<StringName, int64_t> &E : index_type.enum_values) {
						index_keys.push_back(E.value);
					}
				} else {
					index_keys = index_type.value_list_values;
				}
				GDScriptParser::DataType common_type;
				bool has_common_type = true;
				bool all_keys_exist = true;
				bool all_keys_hard = true;
				for (int i = 0; i < index_keys.size(); i++) {
					const Variant &key = index_keys[i];
					const int key_index = base_type.find_struct_key_value(key);
					if (key_index < 0) {
						push_error(vformat(R"(Key %s of "%s" does not exist in struct type "%s".)", key.get_construct_string(), index_type.to_string(), base_type.to_string()), p_subscript->index);
						all_keys_exist = false;
						break;
					}
					const GDScriptParser::DataType key_type = get_struct_key_read_type(base_type, key_index);
					all_keys_hard = all_keys_hard && key_type.is_hard_type();
					if (i == 0) {
						common_type = key_type;
					} else if (key_type.to_string_expanded() != common_type.to_string_expanded()) {
						has_common_type = false;
					}
				}
				if (all_keys_exist && has_common_type && common_type.is_set() && !common_type.is_variant()) {
					result_type = common_type;
					// A `DictionaryWithKeys` has all of its keys and a struct has its required ones (a `Record` may miss any), and their
					// values are checked when it's assigned, so the type is known (like with a constant key) and can be inferred
					// (`var cost := costs[tile]`).
					const bool is_known = all_keys_hard && !base_type.dictionary_with_keys_is_record;
					result_type.type_source = is_known ? GDScriptParser::DataType::ANNOTATED_EXPLICIT : GDScriptParser::DataType::INFERRED;
				} else {
					result_type.kind = GDScriptParser::DataType::VARIANT;
				}
			} else if (base_type.is_struct_type() && !base_type.dictionary_with_keys_source.is_empty() && report_invalid_dictionary_with_keys_index(p_subscript, base_type)) {
				// `DictionaryWithKeys[...]` indexed with a value that isn't one of its keys (error already reported).
				result_type.kind = GDScriptParser::DataType::VARIANT;
			} else {
				if (base_type.kind == GDScriptParser::DataType::BUILTIN && !index_type.is_variant()) {
					// Check if indexing is valid.
					bool error = index_type.kind != GDScriptParser::DataType::BUILTIN && base_type.builtin_type != Variant::DICTIONARY;
					if (!error) {
						switch (base_type.builtin_type) {
							// Expect int or real as index.
							case Variant::PACKED_BYTE_ARRAY:
							case Variant::PACKED_FLOAT32_ARRAY:
							case Variant::PACKED_FLOAT64_ARRAY:
							case Variant::PACKED_INT32_ARRAY:
							case Variant::PACKED_INT64_ARRAY:
							case Variant::PACKED_STRING_ARRAY:
							case Variant::PACKED_VECTOR2_ARRAY:
							case Variant::PACKED_VECTOR3_ARRAY:
							case Variant::PACKED_COLOR_ARRAY:
							case Variant::PACKED_VECTOR4_ARRAY:
							case Variant::ARRAY:
							case Variant::STRING:
								error = index_type.builtin_type != Variant::INT && index_type.builtin_type != Variant::FLOAT;
								break;
							// Expect String only.
							case Variant::RECT2:
							case Variant::RECT2I:
							case Variant::PLANE:
							case Variant::QUATERNION:
							case Variant::AABB:
							case Variant::OBJECT:
								error = index_type.builtin_type != Variant::STRING && index_type.builtin_type != Variant::STRING_NAME;
								break;
							// Expect String or number.
							case Variant::BASIS:
							case Variant::VECTOR2:
							case Variant::VECTOR2I:
							case Variant::VECTOR3:
							case Variant::VECTOR3I:
							case Variant::VECTOR4:
							case Variant::VECTOR4I:
							case Variant::TRANSFORM2D:
							case Variant::TRANSFORM3D:
							case Variant::PROJECTION:
								error = index_type.builtin_type != Variant::INT && index_type.builtin_type != Variant::FLOAT &&
										index_type.builtin_type != Variant::STRING && index_type.builtin_type != Variant::STRING_NAME;
								break;
							// Expect String or int.
							case Variant::COLOR:
								error = index_type.builtin_type != Variant::INT && index_type.builtin_type != Variant::STRING && index_type.builtin_type != Variant::STRING_NAME;
								break;
							// Don't support indexing, but we will check it later.
							case Variant::RID:
							case Variant::BOOL:
							case Variant::CALLABLE:
							case Variant::FLOAT:
							case Variant::INT:
							case Variant::NIL:
							case Variant::NODE_PATH:
							case Variant::SIGNAL:
							case Variant::STRING_NAME:
								break;
							// Support depends on if the dictionary has a typed key, otherwise anything is valid.
							case Variant::DICTIONARY:
								if (base_type.has_container_element_type(0)) {
									GDScriptParser::DataType key_type = base_type.get_container_element_type(0);
									if (!key_type.is_variant() && key_type.is_hard_type()) {
										switch (index_type.builtin_type) {
											// Null value will be treated as an empty object, allow.
											case Variant::NIL:
												error = key_type.builtin_type != Variant::OBJECT;
												break;
											// Objects are parsed for validity in a similar manner to container types.
											case Variant::OBJECT:
												if (key_type.builtin_type == Variant::OBJECT) {
													error = !key_type.can_reference(index_type);
												} else {
													error = key_type.builtin_type != Variant::NIL;
												}
												break;
											// String and StringName interchangeable in this context.
											case Variant::STRING:
											case Variant::STRING_NAME:
												error = key_type.builtin_type != Variant::STRING_NAME && key_type.builtin_type != Variant::STRING;
												break;
											// Ints are valid indices for floats, but not the other way around.
											case Variant::INT:
												error = key_type.builtin_type != Variant::INT && key_type.builtin_type != Variant::FLOAT;
												break;
											// All other cases require the types to match exactly.
											default:
												error = key_type.builtin_type != index_type.builtin_type;
												break;
										}
									}
								}
								break;
							// Here for completeness.
							case Variant::VARIANT_MAX:
								break;
						}

						if (error) {
							push_error(vformat(R"(Invalid index type "%s" for a base of type "%s".)", index_type.to_string(), base_type.to_string()), p_subscript->index);
						}
					}
				} else if (base_type.kind != GDScriptParser::DataType::BUILTIN && !index_type.is_variant()) {
					if (index_type.builtin_type != Variant::STRING && index_type.builtin_type != Variant::STRING_NAME) {
						push_error(vformat(R"(Only "String" or "StringName" can be used as index for type "%s", but received "%s".)", base_type.to_string(), index_type.to_string()), p_subscript->index);
					}
				}

				// Check resulting type if possible.
				result_type.builtin_type = Variant::NIL;
				result_type.kind = GDScriptParser::DataType::BUILTIN;
				result_type.type_source = base_type.is_hard_type() ? GDScriptParser::DataType::ANNOTATED_INFERRED : GDScriptParser::DataType::INFERRED;

				if (base_type.kind != GDScriptParser::DataType::BUILTIN) {
					base_type.builtin_type = Variant::OBJECT;
				}
				switch (base_type.builtin_type) {
					// Can't index at all.
					case Variant::RID:
					case Variant::BOOL:
					case Variant::CALLABLE:
					case Variant::FLOAT:
					case Variant::INT:
					case Variant::NIL:
					case Variant::NODE_PATH:
					case Variant::SIGNAL:
					case Variant::STRING_NAME:
						result_type.kind = GDScriptParser::DataType::VARIANT;
						push_error(vformat(R"(Cannot use subscript operator on a base of type "%s".)", base_type.to_string()), p_subscript->base);
						break;
					// Return int.
					case Variant::PACKED_BYTE_ARRAY:
					case Variant::PACKED_INT32_ARRAY:
					case Variant::PACKED_INT64_ARRAY:
					case Variant::VECTOR2I:
					case Variant::VECTOR3I:
					case Variant::VECTOR4I:
						result_type.builtin_type = Variant::INT;
						break;
					// Return float.
					case Variant::PACKED_FLOAT32_ARRAY:
					case Variant::PACKED_FLOAT64_ARRAY:
					case Variant::VECTOR2:
					case Variant::VECTOR3:
					case Variant::VECTOR4:
					case Variant::QUATERNION:
						result_type.builtin_type = Variant::FLOAT;
						break;
					// Return String.
					case Variant::PACKED_STRING_ARRAY:
					case Variant::STRING:
						result_type.builtin_type = Variant::STRING;
						break;
					// Return Vector2.
					case Variant::PACKED_VECTOR2_ARRAY:
					case Variant::TRANSFORM2D:
					case Variant::RECT2:
						result_type.builtin_type = Variant::VECTOR2;
						break;
					// Return Vector2I.
					case Variant::RECT2I:
						result_type.builtin_type = Variant::VECTOR2I;
						break;
					// Return Vector3.
					case Variant::PACKED_VECTOR3_ARRAY:
					case Variant::AABB:
					case Variant::BASIS:
						result_type.builtin_type = Variant::VECTOR3;
						break;
					// Return Color.
					case Variant::PACKED_COLOR_ARRAY:
						result_type.builtin_type = Variant::COLOR;
						break;
					// Return Vector4.
					case Variant::PACKED_VECTOR4_ARRAY:
						result_type.builtin_type = Variant::VECTOR4;
						break;
					// Depends on the index.
					case Variant::TRANSFORM3D:
					case Variant::PROJECTION:
					case Variant::PLANE:
					case Variant::COLOR:
					case Variant::OBJECT:
						result_type.kind = GDScriptParser::DataType::VARIANT;
						result_type.type_source = GDScriptParser::DataType::UNDETECTED;
						break;
					// Can have an element type.
					case Variant::ARRAY:
						if (base_type.has_container_element_type(0)) {
							result_type = base_type.get_container_element_type(0);
							result_type.type_source = base_type.type_source;
						} else {
							result_type.kind = GDScriptParser::DataType::VARIANT;
							result_type.type_source = GDScriptParser::DataType::UNDETECTED;
						}
						break;
					// Can have two element types, but we only care about the value.
					case Variant::DICTIONARY:
						if (base_type.has_container_element_type(1)) {
							result_type = base_type.get_container_element_type(1);
							result_type.type_source = base_type.type_source;
						} else {
							result_type.kind = GDScriptParser::DataType::VARIANT;
							result_type.type_source = GDScriptParser::DataType::UNDETECTED;
						}
						break;
					// Here for completeness.
					case Variant::VARIANT_MAX:
						break;
				}
			}
		}
	}

	p_subscript->type_constraint = result_type;
	if (p_subscript->is_optional_chain_root) {
		weaken_optional_chain_type(p_subscript);
	}

#ifdef DEBUG_ENABLED
	warn_confusable_temporary_modification(p_subscript);
#endif // DEBUG_ENABLED
}

// An optional chain (`a?.b`, `a?.[key]`) can give `null`, so a built-in result type is "weak": still known for completion,
// but checked at runtime when assigned to a typed variable. Objects and `Variant` can hold `null`, so they keep their type.
void GDScriptAnalyzer::weaken_optional_chain_type(GDScriptParser::ExpressionNode *p_expression) {
	GDScriptParser::DataType &type = p_expression->type_constraint;
	if (p_expression->is_constant || !type.is_set() || !type.is_hard_type() || type.kind != GDScriptParser::DataType::BUILTIN || type.builtin_type == Variant::NIL) {
		return;
	}
	p_expression->optional_chain_type_source = type.type_source;
	type.type_source = GDScriptParser::DataType::INFERRED;
}

void GDScriptAnalyzer::reduce_ternary_op(GDScriptParser::TernaryOpNode *p_ternary_op, bool p_is_root) {
	reduce_expression(p_ternary_op->condition);
	reduce_expression(p_ternary_op->true_expr, p_is_root);
	reduce_expression(p_ternary_op->false_expr, p_is_root);

	GDScriptParser::DataType result;

	if (p_ternary_op->condition && p_ternary_op->condition->is_constant && p_ternary_op->true_expr->is_constant && p_ternary_op->false_expr && p_ternary_op->false_expr->is_constant) {
		p_ternary_op->is_constant = true;
		if (p_ternary_op->condition->reduced_value.booleanize()) {
			p_ternary_op->reduced_value = p_ternary_op->true_expr->reduced_value;
		} else {
			p_ternary_op->reduced_value = p_ternary_op->false_expr->reduced_value;
		}
	}

	GDScriptParser::DataType true_type;
	if (p_ternary_op->true_expr) {
		true_type = p_ternary_op->true_expr->type_constraint;
	} else {
		true_type.kind = GDScriptParser::DataType::VARIANT;
	}
	GDScriptParser::DataType false_type;
	if (p_ternary_op->false_expr) {
		false_type = p_ternary_op->false_expr->type_constraint;
	} else {
		false_type.kind = GDScriptParser::DataType::VARIANT;
	}

	if (true_type.is_value_list_type() && false_type.is_value_list_type()) {
		// Two `List[...]` types: the values of both.
		Vector<Variant> values = true_type.value_list_values;
		for (const Variant &value : false_type.value_list_values) {
			if (!GDScriptParser::DataType::value_list_has(values, value)) {
				values.push_back(value);
			}
		}
		result = make_value_list_type(values);
	} else if (true_type.is_variant() || false_type.is_variant()) {
		result.kind = GDScriptParser::DataType::VARIANT;
	} else if (true_type.kind == GDScriptParser::DataType::BUILTIN && false_type.kind == GDScriptParser::DataType::BUILTIN && true_type.builtin_type == Variant::CALLABLE && false_type.builtin_type == Variant::CALLABLE && !true_type.is_meta_type && !false_type.is_meta_type) {
		// Two callables: the result keeps a signature only when both sides have the same one.
		result = true_type;
		const bool same_signature = true_type.is_typed_callable_type() && false_type.is_typed_callable_type() && is_callable_signature_compatible(true_type, false_type) && is_callable_signature_compatible(false_type, true_type);
		if (!same_signature) {
			result.clear_callable_signature();
		}
	} else {
		result = true_type;
		if (!is_type_compatible(true_type, false_type)) {
			result = false_type;
			if (!is_type_compatible(false_type, true_type)) {
				result.kind = GDScriptParser::DataType::VARIANT;
#ifdef DEBUG_ENABLED
				parser->push_warning(p_ternary_op, GDScriptWarning::INCOMPATIBLE_TERNARY);
#endif // DEBUG_ENABLED
			}
		}
	}
	result.type_source = true_type.is_hard_type() && false_type.is_hard_type() ? GDScriptParser::DataType::ANNOTATED_INFERRED : GDScriptParser::DataType::INFERRED;

	p_ternary_op->type_constraint = result;
}

void GDScriptAnalyzer::reduce_type_test(GDScriptParser::TypeTestNode *p_type_test) {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = Variant::BOOL;
	p_type_test->type_constraint = result;

	if (!p_type_test->operand || !p_type_test->test_type) {
		return;
	}

	reduce_expression(p_type_test->operand);
	GDScriptParser::DataType operand_type = p_type_test->operand->type_constraint;
	GDScriptParser::DataType test_type = type_from_metatype(resolve_datatype(p_type_test->test_type));
	p_type_test->test_datatype = test_type;

	if (!operand_type.is_set() || !test_type.is_set()) {
		return;
	}

	if (test_type.is_struct_type()) {
		push_error(R"*(Struct types cannot be used with the "is" operator. Test for "Dictionary" and check its keys with "has()" instead.)*", p_type_test->test_type);
		return;
	}

	if (test_type.is_value_list_type()) {
		push_error(R"*("List" types cannot be used with the "is" operator. Use "in" with the accepted values instead.)*", p_type_test->test_type);
		return;
	}

	for (int i = 0; i < test_type.get_container_element_type_count(); i++) {
		if (test_type.get_container_element_type(i).has_container_element_types()) {
			push_error(R"*(Nested typed collections cannot be used with the "is" operator, since only the outer element types are known at runtime.)*", p_type_test->test_type);
			return;
		}
	}

	if (test_type.is_typed_callable_type()) {
		push_error(R"*(Typed callables cannot be used with the "is" operator, since the signature is not known at runtime. Test for "Callable" instead.)*", p_type_test->test_type);
		return;
	}

	if (p_type_test->operand->is_constant) {
		p_type_test->is_constant = true;
		p_type_test->reduced_value = false;

		if (!is_type_compatible_strict_collections(test_type, operand_type)) {
			push_error(vformat(R"(Expression is of type "%s" so it can't be of type "%s".)", operand_type.to_string(), test_type.to_string()), p_type_test->operand);
		} else if (is_type_compatible_strict_collections(test_type, type_from_variant(p_type_test->operand->reduced_value, p_type_test->operand))) {
			p_type_test->reduced_value = test_type.builtin_type != Variant::OBJECT || !p_type_test->operand->reduced_value.is_null();
		}

		return;
	}

	if (!is_type_compatible(test_type, operand_type) && !is_type_compatible(operand_type, test_type)) {
		if (operand_type.is_hard_type()) {
			push_error(vformat(R"(Expression is of type "%s" so it can't be of type "%s".)", operand_type.to_string(), test_type.to_string()), p_type_test->operand);
		} else {
			downgrade_node_type_source(p_type_test->operand);
		}
	}
}

void GDScriptAnalyzer::reduce_unary_op(GDScriptParser::UnaryOpNode *p_unary_op) {
	reduce_expression(p_unary_op->operand);

	GDScriptParser::DataType result;

	if (p_unary_op->operand == nullptr) {
		result.kind = GDScriptParser::DataType::VARIANT;
		p_unary_op->type_constraint = result;
		return;
	}

	GDScriptParser::DataType operand_type = p_unary_op->operand->type_constraint;

	if (p_unary_op->operand->is_constant) {
		p_unary_op->is_constant = true;
		p_unary_op->reduced_value = Variant::evaluate(p_unary_op->variant_op, p_unary_op->operand->reduced_value, Variant());
		result = type_from_variant(p_unary_op->reduced_value, p_unary_op);
	}

	if (operand_type.is_variant()) {
		result.kind = GDScriptParser::DataType::VARIANT;
		mark_node_unsafe(p_unary_op);
	} else {
		bool valid = false;
		result = get_operation_type(p_unary_op->variant_op, operand_type, valid, p_unary_op);

		if (!valid) {
			push_error(vformat(R"(Invalid operand of type "%s" for unary operator "%s".)", operand_type.to_string(), Variant::get_operator_name(p_unary_op->variant_op)), p_unary_op);
		}
	}

	p_unary_op->type_constraint = result;
}

Variant GDScriptAnalyzer::make_expression_reduced_value(GDScriptParser::ExpressionNode *p_expression, bool &r_is_reduced) {
	if (p_expression == nullptr) {
		return Variant();
	}

	if (p_expression->is_constant) {
		r_is_reduced = true;
		return p_expression->reduced_value;
	}

	switch (p_expression->type) {
		case GDScriptParser::Node::ARRAY:
			return make_array_reduced_value(static_cast<GDScriptParser::ArrayNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::DICTIONARY:
			return make_dictionary_reduced_value(static_cast<GDScriptParser::DictionaryNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::SUBSCRIPT:
			return make_subscript_reduced_value(static_cast<GDScriptParser::SubscriptNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::CALL:
			return make_call_reduced_value(static_cast<GDScriptParser::CallNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::BINARY_OPERATOR:
			return make_binary_op_reduced_value(static_cast<GDScriptParser::BinaryOpNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::TERNARY_OPERATOR:
			return make_ternary_op_reduced_value(static_cast<GDScriptParser::TernaryOpNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::CAST:
			return make_cast_reduced_value(static_cast<GDScriptParser::CastNode *>(p_expression), r_is_reduced);
		case GDScriptParser::Node::TYPE_TEST:
			return make_type_test_reduced_value(static_cast<GDScriptParser::TypeTestNode *>(p_expression), r_is_reduced);
		default:
			break;
	}

	return Variant();
}

Variant GDScriptAnalyzer::make_array_reduced_value(GDScriptParser::ArrayNode *p_array, bool &r_is_reduced) {
	Array array = p_array->type_constraint.has_container_element_type(0) ? make_array_from_element_datatype(p_array->type_constraint.get_container_element_type(0)) : Array();

	array.resize(p_array->elements.size());
	for (uint32_t i = 0; i < p_array->elements.size(); i++) {
		GDScriptParser::ExpressionNode *element = p_array->elements[i];

		bool is_element_value_reduced = false;
		Variant element_value = make_expression_reduced_value(element, is_element_value_reduced);
		if (!is_element_value_reduced) {
			return Variant();
		}

		array[i] = element_value;
	}

	array.make_read_only();

	r_is_reduced = true;
	return array;
}

Variant GDScriptAnalyzer::make_dictionary_reduced_value(GDScriptParser::DictionaryNode *p_dictionary, bool &r_is_reduced) {
	Dictionary dictionary = p_dictionary->type_constraint.has_container_element_types()
			? make_dictionary_from_element_datatype(p_dictionary->type_constraint.get_container_element_type_or_variant(0), p_dictionary->type_constraint.get_container_element_type_or_variant(1))
			: Dictionary();

	for (const GDScriptParser::DictionaryNode::Pair &element : p_dictionary->elements) {
		bool is_element_key_reduced = false;
		Variant element_key = make_expression_reduced_value(element.key, is_element_key_reduced);
		if (!is_element_key_reduced) {
			return Variant();
		}

		bool is_element_value_reduced = false;
		Variant element_value = make_expression_reduced_value(element.value, is_element_value_reduced);
		if (!is_element_value_reduced) {
			return Variant();
		}

		dictionary[element_key] = element_value;
	}

	dictionary.make_read_only();

	r_is_reduced = true;
	return dictionary;
}

Variant GDScriptAnalyzer::make_subscript_reduced_value(GDScriptParser::SubscriptNode *p_subscript, bool &r_is_reduced) {
	if (p_subscript->base == nullptr || p_subscript->index == nullptr) {
		return Variant();
	}

	bool is_base_value_reduced = false;
	Variant base_value = make_expression_reduced_value(p_subscript->base, is_base_value_reduced);
	if (!is_base_value_reduced) {
		return Variant();
	}

	if (p_subscript->is_attribute) {
		bool is_valid = false;
		Variant value = base_value.get_named(p_subscript->attribute->name, is_valid);
		if (is_valid) {
			r_is_reduced = true;
			return value;
		} else {
			return Variant();
		}
	} else {
		bool is_index_value_reduced = false;
		Variant index_value = make_expression_reduced_value(p_subscript->index, is_index_value_reduced);
		if (!is_index_value_reduced) {
			return Variant();
		}

		bool is_valid = false;
		Variant value = base_value.get(index_value, &is_valid);
		if (is_valid) {
			r_is_reduced = true;
			return value;
		} else {
			return Variant();
		}
	}
}

Variant GDScriptAnalyzer::make_call_reduced_value(GDScriptParser::CallNode *p_call, bool &r_is_reduced) {
	if (is_load_file_call(p_call)) {
		if (constant_required_depth == 0) {
			return Variant(); // Loaded at runtime.
		}
		return make_load_file_reduced_value(p_call, r_is_reduced);
	}
	if (p_call->get_callee_type() == GDScriptParser::Node::IDENTIFIER) {
		Variant::Type type = Variant::NIL;
		if (p_call->function_name == SNAME("Array")) {
			type = Variant::ARRAY;
		} else if (p_call->function_name == SNAME("Dictionary")) {
			type = Variant::DICTIONARY;
		} else {
			return Variant();
		}

		Vector<Variant> args;
		args.resize(p_call->arguments.size());
		const Variant **argptrs = (const Variant **)alloca(sizeof(const Variant *) * args.size());
		for (uint32_t i = 0; i < p_call->arguments.size(); i++) {
			bool is_arg_value_reduced = false;
			Variant arg_value = make_expression_reduced_value(p_call->arguments[i], is_arg_value_reduced);
			if (!is_arg_value_reduced) {
				return Variant();
			}
			args.write[i] = arg_value;
			argptrs[i] = &args[i];
		}

		Variant result;
		Callable::CallError ce;
		Variant::construct(type, result, argptrs, args.size(), ce);
		if (ce.error) {
			return Variant();
		}

		if (type == Variant::ARRAY) {
			Array array = result;
			array.make_read_only();
		} else if (type == Variant::DICTIONARY) {
			Dictionary dictionary = result;
			dictionary.make_read_only();
		}

		r_is_reduced = true;
		return result;
	}

	return Variant();
}

Variant GDScriptAnalyzer::make_binary_op_reduced_value(GDScriptParser::BinaryOpNode *p_binary_op, bool &r_is_reduced) {
	if (p_binary_op->variant_op == Variant::OP_MAX) {
		return Variant();
	}

	bool is_left_op_value_reduced = false;
	Variant left_op_value = make_expression_reduced_value(p_binary_op->left_operand, is_left_op_value_reduced);
	if (!is_left_op_value_reduced) {
		return Variant();
	}

	bool is_right_op_value_reduced = false;
	Variant right_op_value = make_expression_reduced_value(p_binary_op->right_operand, is_right_op_value_reduced);
	if (!is_right_op_value_reduced) {
		return Variant();
	}

	Variant result;
	bool valid = false;
	Variant::evaluate(p_binary_op->variant_op, left_op_value, right_op_value, result, valid);
	if (!valid) {
		return Variant();
	}

	if (result.get_type() == Variant::ARRAY) {
		Array array = result;
		array.make_read_only();
	} else if (result.get_type() == Variant::DICTIONARY) {
		Dictionary dictionary = result;
		dictionary.make_read_only();
	}

	r_is_reduced = true;
	return result;
}

Variant GDScriptAnalyzer::make_ternary_op_reduced_value(GDScriptParser::TernaryOpNode *p_ternary_op, bool &r_is_reduced) {
	bool is_condition_value_reduced = false;
	Variant condition_value = make_expression_reduced_value(p_ternary_op->condition, is_condition_value_reduced);
	if (!is_condition_value_reduced) {
		return Variant();
	}

	bool is_true_expr_value_reduced = false;
	Variant true_expr_value = make_expression_reduced_value(p_ternary_op->true_expr, is_true_expr_value_reduced);
	if (!is_true_expr_value_reduced) {
		return Variant();
	}

	bool is_false_expr_value_reduced = false;
	Variant false_expr_value = make_expression_reduced_value(p_ternary_op->false_expr, is_false_expr_value_reduced);
	if (!is_false_expr_value_reduced) {
		return Variant();
	}

	r_is_reduced = true;
	return condition_value.booleanize() ? true_expr_value : false_expr_value;
}

Variant GDScriptAnalyzer::make_cast_reduced_value(GDScriptParser::CastNode *p_cast, bool &r_is_reduced) {
	bool is_operand_value_reduced = false;
	Variant operand_value = make_expression_reduced_value(p_cast->operand, is_operand_value_reduced);
	if (!is_operand_value_reduced) {
		return Variant();
	}

	GDScriptParser::DataType cast_type = type_from_metatype(resolve_datatype(p_cast->cast_type));

	if (!cast_type.is_set()) {
		return Variant();
	}

	if (cast_type.is_variant()) {
		r_is_reduced = true;
		return operand_value;
	}

	if (cast_type.kind == GDScriptParser::DataType::BUILTIN || cast_type.kind == GDScriptParser::DataType::ENUM) {
		Variant result;
		const Variant *argptr = &operand_value;
		Callable::CallError ce;
		Variant::construct(cast_type.builtin_type, result, &argptr, 1, ce);
		if (ce.error) {
			return Variant();
		}

		if (result.get_type() == Variant::ARRAY) {
			Array array = cast_type.has_container_element_type(0) ? make_array_from_element_datatype(cast_type.get_container_element_type(0)) : Array();
			array.assign(result);
			array.make_read_only();
			result = array;
		} else if (result.get_type() == Variant::DICTIONARY) {
			Dictionary dictionary = cast_type.has_container_element_types()
					? make_dictionary_from_element_datatype(cast_type.get_container_element_type_or_variant(0), cast_type.get_container_element_type_or_variant(1))
					: Dictionary();
			dictionary.assign(result);
			dictionary.make_read_only();
			result = dictionary;
		}

		r_is_reduced = true;
		return result;
	}

	return Variant();
}

Variant GDScriptAnalyzer::make_type_test_reduced_value(GDScriptParser::TypeTestNode *p_type_test, bool &r_is_reduced) {
	bool is_operand_value_reduced = false;
	Variant operand_value = make_expression_reduced_value(p_type_test->operand, is_operand_value_reduced);
	if (!is_operand_value_reduced) {
		return Variant();
	}

	GDScriptParser::DataType test_type = type_from_metatype(p_type_test->test_type->resolved_type);
	if (!test_type.is_set()) {
		return Variant();
	}

	GDScriptParser::DataType operand_type = type_from_variant(operand_value, p_type_test->operand);
	if (!operand_type.is_set()) {
		return Variant();
	}

	bool result = false;
	if (is_type_compatible_strict_collections(test_type, operand_type)) {
		result = test_type.builtin_type != Variant::OBJECT || !operand_value.is_null();
	}

	r_is_reduced = true;
	return result;
}

Array GDScriptAnalyzer::make_array_from_element_datatype(const GDScriptParser::DataType &p_element_datatype, const GDScriptParser::Node *p_source_node) {
	Array array;

	if (p_element_datatype.builtin_type == Variant::OBJECT) {
		Ref<Script> script_type = p_element_datatype.script_type;
		if (p_element_datatype.kind == GDScriptParser::DataType::CLASS && script_type.is_null()) {
			Error err = OK;
			Ref<GDScript> scr = get_depended_shallow_script(p_element_datatype.script_path, err);
			if (err) {
				push_error(vformat(R"(Error while getting cache for script "%s".)", p_element_datatype.script_path), p_source_node);
				return array;
			}
			script_type.reference_ptr(scr->find_class(p_element_datatype.class_type->fqcn));
		}

		array.set_typed(p_element_datatype.builtin_type, p_element_datatype.native_type, script_type);
	} else {
		array.set_typed(p_element_datatype.builtin_type, StringName(), Variant());
	}

	return array;
}

Dictionary GDScriptAnalyzer::make_dictionary_from_element_datatype(const GDScriptParser::DataType &p_key_element_datatype, const GDScriptParser::DataType &p_value_element_datatype, const GDScriptParser::Node *p_source_node) {
	Dictionary dictionary;
	StringName key_name;
	Variant key_script;
	StringName value_name;
	Variant value_script;

	if (p_key_element_datatype.builtin_type == Variant::OBJECT) {
		Ref<Script> script_type = p_key_element_datatype.script_type;
		if (p_key_element_datatype.kind == GDScriptParser::DataType::CLASS && script_type.is_null()) {
			Error err = OK;
			Ref<GDScript> scr = get_depended_shallow_script(p_key_element_datatype.script_path, err);
			if (err) {
				push_error(vformat(R"(Error while getting cache for script "%s".)", p_key_element_datatype.script_path), p_source_node);
				return dictionary;
			}
			script_type.reference_ptr(scr->find_class(p_key_element_datatype.class_type->fqcn));
		}

		key_name = p_key_element_datatype.native_type;
		key_script = script_type;
	}

	if (p_value_element_datatype.builtin_type == Variant::OBJECT) {
		Ref<Script> script_type = p_value_element_datatype.script_type;
		if (p_value_element_datatype.kind == GDScriptParser::DataType::CLASS && script_type.is_null()) {
			Error err = OK;
			Ref<GDScript> scr = get_depended_shallow_script(p_value_element_datatype.script_path, err);
			if (err) {
				push_error(vformat(R"(Error while getting cache for script "%s".)", p_value_element_datatype.script_path), p_source_node);
				return dictionary;
			}
			script_type.reference_ptr(scr->find_class(p_value_element_datatype.class_type->fqcn));
		}

		value_name = p_value_element_datatype.native_type;
		value_script = script_type;
	}

	dictionary.set_typed(p_key_element_datatype.builtin_type, key_name, key_script, p_value_element_datatype.builtin_type, value_name, value_script);
	return dictionary;
}

Variant GDScriptAnalyzer::make_variable_default_value(GDScriptParser::VariableNode *p_variable) {
	Variant result = Variant();

	if (p_variable->initializer) {
		bool is_initializer_value_reduced = false;
		Variant initializer_value = make_expression_reduced_value(p_variable->initializer, is_initializer_value_reduced);
		if (is_initializer_value_reduced) {
			result = initializer_value;
		}
	} else {
		GDScriptParser::DataType datatype = p_variable->type_constraint;
		if (datatype.is_hard_type()) {
			if (datatype.kind == GDScriptParser::DataType::BUILTIN && datatype.builtin_type != Variant::OBJECT) {
				if (datatype.builtin_type == Variant::ARRAY && datatype.has_container_element_type(0)) {
					result = make_array_from_element_datatype(datatype.get_container_element_type(0));
				} else if (datatype.builtin_type == Variant::DICTIONARY && datatype.has_container_element_types()) {
					GDScriptParser::DataType key = datatype.get_container_element_type_or_variant(0);
					GDScriptParser::DataType value = datatype.get_container_element_type_or_variant(1);
					result = make_dictionary_from_element_datatype(key, value);
				} else {
					VariantInternal::initialize(&result, datatype.builtin_type);
				}
			} else if (datatype.kind == GDScriptParser::DataType::ENUM) {
				result = 0;
			}
		}
	}

	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::meta_type_from_container_type(const ContainerType &p_type, const GDScriptParser::Node *p_source) {
	if (p_type.script.is_valid()) {
		return type_from_script(p_type.script, p_source, true);
	} else if (p_type.class_name) {
		return make_native_meta_type(p_type.class_name);
	} else if (p_type.variant_type != Variant::Type::NIL) {
		return make_builtin_meta_type(p_type.variant_type);
	}
	ERR_FAIL_V_MSG(GDScriptParser::DataType(), "Internal error, please report: attempted to convert an untyped ContainerType to a DataType.");
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_script(const Ref<Script> &p_script, const GDScriptParser::Node *p_source, bool p_is_meta_type) {
	ERR_FAIL_COND_V(!p_script.is_valid(), GDScriptParser::DataType());

	GDScriptParser::DataType result;
	result.is_constant = true;
	result.kind = GDScriptParser::DataType::NATIVE;
	result.builtin_type = Variant::OBJECT;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT; // Constant has explicit type.
	result.is_meta_type = p_is_meta_type;

	Ref<GDScript> gds = p_script;
	if (gds.is_valid()) {
		// This might be an inner class, so we want to get the parser for the root.
		// But still get the inner class from that tree.
		String script_path = gds->get_script_path();
		Ref<GDScriptParserRef> ref = parser->get_depended_parser_for(script_path);
		if (ref.is_null()) {
			push_error(vformat(R"(Could not find script "%s".)", script_path), p_source);
			GDScriptParser::DataType error_type;
			error_type.kind = GDScriptParser::DataType::VARIANT;
			return error_type;
		}
		Error err = ref->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
		GDScriptParser::ClassNode *found = nullptr;
		if (err == OK) {
			found = ref->get_parser()->find_class(gds->fully_qualified_name);
			if (found != nullptr) {
				err = resolve_class_inheritance(found, p_source);
			}
		}
		if (err || found == nullptr) {
			push_error(vformat(R"(Could not resolve script "%s".)", script_path), p_source);
			GDScriptParser::DataType error_type;
			error_type.kind = GDScriptParser::DataType::VARIANT;
			return error_type;
		}

		result.kind = GDScriptParser::DataType::CLASS;
		result.native_type = found->self_type.native_type;
		result.class_type = found;
		result.script_path = ref->get_parser()->script_path;
	} else {
		result.kind = GDScriptParser::DataType::SCRIPT;
		result.native_type = p_script->get_instance_base_type();
		result.script_path = p_script->get_path();
	}
	result.script_type = p_script;

	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_variant(const Variant &p_value, const GDScriptParser::Node *p_source) {
	GDScriptParser::DataType result;
	result.is_constant = true;
	result.kind = GDScriptParser::DataType::BUILTIN;
	result.builtin_type = p_value.get_type();
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT; // Constant has explicit type.

	if (p_value.get_type() == Variant::ARRAY) {
		const Array &array = p_value;
		if (array.is_typed()) {
			result.set_container_element_type(0, type_from_metatype(meta_type_from_container_type(array.get_element_type(), p_source)));
		}
	} else if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary &dict = p_value;
		if (dict.is_typed_key()) {
			result.set_container_element_type(0, type_from_metatype(meta_type_from_container_type(dict.get_key_type(), p_source)));
		}
		if (dict.is_typed_value()) {
			result.set_container_element_type(1, type_from_metatype(meta_type_from_container_type(dict.get_value_type(), p_source)));
		}
	} else if (p_value.get_type() == Variant::OBJECT) {
		// Object is treated as a native type, not a builtin type.
		result.kind = GDScriptParser::DataType::NATIVE;

		Object *obj = p_value;
		if (!obj) {
			return GDScriptParser::DataType();
		}
		result.native_type = obj->get_class_name();

		Ref<Script> scr = p_value; // Check if value is a script itself.
		bool is_meta_type;
		if (scr.is_valid()) {
			is_meta_type = true;
		} else {
			is_meta_type = false;
			scr = obj->get_script();
		}

		if (scr.is_valid()) {
			result = type_from_script(scr, p_source, is_meta_type);
		} else {
			result.kind = GDScriptParser::DataType::NATIVE;
			if (result.native_type == GDScriptNativeClass::get_class_static()) {
				result.is_meta_type = true;
			}
		}
	}

	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_metatype(const GDScriptParser::DataType &p_meta_type) {
	GDScriptParser::DataType result = p_meta_type;
	result.is_meta_type = false;
	result.is_pseudo_type = false;
	if (p_meta_type.kind == GDScriptParser::DataType::ENUM) {
		result.builtin_type = Variant::INT;
	} else {
		result.is_constant = false;
	}
	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_property_hint_string(const String &p_type_name) const {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	result.is_constant = false;

	const Variant::Type builtin_type = GDScriptParser::get_builtin_type(p_type_name);
	if (builtin_type < Variant::VARIANT_MAX) {
		// Built-in type.
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = builtin_type;
	} else if (class_exists(p_type_name)) {
		result.kind = GDScriptParser::DataType::NATIVE;
		result.builtin_type = Variant::OBJECT;
		result.native_type = p_type_name;
	} else if (ScriptServer::is_global_class(p_type_name)) {
		// Just load this as it shouldn't be a GDScript.
		Ref<Script> script = ResourceLoader::load(ScriptServer::get_global_class_path(p_type_name));
		result.kind = GDScriptParser::DataType::SCRIPT;
		result.builtin_type = Variant::OBJECT;
		result.native_type = script->get_instance_base_type();
		result.script_type = script;
	} else if (p_type_name == SNAME("Variant")) {
		result.kind = GDScriptParser::DataType::VARIANT;
	} else {
		result.kind = GDScriptParser::DataType::VARIANT;
		ERR_FAIL_V_MSG(result, "Could not find type from property hint string.");
	}

	return result;
}

GDScriptParser::DataType GDScriptAnalyzer::type_from_property(const PropertyInfo &p_property, bool p_is_arg, const GDScriptParser::Node *p_source) const {
	GDScriptParser::DataType result;
	result.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
	if (p_property.type == Variant::NIL && (p_is_arg || (p_property.usage & PROPERTY_USAGE_NIL_IS_VARIANT))) {
		// Variant
		result.kind = GDScriptParser::DataType::VARIANT;
		return result;
	}
	result.builtin_type = p_property.type;
	if (p_property.type == Variant::OBJECT) {
		const StringName &class_name = p_property.class_name.is_empty() ? Object::get_class_static() : p_property.class_name;
		if (ScriptServer::is_global_class(class_name)) {
			result = type_from_metatype(make_global_class_meta_type(class_name, p_source));
		} else if (class_exists(class_name)) {
			result.kind = GDScriptParser::DataType::NATIVE;
			result.native_type = class_name;
		} else {
			push_error(vformat("Parser Bug: Could not make datatype from class '%s'", class_name), nullptr);
			result.kind = GDScriptParser::DataType::VARIANT;
		}
	} else {
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = p_property.type;
		if (p_property.type == Variant::ARRAY && p_property.hint == PROPERTY_HINT_ARRAY_TYPE) {
			result.set_container_element_type(0, type_from_property_hint_string(p_property.hint_string));
		} else if (p_property.type == Variant::DICTIONARY && p_property.hint == PROPERTY_HINT_DICTIONARY_TYPE) {
			result.set_container_element_type(0, type_from_property_hint_string(p_property.hint_string.get_slicec(';', 0)));
			result.set_container_element_type(1, type_from_property_hint_string(p_property.hint_string.get_slicec(';', 1)));
		} else if (p_property.type == Variant::INT) {
			// Check if it's enum.
			if ((p_property.usage & PROPERTY_USAGE_CLASS_IS_ENUM) && p_property.class_name != StringName()) {
				if (CoreConstants::is_global_enum(p_property.class_name)) {
					result = make_global_enum_type(p_property.class_name, StringName(), false);
					result.is_constant = false;
				} else {
					Vector<String> names = String(p_property.class_name).split(ENUM_SEPARATOR);
					if (names.size() == 2) {
						result = make_enum_type(names[1], names[0], false);
						result.is_constant = false;
					}
				}
			}
			// PROPERTY_USAGE_CLASS_IS_BITFIELD: BitField[T] isn't supported (yet?), use plain int.
		}
	}
	return result;
}

bool GDScriptAnalyzer::get_function_signature(GDScriptParser::Node *p_source, bool p_is_constructor, GDScriptParser::DataType p_base_type, const StringName &p_function, GDScriptParser::DataType &r_return_type, List<GDScriptParser::DataType> &r_par_types, int &r_default_arg_count, BitField<MethodFlags> &r_method_flags, StringName *r_native_class, GDScriptParser::FunctionNode **r_function) {
	r_method_flags = METHOD_FLAGS_DEFAULT;
	r_default_arg_count = 0;
	if (r_function) {
		*r_function = nullptr;
	}
	if (r_native_class) {
		*r_native_class = StringName();
	}
	StringName function_name = p_function;

	bool was_enum = false;
	if (p_base_type.kind == GDScriptParser::DataType::ENUM) {
		was_enum = true;
		if (p_base_type.is_meta_type) {
			// Enum type can be treated as a dictionary value.
			p_base_type.kind = GDScriptParser::DataType::BUILTIN;
			p_base_type.is_meta_type = false;
		} else {
			push_error("Cannot call function on enum value.", p_source);
			return false;
		}
	}

	if (p_base_type.kind == GDScriptParser::DataType::BUILTIN) {
		// Construct a base type to get methods.
		Callable::CallError err;
		Variant dummy;
		Variant::construct(p_base_type.builtin_type, dummy, nullptr, 0, err);
		if (err.error != Callable::CallError::CALL_OK) {
			ERR_FAIL_V_MSG(false, "Could not construct base Variant type.");
		}
		List<MethodInfo> methods;
		dummy.get_method_list(&methods);

		for (const MethodInfo &E : methods) {
			if (E.name == p_function) {
				function_signature_from_info(E, r_return_type, r_par_types, r_default_arg_count, r_method_flags, p_source);
				// Cannot use non-const methods on enums.
				if (!r_method_flags.has_flag(METHOD_FLAG_STATIC) && was_enum && !(E.flags & METHOD_FLAG_CONST)) {
					push_error(vformat(R"*(Cannot call non-const Dictionary function "%s()" on enum "%s".)*", p_function, p_base_type.enum_type), p_source);
				}
				return true;
			}
		}

		return false;
	}

	StringName base_native = p_base_type.native_type;
	if (base_native != StringName()) {
		// Empty native class might happen in some Script implementations.
		// Just ignore it.
		if (!class_exists(base_native)) {
			push_error(vformat("Native class %s used in script doesn't exist or isn't exposed.", base_native), p_source);
			return false;
		} else if (p_is_constructor && ClassDB::is_abstract(base_native)) {
			if (p_base_type.kind == GDScriptParser::DataType::CLASS) {
				push_error(vformat(R"(Class "%s" cannot be constructed as it is based on abstract native class "%s".)", p_base_type.class_type->fqcn.get_file(), base_native), p_source);
			} else if (p_base_type.kind == GDScriptParser::DataType::SCRIPT) {
				push_error(vformat(R"(Script "%s" cannot be constructed as it is based on abstract native class "%s".)", p_base_type.script_path.get_file(), base_native), p_source);
			} else {
				push_error(vformat(R"(Native class "%s" cannot be constructed as it is abstract.)", base_native), p_source);
			}
			return false;
		}
	}

	if (p_is_constructor) {
		function_name = GDScriptLanguage::get_singleton()->strings._init;
		r_method_flags.set_flag(METHOD_FLAG_STATIC);
	}

	GDScriptParser::ClassNode *base_class = p_base_type.class_type;
	GDScriptParser::FunctionNode *found_function = nullptr;

	while (found_function == nullptr && base_class != nullptr) {
		if (base_class->has_member(function_name)) {
			if (base_class->get_member(function_name).type != GDScriptParser::ClassNode::Member::FUNCTION) {
				// TODO: If this is Callable it can have a better error message.
				push_error(vformat(R"(Member "%s" is not a function.)", function_name), p_source);
				return false;
			}

			resolve_class_member(base_class, function_name, p_source);
			found_function = base_class->get_member(function_name).function;
		}

		resolve_class_inheritance(base_class, p_source);
		base_class = base_class->base_type.class_type;
	}

	if (found_function != nullptr) {
		if (found_function->is_abstract) {
			r_method_flags.set_flag(METHOD_FLAG_VIRTUAL_REQUIRED);
		}
		if (p_is_constructor || found_function->is_static) {
			r_method_flags.set_flag(METHOD_FLAG_STATIC);
		}
		for (GDScriptParser::ParameterNode *param : found_function->parameters) {
			GDScriptParser::DataType par_type = param->type_constraint;
			if (param->infer_parameter_index >= 0) {
				// `b: Infer[a]`: typed from the argument for `a` at the call site (see `apply_infer_parameter_types()`).
				par_type.infer_parameter_index = param->infer_parameter_index;
				par_type.infer_parameter_name = found_function->parameters[param->infer_parameter_index]->identifier->name;
			}
			if (!param->infer_element_parameter_indices.is_empty()) {
				par_type = param->infer_call_site_type; // With the declared element types (see `ParameterNode::infer_call_site_type`).
				par_type.infer_element_parameter_indices = param->infer_element_parameter_indices;
			}
			if (param->infer_template != nullptr) {
				par_type.infer_template_parameter = param; // Resolved again with the arguments (see `apply_infer_parameter_types()`).
			}
			r_par_types.push_back(par_type);
			if (param->initializer != nullptr) {
				r_default_arg_count++;
			}
		}
		if (found_function->is_vararg()) {
			r_method_flags.set_flag(METHOD_FLAG_VARARG);
		}
		if (r_function) {
			*r_function = found_function;
		}
		r_return_type = p_is_constructor ? p_base_type : found_function->return_type_constraint;
		r_return_type.is_meta_type = false;
		r_return_type.is_coroutine = found_function->is_coroutine;

		return true;
	}

	Ref<Script> base_script = p_base_type.script_type;

	while (base_script.is_valid() && base_script->has_method(function_name)) {
		MethodInfo info = base_script->get_method_info(function_name);

		if (!(info == MethodInfo())) {
			return function_signature_from_info(info, r_return_type, r_par_types, r_default_arg_count, r_method_flags, p_source);
		}
		base_script = base_script->get_base_script();
	}

	// If the base is a script, it might be trying to access members of the Script class itself.
	if (p_base_type.is_meta_type && !p_is_constructor && (p_base_type.kind == GDScriptParser::DataType::SCRIPT || p_base_type.kind == GDScriptParser::DataType::CLASS)) {
		MethodInfo info;
		StringName script_class = p_base_type.kind == GDScriptParser::DataType::SCRIPT ? p_base_type.script_type->get_class_name() : StringName(GDScript::get_class_static());

		if (ClassDB::get_method_info(script_class, function_name, &info)) {
			return function_signature_from_info(info, r_return_type, r_par_types, r_default_arg_count, r_method_flags, p_source);
		}
	}

	const bool is_struct_ref = base_native != StringName() && ClassDB::is_parent_class(base_native, StructRef::get_class_static());
	if (is_struct_ref && (p_is_constructor || function_name == SNAME("assign"))) {
		// `StructRef` classes without their own `_init()` are constructed from a struct of their variables
		// (`Foo.new({ foo = 1 })`), like `StructFromClass[Foo]`: variables without a default value are required keys,
		// and the argument itself can only be left out when every variable has a default value.
		// `assign()` takes any subset of the variables (like `Partial[StructFromClass[Foo]]`).
		GDScriptParser::DataType struct_type;
		if (p_base_type.kind == GDScriptParser::DataType::CLASS && p_base_type.class_type != nullptr) {
			struct_type = make_struct_type_from_class(p_base_type.class_type, p_source);
		} else {
			struct_type.kind = GDScriptParser::DataType::BUILTIN;
			struct_type.builtin_type = Variant::DICTIONARY;
			struct_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		}
		bool has_required_keys = false;
		for (int i = 0; i < struct_type.struct_key_optional.size(); i++) {
			if (!p_is_constructor) {
				struct_type.struct_key_optional.write[i] = true;
			} else if (!struct_type.struct_key_optional[i]) {
				has_required_keys = true;
			}
		}
		// Unknown keys are runtime errors, so a struct with keys the class doesn't have is rejected statically too.
		struct_type.struct_is_exact = struct_type.is_struct_type();
		if (p_is_constructor) {
			r_return_type = p_base_type;
			r_return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			r_return_type.is_meta_type = false;
			r_default_arg_count = has_required_keys ? 0 : 1; // `Foo.new()` is only valid if no variable is required.
		} else {
			r_return_type.kind = GDScriptParser::DataType::BUILTIN;
			r_return_type.builtin_type = Variant::BOOL;
			r_return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
			if (p_base_type.is_meta_type) {
				push_error(R"*(Cannot call non-static function "assign()" on the class directly. Make an instance instead.)*", p_source);
				return false;
			}
		}
		r_par_types.push_back(struct_type);
		return true;
	}

	if (p_is_constructor) {
		// Native types always have a default constructor.
		r_return_type = p_base_type;
		r_return_type.type_source = GDScriptParser::DataType::ANNOTATED_EXPLICIT;
		r_return_type.is_meta_type = false;
		return true;
	}

	MethodInfo info;
	if (ClassDB::get_method_info(base_native, function_name, &info)) {
		bool valid = function_signature_from_info(info, r_return_type, r_par_types, r_default_arg_count, r_method_flags, p_source);
		if (valid && Engine::get_singleton()->has_singleton(base_native)) {
			r_method_flags.set_flag(METHOD_FLAG_STATIC);
		}
#ifdef DEBUG_ENABLED
		const MethodBind *native_method = ClassDB::get_method(base_native, function_name);
		if (native_method && r_native_class) {
			*r_native_class = native_method->get_instance_class();
		}
#endif // DEBUG_ENABLED
		return valid;
	}

	return false;
}

bool GDScriptAnalyzer::function_signature_from_info(const MethodInfo &p_info, GDScriptParser::DataType &r_return_type, List<GDScriptParser::DataType> &r_par_types, int &r_default_arg_count, BitField<MethodFlags> &r_method_flags, const GDScriptParser::Node *p_source) {
	r_return_type = type_from_property(p_info.return_val, false, p_source);
	r_default_arg_count = p_info.default_arguments.size();
	r_method_flags = p_info.flags;

	for (const PropertyInfo &E : p_info.arguments) {
		r_par_types.push_back(type_from_property(E, true, p_source));
	}
	return true;
}

void GDScriptAnalyzer::validate_call_arg(const MethodInfo &p_method, const GDScriptParser::CallNode *p_call) {
	List<GDScriptParser::DataType> arg_types;

	for (const PropertyInfo &E : p_method.arguments) {
		arg_types.push_back(type_from_property(E, true, p_call));
	}

	validate_call_arg(arg_types, p_method.default_arguments.size(), (p_method.flags & METHOD_FLAG_VARARG) != 0, p_call);
}

void GDScriptAnalyzer::validate_call_arg(const List<GDScriptParser::DataType> &p_par_types, int p_default_args_count, bool p_is_vararg, const GDScriptParser::CallNode *p_call) {
	if (p_call->arguments.size() < (uint32_t)(p_par_types.size() - p_default_args_count)) {
		push_error(vformat(R"*(Too few arguments for "%s()" call. Expected at least %d but received %d.)*", p_call->function_name, p_par_types.size() - p_default_args_count, p_call->arguments.size()), p_call);
	}
	if (!p_is_vararg && p_call->arguments.size() > (uint32_t)p_par_types.size()) {
		push_error(vformat(R"*(Too many arguments for "%s()" call. Expected at most %d but received %d.)*", p_call->function_name, p_par_types.size(), p_call->arguments.size()), p_call->arguments[p_par_types.size()]);
	}

	List<GDScriptParser::DataType>::ConstIterator par_itr = p_par_types.begin();
	for (uint32_t i = 0; i < p_call->arguments.size(); ++par_itr, ++i) {
		if (i >= (uint32_t)p_par_types.size()) {
			// Already on vararg place.
			break;
		}
		GDScriptParser::DataType par_type = *par_itr;

		if (par_type.is_hard_type() && p_call->arguments[i]->is_constant) {
			update_const_expression_builtin_type(p_call->arguments[i], par_type, "pass");
		}
		GDScriptParser::DataType arg_type = p_call->arguments[i]->type_constraint;

		if ((arg_type.is_variant() && !(arg_type.is_value_list_type() && par_type.is_value_list_type())) || !arg_type.is_hard_type()) {
#ifdef DEBUG_ENABLED
			// Argument can be anything, so this is unsafe (unless the parameter is a hard variant).
			if (!(par_type.is_hard_type() && par_type.is_variant() && !par_type.is_value_list_type())) {
				mark_node_unsafe(p_call->arguments[i]);
				parser->push_warning(p_call->arguments[i], GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "function", p_call->function_name, par_type.to_string(), arg_type.to_string_strict());
			}
#endif // DEBUG_ENABLED
		} else if (par_type.is_hard_type() && !is_type_compatible(par_type, arg_type, true)) {
			if (is_struct_mismatch(par_type, arg_type) || !is_type_compatible(arg_type, par_type)) {
				String struct_reason;
				if (is_struct_mismatch(par_type, arg_type)) {
					is_struct_compatible(par_type, arg_type, &struct_reason);
					struct_reason = " " + struct_reason;
				}
				push_error(vformat(R"*(Invalid argument for "%s()" function: argument %d should be "%s" but is "%s".%s)*",
								   p_call->function_name, i + 1, par_type.to_string(), arg_type.to_string(), struct_reason),
						p_call->arguments[i]);
#ifdef DEBUG_ENABLED
			} else {
				// Supertypes are acceptable for dynamic compliance, but it's unsafe.
				mark_node_unsafe(p_call);
				parser->push_warning(p_call->arguments[i], GDScriptWarning::UNSAFE_CALL_ARGUMENT, itos(i + 1), "function", p_call->function_name, par_type.to_string(), arg_type.to_string_strict());
#endif // DEBUG_ENABLED
			}
#ifdef DEBUG_ENABLED
		} else if (par_type.kind == GDScriptParser::DataType::BUILTIN && par_type.builtin_type == Variant::INT && arg_type.kind == GDScriptParser::DataType::BUILTIN && arg_type.builtin_type == Variant::FLOAT) {
			parser->push_warning(p_call->arguments[i], GDScriptWarning::NARROWING_CONVERSION, p_call->function_name);
#endif // DEBUG_ENABLED
		} else if (par_type.is_hard_type() && is_struct_assignment_unsafe(par_type, arg_type)) {
			// The struct shape is validated when the function is called.
			mark_node_unsafe(p_call->arguments[i]);
		}
	}
}

#ifdef DEBUG_ENABLED

void GDScriptAnalyzer::is_shadowing(GDScriptParser::IdentifierNode *p_identifier, const String &p_context, const bool p_in_local_scope) {
	const StringName &name = p_identifier->name;

	{
		List<MethodInfo> gdscript_funcs;
		GDScriptLanguage::get_singleton()->get_public_functions(&gdscript_funcs);

		for (MethodInfo &info : gdscript_funcs) {
			if (info.name == name) {
				parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, "built-in function");
				return;
			}
		}
		if (Variant::has_utility_function(name)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, "built-in function");
			return;
		} else if (class_exists(name)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, "native class");
			return;
		} else if (ScriptServer::is_global_class(name)) {
			String class_path = ScriptServer::get_global_class_path(name).get_file();
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, vformat(R"(global class defined in "%s")", class_path));
			return;
		} else if (GDScriptParser::get_builtin_type(name) < Variant::VARIANT_MAX) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_GLOBAL_IDENTIFIER, p_context, name, "built-in type");
			return;
		}
	}

	const GDScriptParser::DataType current_class_type = parser->current_class->self_type;
	if (p_in_local_scope) {
		GDScriptParser::ClassNode *base_class = current_class_type.class_type;

		if (base_class != nullptr) {
			if (base_class->has_member(name)) {
				parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE, p_context, p_identifier->name, base_class->get_member(name).get_type_name(), itos(base_class->get_member(name).get_line()));
				return;
			}
			base_class = base_class->base_type.class_type;
		}

		while (base_class != nullptr) {
			if (base_class->has_member(name)) {
				String base_class_name = base_class->get_global_name();
				if (base_class_name.is_empty()) {
					base_class_name = base_class->fqcn;
				}

				parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, base_class->get_member(name).get_type_name(), itos(base_class->get_member(name).get_line()), base_class_name);
				return;
			}
			base_class = base_class->base_type.class_type;
		}
	}

	StringName native_base_class = current_class_type.native_type;
	while (native_base_class != StringName()) {
		ERR_FAIL_COND_MSG(!class_exists(native_base_class), "Non-existent native base class.");

		if (ClassDB::has_method(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "method", native_base_class);
			return;
		} else if (ClassDB::has_signal(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "signal", native_base_class);
			return;
		} else if (ClassDB::has_property(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "property", native_base_class);
			return;
		} else if (ClassDB::has_integer_constant(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "constant", native_base_class);
			return;
		} else if (ClassDB::has_enum(native_base_class, name, true)) {
			parser->push_warning(p_identifier, GDScriptWarning::SHADOWED_VARIABLE_BASE_CLASS, p_context, p_identifier->name, "enum", native_base_class);
			return;
		}
		native_base_class = ClassDB::get_parent_class(native_base_class);
	}
}

void GDScriptAnalyzer::warn_confusable_temporary_modification(GDScriptParser::ExpressionNode *p_expression) {
	ERR_FAIL_NULL(p_expression);

	GDScriptParser::ExpressionNode *current = nullptr;
	if (p_expression->type == GDScriptParser::Node::ASSIGNMENT) {
		current = static_cast<GDScriptParser::AssignmentNode *>(p_expression)->assignee;
	} else if (p_expression->type == GDScriptParser::Node::SUBSCRIPT) {
		current = static_cast<GDScriptParser::SubscriptNode *>(p_expression);
	} else {
		ERR_FAIL_MSG("GDScript bug: Invalid expression type.");
	}

	while (current && current->type == GDScriptParser::Node::SUBSCRIPT) {
		GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(current);
		GDScriptParser::ExpressionNode *base = subscript->base;
		if (base && base->type_constraint.is_typed_container_type() && !base->type_constraint.is_meta_type) {
			GDScriptParser::IdentifierNode *base_id = nullptr;
			GDScriptParser::DataType scope_type;
			if (base->type == GDScriptParser::Node::IDENTIFIER) {
				base_id = static_cast<GDScriptParser::IdentifierNode *>(base);
				scope_type = type_from_metatype(parser->current_class->self_type);
			} else if (base->type == GDScriptParser::Node::SUBSCRIPT) {
				GDScriptParser::SubscriptNode *base_subscript = static_cast<GDScriptParser::SubscriptNode *>(base);
				if (base_subscript->is_attribute) {
					base_id = base_subscript->attribute;
					if (base_subscript->base) {
						scope_type = base_subscript->base->type_constraint;
					}
				}
			}

			if (base_id && base_id->source == GDScriptParser::IdentifierNode::INHERITED_VARIABLE) {
				const StringName &scope_native_type = scope_type.native_type;
				if (class_exists(scope_native_type) && ClassDB::has_property(scope_native_type, base_id->name)) {
					if (p_expression->type == GDScriptParser::Node::ASSIGNMENT) {
						parser->push_warning(p_expression, GDScriptWarning::CONFUSABLE_TEMPORARY_MODIFICATION, scope_native_type, base_id->name);
					} else if (p_expression->type == GDScriptParser::Node::SUBSCRIPT) {
						StringName member;
						if (subscript->is_attribute && subscript->attribute) {
							member = subscript->attribute->name;
						}

						const Variant::Type builtin_type = base->type_constraint.builtin_type;
						if (member && Variant::has_builtin_method(builtin_type, member) && !Variant::is_builtin_method_const(builtin_type, member)) {
							parser->push_warning(subscript, GDScriptWarning::CONFUSABLE_TEMPORARY_MODIFICATION, scope_native_type, base_id->name, member);
						}
					}
				}
			}
		}

		current = base;
	}
}

#endif // DEBUG_ENABLED

GDScriptParser::DataType GDScriptAnalyzer::get_operation_type(Variant::Operator p_operation, const GDScriptParser::DataType &p_a, bool &r_valid, const GDScriptParser::Node *p_source) {
	// Unary version.
	GDScriptParser::DataType nil_type;
	nil_type.builtin_type = Variant::NIL;
	nil_type.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
	return get_operation_type(p_operation, p_a, nil_type, r_valid, p_source);
}

GDScriptParser::DataType GDScriptAnalyzer::get_operation_type(Variant::Operator p_operation, const GDScriptParser::DataType &p_a, const GDScriptParser::DataType &p_b, bool &r_valid, const GDScriptParser::Node *p_source) {
	if (p_operation == Variant::OP_AND || p_operation == Variant::OP_OR) {
		// Those work for any type of argument and always return a boolean.
		// They don't use the Variant operator since they have short-circuit semantics.
		r_valid = true;
		GDScriptParser::DataType result;
		result.type_source = GDScriptParser::DataType::ANNOTATED_INFERRED;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::BOOL;
		return result;
	}

	Variant::Type a_type = p_a.builtin_type;
	Variant::Type b_type = p_b.builtin_type;

	if (p_a.kind == GDScriptParser::DataType::ENUM) {
		if (p_a.is_meta_type) {
			a_type = Variant::DICTIONARY;
		} else {
			a_type = Variant::INT;
		}
	}
	if (p_b.kind == GDScriptParser::DataType::ENUM) {
		if (p_b.is_meta_type) {
			b_type = Variant::DICTIONARY;
		} else {
			b_type = Variant::INT;
		}
	}

	GDScriptParser::DataType result;
	bool hard_operation = p_a.is_hard_type() && p_b.is_hard_type();

	if (p_operation == Variant::OP_ADD && a_type == Variant::ARRAY && b_type == Variant::ARRAY) {
		if (p_a.has_container_element_type(0) && p_b.has_container_element_type(0) && p_a.get_container_element_type(0) == p_b.get_container_element_type(0)) {
			r_valid = true;
			result = p_a;
			result.type_source = hard_operation ? GDScriptParser::DataType::ANNOTATED_INFERRED : GDScriptParser::DataType::INFERRED;
			return result;
		}
	}

	Variant::ValidatedOperatorEvaluator op_eval = Variant::get_validated_operator_evaluator(p_operation, a_type, b_type);
	bool validated = op_eval != nullptr;

	if (validated) {
		r_valid = true;
		result.type_source = hard_operation ? GDScriptParser::DataType::ANNOTATED_INFERRED : GDScriptParser::DataType::INFERRED;
		result.kind = GDScriptParser::DataType::BUILTIN;
		result.builtin_type = Variant::get_operator_return_type(p_operation, a_type, b_type);
	} else {
		r_valid = !hard_operation;
		result.kind = GDScriptParser::DataType::VARIANT;
	}

	return result;
}

bool GDScriptAnalyzer::is_type_compatible(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, bool p_allow_implicit_conversion, const GDScriptParser::Node *p_source_node) {
#ifdef DEBUG_ENABLED
	if (p_source_node) {
		if (p_target.kind == GDScriptParser::DataType::ENUM) {
			if (p_source.kind == GDScriptParser::DataType::BUILTIN && p_source.builtin_type == Variant::INT) {
				parser->push_warning(p_source_node, GDScriptWarning::INT_AS_ENUM_WITHOUT_CAST);
			}
		}
	}
#endif // DEBUG_ENABLED
	return check_type_compatibility(p_target, p_source, p_allow_implicit_conversion, p_source_node);
}

// NOTE:`is_type_compatible()` considers typed arrays/dictionaries compatible with untyped ones (but the operation is unsafe).
// However, in the case of constant expressions, this leads to incorrect results.
bool GDScriptAnalyzer::is_type_compatible_strict_collections(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source) {
	if (p_target.builtin_type == Variant::ARRAY && p_source.builtin_type == Variant::ARRAY) {
		if (p_target.has_container_element_type(0) && !p_source.has_container_element_type(0)) {
			return false;
		}
	} else if (p_target.builtin_type == Variant::DICTIONARY && p_source.builtin_type == Variant::DICTIONARY) {
		if (p_target.has_container_element_types() && !p_source.has_container_element_types()) {
			return false;
		}
	}
	return is_type_compatible(p_target, p_source);
}

// TODO: Add safe/unsafe return variable (for variant cases)
bool GDScriptAnalyzer::check_type_compatibility(const GDScriptParser::DataType &p_target, const GDScriptParser::DataType &p_source, bool p_allow_implicit_conversion, const GDScriptParser::Node *p_source_node) {
	// These return "true" so it doesn't affect users negatively.
	ERR_FAIL_COND_V_MSG(!p_target.is_set(), true, "Parser bug (please report): Trying to check compatibility of unset target type");
	ERR_FAIL_COND_V_MSG(!p_source.is_set(), true, "Parser bug (please report): Trying to check compatibility of unset value type");

	if (p_target.is_value_list_type() && p_source.kind != GDScriptParser::DataType::VARIANT) {
		// `List[...]` only accepts the values of another list that are all valid here. Constants are checked by
		// `update_const_expression_builtin_type()`. Other values of a type of the list are a "maybe compatible" downcast (unsafe).
		return p_source.is_value_list_type() && is_value_list_compatible(p_target, p_source);
	}

	if (p_target.kind == GDScriptParser::DataType::VARIANT) {
		// Variant can receive anything.
		return true;
	}

	if (p_source.kind == GDScriptParser::DataType::VARIANT) {
		// TODO: This is acceptable but unsafe. Make sure unsafe line is set.
		return true;
	}

	if (p_target.kind == GDScriptParser::DataType::BUILTIN) {
		bool valid = p_source.kind == GDScriptParser::DataType::BUILTIN && p_target.builtin_type == p_source.builtin_type;
		if (!valid && p_allow_implicit_conversion) {
			valid = Variant::can_convert_strict(p_source.builtin_type, p_target.builtin_type);
		}
		if (!valid && p_target.builtin_type == Variant::INT && p_source.kind == GDScriptParser::DataType::ENUM && !p_source.is_meta_type) {
			// Enum value is also integer.
			valid = true;
		}
		if (valid && p_target.builtin_type == Variant::ARRAY && p_source.builtin_type == Variant::ARRAY) {
			// Check the element type.
			if (p_target.has_container_element_type(0) && p_source.has_container_element_type(0)) {
				valid = is_container_element_type_equal(p_target.get_container_element_type(0), p_source.get_container_element_type(0));
				if (valid && is_struct_mismatch(p_target.get_container_element_type(0), p_source.get_container_element_type(0))) {
					// Containers are invariant, so struct element types must match both ways.
					valid = is_struct_compatible(p_target.get_container_element_type(0), p_source.get_container_element_type(0)) && is_struct_compatible(p_source.get_container_element_type(0), p_target.get_container_element_type(0));
				}
			}
		}
		if (valid && p_target.builtin_type == Variant::DICTIONARY && p_source.builtin_type == Variant::DICTIONARY) {
			// Check the element types.
			if (p_target.has_container_element_type(0) && p_source.has_container_element_type(0)) {
				valid = is_container_element_type_equal(p_target.get_container_element_type(0), p_source.get_container_element_type(0));
				if (valid && p_target.get_container_element_type(0).is_value_list_type() && is_struct_mismatch(p_target.get_container_element_type(0), p_source.get_container_element_type(0))) {
					// `Dictionary[List[...], ...]`: the accepted keys must match both ways.
					valid = is_struct_compatible(p_target.get_container_element_type(0), p_source.get_container_element_type(0)) && is_struct_compatible(p_source.get_container_element_type(0), p_target.get_container_element_type(0));
				}
			}
			if (valid && p_target.has_container_element_type(1) && p_source.has_container_element_type(1)) {
				valid = is_container_element_type_equal(p_target.get_container_element_type(1), p_source.get_container_element_type(1));
				if (valid && is_struct_mismatch(p_target.get_container_element_type(1), p_source.get_container_element_type(1))) {
					valid = is_struct_compatible(p_target.get_container_element_type(1), p_source.get_container_element_type(1)) && is_struct_compatible(p_source.get_container_element_type(1), p_target.get_container_element_type(1));
				}
			}
			if (valid && p_target.is_struct_type() && p_source.is_struct_type()) {
				valid = is_struct_compatible(p_target, p_source);
			}
		}
		if (valid && p_target.is_typed_callable_type() && p_source.is_typed_callable_type()) {
			// Callables with an unknown signature are accepted (checked at runtime).
			valid = is_callable_signature_compatible(p_target, p_source);
		}
		return valid;
	}

	if (p_target.kind == GDScriptParser::DataType::ENUM) {
		if (p_source.kind == GDScriptParser::DataType::BUILTIN && p_source.builtin_type == Variant::INT) {
			return true;
		}
		if (p_source.kind == GDScriptParser::DataType::ENUM) {
			if (p_source.native_type == p_target.native_type) {
				return true;
			}
		}
		return false;
	}

	// From here on the target type is an object, so we have to test polymorphism.

	if (p_source.kind == GDScriptParser::DataType::BUILTIN && p_source.builtin_type == Variant::NIL) {
		// null is acceptable in object.
		return true;
	}

	StringName src_native;
	Ref<Script> src_script;
	const GDScriptParser::ClassNode *src_class = nullptr;

	switch (p_source.kind) {
		case GDScriptParser::DataType::NATIVE:
			if (p_target.kind != GDScriptParser::DataType::NATIVE) {
				// Non-native class cannot be supertype of native.
				return false;
			}
			if (p_source.is_meta_type) {
				src_native = GDScriptNativeClass::get_class_static();
			} else {
				src_native = p_source.native_type;
			}
			break;
		case GDScriptParser::DataType::SCRIPT:
			if (p_target.kind == GDScriptParser::DataType::CLASS) {
				// A script type cannot be a subtype of a GDScript class.
				return false;
			}
			if (p_source.script_type.is_null()) {
				return false;
			}
			if (p_source.is_meta_type) {
				src_native = p_source.script_type->get_class_name();
			} else {
				src_script = p_source.script_type;
				src_native = src_script->get_instance_base_type();
			}
			break;
		case GDScriptParser::DataType::CLASS:
			if (p_source.is_meta_type) {
				src_native = GDScript::get_class_static();
			} else {
				src_class = p_source.class_type;
				const GDScriptParser::ClassNode *base = src_class;
				while (base->base_type.kind == GDScriptParser::DataType::CLASS) {
					base = base->base_type.class_type;
				}
				src_native = base->base_type.native_type;
				src_script = base->base_type.script_type;
			}
			break;
		case GDScriptParser::DataType::VARIANT:
		case GDScriptParser::DataType::BUILTIN:
		case GDScriptParser::DataType::ENUM:
		case GDScriptParser::DataType::RESOLVING:
		case GDScriptParser::DataType::UNRESOLVED:
			break; // Already solved before.
	}

	switch (p_target.kind) {
		case GDScriptParser::DataType::NATIVE: {
			if (p_target.is_meta_type) {
				return ClassDB::is_parent_class(src_native, GDScriptNativeClass::get_class_static());
			}
			return ClassDB::is_parent_class(src_native, p_target.native_type);
		}
		case GDScriptParser::DataType::SCRIPT:
			if (p_target.is_meta_type) {
				return ClassDB::is_parent_class(src_native, p_target.script_type->get_class_name());
			}
			while (src_script.is_valid()) {
				if (src_script == p_target.script_type) {
					return true;
				}
				src_script = src_script->get_base_script();
			}
			return false;
		case GDScriptParser::DataType::CLASS:
			if (p_target.is_meta_type) {
				return ClassDB::is_parent_class(src_native, GDScript::get_class_static());
			}
			while (src_class != nullptr) {
				if (src_class == p_target.class_type || src_class->fqcn == p_target.class_type->fqcn) {
					return true;
				}
				src_class = src_class->base_type.class_type;
			}
			return false;
		case GDScriptParser::DataType::VARIANT:
		case GDScriptParser::DataType::BUILTIN:
		case GDScriptParser::DataType::ENUM:
		case GDScriptParser::DataType::RESOLVING:
		case GDScriptParser::DataType::UNRESOLVED:
			break; // Already solved before.
	}

	return false;
}

void GDScriptAnalyzer::push_error(const String &p_message, const GDScriptParser::Node *p_origin) const {
	mark_node_unsafe(p_origin);
	parser->push_error(p_message, p_origin);
}

void GDScriptAnalyzer::push_error(const String &p_message, const GDScriptParser::Node *p_origin, int p_start_line, int p_start_column, int p_end_line, int p_end_column) const {
	mark_node_unsafe(p_origin);
	parser->push_error(p_message, p_start_line, p_start_column, p_end_line, p_end_column);
}

void GDScriptAnalyzer::mark_node_unsafe(const GDScriptParser::Node *p_node) const {
#ifdef DEBUG_ENABLED
	if (p_node == nullptr) {
		return;
	}

	for (int i = p_node->start_line; i <= p_node->end_line; i++) {
		parser->unsafe_lines.insert(i);
	}
#endif // DEBUG_ENABLED
}

void GDScriptAnalyzer::downgrade_node_type_source(GDScriptParser::ExpressionNode *p_node) {
	GDScriptParser::IdentifierNode *identifier = nullptr;
	if (p_node->type == GDScriptParser::Node::IDENTIFIER) {
		identifier = static_cast<GDScriptParser::IdentifierNode *>(p_node);
	} else if (p_node->type == GDScriptParser::Node::SUBSCRIPT) {
		GDScriptParser::SubscriptNode *subscript = static_cast<GDScriptParser::SubscriptNode *>(p_node);
		if (subscript->is_attribute) {
			identifier = subscript->attribute;
		}
	}
	if (identifier == nullptr) {
		return;
	}

	GDScriptParser::DataType *source_type = nullptr;
	switch (identifier->source) {
		case GDScriptParser::IdentifierNode::MEMBER_VARIABLE: {
			source_type = &identifier->variable_source->type_constraint;
		} break;
		case GDScriptParser::IdentifierNode::FUNCTION_PARAMETER: {
			source_type = &identifier->parameter_source->type_constraint;
		} break;
		case GDScriptParser::IdentifierNode::LOCAL_VARIABLE: {
			source_type = &identifier->variable_source->type_constraint;
		} break;
		case GDScriptParser::IdentifierNode::LOCAL_ITERATOR: {
			source_type = &identifier->bind_source->type_constraint;
		} break;
		default:
			break;
	}
	if (source_type == nullptr) {
		return;
	}

	GDScriptParser::DataType datatype;
	datatype.kind = GDScriptParser::DataType::VARIANT;
	*source_type = datatype;
}

void GDScriptAnalyzer::mark_lambda_use_self() {
	GDScriptParser::LambdaNode *lambda = current_lambda;
	while (lambda != nullptr) {
		lambda->use_self = true;
		lambda = lambda->parent_lambda;
	}
}

void GDScriptAnalyzer::resolve_pending_lambda_bodies() {
	if (pending_body_resolution_lambdas.is_empty()) {
		return;
	}

	GDScriptParser::LambdaNode *previous_lambda = current_lambda;
	bool previous_static_context = static_context;

	List<GDScriptParser::LambdaNode *> lambdas = std::move(pending_body_resolution_lambdas);
	pending_body_resolution_lambdas.clear();

	for (GDScriptParser::LambdaNode *lambda : lambdas) {
		resolve_lambda_body(lambda);
	}

	current_lambda = previous_lambda;
	static_context = previous_static_context;
}

// Resolves the body of a lambda now (if it wasn't already), instead of after the current statement.
void GDScriptAnalyzer::resolve_lambda_body(GDScriptParser::LambdaNode *p_lambda) {
	if (p_lambda == nullptr || p_lambda->function == nullptr || p_lambda->function->resolved_body) {
		return;
	}
	pending_body_resolution_lambdas.erase(p_lambda);

	GDScriptParser::LambdaNode *previous_lambda = current_lambda;
	bool previous_static_context = static_context;
	{
		GDScriptParser::LambdaNode *lambda = p_lambda;
		current_lambda = lambda;
		static_context = lambda->function->is_static;

		resolve_function_body(lambda->function, true);

		uint32_t captures_amount = lambda->captures.size();
		if (captures_amount > 0) {
			// Create space for lambda parameters.
			// At the beginning to not mess with optional parameters.
			int64_t param_count = lambda->function->parameters.size();
			lambda->function->parameters.resize(param_count + captures_amount);
			for (int64_t i = param_count - 1; i >= 0; i--) {
				lambda->function->parameters[i + captures_amount] = lambda->function->parameters[i];
				lambda->function->parameters_indices[lambda->function->parameters[i]->identifier->name] = i + captures_amount;
			}

			// Add captures as extra parameters at the beginning.
			for (uint32_t i = 0; i < lambda->captures.size(); i++) {
				GDScriptParser::IdentifierNode *capture = lambda->captures[i];
				GDScriptParser::ParameterNode *capture_param = parser->alloc_node<GDScriptParser::ParameterNode>();
				capture_param->identifier = capture;
				capture_param->usages = capture->usages;
				capture_param->type_constraint = capture->type_constraint;

				lambda->function->parameters[i] = capture_param;
				lambda->function->parameters_indices[capture->name] = i;
			}
		}
	}

	current_lambda = previous_lambda;
	static_context = previous_static_context;
}

bool GDScriptAnalyzer::class_exists(const StringName &p_class) {
	return ClassDB::class_exists(p_class) && ClassDB::is_class_exposed(p_class);
}

Error GDScriptAnalyzer::resolve_inheritance() {
	return resolve_class_inheritance(parser->head, true);
}

Error GDScriptAnalyzer::resolve_interface() {
	resolve_class_interface(parser->head, true);
	flush_pending_struct_key_errors();
	return parser->errors.is_empty() ? OK : ERR_PARSE_ERROR;
}

Error GDScriptAnalyzer::resolve_body() {
	resolve_class_body(parser->head, true);
	flush_pending_struct_key_errors();

#ifdef DEBUG_ENABLED
	// Apply here, after all `@warning_ignore`s have been resolved and applied.
	parser->apply_pending_warnings();
#endif // DEBUG_ENABLED

	return parser->errors.is_empty() ? OK : ERR_PARSE_ERROR;
}

Error GDScriptAnalyzer::resolve_dependencies() {
	for (KeyValue<String, Ref<GDScriptParserRef>> &K : parser->depended_parsers) {
		if (K.value.is_null()) {
			return ERR_PARSE_ERROR;
		}
		K.value->raise_status(GDScriptParserRef::INHERITANCE_SOLVED);
	}

	return parser->errors.is_empty() ? OK : ERR_PARSE_ERROR;
}

Error GDScriptAnalyzer::analyze() {
	parser->errors.clear();

	RETURN_IF_ERROR(resolve_inheritance());

	resolve_interface();
	RETURN_IF_ERROR(resolve_body());

	return resolve_dependencies();
}

GDScriptAnalyzer::GDScriptAnalyzer(GDScriptParser *p_parser) {
	parser = p_parser;
}
