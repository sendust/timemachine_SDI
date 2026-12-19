# tm-playout: links the static ffmpeg in /usr/local (same build as /usr/local/bin/ffmpeg),
# so apt upgrades of the distro libav* never change the playout.
SDK      ?= /home/sendust/SDK/Linux/include
PKG      := PKG_CONFIG_PATH=/usr/local/lib/pkgconfig PKG_CONFIG_LIBDIR=/usr/local/lib/pkgconfig pkg-config
AVLIBS   := libavformat libavcodec libswscale libavutil
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -Wno-unused-parameter -pthread -I/usr/local/include -I$(SDK)
LDLIBS   := $(shell $(PKG) --static --libs $(AVLIBS)) -ldl -pthread

SRC := src/main.cpp src/engine.cpp src/decoder.cpp src/segindex.cpp src/tail.cpp src/pgmshm.cpp
OBJ := $(SRC:src/%.cpp=build/%.o) build/DeckLinkAPIDispatch.o

all: build/tm-playout

build/%.o: src/%.cpp src/*.h | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build/DeckLinkAPIDispatch.o: $(SDK)/DeckLinkAPIDispatch.cpp | build
	$(CXX) $(CXXFLAGS) -w -c $< -o $@

build/tm-playout: $(OBJ)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJ) $(LDLIBS)

# live-edge reader check: tail decode vs normal decode of the same segments (needs a recording that
# is still being written):  make test && build/tail_check <root> 10
# build/tail_lag <root> [s]: how far the live edge trails the clock; build/index_check <root>: segment
# placement vs file time + calibration
test: build/tail_check build/tail_lag build/index_check build/seek_check

build/tail_check: test/tail_check.cpp build/decoder.o build/segindex.o build/tail.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)

build/tail_lag: test/tail_lag.cpp build/decoder.o build/segindex.o build/tail.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)

build/index_check: test/index_check.cpp build/segindex.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all clean test

# build/seek_check <root> [n]: seek decode == full decode, old vs new decode times
build/seek_check: test/seek_check.cpp build/decoder.o build/segindex.o
	$(CXX) $(CXXFLAGS) -DLEGACY='"legacy_decode.inc"' -Itest -o $@ $^ $(LDLIBS)
