# `Callable[int, Infer[arg1]]`: an argument typed at each `call()` from the argument passed for an earlier one
# (`arg1` is the first), like `Infer[param]` in a function.
type Pair = Callable[Variant, Infer[arg1]]
type Chain = Callable[Variant, Infer[arg1], Infer[arg2]]

func join(a, b: Infer[a]) -> String:
	return "%s+%s" % [a, b]

func apply(callback: Callable[int, Infer[arg1]]) -> void:
	callback.call(1, 2)

func test():
	var pair: Pair = func(a, b): print(a, " ", b)
	pair.call(1, 2)
	pair.call("a", "b")

	var chain: Chain = func(a, b, c): print(a, b, c)
	chain.call(1, 2, 3)

	# A function with `b: Infer[a]` is a `Callable[Variant, Infer[arg1]]`.
	var joined := inferType(join)
	print(joined.call(1, 2))
	var lambda := inferType(func(a: int, b: Infer[a]): return a + b)
	print(lambda.call(3, 4))
	var assigned: Pair = join
	print(assigned.call("x", "y"))

	apply(func(a: int, b: int): print(a + b))
	apply(join)
	apply(func(a, b: Infer[a]): print(a, b))

	var bound := pair.bind_strict(5, 6)
	bound.call()

	# `Infer[source[key]]` and `Array[Infer[a]]` parameters of a lambda are typed at each `call()` too.
	var settings: Struct[{ volume: float, title: String }] = { volume = 1.0, title = "" }
	var set_setting := inferType(func(key: KeysOf[TypeOf[settings]], value: Infer[settings[key]]): print(key, " = ", value))
	set_setting.call("volume", 1)
	set_setting.call("title", "Menu")
	var collect := inferType(func(first, rest: Array[Infer[first]]): print(first, rest))
	collect.call(1, [2, 3])
