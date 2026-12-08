# An optional key without a default can be missing (`null`): the value of a `KeysOf` index that may be one is not inferred.
type Size = Struct[{ width: float, height?: float }]

func test():
	var size: Size = { width = 1.0 }
	var side: KeysOf[Size] = "width"
	var value := size[side]
	print(value)
