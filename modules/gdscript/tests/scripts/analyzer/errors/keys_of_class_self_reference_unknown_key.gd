class State:
	type Keys = KeysOf[State]

	var flags: Record[Keys, bool] = {}
	var score := 0

func test():
	var state := State.new()
	state.flags = { nope = true }
