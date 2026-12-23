SRC := src/cpu.c src/hw.c src/dos.c
build/breakfree-host: $(SRC) src/pc.h host/main.c
	mkdir -p build && gcc -O2 -g -Wall -Wno-misleading-indentation -fno-strict-aliasing -o $@ $(SRC) host/main.c
