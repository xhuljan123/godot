# `Infer[key]` / `Infer[Source[key]]` as the type of a struct key, where `key` is an earlier key of the same struct: each
# struct literal types it from the value it gives for `key` (in any order).
type Settings = Struct[{ volume: float, title: String, tags: Array[String] }]

class Config:
	var speed: int = 1
	var label := "fast"

func set_setting(arg: Struct[{ name: KeysOf[Settings], value: Infer[Settings[name]] }]) -> String:
	return "%s = %s" % [arg.name, arg.value]

func echo(arg: Struct[{ first: Variant, second: Infer[first] }]) -> Variant:
	return arg.second

func set_config(arg: Struct[{ key: KeysOf[Config], value: Infer[Config[key]] }]) -> String:
	return "%s = %s" % [arg.key, arg.value]

func set_any(arg: Struct[{ name: String, value: Infer[Settings[name]] }]) -> String:
	return "%s = %s" % [arg.name, arg.value]

func test():
	print(set_setting({ name = "volume", value = 0.5 }))
	print(set_setting({ value = "Menu", name = "title" }))
	print(set_setting({ name = "volume", value = 1 })) # Converted to a float.
	print(set_setting({ name = "tags", value = ["a", "b"] }))
	print(echo({ first = 1, second = 2 }))
	print(echo({ first = "a", second = "b" }))
	print(set_config({ key = "speed", value = 3 }))
	print(set_config({ key = "label", value = "slow" }))
	print(set_any({ name = "title", value = "Any" }))

	var name: KeysOf[Settings] = "volume"
	print(set_setting({ name = name, value = 0.25 })) # Not a constant: the keys don't share a type, so not checked.

	var pair: Struct[{ name: KeysOf[Settings], value: Infer[Settings[name]] }] = { name = "title", value = "Game" }
	print(pair)
