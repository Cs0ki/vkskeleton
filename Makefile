.PHONY: all verify clean

all:
	./build.sh

verify: all
	ldd -r build/vkskeleton.so

clean:
	rm -rf build src/shaders_spirv.h
