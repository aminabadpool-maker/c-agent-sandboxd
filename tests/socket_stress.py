#!/usr/bin/env python3
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time

BIN = os.path.abspath("build/c-agent-sandboxd")
if not os.path.isfile(BIN):
    print("FAIL: build/c-agent-sandboxd not found")
    sys.exit(1)

with tempfile.TemporaryDirectory(prefix="sandboxd_sock_") as tmp:
    sock_path = os.path.join(tmp, "d.sock")
    env = os.environ.copy()
    env["C_AGENT_SANDBOX_SOCK"] = sock_path

    proc = subprocess.Popen(
        [BIN],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )

    deadline = time.time() + 2.0
    while time.time() < deadline and not os.path.exists(sock_path):
        if proc.poll() is not None:
            break
        time.sleep(0.05)

    if not os.path.exists(sock_path):
        out, err = proc.communicate(timeout=2)
        print("FAIL: socket not created; rc=", proc.returncode)
        print("stdout:", out.decode(errors="replace"))
        print("stderr:", err.decode(errors="replace"))
        sys.exit(1)

    errors = []

    def overflow_and_ping(tid: int):
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(3.0)
                s.connect(sock_path)
                s.sendall((b"X" * 65536) + b"\n")
                resp = s.recv(4096)
                if b"err line_too_long\n" not in resp:
                    errors.append(f"tid={tid}: expected err line_too_long, got={resp!r}")
                s.sendall(b"ping\n")
                pong = s.recv(4096)
                if not pong:
                    errors.append(f"tid={tid}: empty response after overflow")
        except Exception as exc:
            errors.append(f"tid={tid}: {exc}")

    def abrupt_disconnect(tid: int):
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(2.0)
                s.connect(sock_path)
                s.sendall(b"Y" * 131072)
        except Exception as exc:
            errors.append(f"abrupt tid={tid}: {exc}")

    try:
        threads = [threading.Thread(target=overflow_and_ping, args=(i,)) for i in range(16)]
        threads += [threading.Thread(target=abrupt_disconnect, args=(i,)) for i in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
    finally:
        proc.terminate()
        try:
            out, err = proc.communicate(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, err = proc.communicate()
        print("daemon_rc:", proc.returncode)
        if err:
            print("daemon_stderr:", err.decode(errors="replace")[-1000:])

    if errors:
        print("BUGS/FAILURES:")
        for e in errors[:20]:
            print(" ", e)
        sys.exit(1)

    print("socket_stress.py: PASS")
