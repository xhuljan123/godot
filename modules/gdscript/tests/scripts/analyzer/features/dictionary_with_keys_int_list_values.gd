# `DictionaryWithKeys` with int keys (enum values) whose values are `List`/`KeysOf`
# strings: string literals are accepted as values when they are in the list.
enum Effect { TRAP, GIFT }
type Names = Struct[{ TRAP_NAME: Struct[{}], GIFT_NAME: Struct[{}] }]

const KEYS: DictionaryWithKeys[ValuesOf[Effect], KeysOf[Names]] = {
	Effect.TRAP: "TRAP_NAME",
	Effect.GIFT: "GIFT_NAME",
}
var labels: DictionaryWithKeys[ValuesOf[Effect], List["trap", "gift"]] = {
	Effect.TRAP: "trap",
	Effect.GIFT: "gift",
}

func test():
	print(KEYS[Effect.TRAP])
	print(KEYS[Effect.GIFT])
	print(labels[Effect.GIFT])
