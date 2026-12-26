#!/usr/bin/env python3
"""Headless QEMU runner for Zero-Copy benchmarks and concurrency stress tests.

Boots CUSTOM_DEVICE=1 ./scripts/run.sh over a PTY, logs into the ARM64 guest,
mounts the Virtio-9P share if needed, loads virtio_custom.ko if needed, runs
the selected test suite, verifies every command exits with code 0, and tees the
serial transcript to a log file (default: logs/bench-latest.log).
"""

import argparse
import os
from pathlib import Path
import pty
import re
import select
import subprocess
import sys
import time

REPO = Path(__file__).resolve().parent.parent
DEFAULT_LOG = REPO / "logs" / "bench-latest.log"
TIMEOUT_BOOT = 180
TIMEOUT_CMD = 240
RC_RE = re.compile(r"__RC=(\d+)__")


def write_output(chunk, log_fp):
    sys.stdout.buffer.write(chunk)
    sys.stdout.buffer.flush()
    if log_fp is not None:
        log_fp.write(chunk)
        log_fp.flush()


def read_until(fd, markers, timeout, log_fp):
    buf = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        remaining = max(0.1, deadline - time.time())
        r, _, _ = select.select([fd], [], [], min(1.0, remaining))
        if fd in r:
            try:
                chunk = os.read(fd, 4096)
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
            write_output(chunk, log_fp)
            for m in markers:
                if m in buf:
                    return buf, m
    return buf, None


def run_cmd(fd, cmd, log_fp, timeout=TIMEOUT_CMD):
    header = f"\n===== CMD: {cmd} =====\n".encode("utf-8")
    write_output(header, log_fp)

    wrapped = f"{cmd}; echo \"__RC=$?__\"\n"
    os.write(fd, wrapped.encode("utf-8"))

    buf, marker = read_until(fd, [b"\n# ", b"\r\n# "], timeout, log_fp)
    if marker is None:
        raise RuntimeError(f"Timed out waiting for prompt after: {cmd}")

    text = buf.decode("utf-8", errors="replace")
    matches = RC_RE.findall(text)
    if not matches:
        raise RuntimeError(f"Could not parse exit status for: {cmd}")

    rc = int(matches[-1])
    if rc != 0:
        raise RuntimeError(f"Guest command failed (rc={rc}): {cmd}")
    return text


def parse_args():
    parser = argparse.ArgumentParser(
        description="Boot QEMU and run virtio_custom benchmarks/stress tests headlessly."
    )
    parser.add_argument(
        "--log",
        type=Path,
        default=DEFAULT_LOG,
        help="Path to write full serial output log (default: logs/bench-latest.log)",
    )
    parser.add_argument(
        "--no-log",
        action="store_true",
        help="Do not write a log file; print output to stdout only.",
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--bench-only",
        action="store_true",
        help="Run only the Zero-Copy vs. Copy-Based A/B benchmark (-B).",
    )
    mode.add_argument(
        "--stress-only",
        action="store_true",
        help="Run only the multi-threaded concurrency stress tests.",
    )
    return parser.parse_args()


def main():
    args = parse_args()
    log_fp = None
    log_path = None

    if not args.no_log:
        log_path = args.log.resolve()
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_fp = log_path.open("wb")

    master, slave = pty.openpty()
    env = os.environ.copy()
    env["CUSTOM_DEVICE"] = "1"
    proc = subprocess.Popen(
        ["./scripts/run.sh"],
        cwd=REPO,
        env=env,
        stdin=slave,
        stdout=slave,
        stderr=slave,
        close_fds=True,
    )
    os.close(slave)

    try:
        _, marker = read_until(master, [b"virtio-guest login:"], TIMEOUT_BOOT, log_fp)
        if marker is None:
            raise RuntimeError("Timed out waiting for login prompt")

        os.write(master, b"root\n")
        _, marker = read_until(master, [b"# "], 30, log_fp)
        if marker is None:
            raise RuntimeError("Timed out waiting for shell prompt")

        cmds = [
            "mkdir -p /mnt && (mountpoint -q /mnt || mount -t 9p -o trans=virtio host_share /mnt)",
            "lsmod | grep -q '^virtio_custom ' || insmod /mnt/virtio_custom.ko",
            "cat /sys/bus/virtio/devices/virtio*/dma_stats",
        ]
        if not args.stress_only:
            cmds.append("/mnt/dma_stress_test -B")
        if not args.bench_only:
            cmds.extend(
                [
                    "/mnt/dma_stress_test -t 8 -i 100 -s 4096",
                    "/mnt/dma_stress_test -t 16 -i 100 -s 4096 -S",
                ]
            )
        cmds.append("cat /sys/bus/virtio/devices/virtio*/dma_stats")

        for cmd in cmds:
            run_cmd(master, cmd, log_fp)

        os.write(master, b"poweroff\n")
        read_until(master, [b"Power down", b"reboot: System halted"], 30, log_fp)
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:
            proc.kill()
        os.close(master)
        if log_fp is not None:
            log_fp.close()

    if log_path is not None:
        print(f"\nSaved serial log to: {log_path}")


if __name__ == "__main__":
    main()
