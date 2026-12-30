CC ?= clang
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Iinclude
SAN_FLAGS ?= -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude
SRCS := src/main.c src/cfg.c
TARGET := build/c-agent-sandboxd
TEST_BIN := build/test_cfg

.PHONY: all test clean

all: $(TARGET)

build:
	mkdir -p build

$(TARGET): $(SRCS) include/c_agent_sandboxd.h | build
	$(CC) $(CFLAGS) $(SRCS) -o $@

$(TEST_BIN): src/cfg.c tests/test_cfg.c include/c_agent_sandboxd.h | build
	$(CC) $(SAN_FLAGS) src/cfg.c tests/test_cfg.c -o $@

test: $(TEST_BIN)
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 ./$(TEST_BIN)

clean:
	rm -rf build
