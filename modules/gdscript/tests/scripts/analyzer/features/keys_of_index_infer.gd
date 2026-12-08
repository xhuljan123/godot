# Indexing a struct with a `KeysOf` key whose keys are all required and of the same type gives that type,
# like a constant key, so `:=` can infer it.
type Point = Struct[{ x: float, y: float }]

static var scenes := inferType({ first = "a.tscn", second = "b.tscn" })

func test():
	var point: Point = { x = 1.5, y = 2.0 }
	var axis: KeysOf[Point] = "y"
	var value := point[axis]
	print(type_string(typeof(value)), " ", value)

	var scene_name: KeysOf[scenes] = "second"
	var path := scenes[scene_name]
	print(type_string(typeof(path)), " ", path)
