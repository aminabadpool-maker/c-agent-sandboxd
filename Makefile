CC ?= clang
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Iinclude
TARGET := build/c-agent-sandboxd

.PHONY: all clean

all: $(TARGET)

build:
	mkdir -p build

$(TARGET): src/main.c include/c_agent_sandboxd.h | build
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -rf build
