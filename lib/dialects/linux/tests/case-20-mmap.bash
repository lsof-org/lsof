#!/usr/bin/env bash
source tests/common.bash

if [[ $(id -u) != 0 ]]; then
    echo "root privileges are needed to run $(basename "$0")" >> "${report}"
    exit 77
fi

for tool in unshare mount umount mkfs.ext4 dd ps awk; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "SKIP: $tool is not available" >> "${report}"
        exit 77
    fi
done

if [[ -x "$tcasedir/mount-and-mmap.bash" ]]; then
    helper="$tcasedir/mount-and-mmap.bash"
else
    # In an out-of-tree distcheck build the helper script is in the source
    # tree, while $tcasedir points at the build tree for compiled binaries.
    helper="$(cd "$(dirname "$0")" && pwd)/mount-and-mmap.bash"
fi
if [[ ! -x "$helper" ]]; then
    echo "SKIP: $helper is not available" >> "${report}"
    exit 77
fi

cleanup()
{
    pidlist=`ps aux | grep "TEST\/MMAP" | grep -v grep | awk '{print $2}'`
    for pid in $pidlist
    do
        kill -9 "$pid" 2>/dev/null
    done

    if mount | grep -q "tmp/ext4.img"
    then
        umount /tmp/ext4.img 2>/dev/null
    fi

    rm -f /tmp/ext4.img
    rm -rf /tmp/TEST
}

# cleanup the environment
cleanup

# create a new namespace and mmap
output=$(unshare --mount --propagation private \
    "$helper" "$lsof" "$report" "$tcasedir" "$dialect" 2>&1)
status=$?
echo "$output" >> "$report"
if [[ $status -ne 0 ]]; then
    echo "unshare/mount setup failed (status $status), skipping" >> "$report"
    cleanup
    exit 77
fi

# get pid of the mmap process
pid=`ps aux | grep "TEST\/MMAP" | grep -v grep | awk '{print $2}'`
if [ -z "$pid" ]
then
    echo "mmap process does not exist, skipping" >> "$report"
    cleanup
    exit 77
fi

# lsof -p pid and obtain the output
output=`"$lsof" -p "$pid"`

if ! printf '%s\n' "$output" | grep -q "TEST\/MMAP"
then
    echo "lsof did not report TEST/MMAP" >> "$report"
    cleanup
    exit 1
fi

error=`printf '%s\n' "$output" | grep "TEST\/MMAP" | grep "stat: No such file or directory"`

if [ -z "$error" ]
then
    cleanup
    exit 0
else
    echo "unexpected output: $error" >> "$report"
    cleanup
    exit 1
fi
