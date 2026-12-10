# `KeysOf[MyClass]` only needs the names of the class's variables, so a variable of the class can use the keys in its own
# type, directly or through a type alias, without a cyclic reference.
class State:
	type Keys = KeysOf[State]

	var flags: Record[Keys, bool] = {}
	var direct: Record[KeysOf[State], int] = {}
	var score := 0

func test():
	var state := State.new()
	state.flags = { score = true, flags = false }
	state.direct = { direct = 1, score = 2 }
	print(state.flags)
	print(state.direct)
	var key: State.Keys = "score"
	print(key)
