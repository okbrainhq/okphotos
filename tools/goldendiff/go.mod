module okphotos/tools/goldendiff

go 1.22

require okphotos/core/tests v0.0.0

replace (
	okphotos/core/tests => ../../core/tests
	okphotos/tools/corpus => ../corpus
)
