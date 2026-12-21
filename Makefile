# Native core: builds build/libatto_actor.{a,so|dylib} and runs the C/C++ conformance tests.
# Language bindings live under langs/<lang>; `make test-langs` runs every binding whose
# toolchain is installed and reports the rest as SKIPPED.

CC      ?= cc
CXX     ?= c++
CFLAGS  ?= -O2 -g
WARN     = -std=c11 -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden -fPIC
BUILD   := build
UNAME   := $(shell uname -s)

ifeq ($(UNAME),Darwin)
  SHLIB := $(BUILD)/libatto_actor.dylib
  SHFLAGS = -dynamiclib -install_name @rpath/libatto_actor.dylib
else
  SHLIB := $(BUILD)/libatto_actor.so
  SHFLAGS = -shared -Wl,-soname,libatto_actor.so
  LDLIBS += -lpthread
endif
STLIB := $(BUILD)/libatto_actor.a

.PHONY: all test test-asan test-langs clean
all: $(SHLIB) $(STLIB)

$(BUILD)/actor.o: src/actor.c src/include/atto/actor.h | $(BUILD)
	$(CC) $(WARN) $(CFLAGS) -Isrc/include -c $< -o $@

$(SHLIB): $(BUILD)/actor.o
	$(CC) $(SHFLAGS) $^ -o $@ $(LDLIBS)

$(STLIB): $(BUILD)/actor.o
	ar rcs $@ $^

$(BUILD):
	mkdir -p $@

$(BUILD)/test_core: src/tests/test_core.c src/actor.c src/include/atto/actor.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror $(CFLAGS) -Isrc/include src/tests/test_core.c src/actor.c -o $@ -lpthread

$(BUILD)/test_cpp: src/tests/test_cpp.cpp src/include/atto/actor.hpp $(STLIB)
	$(CXX) -std=c++17 -Wall -Wextra -Werror $(CFLAGS) -Isrc/include $< $(STLIB) -o $@ -lpthread

test: all $(BUILD)/test_core $(BUILD)/test_cpp
	$(BUILD)/test_core
	$(BUILD)/test_cpp

# Address + UB sanitizers over the same conformance suite.
test-asan: | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
	  -Isrc/include src/tests/test_core.c src/actor.c -o $(BUILD)/test_core_asan -lpthread
	$(BUILD)/test_core_asan

test-langs: all
	./scripts/test-langs.sh

clean:
	rm -rf $(BUILD)
