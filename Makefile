CC ?= clang
PKG_CONFIG ?= pkg-config
RUNTIME_CFLAGS := $(shell $(PKG_CONFIG) --cflags c-agent-runtime 2>/dev/null)
RUNTIME_LIBS := $(shell $(PKG_CONFIG) --libs c-agent-runtime 2>/dev/null)

PREFIX ?= /usr/local
DESTDIR ?=
BINDIR := $(PREFIX)/bin
SYSTEMDDIR ?= /etc/systemd/system

CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Iinclude $(RUNTIME_CFLAGS)
LDLIBS ?= $(RUNTIME_LIBS)
SAN_FLAGS ?= -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude
SRCS := src/main.c src/cfg.c
TARGET := build/c-agent-sandboxd
TEST_BIN := build/test_cfg

.PHONY: all test install uninstall clean

all: $(TARGET)

build:
	mkdir -p build

$(TARGET): $(SRCS) include/c_agent_sandboxd.h | build
	$(CC) $(CFLAGS) $(SRCS) -o $@ $(LDLIBS)

$(TEST_BIN): src/cfg.c tests/test_cfg.c include/c_agent_sandboxd.h | build
	$(CC) $(SAN_FLAGS) src/cfg.c tests/test_cfg.c -o $@

test: $(TEST_BIN)
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 ./$(TEST_BIN)

install: $(TARGET)
	install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(SYSTEMDDIR)"
	install -m 0755 $(TARGET) "$(DESTDIR)$(BINDIR)/c-agent-sandboxd"
	install -m 0644 systemd/c-agent-sandboxd.service "$(DESTDIR)$(SYSTEMDDIR)/c-agent-sandboxd.service"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/c-agent-sandboxd" "$(DESTDIR)$(SYSTEMDDIR)/c-agent-sandboxd.service"

clean:
	rm -rf build
