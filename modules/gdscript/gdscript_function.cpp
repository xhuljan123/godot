/**************************************************************************/
/*  gdscript_function.cpp                                                 */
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

#include "gdscript_function.h"

#include "gdscript.h"

#include "core/object/class_db.h"
#include "core/variant/container_type_validate.h"

bool GDScriptDataType::is_type_exact(const ContainerType &p_container_type) const {
	if (p_container_type.script.is_valid()) {
		return (kind == SCRIPT || kind == GDSCRIPT) && script_type == p_container_type.script.ptr();
	} else if (p_container_type.class_name != StringName()) {
		return kind == NATIVE && native_type == p_container_type.class_name;
	} else {
		return kind == BUILTIN && builtin_type == p_container_type.variant_type;
	}
}

String GDScriptDataType::validate_struct(const Dictionary &p_dictionary, const String &p_path) const {
	for (int i = 0; i < struct_keys.size(); i++) {
		const StringName &key = struct_keys[i];
		const String path = p_path.is_empty() ? String(key) : p_path + "." + String(key);
		const Variant *value = i < struct_key_values.size() ? p_dictionary.getptr(struct_key_values[i]) : p_dictionary.getptr(key);
		if (value == nullptr) {
			if (!struct_key_optional[i]) {
				return vformat(R"(Missing required key "%s".)", path);
			}
			continue;
		}
		const GDScriptDataType &key_type = struct_key_types[i];
		if (key_type.is_struct_type()) {
			if (value->get_type() != Variant::DICTIONARY) {
				return vformat(R"(Key "%s" should be "%s" but is "%s".)", path, key_type.to_string(), Variant::get_type_name(value->get_type()));
			}
			const String nested_error = key_type.validate_struct(*value, path);
			if (!nested_error.is_empty()) {
				return nested_error;
			}
		} else if (!key_type.is_type(*value, true)) {
			String value_type_name = Variant::get_type_name(value->get_type());
			if (value->get_type() == Variant::OBJECT) {
				Object *obj = value->get_validated_object();
				value_type_name = obj ? String(obj->get_class()) : String("previously freed");
			} else if (value->get_type() == Variant::ARRAY && Array(*value).is_typed()) {
				value_type_name = "typed Array";
			}
			return vformat(R"(Key "%s" should be "%s" but is "%s".)", path, key_type.to_string(), value_type_name);
		}
	}
	return String();
}

// `p_value` as `p_type`: itself when it already is, or with its containers converted (see `convert_containers()`).
static bool convert_container_element(const GDScriptDataType &p_type, const Variant &p_value, Variant &r_converted) {
	if (p_type.is_type(p_value, true)) {
		r_converted = p_value;
		return true;
	}
	return p_type.convert_containers(p_value, r_converted);
}

// Converts `p_value` to this type when only the types of its containers differ: an untyped (or differently typed) array or
// dictionary becomes a typed one, also in the keys of a struct and in the elements of a container. For values whose
// containers lost their types, like a resource loaded from the binary format (which only keeps the type of the top-level
// container) or a dictionary received through an RPC. Returns false when an element can't be converted.
bool GDScriptDataType::convert_containers(const Variant &p_value, Variant &r_converted) const {
	if (kind != BUILTIN || p_value.get_type() != builtin_type) {
		return false;
	}

	if (builtin_type == Variant::ARRAY && has_container_element_type(0)) {
		const GDScriptDataType &element_type = container_element_types[0];
		const Array source = p_value;
		Array elements;
		elements.resize(source.size());
		for (int i = 0; i < source.size(); i++) {
			Variant element;
			if (!convert_container_element(element_type, source[i], element)) {
				return false;
			}
			elements[i] = element;
		}
		r_converted = Array(elements, element_type.builtin_type, element_type.native_type, element_type.script_type);
		return true;
	}

	if (builtin_type == Variant::DICTIONARY && has_container_element_types()) {
		const GDScriptDataType key_type = get_container_element_type_or_variant(0);
		const GDScriptDataType value_type = get_container_element_type_or_variant(1);
		const Dictionary source = p_value;
		Dictionary entries;
		for (const KeyValue<Variant, Variant> &entry : source) {
			Variant key;
			Variant value;
			if (!convert_container_element(key_type, entry.key, key) || !convert_container_element(value_type, entry.value, value)) {
				return false;
			}
			entries[key] = value;
		}
		r_converted = Dictionary(entries, key_type.builtin_type, key_type.native_type, key_type.script_type, value_type.builtin_type, value_type.native_type, value_type.script_type);
		return true;
	}

	if (is_struct_type()) {
		const Dictionary source = p_value;
		Dictionary result = source.duplicate();
		for (int i = 0; i < struct_keys.size(); i++) {
			Variant key = i < struct_key_values.size() ? struct_key_values[i] : Variant(struct_keys[i]);
			const Variant *value = source.getptr(key);
			if (value == nullptr && i < struct_key_values.size()) {
				key = struct_keys[i];
				value = source.getptr(key);
			}
			if (value == nullptr) {
				continue;
			}
			Variant converted;
			if (!convert_container_element(struct_key_types[i], *value, converted)) {
				return false;
			}
			result[key] = converted;
		}
		if (!validate_struct(result).is_empty()) {
			return false;
		}
		r_converted = result;
		return true;
	}

	return false;
}

