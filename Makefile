.PHONY: all windows verify verify-windows clean

all:
	./build.sh

windows:
	./build-windows.sh

verify: all
	ldd -r build/vkskeleton.so

verify-windows: windows
	i686-w64-mingw32-objdump -p build/vkskeleton.dll | grep -i CreateInterface

clean:
	rm -rf build src/shaders_spirv.h
