# MiniSSD — build and test.
#
#   make            build everything
#   make test       build and run the test suite
#   make asan       run the tests under AddressSanitizer + UBSan
#   make clean      delete build output
#
# Warnings are errors on purpose. Firmware bugs are usually the warnings
# somebody decided to ignore.

CC      ?= cc
CSTD     = -std=c11
WARN     = -Wall -Wextra -Werror -Wshadow -Wconversion -Wpointer-arith \
           -Wstrict-prototypes -Wwrite-strings
OPT     ?= -O2 -g
INC      = -Iinclude -Itests
CFLAGS   = $(CSTD) $(WARN) $(OPT) $(INC)
LDLIBS   = -lm

BUILD    = build
SRC      = $(wildcard src/*.c)
OBJ      = $(patsubst src/%.c,$(BUILD)/%.o,$(SRC))

TEST_SRC = $(wildcard tests/test_*.c)
TEST_BIN = $(patsubst tests/%.c,$(BUILD)/%,$(TEST_SRC))

TOOL_SRC = $(wildcard tools/*.c)
TOOL_BIN = $(patsubst tools/%.c,$(BUILD)/%,$(TOOL_SRC))

.PHONY: all test demo asan clean
.DEFAULT_GOAL := all

all: $(TEST_BIN) $(TOOL_BIN)

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/test_%: tests/test_%.c $(OBJ) | $(BUILD)
	$(CC) $(CFLAGS) $< $(OBJ) -o $@ $(LDLIBS)

$(BUILD)/%: tools/%.c $(OBJ) | $(BUILD)
	$(CC) $(CFLAGS) $< $(OBJ) -o $@ $(LDLIBS)

test: $(TEST_BIN)
	@for t in $(TEST_BIN); do \
		echo "==> $$t"; \
		$$t || exit 1; \
	done

# Run the measurement programs.
demo: $(TOOL_BIN)
	@for t in $(TOOL_BIN); do echo; $$t || exit 1; done

# Sanitizers catch the bugs that -Werror cannot: out-of-bounds access,
# use-after-free, leaks, signed overflow. Slow, so not the default.
asan:
	@$(MAKE) --no-print-directory clean
	@$(MAKE) --no-print-directory test \
		OPT="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
		     -fno-sanitize-recover=all"

clean:
	@rm -rf $(BUILD)
