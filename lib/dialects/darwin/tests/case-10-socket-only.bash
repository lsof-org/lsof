#!/usr/bin/env bash
# A socket-only query shouldn't need mount information for a regular file.
source tests/common.bash

if ! command -v python3 >/dev/null 2>&1; then
    echo "SKIP: python3 not available" >> "$report"
    exit 77
fi

python3 - "$lsof" <<'PY' >> "$report" 2>&1
import os
import socket
import subprocess
import sys

# -b makes a mount lookup observable even when all mounts are accessible.
base = [sys.argv[1], "-b", "+w", "-nP", "-a", "-p", str(os.getpid()), "-Fft"]
with open("tests/common.bash", "rb") as regular, socket.socket(
    socket.AF_INET, socket.SOCK_DGRAM
) as udp:
    udp.bind(("127.0.0.1", 0))
    net = subprocess.run(base + ["-i"], capture_output=True, timeout=10)
    if net.returncode or f"f{udp.fileno()}\ntIPv4\n".encode() not in net.stdout:
        sys.exit("FAIL: missing UDP socket")
    if b"from mount table" in net.stderr:
        sys.exit("FAIL: socket-only selection scanned mounts")
    fd = str(regular.fileno())
    files = subprocess.run(base + ["-d", fd], capture_output=True, timeout=10)
    if files.returncode or f"f{fd}\ntREG\n".encode() not in files.stdout:
        sys.exit("FAIL: missing regular file in descriptor selection")
PY
