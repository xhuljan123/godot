const Item = preload("external_parser_struct_key_item.notest.gd")

var status: Struct[{
	connected: Dictionary[int, Item],
}] = { connected = {} }

func add_item(id: int) -> void:
	status.connected[id] = Item.new()
