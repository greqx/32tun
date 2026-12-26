# Built with the MSYS2 mingw64 toolchain; absolute paths so make works from any shell.
CXX := C:/msys64/mingw64/bin/g++.exe
WINDRES := C:/msys64/mingw64/bin/windres.exe

# -municode selects wWinMain; -mwindows drops the console and links as a GUI app.
# Everything is linked statically (libgcc/libstdc++/winpthread) so the exe is standalone.
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -municode -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0601
LDFLAGS := -mwindows -municode -static -static-libgcc -static-libstdc++ -pthread
# winhttp: subscription fetch, wininet: system proxy refresh, advapi32: registry/token,
# ws2_32: TCP ping
LIBS := -lwinhttp -lwininet -lcomctl32 -lshell32 -ladvapi32 -lws2_32

BUILD ?= build
TARGET := $(BUILD)/32tun.exe
SRC := src/main.cpp src/ui.cpp src/subscription.cpp src/store.cpp src/core.cpp src/proxy.cpp src/ping.cpp \
       src/instance.cpp
# Objects live in obj/ so the build directory holds only the exe and core/
OBJ := $(patsubst src/%.cpp,$(BUILD)/obj/%.o,$(SRC))
RES := $(BUILD)/obj/app.res

all: $(TARGET)

$(BUILD)/obj/%.o: src/%.cpp src/subscription.h src/store.h src/core.h src/ui.h src/proxy.h src/ping.h src/instance.h | $(BUILD)
	mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(RES): res/app.rc res/app.manifest res/app.ico res/version.rc | $(BUILD)
	mkdir -p $(BUILD)/obj
	$(WINDRES) -I res $< -O coff -o $@

$(TARGET): $(OBJ) $(RES)
	$(CXX) $(OBJ) $(RES) -o $@ $(LDFLAGS) $(LIBS)
	@# ship the core next to the exe when it has been downloaded into core/
	@if [ -f core/sing-box.exe ]; then mkdir -p $(BUILD)/core && cp core/sing-box.exe $(BUILD)/core/; fi
	@if [ -f core/LICENSE ]; then cp core/LICENSE $(BUILD)/core/; fi

# Stripped binary with the core bundled, ready to copy to another machine.
release:
	$(MAKE) BUILD=build/release LDFLAGS="$(LDFLAGS) -s" all

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf build

.PHONY: all clean release
