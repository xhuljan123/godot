# A class used only inside a struct key type of another script (here `Item` in `State.status`) can be read
# through that key, without this script depending on the class itself.
const State = preload("external_parser_struct_key_state.notest.gd")

func test():
	var state := State.new()
	state.add_item(1)
	print(state.status.connected[1].label)
