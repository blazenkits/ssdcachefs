CXX      ?= g++
CXXFLAGS ?= -O2 -g -Wall -Wextra
CXXFLAGS += -std=c++20 $(shell pkg-config --cflags fuse3)
LDLIBS   += $(shell pkg-config --libs fuse3)

PREFIX ?= /usr/local

build/ssdcachefs: src/ssdcachefs.cc
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

test: build/ssdcachefs
	tests/run_tests.sh

install: build/ssdcachefs
	install -Dm755 build/ssdcachefs $(DESTDIR)$(PREFIX)/bin/ssdcachefs

clean:
	rm -rf build

.PHONY: test install clean
