#!/usr/bin/env bash
# Regression test for host name filters with a port list.
#
# A host name can resolve to both IPv4 and IPv6 addresses.  Every port in
# -i@host:port1,port2,... must search both address families.  An IPv4
# fallback for the first port must not leave the parser restricted to IPv4
# for the later ports.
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

lsof = sys.argv[1]


def fail(message):
    print(f"FAIL: {message}")
    sys.exit(1)


def loopback(family):
    """Return a loopback sockaddr for localhost in family, or an error."""
    try:
        infos = socket.getaddrinfo("localhost", 0, family, socket.SOCK_STREAM)
    except OSError as e:
        return None, str(e)
    for fam, _, _, _, sockaddr in infos:
        if fam != family:
            continue
        address = sockaddr[0]
        if family == socket.AF_INET6:
            try:
                packed = socket.inet_pton(socket.AF_INET6, address)
            except OSError:
                continue
            if packed[:12] == b"\0" * 10 + b"\xff\xff":
                continue
        return sockaddr, None
    return None, "no usable loopback address"


sockets = []
for family in (socket.AF_INET, socket.AF_INET6):
    sockaddr, error = loopback(family)
    if sockaddr is None:
        print(f"SKIP: dual-family localhost unavailable: {error}")
        sys.exit(77)
    try:
        sock = socket.socket(family, socket.SOCK_STREAM)
        sock.bind(sockaddr)
        sock.listen(1)
    except OSError as e:
        print(f"SKIP: can't listen on {sockaddr[0]}: {e}")
        sys.exit(77)
    sockets.append(sock)

ports = [str(sock.getsockname()[1]) for sock in sockets]
expected = {str(sock.fileno()) for sock in sockets}

# Port 0 matches nothing; putting it first forces the parser to switch to the
# IPv4 fallback before it processes the ports that matter.
for order in (["0"] + ports, ports[::-1]):
    try:
        result = subprocess.run(
            [lsof, "-nP", "-a", "-p", str(os.getpid()), "-Ff",
             "-iTCP@localhost:" + ",".join(order)],
            capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as e:
        fail(f"lsof {' '.join(order)}: {e}")
    found = {line[1:] for line in result.stdout.splitlines()
             if line.startswith("f")}
    if result.returncode != 0 or found != expected:
        fail(f"order={order} returncode={result.returncode} "
             f"found={sorted(found)} expected={sorted(expected)} "
             f"stderr={result.stderr.strip()}")

print("PASS: hostname port lists search both families in either order")
PY
