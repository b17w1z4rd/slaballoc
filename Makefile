CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wpedantic -fPIC -fvisibility=hidden -D_GNU_SOURCE
BUILD    = build

all: $(BUILD)/libslaballoc.so

$(BUILD)/libslaballoc.so: src/slaballoc.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -shared -o $@ $< -pthread

$(BUILD)/test_alloc: tests/test_alloc.c $(BUILD)/libslaballoc.so
	$(CC) -O1 -g -std=c11 -Wall -D_GNU_SOURCE -o $@ $< -L$(BUILD) -lslaballoc -Wl,-rpath,'$$ORIGIN' -pthread

$(BUILD)/bench: bench/bench.c
	@mkdir -p $(BUILD)
	$(CC) -O2 -std=c11 -D_GNU_SOURCE -o $@ $< -pthread

test: $(BUILD)/test_alloc
	./$(BUILD)/test_alloc
	./tests/preload.sh $(BUILD)/libslaballoc.so

bench: $(BUILD)/bench $(BUILD)/libslaballoc.so
	@echo "--- glibc malloc"; ./$(BUILD)/bench
	@echo "--- slaballoc";    LD_PRELOAD=./$(BUILD)/libslaballoc.so ./$(BUILD)/bench

clean:
	rm -rf $(BUILD)

.PHONY: all test bench clean
