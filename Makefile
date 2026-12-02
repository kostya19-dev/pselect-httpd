CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2
LDFLAGS ?=

SRC := src/main.c src/worker.c src/http.c src/log.c
OBJ := $(SRC:src/%.c=build/%.o)
HDR := $(wildcard src/*.h)
BIN := httpd

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

build/%.o: src/%.c $(HDR) | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

test: $(BIN)
	bash tests/functional.sh

asan:
	rm -rf build $(BIN)
	$(MAKE) CC="$(CC) -fsanitize=address,undefined -fno-omit-frame-pointer" $(BIN)

bench/loadgen: bench/loadgen.c
	$(CC) $(CFLAGS) -pthread -o $@ $<

bench: $(BIN) bench/loadgen
	bash bench/run_bench.sh

clean:
	rm -rf build $(BIN) bench/loadgen

.PHONY: all test asan bench clean
