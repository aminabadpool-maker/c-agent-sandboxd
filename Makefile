CC ?= clang
PKG_CONFIG ?= pkg-config
RUNTIME_CFLAGS = $(shell PKG_CONFIG_PATH="$(PKG_CONFIG_PATH)" $(PKG_CONFIG) --cflags c-agent-runtime 2>/dev/null)
RUNTIME_LIBS = $(shell PKG_CONFIG_PATH="$(PKG_CONFIG_PATH)" $(PKG_CONFIG) --libs c-agent-runtime 2>/dev/null)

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

.PHONY: smoke stress all test install uninstall clean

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

STRESS_BIN := build/stress_client

$(STRESS_BIN): tests/stress_client.c | build
	$(CC) -std=c11 -O2 -pthread -Wall -Wextra -Werror $< -o $@

smoke: all
	@set -euo pipefail; \
	if [ -x ./scripts/smoke_socket.sh ]; then \
	  C_AGENT_SANDBOX_SOCK="$${TMPDIR:-/tmp}/c-agent-sandboxd-smoke-$$$$.sock" ./scripts/smoke_socket.sh ./build/c-agent-sandboxd; \
	  exit 0; \
	fi; \
	tmp_dir="$${TMPDIR:-/tmp}"; \
	sock="$$tmp_dir/c-agent-sandboxd-smoke-$$$$.sock"; \
	log="$$tmp_dir/c-agent-sandboxd-smoke-$$$$.log"; \
	dpid=""; \
	cleanup() { \
	  rc=$$?; \
	  [ -n "$$dpid" ] && kill -TERM "$$dpid" 2>/dev/null || true; \
	  [ -n "$$dpid" ] && wait "$$dpid" 2>/dev/null || true; \
	  rm -rf "$$sock" "$$log"; \
	  exit "$$rc"; \
	}; \
	trap cleanup EXIT; \
	C_AGENT_SANDBOX_SOCK="$$sock" ./build/c-agent-sandboxd >"$$log" 2>&1 & dpid=$$!; \
	for _ in $$(seq 1 60); do [ -S "$$sock" ] && break; kill -0 "$$dpid" 2>/dev/null || { cat "$$log" >&2; exit 1; }; sleep 0.05; done; \
	[ -S "$$sock" ] || { echo "smoke socket timeout" >&2; cat "$$log" >&2; exit 1; }; \
	python3 -c 'import socket,sys; s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM); s.settimeout(2); s.connect(sys.argv[1]); s.sendall(b"ping\n"); assert s.recv(64)==b"pong\n"; s.close()' "$$sock"; \
	kill -TERM "$$dpid"; wait "$$dpid"; dpid=""; \
	grep -q "c-agent-sandboxd stopped cleanly" "$$log"
stress: all $(STRESS_BIN)
	@set -euo pipefail; \
	tmp_dir="$${TMPDIR:-/tmp}"; \
	sock="$$tmp_dir/c-agent-sandboxd-stress-$$$$.sock"; \
	log="$$tmp_dir/c-agent-sandboxd-stress-$$$$.log"; \
	to_prefix="$$tmp_dir/c-agent-sandboxd-stress-topfx-$$$$"; \
	to_sock="$$tmp_dir/c-agent-sandboxd-stress-to-$$$$.sock"; \
	to_log="$$tmp_dir/c-agent-sandboxd-stress-to-$$$$.log"; \
	daemon_pid=""; to_pid=""; \
	cleanup() { \
	  rc=$$?; \
	  [ -n "$$to_pid" ] && kill -TERM "$$to_pid" 2>/dev/null || true; \
	  [ -n "$$to_pid" ] && wait "$$to_pid" 2>/dev/null || true; \
	  [ -n "$$daemon_pid" ] && kill -TERM "$$daemon_pid" 2>/dev/null || true; \
	  [ -n "$$daemon_pid" ] && wait "$$daemon_pid" 2>/dev/null || true; \
	  rm -rf "$$sock" "$$log" "$$to_prefix" "$$to_sock" "$$to_log"; \
	  exit "$$rc"; \
	}; \
	trap cleanup EXIT; \
	C_AGENT_SANDBOX_SOCK="$$sock" ./build/c-agent-sandboxd >"$$log" 2>&1 & daemon_pid=$$!; \
	for _ in $$(seq 1 60); do [ -S "$$sock" ] && break; kill -0 "$$daemon_pid" 2>/dev/null || { cat "$$log" >&2; exit 1; }; sleep 0.05; done; \
	[ -S "$$sock" ] || { echo "stress socket timeout" >&2; cat "$$log" >&2; exit 1; }; \
	mkdir -p "$$to_prefix/bin"; \
	printf "#!/usr/bin/env sh\nexec sleep 4\n" > "$$to_prefix/bin/pwd"; \
	chmod +x "$$to_prefix/bin/pwd"; \
	C_AGENT_SANDBOX_SOCK="$$to_sock" C_AGENT_TOOL_PREFIX="$$to_prefix" C_AGENT_TIMEOUT_MS=250 ./build/c-agent-sandboxd >"$$to_log" 2>&1 & to_pid=$$!; \
	for _ in $$(seq 1 60); do [ -S "$$to_sock" ] && break; kill -0 "$$to_pid" 2>/dev/null || { cat "$$to_log" >&2; exit 1; }; sleep 0.05; done; \
	[ -S "$$to_sock" ] || { echo "stress timeout socket failed" >&2; exit 1; }; \
	./$(STRESS_BIN) "$$sock" "$$to_sock"; \
	kill -TERM "$$to_pid"; wait "$$to_pid"; to_pid=""; \
	kill -TERM "$$daemon_pid"; wait "$$daemon_pid"; daemon_pid=""; \
	grep -q "c-agent-sandboxd stopped cleanly" "$$log"; \
	grep -q "c-agent-sandboxd stopped cleanly" "$$to_log"
