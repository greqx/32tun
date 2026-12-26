# Built with the MSYS2 mingw64 toolchain; absolute paths so make works from any shell.
CXX := C:/msys64/mingw64/bin/g++.exe
WINDRES := C:/msys64/mingw64/bin/windres.exe

# -municode selects wWinMain; -mwindows drops the console and links as a GUI app.
# Everything is linked statically (libgcc/libstdc++/winpthread) so the exe is standalone.
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -municode -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0601
LDFLAGS := -mwindows -municode -static -static-libgcc -static-libstdc++ -pthread
# winhttp: subscription fetch, wininet: system proxy refresh, advapi32: registry/token
LIBS := -lwinhttp -lwininet -lcomctl32 -lshell32 -ladvapi32

BUILD := build
TARGET := $(BUILD)/32tun.exe
SRC := src/main.cpp src/ui.cpp src/subscription.cpp src/store.cpp src/core.cpp src/proxy.cpp
OBJ := $(patsubst src/%.cpp,$(BUILD)/%.o,$(SRC))
RES := $(BUILD)/app.res

all: $(TARGET)

$(BUILD)/%.o: src/%.cpp src/subscription.h src/store.h src/core.h src/ui.h src/proxy.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(RES): res/app.rc res/app.manifest | $(BUILD)
	$(WINDRES) -I res $< -O coff -o $@

$(TARGET): $(OBJ) $(RES)
	$(CXX) $(OBJ) $(RES) -o $@ $(LDFLAGS) $(LIBS)
	@# ship the core next to the exe when it has been downloaded into core/
	@if [ -f core/sing-box.exe ]; then mkdir -p $(BUILD)/core && cp core/sing-box.exe $(BUILD)/core/; fi

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)

.PHONY: all clean
