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
  LDLIBS += -lpthread -ldl
endif
STLIB := $(BUILD)/libatto_actor.a

.PHONY: all images test test-asan test-tsan test-langs clean
all: $(SHLIB) $(STLIB)

$(BUILD)/actor.o: src/actor.c src/include/atto/actor.h | $(BUILD)
	$(CC) $(WARN) $(CFLAGS) -Isrc/include -c $< -o $@

$(BUILD)/native_image.o: src/native_image.c src/include/atto/native_image.h src/include/atto/actor.h | $(BUILD)
	$(CC) $(WARN) $(CFLAGS) -Isrc/include -c $< -o $@

$(SHLIB): $(BUILD)/actor.o $(BUILD)/native_image.o
	$(CC) $(SHFLAGS) $^ -o $@ $(LDLIBS)

$(STLIB): $(BUILD)/actor.o $(BUILD)/native_image.o
	ar rcs $@ $^

$(BUILD):
	mkdir -p $@

$(BUILD)/test_core: src/tests/test_core.c src/actor.c src/include/atto/actor.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror $(CFLAGS) -DNOW_MS=test_now_ms -Isrc/include src/tests/test_core.c src/actor.c -o $@ -lpthread

$(BUILD)/test_cpp: src/tests/test_cpp.cpp src/include/atto/actor.hpp $(STLIB)
	$(CXX) -std=c++17 -Wall -Wextra -Werror $(CFLAGS) -Isrc/include $< $(STLIB) -o $@ -lpthread

# Native actor images: hand-written ones that also misbehave. See
# scripts/test-native-images.sh for images from the real compilers.
IMAGES := $(BUILD)/images
IMAGE_VARIANTS := v1=1 doubles=2 adds_field=3 renames=4 converts=5 rescales=6 frozen=7 says_replies=8 says_silent=9 \
  replies_converts=10 replies_same_state=11 \
  bad_magic=20 bad_version=21 bad_flags=22 extra_slots=23 text_mail=24 bad_blocks=25 \
  short_traits=26 bad_traits=27
IMAGE_CC = $(CC) -std=c11 -Wall -Wextra -Werror -fPIC -shared -Isrc/include
ifeq ($(UNAME),Darwin)
  ALLOW_UNDEFINED = -undefined dynamic_lookup
else
  KEEP_UNUSED = -Wl,--no-as-needed
endif

images: $(IMAGES)/.built

$(IMAGES)/.built: src/tests/native_image_fixture.c src/tests/native_image_foreign.c src/native_image_stub.c src/include/atto/native_image.h src/tests/adds_field.manifest $(wildcard src/tests/*.attoabi) Makefile
	rm -rf $(IMAGES) && mkdir -p $(IMAGES)
	for v in $(IMAGE_VARIANTS); do \
	  $(IMAGE_CC) -DIMAGE=$${v#*=} src/tests/native_image_fixture.c src/native_image_stub.c \
	    -o $(IMAGES)/$${v%=*}.image || exit 1; done
	$(IMAGE_CC) $(ALLOW_UNDEFINED) -DIMAGE=1 src/tests/native_image_fixture.c -o $(IMAGES)/unstubbed.image
	$(IMAGE_CC) src/tests/native_image_foreign.c -o "$(CURDIR)/$(IMAGES)/foreign.lib"
	$(IMAGE_CC) $(KEEP_UNUSED) -DIMAGE=1 src/tests/native_image_fixture.c src/native_image_stub.c \
	  "$(CURDIR)/$(IMAGES)/foreign.lib" -o $(IMAGES)/links_foreign.image
	(shasum -a 256 $(IMAGES)/v1.image || sha256sum $(IMAGES)/v1.image) 2>/dev/null | cut -d' ' -f1 > $(IMAGES)/v1.sha256
	cp src/tests/adds_field.manifest src/tests/*.attoabi $(IMAGES)/
	touch $@

$(BUILD)/test_native_image: src/tests/test_native_image.c $(STLIB)
	$(CC) -std=c11 -Wall -Wextra -Werror $(CFLAGS) -Isrc/include $< $(STLIB) -o $@ $(LDLIBS) -lpthread

$(BUILD)/test_two_image_hosts: src/tests/test_two_image_hosts.c src/include/atto/native_image.h | $(BUILD)
	$(CC) -std=gnu11 -Wall -Wextra -Werror $(CFLAGS) -Isrc/include $< -o $@ $(LDLIBS)

test: all $(BUILD)/test_core $(BUILD)/test_cpp $(BUILD)/test_native_image $(BUILD)/test_two_image_hosts $(IMAGES)/.built
	$(BUILD)/test_core
	$(BUILD)/test_cpp
	$(BUILD)/test_native_image $(IMAGES)
	cp $(SHLIB) $(BUILD)/second-host.lib
	$(BUILD)/test_two_image_hosts $(SHLIB) $(BUILD)/second-host.lib $(IMAGES)/v1.image

# Address + UB sanitizers over the same conformance suite.
test-asan: $(IMAGES)/.built
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
	  -DNOW_MS=test_now_ms -Isrc/include src/tests/test_core.c src/actor.c -o $(BUILD)/test_core_asan -lpthread
	$(BUILD)/test_core_asan
	for slots in 4096u 4u; do \
	  $(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -DREUSE_THRESHOLD=$$slots -DNOW_MS=test_now_ms \
	    -Isrc/include src/tests/test_upgrade_random.c src/actor.c -o $(BUILD)/test_upgrade_random_$$slots -lpthread && \
	  $(BUILD)/test_upgrade_random_$$slots 0 1000 || exit 1; done
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
	  -Isrc/include src/tests/test_native_image.c src/native_image.c src/actor.c -o $(BUILD)/test_native_image_asan $(LDLIBS) -lpthread
	$(BUILD)/test_native_image_asan $(IMAGES)

# Upgrading actors and publishing new images while several threads pump turns.
test-tsan: $(IMAGES)/.built
	for slots in 4096u 4u; do \
	  $(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=thread -DREUSE_THRESHOLD=$$slots \
	    -Isrc/include src/tests/test_upgrade_threads.c src/actor.c -o $(BUILD)/test_upgrade_threads_$$slots -lpthread && \
	  $(BUILD)/test_upgrade_threads_$$slots 3 || exit 1; done
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=thread \
	  -Isrc/include src/tests/test_native_image.c src/native_image.c src/actor.c -o $(BUILD)/test_native_image_tsan $(LDLIBS) -lpthread
	$(BUILD)/test_native_image_tsan $(IMAGES)

test-langs: all
	./scripts/test-langs.sh

clean:
	rm -rf $(BUILD)