bool GDScriptDataType::has_value_list_value(const Variant &p_value) const {
	const bool is_string = p_value.get_type() == Variant::STRING || p_value.get_type() == Variant::STRING_NAME;
	for (const Variant &value : value_list_values) {
		const bool value_is_string = value.get_type() == Variant::STRING || value.get_type() == Variant::STRING_NAME;
		if (is_string != value_is_string || (!is_string && value.get_type() != p_value.get_type())) {
			continue;
		}
		if (is_string ? (value.operator String() == p_value.operator String()) : (value == p_value)) {
			return true;
		}
	}
	return false;
}

String GDScriptDataType::get_value_list_text() const {
	String text;
	for (int i = 0; i < value_list_values.size(); i++) {
		if (i > 0) {
			text += ", ";
		}
		text += value_list_values[i].get_construct_string();
	}
	return text;
}

String GDScriptDataType::to_string() const {
	if (is_value_list) {
		return vformat("List[%s]", get_value_list_text());
	}
	switch (kind) {
		case VARIANT:
			return "Variant";
		case BUILTIN: {
			if (builtin_type == Variant::ARRAY && has_container_element_type(0)) {
				return vformat("Array[%s]", container_element_types[0].to_string());
			}
			if (builtin_type == Variant::DICTIONARY && has_container_element_types()) {
				return vformat("Dictionary[%s, %s]", get_container_element_type_or_variant(0).to_string(), get_container_element_type_or_variant(1).to_string());
			}
			if (is_struct_type()) {
				String fields;
				for (int i = 0; i < struct_keys.size(); i++) {
					if (i > 0) {
						fields += ", ";
					}
					fields += String(struct_keys[i]) + (struct_key_optional[i] ? "?: " : ": ") + struct_key_types[i].to_string();
				}
				return fields.is_empty() ? String("Struct[{}]") : vformat("Struct[{ %s }]", fields);
			}
			return Variant::get_type_name(builtin_type);
		}
		case NATIVE:
			return native_type;
		case SCRIPT:
		case GDSCRIPT: {
			if (script_type) {
				const StringName global_name = script_type->get_global_name();
				if (global_name != StringName()) {
					return global_name;
				}
				return script_type->get_path().get_file();
			}
			return native_type;
		}
	}
	return "Variant";
}

