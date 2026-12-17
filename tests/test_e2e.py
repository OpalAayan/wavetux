#!/usr/bin/env python3
"""End-to-end CLI and PTY integration tests for wavetux (ASan + UBSan + LSan)."""

import fcntl
import os
import pty
import select
import signal
import struct
import subprocess
import sys
import termios
import time


def base_env():
    env = os.environ.copy()
    env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    env["TERM"] = "xterm-256color"
    return env


def run_cli(bin_path, args, timeout=5.0):
    return subprocess.run(
        [bin_path] + args,
        capture_output=True,
        env=base_env(),
        timeout=timeout,
    )


def set_winsize(fd, rows, cols):
    winsize = struct.pack("HHHH", rows, cols, 0, 0)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, winsize)


def read_pty_until_exit(proc, master_fd, timeout=5.0):
    chunks = []
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rlist, _, _ = select.select([master_fd], [], [], 0.05)
        if rlist:
            try:
                data = os.read(master_fd, 65536)
                if data:
                    chunks.append(data)
                else:
                    break
            except OSError:
                break
        if proc.poll() is not None:
            # Drain remaining buffered PTY bytes
            while True:
                r2, _, _ = select.select([master_fd], [], [], 0.02)
                if not r2:
                    break
                try:
                    data = os.read(master_fd, 65536)
                    if not data:
                        break
                    chunks.append(data)
                except OSError:
                    break
            break
    if proc.poll() is None:
        proc.kill()
        proc.wait()
        raise AssertionError("Process timed out waiting to exit")
    return b"".join(chunks), proc.returncode


def test_help_version_and_validation(bin_path):
    print("  [E2E] help, version, and invalid args ... ", end="", flush=True)
    res = run_cli(bin_path, ["-h"])
    assert res.returncode == 0
    assert b"2.0.0" in res.stdout
    assert res.stderr == b""

    res = run_cli(bin_path, ["-v"])
    assert res.returncode == 0
    assert res.stdout.strip() == b"wave 2.0.0"

    bad_cases = [
        ["-s", "nan"],
        ["-s", "inf"],
        ["-s", "-1"],
        ["-s", "0"],
        ["-f", "0"],
        ["-f", "999"],
        ["-n", "0"],
        ["-n", "101"],
        ["-c", "unknown_palette"],
        ["-p", "unknown_pattern"],
        ["-r", "unknown_renderer"],
        ["-t", "-0.5"],
        ["-g", ""],
        ["extra_arg"],
    ]
    for args in bad_cases:
        r = run_cli(bin_path, args)
        assert r.returncode == 1, f"Expected exit 1 for {args}, got {r.returncode}"
        assert b"Sanitizer" not in r.stderr, f"Sanitizer triggered on {args}: {r.stderr}"
    print("OK")


def test_snapshots(bin_path):
    print("  [E2E] snapshot mode across patterns & renderers ... ", end="", flush=True)
    combos = [
        ["--snapshot"],
        ["--snapshot", "-n", "50"],
        ["--snapshot", "-p", "classic"],
        ["--snapshot", "-p", "old-dna", "-n", "5"],
        ["--snapshot", "-p", "classic", "-r", "braille"],
        ["--snapshot", "-p", "harmonic", "-r", "braille"],
        ["--snapshot", "-p", "silk", "-r", "blocks", "-n", "50"],
        ["--snapshot", "-p", "dna", "-r", "braille", "-c", "synthwave"],
        ["--snapshot", "-p", "lissajous", "-r", "braille", "-n", "25", "-c", "catppuccin"],
        ["--snapshot", "-p", "aurora", "-r", "blocks", "-c", "aurora", "--stars", "--hud"],
        ["--snapshot", "-p", "pulse", "-r", "glyph", "-g", "◆", "--256"],
    ]
    for args in combos:
        res = run_cli(bin_path, args)
        assert res.returncode == 0, f"Snapshot failed {args}: {res.stderr}"
        assert res.stderr == b"", f"Unexpected stderr for {args}: {res.stderr}"
        text = res.stdout.decode("utf-8")
        assert len(text) > 50
        assert "\033[?1049h" not in text
    print("OK")


def test_pty_timer_exit(bin_path):
    print("  [E2E] PTY timer (-t 0.35 -n 50) ... ", end="", flush=True)
    master_fd, slave_fd = pty.openpty()
    set_winsize(slave_fd, 40, 140)
    stderr_r, stderr_w = os.pipe()
    t0 = time.monotonic()
    proc = subprocess.Popen(
        [bin_path, "-t", "0.35", "-f", "60", "-n", "50", "-c", "neon"],
        stdin=slave_fd,
        stdout=slave_fd,
        stderr=stderr_w,
        env=base_env(),
        close_fds=True,
    )
    os.close(slave_fd)
    os.close(stderr_w)

    out, rc = read_pty_until_exit(proc, master_fd, timeout=4.0)
    elapsed = time.monotonic() - t0
    os.close(master_fd)
    err = os.read(stderr_r, 65536)
    os.close(stderr_r)

    assert rc == 0, f"Expected 0, got {rc}, stderr={err}"
    assert err == b"", f"Sanitizer/stderr error: {err}"
    assert elapsed < 3.0, f"Timer took too long: {elapsed:.2f}s"
    assert b"\033[?1049h" in out
    assert b"\033[?1049l" in out
    assert b"\033[?25h" in out
    print("OK")


