# invar — property-based testing for C
#
# Layout:
#   src/       sources
#   include/   headers
#   example/   example specifications
#   build/     object files and dependency files (mirrors the source tree)
#   bin/       linked executables
#
# Targets:
#   make                  normal build        -> build/, bin/
#   make san              ASan + UBSan build  -> build/san/, bin/san/
#   make run-<name>       build and run the example by name
#   make run-san-<name>   build and run the example by name under sanitizers
#   make run-all          build and run all examples
#   make check-<name>     build and run example by name without ignoring exit code
#   make test-<name>      build and run unit test by name
#   make test             build and run all unit tests
#   make cli              build and run end-to-end cli tests
#   make ci               build and run check-bst, test, and cli under sanitizers
#   make clean            remove build/ and bin/

CC       ?= cc
CSTD     := -std=gnu23
WARN     := -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Werror=format
CFLAGS   ?= -O2 -g
override CPPFLAGS += -Iinclude -MMD -MP
LDFLAGS  ?=
LDLIBS   ?=

# SAN=1 switches every output into its own subdirectory, so sanitized and
# plain objects never get mixed up and you never need a clean between them.
#
# By default a sanitizer report ends the process with exit(1), which invar
# would show as "exited early with code 1". abort_on_error makes it raise
# SIGABRT instead, so the failure is reported as a signal like any other crash.
# The full sanitizer report still goes to stderr.
ifeq ($(SAN),1)
  SAN_FLAGS := -fsanitize=address,undefined -fno-sanitize-recover=all \
               -fno-omit-frame-pointer
  SAN_ENV   := ASAN_OPTIONS=abort_on_error=1 \
               UBSAN_OPTIONS=abort_on_error=1:print_stacktrace=1
  BUILD     := build/san
  BIN       := bin/san
  CFLAGS    := -O1 -g $(SAN_FLAGS)
  LDFLAGS   += $(SAN_FLAGS)
else
  SAN_ENV   :=
  BUILD     := build
  BIN       := bin
endif

LIB_SRC     := src/invar.c
LIB_OBJ     := $(LIB_SRC:%.c=$(BUILD)/%.o)

EXAMPLE_SRC := $(wildcard example/*.c)
EXAMPLES    := $(EXAMPLE_SRC:example/%.c=$(BIN)/%)

TEST_SRC    := $(wildcard test/*.c)
TESTS	    := $(TEST_SRC:test/%.c=$(BIN)/test/%)

all: $(EXAMPLES)

# One rule for every object: build/X.o comes from X.c, so the build tree
# mirrors the source tree (build/src/invar.o, build/example/failures.o).
$(BUILD)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CSTD) $(WARN) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(EXAMPLES): $(BIN)/%: $(BUILD)/example/%.o $(LIB_OBJ) | $(BIN)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/test/%.o: CPPFLAGS += -Isrc

$(TESTS): $(BIN)/test/%: $(BUILD)/test/%.o | $(BIN)/test
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BIN) $(BIN)/test:
	mkdir -p $@

# Re-invoke make with SAN=1 so the variable applies to the whole build.
san:
	$(MAKE) SAN=1 all

run-%: $(BIN)/%
	- $(SAN_ENV) ./$<

run-san-%:
	$(MAKE) SAN=1 run-$*

run-all: $(EXAMPLES:$(BIN)/%=run-%)

check-%: $(BIN)/%
	$(SAN_ENV) ./$<

test-%: $(BIN)/test/%
	$(SAN_ENV) ./$<

test: $(TESTS:$(BIN)/test/%=test-%)

cli: $(BIN)/failures $(BIN)/bst
	$(SAN_ENV) ./test/cli.sh $(BIN)

ci:
	$(MAKE) SAN=1 check-bst test cli

clean:
	rm -rf build bin

-include $(wildcard $(BUILD)/src/*.d $(BUILD)/example/*.d $(BUILD)/test/*.d)

.PHONY: all san clean run-all ci test cli
