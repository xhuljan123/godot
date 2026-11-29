type Settings = Struct[{ volume: float, title: String }]

func set_setting(arg: Struct[{ name: KeysOf[Settings], value: Infer[Settings[name]] }]) -> void:
	print(arg)

func echo(arg: Struct[{ first: Variant, second: Infer[first] }]) -> void:
	print(arg)

func set_any(arg: Struct[{ name: String, value: Infer[Settings[name]] }]) -> void:
	print(arg)

func not_struct(arg: Struct[{ name: String, value: Infer[TAU[name]] }]) -> void:
	print(arg)

func test():
	set_setting({ name = "volume", value = "loud" })
	set_setting({ value = 1.5, name = "title" })
	set_setting({ name = "speed", value = 1 })
	echo({ first = 1, second = "two" })
	set_any({ name = "speed", value = 1 })
	var pair: Struct[{ name: KeysOf[Settings], value: Infer[Settings[name]] }] = { name = "title", value = 2 }
	print(pair)
