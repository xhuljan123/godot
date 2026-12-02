type Pair = Callable[Variant, Infer[arg1]]

func join(a, b: Infer[a]) -> String:
	return "%s+%s" % [a, b]

func apply(callback: Callable[int, Infer[arg1]]) -> void:
	callback.call(1, "two")

func test():
	var pair: Pair = func(a, b): print(a, b)
	pair.call(1, "two")
	var joined := inferType(join)
	joined.call("one", 2)
	var lambda := inferType(func(a: int, b: Infer[a]): return a + b)
	lambda.call(1, "two")
	var text: String = lambda
	apply(func(a: int, b: String): print(a, b))
	pair.bind_strict(1, "two")
	print(text)
	var settings: Struct[{ volume: float, title: String }] = { volume = 1.0, title = "" }
	var set_setting := inferType(func(key: KeysOf[TypeOf[settings]], value: Infer[settings[key]]): print(key, value))
	set_setting.call("title", 2)
	var collect := inferType(func(first, rest: Array[Infer[first]]): print(first, rest))
	collect.call(1, ["two"])
