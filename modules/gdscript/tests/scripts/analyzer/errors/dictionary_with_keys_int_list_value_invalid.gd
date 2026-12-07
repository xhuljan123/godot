# A string that is not one of the `List` values is still rejected for an int key.
enum Effect { TRAP, GIFT }

var labels: DictionaryWithKeys[ValuesOf[Effect], List["trap", "gift"]] = {
	Effect.TRAP: "trap",
	Effect.GIFT: "box",
}

func test():
	print(labels)
