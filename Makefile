# make            build/libbarrow.dylib (or .so), what Python loads
# make test       C tests, then Python tests; add -j4 to run them side by side
# make test-long  the random tests with many more examples, some minutes
# make asan       the C tests under AddressSanitizer and UndefinedBehaviorSanitizer
# make asan-lib   build/asan/libbarrow, for Python tests: see tests/README.md
CC ?= cc
UNAME := $(shell uname -s)
EXT := $(if $(filter Darwin,$(UNAME)),dylib,so)
# -ffp-contract=off: the decimal codec checks that a value survives the round trip bit for bit.
BASE := -std=gnu11 -ffp-contract=off -fno-math-errno -fvisibility=default -fPIC -pthread -MMD -MP
# On x86, a tight loop can take 20% longer when a change of the code before it moves it to a worse address.
BASE += $(if $(filter x86_64,$(shell uname -m)),-falign-loops=32)
WARN := -Wall -Wextra -Wno-unused-parameter
CFLAGS ?= -O3 -g
ASAN := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer

# Vendored zstd: plain C, and its functions stay inside the library.
ZSTD := -w -fvisibility=hidden -DZSTD_DISABLE_ASM=1 -DZSTD_LEGACY_SUPPORT=0 -DZSTDLIB_VISIBLE= -DZSTDERRORLIB_VISIBLE=

SRC := $(wildcard src/*.c) $(wildcard src/kernels/*.c) $(wildcard src/zstd/*/*.c)
TESTS := $(wildcard tests/c/test_*.c)

LIB := build/libbarrow.$(EXT)
OBJ := $(SRC:%.c=build/o/%.o)
AOBJ := $(SRC:%.c=build/asan/o/%.o)

all: $(LIB)

$(LIB): $(OBJ)
	$(CC) -shared -pthread -o $@ $^ -lm
build/asan/libbarrow.$(EXT): $(AOBJ)
	$(CC) -shared -pthread -fsanitize=address,undefined -o $@ $^ -lm
asan-lib: build/asan/libbarrow.$(EXT) build/asan/tests/libhelper.$(EXT)

build/o/src/kernels/%.o: src/kernels/%.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(CFLAGS) -w -c -o $@ $<
build/o/src/zstd/%.o: src/zstd/%.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(CFLAGS) $(ZSTD) -c -o $@ $<
build/o/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(WARN) $(CFLAGS) -c -o $@ $<
build/asan/o/src/kernels/%.o: src/kernels/%.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(ASAN) -w -c -o $@ $<
build/asan/o/src/zstd/%.o: src/zstd/%.c
	@mkdir -p $(@D)
	$(CC) $(BASE) $(ASAN) $(ZSTD) -c -o $@ $<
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

# tests/c/helper.c for the Python tests, with its own copy of the library.
build/tests/libhelper.$(EXT): tests/c/helper.c $(OBJ)
	@mkdir -p $(@D)
	$(CC) $(BASE) $(WARN) $(CFLAGS) -Isrc -shared -o $@ $< $(OBJ) -lm
build/asan/tests/libhelper.$(EXT): tests/c/helper.c $(AOBJ)
	@mkdir -p $(@D)
	$(CC) $(BASE) $(WARN) $(ASAN) -Isrc -shared -o $@ $< $(AOBJ) -lm

# Every test program is a target of its own, so that `make -j4 test-c` runs them side by side.
CRUN := $(TESTS:tests/c/%.c=run/%)
ARUN := $(TESTS:tests/c/%.c=run-asan/%)
$(CRUN): run/%: build/tests/%
	@$< > build/tests/$*.log 2>&1 && echo "ok   $*" || { cat build/tests/$*.log; echo "FAIL $*"; exit 1; }
$(ARUN): run-asan/%: build/asan/tests/%
	@$< > build/asan/tests/$*.log 2>&1 && echo "ok   $* (asan)" || { cat build/asan/tests/$*.log; echo "FAIL $* (asan)"; exit 1; }
test-c: $(CRUN)
asan: $(ARUN)
test-py: $(LIB) build/tests/libhelper.$(EXT)
	.venv/bin/python -m pytest -q tests/py
test-long: $(LIB) build/tests/libhelper.$(EXT) $(TESTS:tests/c/%.c=build/tests/%)
	build/tests/test_num 2 20000
	build/tests/test_str 2000 2
	build/tests/test_exec all 400 2
	build/tests/test_file corrupt 200
	for seed in 1 2 3 4 5 6 7 8 9 10; do build/tests/test_scan all $$seed || exit 1; done
	.venv/bin/python -m pytest -q tests/py -m long
test: test-c test-py

clean:
	rm -rf build
.PHONY: all test test-c test-py test-long asan asan-lib clean $(CRUN) $(ARUN)
-include $(OBJ:.o=.d) $(AOBJ:.o=.d)