bool GDScriptDataType::is_type(const Variant &p_variant, bool p_allow_implicit_conversion) const {
	if (is_value_list && !has_value_list_value(p_variant)) {
		// `List[...]`: an implicit conversion (like `1` for `List[1.0]`) must give one of the values.
		if (!p_allow_implicit_conversion || kind != BUILTIN || p_variant.get_type() == builtin_type || !Variant::can_convert_strict(p_variant.get_type(), builtin_type)) {
			return false;
		}
		Variant converted;
		const Variant *argument = &p_variant;
		Callable::CallError call_error;
		Variant::construct(builtin_type, converted, &argument, 1, call_error);
		if (call_error.error != Callable::CallError::CALL_OK || !has_value_list_value(converted)) {
			return false;
		}
	}
	switch (kind) {
		case VARIANT: {
			return true;
		} break;
		case BUILTIN: {
			Variant::Type var_type = p_variant.get_type();
			bool valid = builtin_type == var_type;
			if (valid && builtin_type == Variant::ARRAY && has_container_element_type(0)) {
				Array array = p_variant;
				if (array.is_typed()) {
					valid = container_element_types[0].is_type_exact(array.get_element_type());
				} else {
					valid = false;
				}
			} else if (valid && builtin_type == Variant::DICTIONARY && has_container_element_types()) {
				Dictionary dictionary = p_variant;
				if (dictionary.is_typed()) {
					if (dictionary.is_typed_key()) {
						GDScriptDataType key = get_container_element_type_or_variant(0);
						valid = key.is_type_exact(dictionary.get_key_type());
					}

					if (valid && dictionary.is_typed_value()) {
						GDScriptDataType value = get_container_element_type_or_variant(1);
						valid = value.is_type_exact(dictionary.get_value_type());
					}
				} else {
					valid = false;
				}
			} else if (valid && is_struct_type()) {
				valid = validate_struct(p_variant).is_empty();
			} else if (!valid && p_allow_implicit_conversion) {
				valid = Variant::can_convert_strict(var_type, builtin_type);
			}
			return valid;
		} break;
		case NATIVE: {
			if (p_variant.get_type() == Variant::NIL) {
				return true;
			}
			if (p_variant.get_type() != Variant::OBJECT) {
				return false;
			}

			bool was_freed = false;
			Object *obj = p_variant.get_validated_object_with_check(was_freed);
			if (!obj) {
				return !was_freed;
			}

			if (!obj->is_class(native_type)) {
				return false;
			}
			return true;
		} break;
		case SCRIPT:
		case GDSCRIPT: {
			if (p_variant.get_type() == Variant::NIL) {
				return true;
			}
			if (p_variant.get_type() != Variant::OBJECT) {
				return false;
			}

			bool was_freed = false;
			Object *obj = p_variant.get_validated_object_with_check(was_freed);
			if (!obj) {
				return !was_freed;
			}

			Script *base = obj && obj->get_script_instance() ? obj->get_script_instance()->get_script() : nullptr;
			bool valid = false;
			while (base != nullptr) {
				if (base == script_type) {
					valid = true;
					break;
				}
				base = base->get_base_script().ptr();
			}
			return valid;
		} break;
	}
	return false;
}

/////////////////////

Variant GDScriptFunction::get_constant(int p_idx) const {
	ERR_FAIL_INDEX_V(p_idx, constants.size(), "<errconst>");
	return constants[p_idx];
}

StringName GDScriptFunction::get_global_name(int p_idx) const {
	ERR_FAIL_INDEX_V(p_idx, global_names.size(), "<errgname>");
	return global_names[p_idx];
}

struct _GDFKC {
	int order = 0;
	List<int> pos;
};

struct _GDFKCS {
	int order = 0;
	StringName id;
	int pos = 0;

	bool operator<(const _GDFKCS &p_r) const {
		return order < p_r.order;
	}
};

void GDScriptFunction::debug_get_stack_member_state(int p_line, List<Pair<StringName, int>> *r_stackvars) const {
	int oc = 0;
	HashMap<StringName, _GDFKC> sdmap;
	for (const StackDebug &sd : stack_debug) {
		if (sd.line >= p_line) {
			break;
		}

		if (sd.added) {
			if (!sdmap.has(sd.identifier)) {
				_GDFKC d;
				d.order = oc++;
				d.pos.push_back(sd.pos);
				sdmap[sd.identifier] = d;

			} else {
				sdmap[sd.identifier].pos.push_back(sd.pos);
			}
		} else {
			ERR_CONTINUE(!sdmap.has(sd.identifier));

			sdmap[sd.identifier].pos.pop_back();
			if (sdmap[sd.identifier].pos.is_empty()) {
				sdmap.erase(sd.identifier);
			}
		}
	}

	List<_GDFKCS> stackpositions;
	for (const KeyValue<StringName, _GDFKC> &E : sdmap) {
		_GDFKCS spp;
		spp.id = E.key;
		spp.order = E.value.order;
		spp.pos = E.value.pos.back()->get();
		stackpositions.push_back(spp);
	}

	stackpositions.sort();

	for (_GDFKCS &E : stackpositions) {
		Pair<StringName, int> p;
		p.first = E.id;
		p.second = E.pos;
		r_stackvars->push_back(p);
	}
}

GDScriptFunction::GDScriptFunction() {
	name = "<anonymous>";
#ifdef DEBUG_ENABLED
	{
		MutexLock lock(GDScriptLanguage::get_singleton()->mutex);
		GDScriptLanguage::get_singleton()->function_list.add(&function_list);
	}
#endif
}

