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

t_total_start = time.perf_counter()

with tempfile.TemporaryDirectory(prefix="sandboxd_heavy_") as tmp:
    sock_path = os.path.join(tmp, "d.sock")
    env = os.environ.copy()
    env["C_AGENT_SANDBOX_SOCK"] = sock_path

    t_spawn_start = time.perf_counter()
    proc = subprocess.Popen(
        [BIN],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )

    deadline = time.time() + 3.0
    while time.time() < deadline and not os.path.exists(sock_path):
        if proc.poll() is not None:
            break
        time.sleep(0.02)

    if not os.path.exists(sock_path):
        out, err = proc.communicate(timeout=2)
        print("FAIL: socket not created; rc=", proc.returncode)
        print("stderr:", err.decode(errors="replace"))
        sys.exit(1)

    t_ready = time.perf_counter() - t_spawn_start

    errors = []
    pipeline_notes = []
    lock = threading.Lock()

    def record_err(msg: str):
        with lock:
            errors.append(msg)

    def recv_until_lines(s: socket.socket, min_lines: int, timeout_s: float = 2.5) -> bytes:
        s.settimeout(timeout_s)
        chunks = []
        total_nl = 0
        while total_nl < min_lines:
            try:
                data = s.recv(4096)
            except socket.timeout:
                break
            if not data:
                break
            chunks.append(data)
            total_nl += data.count(b"\n")
        return b"".join(chunks)

    def heavy_overflow_ping(tid: int):
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(4.0)
                s.connect(sock_path)
                for round_i in range(4):
                    size = 131072 if (tid + round_i) % 2 == 0 else 70000
                    s.sendall((b"X" * size) + b"\n")
                    resp = recv_until_lines(s, 1, timeout_s=3.0)
                    if b"err line_too_long\n" not in resp:
                        record_err(f"tid={tid} r={round_i}: expected err line_too_long, got={resp[:120]!r}")
                        return
                    s.sendall(b"ping\n")
                    pong = recv_until_lines(s, 1, timeout_s=3.0)
                    if b"pong" not in pong:
                        record_err(f"tid={tid} r={round_i}: expected pong, got={pong[:120]!r}")
                        return
        except Exception as exc:
            record_err(f"heavy tid={tid}: {exc}")

    def pipeline_probe(tid: int):
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(3.0)
                s.connect(sock_path)
                s.sendall(b"ping\nping\n")
                out = recv_until_lines(s, 2, timeout_s=1.5)
                if out.count(b"pong") < 2:
                    with lock:
                        if len(pipeline_notes) < 5:
                            pipeline_notes.append(f"coalesced pingx2 tid={tid}: got={out!r}")

                s.sendall((b"Z" * 10000) + b"\nping\n")
                out2 = recv_until_lines(s, 2, timeout_s=1.5)
                if b"err line_too_long\n" in out2 and b"pong" not in out2:
                    with lock:
                        if len(pipeline_notes) < 5:
                            pipeline_notes.append(f"overflow+ping coalesced tid={tid}: dropped tail={out2!r}")
        except Exception as exc:
            record_err(f"pipeline tid={tid}: {exc}")

    def abrupt_storm(tid: int):
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(2.0)
                s.connect(sock_path)
                s.sendall(b"Y" * (262144 if tid % 2 == 0 else 16384))
        except Exception as exc:
            record_err(f"abrupt tid={tid}: {exc}")

    def exec_burst(tid: int):
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(3.0)
                s.connect(sock_path)
                cmd = b"exec echo ok\n" if tid % 2 == 0 else b"exec sleep 5\n"
                s.sendall(cmd)
                resp = recv_until_lines(s, 1, timeout_s=2.5)
                if not resp:
                    record_err(f"exec tid={tid}: empty response")
        except Exception as exc:
            record_err(f"exec tid={tid}: {exc}")

    t_work_start = time.perf_counter()
    threads = []
    threads += [threading.Thread(target=heavy_overflow_ping, args=(i,)) for i in range(64)]
    threads += [threading.Thread(target=pipeline_probe, args=(i,)) for i in range(16)]
    threads += [threading.Thread(target=abrupt_storm, args=(i,)) for i in range(24)]
    threads += [threading.Thread(target=exec_burst, args=(i,)) for i in range(8)]

    for t in threads:
        t.start()
    for t in threads:
        t.join()
    t_work_elapsed = time.perf_counter() - t_work_start

    t_stop_start = time.perf_counter()
    proc.terminate()
    try:
        out, err = proc.communicate(timeout=4)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, err = proc.communicate()
    t_stop_elapsed = time.perf_counter() - t_stop_start

    t_total_elapsed = time.perf_counter() - t_total_start

    print(f"timing: ready={t_ready:.3f}s | workload={t_work_elapsed:.3f}s | stop={t_stop_elapsed:.3f}s | total={t_total_elapsed:.3f}s")
    print(f"clients: 64x4 heavy_overflow_ping, 16 pipeline, 24 abrupt, 8 exec")
    print(f"daemon_rc: {proc.returncode}")
    if err:
        print("daemon_stderr:", err.decode(errors="replace")[-1000:])

    if pipeline_notes:
        print("PIPELINE_OBSERVATIONS (non-fatal):")
        for n in pipeline_notes:
            print(" ", n)

    if errors:
        print(f"BUGS/FAILURES ({len(errors)}):")
        for e in errors[:25]:
            print(" ", e)
        sys.exit(1)

    print("heavy_stress.py: PASS")
