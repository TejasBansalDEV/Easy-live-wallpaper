# Cross-compile on Linux:  make            (needs mingw-w64)
# On Windows with MSYS2:   make CC32= CC64=gcc WINDRES64=windres win64
CC32 ?= i686-w64-mingw32-gcc
CC64 ?= x86_64-w64-mingw32-gcc
WINDRES32 ?= i686-w64-mingw32-windres
WINDRES64 ?= x86_64-w64-mingw32-windres

SRC  = src/main.c src/player.c src/watch.c src/convert.c src/codec.c src/demo.c
HDR  = src/app.h src/codec.h
CFLAGS = -O2 -ftree-vectorize -Wall -Wextra -Werror -D_WIN32_WINNT=0x0601 \
         -DPSAPI_VERSION=2 -municode -mwindows -ffunction-sections -fdata-sections
LDFLAGS = -s -static-libgcc -Wl,--gc-sections,--dynamicbase,--nxcompat
LIBS = -ldwmapi -lwtsapi32 -lole32 -luuid

all: win32 win64
win32: build/EasyLiveWallpaper-32bit.exe
win64: build/EasyLiveWallpaper-64bit.exe

build/EasyLiveWallpaper-32bit.exe: $(SRC) $(HDR) res/app.rc res/app.manifest res/app.ico
	@mkdir -p build
	$(WINDRES32) -Ires res/app.rc build/res32.o
	$(CC32) $(CFLAGS) -msse2 $(SRC) build/res32.o -o $@ $(LDFLAGS) $(LIBS)

build/EasyLiveWallpaper-64bit.exe: $(SRC) $(HDR) res/app.rc res/app.manifest res/app.ico
	@mkdir -p build
	$(WINDRES64) -Ires res/app.rc build/res64.o
	$(CC64) $(CFLAGS) $(SRC) build/res64.o -o $@ $(LDFLAGS) $(LIBS)

test:
	@mkdir -p build
	cc -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover src/codec.c tests/codec_test.c -lm -o build/codec_test
	./build/codec_test

clean:
	rm -rf build
.PHONY: all win32 win64 test clean
