func count(value: Variant, ...others: Array[Infer[value]]) -> int:
	return others.size()

func itself(value: Variant, ...others: Array[Infer[others]]) -> void:
	print(value, others)

func unknown(value: Variant, ...others: Array[Infer[missing]]) -> void:
	print(value, others)

func test():
	count(1, 2, "three")
	count("a", "b", 3)
	count([1], ["x"])
