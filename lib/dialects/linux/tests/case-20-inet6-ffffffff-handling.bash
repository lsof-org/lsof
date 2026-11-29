#!/bin/bash
source tests/common.bash

if [[ $(id -u) != 0 ]]; then
    echo "root privileges are needed to run $(basename "$0")" >> "${report}"
    exit 77
fi

for tool in ip nc; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "SKIP: $tool is not available" >> "${report}"
        exit 77
    fi
done

# In a network namespace the loopback interface starts down.
ip link set lo up 2>> "${report}" || true

#
# Derived from the issue #102 opened by @zhrf2020.
#

v6addr=abcd:ef10:ffff:ffff:ffff:ffff:ffff:ff62
port=9999
dev=lo
added=0
pid=

cleanup() {
    if [[ -n "$pid" ]]; then
        kill "$pid" 2>/dev/null
    fi
    if [[ "$added" == 1 ]]; then
        ip -6 address delete "${v6addr}" dev "${dev}" 2>/dev/null
    fi
}
trap cleanup EXIT

ip -6 address delete "${v6addr}" dev "${dev}" 2>/dev/null || true

if ! ip -6 address add "${v6addr}" dev "${dev}" 2>> "${report}"; then
    echo "failed to add ipv6 address ${v6addr} to ${dev}, skipping" >> "${report}"
    exit 77
fi
added=1

ip -6 address show >> "${report}"

nc -6 -l "${v6addr}" "${port}" < /dev/null 2>> "${report}" &
pid=$!

sleep 1
if ! kill -0 "$pid" 2>/dev/null; then
    echo "nc failed to listen on ${v6addr}:${port}, skipping" >> "${report}"
    exit 77
fi

expectation="n[${v6addr}]:$port"
result=1
if "${lsof}" -p "${pid}" -a -d fd -P -n -F n \
    | tee -a "${report}" \
    | grep -Fq "$expectation"; then
    result=0
fi

nc -6 -w 2 "${v6addr}" "${port}" < /dev/null > /dev/null 2>> "${report}"
sleep 1

if [[ "${result}" != 0 ]]; then
    echo "failed to find \"$expectation\" in the output of lsof" >> "${report}"
fi

exit "${result}"