GDScriptFunction::~GDScriptFunction() {
	get_script()->member_functions.erase(name);

	for (int i = 0; i < lambdas.size(); i++) {
		memdelete(lambdas[i]);
	}

	for (int i = 0; i < argument_types.size(); i++) {
		argument_types.write[i].script_type_ref = Ref<Script>();
	}

	return_type.script_type_ref = Ref<Script>();

#ifdef DEBUG_ENABLED
	MutexLock lock(GDScriptLanguage::get_singleton()->mutex);
	GDScriptLanguage::get_singleton()->function_list.remove(&function_list);
#endif
}

/////////////////////

Variant GDScriptFunctionState::_signal_callback(const Variant **p_args, int p_argcount, Callable::CallError &r_error) {
	Variant arg;
	r_error.error = Callable::CallError::CALL_OK;

	if (p_argcount == 0) {
		r_error.error = Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS;
		r_error.expected = 1;
		return Variant();
	} else if (p_argcount == 1) {
		//noooneee
	} else if (p_argcount == 2) {
		arg = *p_args[0];
	} else {
		Array extra_args;
		for (int i = 0; i < p_argcount - 1; i++) {
			extra_args.push_back(*p_args[i]);
		}
		arg = extra_args;
	}

	Ref<GDScriptFunctionState> self = *p_args[p_argcount - 1];

	if (self.is_null()) {
		r_error.error = Callable::CallError::CALL_ERROR_INVALID_ARGUMENT;
		r_error.argument = p_argcount - 1;
		r_error.expected = Variant::OBJECT;
		return Variant();
	}

	return resume(arg);
}

Variant GDScriptFunctionState::resume(const Variant &p_arg) {
	ERR_FAIL_NULL_V(function, Variant());
	{
		MutexLock lock(GDScriptLanguage::singleton->mutex);

		if (!scripts_list.in_list()) {
#ifdef DEBUG_ENABLED
			ERR_FAIL_V_MSG(Variant(), "Resumed function '" + state.function_name + "()' after await, but script is gone. At script: " + state.script_path + ":" + itos(state.line));
#else
			return Variant();
#endif
		}
		if (state.instance && !instances_list.in_list()) {
#ifdef DEBUG_ENABLED
			ERR_FAIL_V_MSG(Variant(), "Resumed function '" + state.function_name + "()' after await, but class instance is gone. At script: " + state.script_path + ":" + itos(state.line));
#else
			return Variant();
#endif
		}
		// Do these now to avoid locking again after the call.
		scripts_list.remove_from_list();
		instances_list.remove_from_list();
	}

	state.result = p_arg;
	Callable::CallError err;
	Variant ret = function->call(nullptr, nullptr, 0, err, &state);

	function = nullptr; // Cleaned up.
	state.result = Variant();

	return ret;
}

void GDScriptFunctionState::_clear_stack() {
	if (state.stack_size) {
		Variant *stack = (Variant *)state.stack.ptr();
		// First `GDScriptFunction::FIXED_ADDRESSES_MAX` stack addresses are special
		// and not copied to the state, so we skip them here.
		for (int i = GDScriptFunction::FIXED_ADDRESSES_MAX; i < state.stack_size; i++) {
			stack[i].~Variant();
		}
		state.stack_size = 0;
	}
}

void GDScriptFunctionState::_clear_connections() {
	List<Object::Connection> conns;
	get_signals_connected_to_this(&conns);

	for (Object::Connection &c : conns) {
		c.signal.disconnect(c.callable);
	}
}

void GDScriptFunctionState::_bind_methods() {
	ClassDB::bind_vararg_method(METHOD_FLAGS_DEFAULT, "_signal_callback", &GDScriptFunctionState::_signal_callback, MethodInfo("_signal_callback"));

	ADD_SIGNAL(MethodInfo("completed", PropertyInfo(Variant::NIL, "result", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NIL_IS_VARIANT)));
}

GDScriptFunctionState::GDScriptFunctionState() :
		scripts_list(this),
		instances_list(this) {
}

void GDScriptFunctionState::clear() {
	if (cleared) {
		return;
	}
	ERR_FAIL_NULL_MSG(GDScriptLanguage::singleton, "GDScript bug (please report): Function state was not cleared before language shutdown.");
	MutexLock lock(GDScriptLanguage::singleton->mutex);
	if (cleared) {
		return;
	}
	cleared = true;

	_clear_connections();
	scripts_list.remove_from_list();
	instances_list.remove_from_list();
	_clear_stack();
}

GDScriptFunctionState::~GDScriptFunctionState() {
	clear();
}
