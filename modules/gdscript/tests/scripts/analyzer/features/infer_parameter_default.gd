# A left-out parameter with `Infer` nested in its type can be left out where its default value fits the type from the other arguments.
type Messages = Struct[{
	TITLE: Struct[{}],
	GREETING: Struct[{ name: String }],
	OPTIONAL: Struct[{ name?: String }],
	COUNT: int,
}]

static func text(key: KeysOf[Messages], values: Infer[Messages[key]] = {}) -> String:
	return str(key, " ", values)

static func number(key: KeysOf[Messages], value: Infer[Messages[key]] = 3) -> String:
	return str(key, " ", value)

func test():
	print(text("TITLE"))
	print(text("OPTIONAL"))
	print(text("GREETING", { name = "Ada" }))
	print(number("COUNT"))
	var key: String = "GREETING"
	print(text(key)) # Not a constant key: the type isn't known, so nothing to check.
