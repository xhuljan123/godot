# `...rest: Array[Infer[param]]`: every extra argument is checked against the type of the argument passed for `param`.
enum Bar { KEY_1, KEY_2 }

func first_defined(value: Variant, ...others: Array[Infer[value]]) -> Infer[value]:
	if value:
		return value
	for other in others:
		if other:
			return other
	return value

func count(value: Variant, ...others: Array[Infer[value]]) -> int:
	return others.size()

func test():
	print(first_defined(0, 0, 3))
	print(first_defined("", "a", "b"))
	print(first_defined(0.0, 1)) # A constant int is converted to float, like for a float parameter.
	print(count(1))
	print(count(Bar.KEY_1, Bar.KEY_2, Bar.KEY_1))
	print(count([1], [2, 3], []))
	var untyped: Variant = "anything"
	print(count(untyped, 1, "two")) # The type of `value` isn't known: anything goes.
	var others: Array = [1, 2]
	print(count(1, others.size()))
