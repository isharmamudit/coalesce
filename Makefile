# coalesce - build, test, fuzz and benchmark.
#
#   make test         unit tests
#   make fuzz         randomised operations with the heap checked throughout
#   make sanitize     both of the above under ASan and UBSan
#   make mutants      build the fuzzer with each injected bug and confirm it fails
#   make bench        compare against the system allocator

CC      ?= cc
OPT     ?= -O2
WARN     = -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wmissing-prototypes
DEFS     = -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE
CFLAGS  += $(OPT) -g $(WARN) $(DEFS) -Iinclude -Isrc
SAN      = -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all

SRC      = src/coalesce.c src/check.c
BUILD    = build

.PHONY: all test fuzz sanitize mutants bench clean

all: $(BUILD)/test $(BUILD)/fuzz $(BUILD)/bench

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/test: tests/test.c $(SRC) src/internal.h include/coalesce.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test.c $(SRC)

$(BUILD)/fuzz: tests/fuzz.c $(SRC) src/internal.h include/coalesce.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/fuzz.c $(SRC)

$(BUILD)/bench: bench/bench.c $(SRC) src/internal.h include/coalesce.h | $(BUILD)
	$(CC) $(CFLAGS) -O2 -o $@ bench/bench.c $(SRC) -lm

test: $(BUILD)/test
	./$(BUILD)/test

fuzz: $(BUILD)/fuzz
	./$(BUILD)/fuzz --seeds 200 --ops 20000

sanitize: | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -O1 -o $(BUILD)/test-san tests/test.c $(SRC)
	$(CC) $(CFLAGS) $(SAN) -O1 -o $(BUILD)/fuzz-san tests/fuzz.c $(SRC)
	./$(BUILD)/test-san
	./$(BUILD)/fuzz-san --seeds 40 --ops 20000

mutants: | $(BUILD)
	python3 tools/mutants.py

bench: $(BUILD)/bench
	python3 tools/bench.py

clean:
	rm -rf $(BUILD)
