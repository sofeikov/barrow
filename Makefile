# make            build/libbarrow.dylib (or .so), what Python loads
# make test       C tests, then Python tests
# make asan       the C tests under AddressSanitizer and UndefinedBehaviorSanitizer
# make asan-lib   build/asan/libbarrow, for Python tests: see tests/README.md
CC ?= cc
UNAME := $(shell uname -s)
EXT := $(if $(filter Darwin,$(UNAME)),dylib,so)
# -ffp-contract=off: the decimal codec checks that a value survives the round trip bit for bit.
BASE := -std=gnu11 -ffp-contract=off -fno-math-errno -fvisibility=default -fPIC -pthread -MMD -MP
WARN := -Wall -Wextra -Wno-unused-parameter
CFLAGS ?= -O3 -g
ASAN := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer

SRC := $(wildcard src/*.c) $(wildcard src/kernels/*.c)
TESTS := $(wildcard tests/c/test_*.c)

LIB := build/libbarrow.$(EXT)
OBJ := $(SRC:%.c=build/o/%.o)
AOBJ := $(SRC:%.c=build/asan/o/%.o)

all: $(LIB)

$(LIB): $(OBJ)
	$(CC) -shared -pthread -o $@ $^ -lm
build/asan/libbarrow.$(EXT): $(AOBJ)
	$(CC) -shared -pthread -fsanitize=address,undefined -o $@ $^ -lm
asan-lib: build/asan/libbarrow.$(EXT)

build/o/src/kernels/%.o: src/kernels/%.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(CFLAGS) -w -c -o $@ $<
build/o/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(WARN) $(CFLAGS) -c -o $@ $<
build/asan/o/src/kernels/%.o: src/kernels/%.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(ASAN) -w -c -o $@ $<
build/asan/o/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(WARN) $(ASAN) -c -o $@ $<

# A C test is one file with a main(). It is linked with every object of the library.
build/tests/%: tests/c/%.c $(OBJ)
	@mkdir -p $(@D)
	$(CC) $(BASE) $(WARN) $(CFLAGS) -Isrc -o $@ $< $(OBJ) -lm
build/asan/tests/%: tests/c/%.c $(AOBJ)
	@mkdir -p $(@D)
	$(CC) $(BASE) $(WARN) $(ASAN) -Isrc -o $@ $< $(AOBJ) -lm

test-c: $(TESTS:tests/c/%.c=build/tests/%)
	@for t in $^; do echo "== $$t"; $$t || exit 1; done
asan: $(TESTS:tests/c/%.c=build/asan/tests/%)
	@for t in $^; do echo "== $$t"; $$t || exit 1; done
test-py: $(LIB)
	.venv/bin/python -m pytest -q tests/py
test: test-c test-py

clean:
	rm -rf build
.PHONY: all test test-c test-py asan asan-lib clean
-include $(OBJ:.o=.d) $(AOBJ:.o=.d)
