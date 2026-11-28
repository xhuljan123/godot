# A left-out parameter with `Infer` nested in its type: its default value must fit the type from the other arguments.
type Messages = Struct[{
	TITLE: Struct[{}],
	GREETING: Struct[{ name: String }],
	COUNT: int,
}]

static func text(key: KeysOf[Messages], values: Infer[Messages[key]] = {}) -> String:
	return str(key, values)

static func with_extra(key: KeysOf[Messages], values: Infer[Messages[key]] = { other = 1 }) -> String:
	return str(key, values)

static func number(key: KeysOf[Messages], value: Infer[Messages[key]] = 3) -> String:
	return str(key, value)

func test():
	text("GREETING")
	with_extra("TITLE")
	number("TITLE")
