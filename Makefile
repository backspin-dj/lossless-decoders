# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Thomas Geraghty

CC        ?= cc
AR        ?= ar
BUILD_DIR ?= build
FUZZ_ITERS ?= 500000

WARN_FLAGS := -std=c11 -Wall -Wextra -Wpedantic -Werror -fno-common
# Clang traps with `-fsanitize-trap=`; GCC only knows `-fsanitize-undefined-trap-on-error`. Override TRAP_FLAGS to force either.
TRAP_CHECKS := signed-integer-overflow,integer-divide-by-zero,shift
ifndef TRAP_FLAGS
TRAP_MODE   := $(shell echo 'int x;' | $(CC) -x c -c -o /dev/null -fsanitize=$(TRAP_CHECKS) -fsanitize-trap=$(TRAP_CHECKS) - >/dev/null 2>&1 && echo -fsanitize-trap=$(TRAP_CHECKS) || echo -fsanitize-undefined-trap-on-error)
TRAP_FLAGS  := -fsanitize=$(TRAP_CHECKS) $(TRAP_MODE)
endif
CFLAGS     ?= -O2
CPPFLAGS   += -Iinclude

LIB_SRCS := src/lossless_flac.c src/lossless_alac.c
LIB_OBJS := $(BUILD_DIR)/lossless_flac.o $(BUILD_DIR)/lossless_alac.o
LIB_A    := $(BUILD_DIR)/liblossless_decoders.a

TEST_BIN    := $(BUILD_DIR)/test_c_api
EXAMPLE_BIN := $(BUILD_DIR)/decode_lossless
FUZZ_FLAC   := $(BUILD_DIR)/fuzz_flac
FUZZ_ALAC   := $(BUILD_DIR)/fuzz_alac

FUZZ_FLAGS := -O2 -g -std=c11 -Wall -Wextra -Wpedantic -Werror -fno-common \
              -fsanitize=address,undefined -fno-omit-frame-pointer -DFUZZ_STANDALONE -Iinclude -Isrc -Itests/fixtures

.PHONY: all test example fuzz clean

all: $(LIB_A)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/lossless_flac.o: src/lossless_flac.c include/lossless_flac.h src/lossless_platform.h | $(BUILD_DIR)
	$(CC) $(WARN_FLAGS) $(TRAP_FLAGS) $(CFLAGS) $(CPPFLAGS) -Isrc -c $< -o $@

$(BUILD_DIR)/lossless_alac.o: src/lossless_alac.c include/lossless_alac.h src/lossless_platform.h | $(BUILD_DIR)
	$(CC) $(WARN_FLAGS) $(TRAP_FLAGS) $(CFLAGS) $(CPPFLAGS) -Isrc -c $< -o $@

$(LIB_A): $(LIB_OBJS)
	$(AR) rcs $@ $^

$(TEST_BIN): tests/c/test_c_api.c tests/fixtures/test_vectors.h $(LIB_A) | $(BUILD_DIR)
	$(CC) $(WARN_FLAGS) $(CFLAGS) $(CPPFLAGS) -Itests/fixtures tests/c/test_c_api.c $(LIB_A) -o $@

test: $(TEST_BIN) $(EXAMPLE_BIN)
	$(TEST_BIN)
	$(EXAMPLE_BIN)

$(EXAMPLE_BIN): examples/decode_lossless.c $(LIB_A) | $(BUILD_DIR)
	$(CC) $(WARN_FLAGS) $(CFLAGS) $(CPPFLAGS) examples/decode_lossless.c $(LIB_A) -o $@

example: $(EXAMPLE_BIN)
	$(EXAMPLE_BIN)

$(FUZZ_FLAC): tests/fuzz/fuzz_flac.c tests/fuzz/fuzz_common.h src/lossless_flac.c include/lossless_flac.h src/lossless_platform.h tests/fixtures/test_vectors.h | $(BUILD_DIR)
	$(CC) $(FUZZ_FLAGS) tests/fuzz/fuzz_flac.c src/lossless_flac.c -o $@

$(FUZZ_ALAC): tests/fuzz/fuzz_alac.c tests/fuzz/fuzz_common.h src/lossless_alac.c include/lossless_alac.h src/lossless_platform.h tests/fixtures/test_vectors.h | $(BUILD_DIR)
	$(CC) $(FUZZ_FLAGS) tests/fuzz/fuzz_alac.c src/lossless_alac.c -o $@

fuzz: $(FUZZ_FLAC) $(FUZZ_ALAC)
	$(FUZZ_FLAC) $(FUZZ_ITERS)
	$(FUZZ_ALAC) $(FUZZ_ITERS)

clean:
	rm -rf $(BUILD_DIR)
