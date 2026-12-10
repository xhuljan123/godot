# `Object.set()` converts containers that lost their types (like a resource loaded from the binary format, or a dictionary
# received through an RPC) to the variable's types, also in the keys of a struct.
class Item:
	var id := 0

class Holder:
	var numbers: Array[int] = []
	var names: Dictionary[int, String] = {}
	var items: Dictionary[int, Item] = {}
	var state: Struct[{ order: Array[int], by_id: Dictionary[int, Item], nested: Struct[{ flags: Dictionary[String, bool] }] }] = {
		order = [],
		by_id = {},
		nested = { flags = {} },
	}

func test():
	var holder := Holder.new()
	var item := Item.new()
	item.id = 7

	holder.set("numbers", [1, 2])
	print(holder.numbers, " ", holder.numbers.is_typed())
	holder.set("names", { 1: "a" })
	print(holder.names, " ", holder.names.is_typed())
	holder.set("items", { 7: item })
	print(holder.items[7].id, " ", holder.items.get_typed_value_script() == Item)

	holder.set("state", { order = [3, 1], by_id = { 7: item }, nested = { flags = { on = true } } })
	print(holder.state.order, " ", holder.state.order.is_typed())
	print(holder.state.by_id[7].id, " ", holder.state.by_id.get_typed_value_script() == Item)
	print(holder.state.nested.flags, " ", holder.state.nested.flags.is_typed())

	# A value that can't be converted is still rejected, and the variable keeps its value.
	holder.set("numbers", ["x"])
	print(holder.numbers)
	holder.set("state", { order = ["x"], by_id = {}, nested = { flags = {} } })
	print(holder.state.order)
