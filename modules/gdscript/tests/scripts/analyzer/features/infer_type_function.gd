# `inferType(function)`: the full signature of a lambda or function, as a typed callable.
func double(value: int) -> int:
	return value * 2

func test():
	# `Callable[int, float][int]`: `arg2` is typed from its default value, the return type from the `return` statements.
	var foo := inferType(func(arg1: int, arg2 = 1.0):
		if arg1 > 10:
			return arg1
		return arg1 + (1 if arg2 > 1.5 else 0)
	)
	var total: int = foo.call(2)
	print(total)
	print(foo.call(20, 2.5))

	var printer := inferType(func(text: String): print(text)) # `Callable[String]`: no return value.
	printer.call("no return value")

	var annotated := inferType(func(a: String) -> String: return a.to_upper())
	print(annotated.call("abc"))

	var doubled := inferType(double)
	print(doubled.call(4))

	var mixed := inferType(func(flag: bool): # `Callable[bool][Variant]`.
		if flag:
			return 1
		return "one"
	)
	print(mixed.call(false))

	# The signature is kept, so it can be passed where a typed callable is expected.
	var typed: Callable[int, float][int] = foo
	print(typed.call(1, 1.0))

	var player := inferType({ name: "Bob" })
	print(player.name)

	# An optional struct key or an optional chain is typed as its value when it isn't `null`.
	var hooks: Struct[{ on_hit?: Callable[int][int] }] = { on_hit = func(a: int) -> int: return a * 3 }
	var on_hit := inferType(hooks?.on_hit)
	print(on_hit.call(2))
	var by_id: Dictionary[int, Callable[int][int]] = { 1: func(a: int) -> int: return a + 1 }
	var by_id_hook := inferType(by_id?.[1])
	print(by_id_hook.call(2))
	var no_hooks: Struct[{ on_hit?: Callable[int][int] }] = {}
	print(inferType(no_hooks?.on_hit))
