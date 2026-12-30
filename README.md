# c-agent-sandboxd

Zero-dependency C11 tool sandbox and frame-bus daemon for AI agents.
Designed to sit on top of `libcagentruntime.a` (`c-agent-runtime`) for bounded execution, timeouts, rollback, and auditable IPC.

## Build
```sh
make
./build/c-agent-sandboxd
```