def drain_pty(master_fd, duration):
    chunks = []
    deadline = time.monotonic() + duration
    while time.monotonic() < deadline:
        rem = max(0.005, deadline - time.monotonic())
        rlist, _, _ = select.select([master_fd], [], [], min(0.02, rem))
        if rlist:
            try:
                data = os.read(master_fd, 65536)
                if data:
                    chunks.append(data)
                else:
                    break
            except OSError:
                break
    return b"".join(chunks)


def test_pty_interactive_controls_and_resize(bin_path):
    print("  [E2E] PTY freeze, step, cycle controls, resize & quit ... ", end="", flush=True)
    master_fd, slave_fd = pty.openpty()
    set_winsize(slave_fd, 36, 120)
    stderr_r, stderr_w = os.pipe()
    proc = subprocess.Popen(
        [bin_path, "-n", "12", "-f", "60"],
        stdin=slave_fd,
        stdout=slave_fd,
        stderr=stderr_w,
        env=base_env(),
        close_fds=True,
    )
    os.close(slave_fd)
    os.close(stderr_w)

    chunks = [drain_pty(master_fd, 0.15)]
    os.write(master_fd, b" ")      # freeze
    chunks.append(drain_pty(master_fd, 0.10))
    os.write(master_fd, b"...")    # step forward
    os.write(master_fd, b",")      # step backward
    os.write(master_fd, b"\t")     # next pattern
    os.write(master_fd, b"c")      # next palette
    os.write(master_fd, b"r")      # next renderer
    os.write(master_fd, b"]")      # add waves
    os.write(master_fd, b"[")      # remove waves
    os.write(master_fd, b"b")      # toggle stars
    os.write(master_fd, b"h")      # toggle HUD
    chunks.append(drain_pty(master_fd, 0.10))

    # Trigger SIGWINCH resize
    set_winsize(master_fd, 28, 96)
    os.kill(proc.pid, signal.SIGWINCH)
    chunks.append(drain_pty(master_fd, 0.10))

    # Quit cleanly
    os.write(master_fd, b"q")
    tail, rc = read_pty_until_exit(proc, master_fd, timeout=4.0)
    chunks.append(tail)
    out = b"".join(chunks)
    os.close(master_fd)
    err = os.read(stderr_r, 65536)
    os.close(stderr_r)

    assert rc == 0, f"Expected 0, got {rc}, stderr={err}"
    assert err == b"", f"Sanitizer/stderr error: {err}"
    assert b"FROZEN" in out
    assert b"\033[?1049l" in out
    print("OK")


def test_pty_timer_then_freeze(bin_path):
    print("  [E2E] PTY timer-then-freeze (-t 0.18 -z) ... ", end="", flush=True)
    master_fd, slave_fd = pty.openpty()
    set_winsize(slave_fd, 24, 80)
    stderr_r, stderr_w = os.pipe()
    proc = subprocess.Popen(
        [bin_path, "-t", "0.18", "-z", "-f", "60"],
        stdin=slave_fd,
        stdout=slave_fd,
        stderr=stderr_w,
        env=base_env(),
        close_fds=True,
    )
    os.close(slave_fd)
    os.close(stderr_w)

    # Wait past 0.18s while draining PTY and confirm it froze rather than exiting
    pre = drain_pty(master_fd, 0.35)
    assert proc.poll() is None, "Process exited instead of freezing at -t with -z"
    os.write(master_fd, b"q")
    tail, rc = read_pty_until_exit(proc, master_fd, timeout=4.0)
    out = pre + tail
    os.close(master_fd)
    err = os.read(stderr_r, 65536)
    os.close(stderr_r)

    assert rc == 0, f"Expected 0, got {rc}, stderr={err}"
    assert err == b"", f"Sanitizer/stderr error: {err}"
    assert b"FROZEN" in out
    assert b"\033[?1049l" in out
    print("OK")


def test_pty_sigint(bin_path):
    print("  [E2E] PTY graceful SIGINT cleanup ... ", end="", flush=True)
    master_fd, slave_fd = pty.openpty()
    set_winsize(slave_fd, 24, 80)
    stderr_r, stderr_w = os.pipe()
    proc = subprocess.Popen(
        [bin_path, "-f", "60"],
        stdin=slave_fd,
        stdout=slave_fd,
        stderr=stderr_w,
        env=base_env(),
        close_fds=True,
    )
    os.close(slave_fd)
    os.close(stderr_w)

    pre = drain_pty(master_fd, 0.12)
    os.kill(proc.pid, signal.SIGINT)
    tail, rc = read_pty_until_exit(proc, master_fd, timeout=4.0)
    out = pre + tail
    os.close(master_fd)
    err = os.read(stderr_r, 65536)
    os.close(stderr_r)

    assert rc == 0, f"Expected 0, got {rc}, stderr={err}"
    assert err == b"", f"Sanitizer/stderr error: {err}"
    assert b"\033[?1049l" in out
    assert b"\033[?25h" in out
    print("OK")


def main():
    if len(sys.argv) < 2:
        print("Usage: test_e2e.py <path-to-wave-binary>", file=sys.stderr)
        sys.exit(2)
    bin_path = sys.argv[1]
    print(f"Running wavetux E2E tests against {bin_path}...")
    test_help_version_and_validation(bin_path)
    test_snapshots(bin_path)
    test_pty_timer_exit(bin_path)
    test_pty_interactive_controls_and_resize(bin_path)
    test_pty_timer_then_freeze(bin_path)
    test_pty_sigint(bin_path)
    print("All E2E tests passed!")


if __name__ == "__main__":
    main()
