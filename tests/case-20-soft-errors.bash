#!/usr/bin/env bash
# Warning-level argument failures must not hide unrelated usage errors.
source tests/common.bash

work=$(mktemp -d "${TMPDIR:-/tmp}/lsof-soft-errors.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
touch "$work/file" || exit 1
missing=$work/missing
long_path=$(printf 'a%.0s' {1..5000})

check_output() {
    local expected=$1
    shift
    local output status expected_status=1
    [[ $expected == help ]] && expected_status=0
    output=$("$lsof" "$@" 2>&1)
    status=$?
    if [[ $status -ne $expected_status ]]; then
        echo "unexpected exit status $status: $*"
        return 1
    fi
    case $expected in
        quiet)
            [[ -z $output ]] && return 0
            ;;
        warning)
            [[ $output == *WARNING:* && $output == *usage:* ]] && return 0
            ;;
        diagnostic)
            [[ $output == *WARNING:* && $output != *usage:* ]] && return 0
            ;;
        usage|help)
            [[ $output == *usage:* ]] && return 0
            ;;
    esac
    echo "expected $expected output: $*"
    echo "$output"
    return 1
}

{
    for option in +d +D; do
        for path in "$missing" "$work/file"; do
            check_output warning "$option" "$path" || exit 1
            for flag in -w -t; do
                check_output quiet "$flag" "$option" "$path" || exit 1
                # A later flag suppresses usage, not an already printed warning.
                check_output diagnostic "$option" "$path" "$flag" || exit 1
                # Illegal FD ranges are portable hard argument errors.
                check_output usage "$flag" -d 3-1 "$option" "$path" || exit 1
                check_output usage "$flag" "$option" "$path" -d 3-1 || exit 1
                check_output help "$flag" "$option" "$path" -h || exit 1
            done
        done
    done
    check_output quiet -w +d "$missing" +D "$missing" || exit 1
    check_output usage -w +D "$missing" +w || exit 1
    # Missing option arguments are syntax errors, so -w must not hide usage.
    for option in +d +D; do
        check_output usage -w "$option" || exit 1
        check_output usage -w "$option" "" || exit 1
        check_output usage "$option" "" || exit 1
    done
    if "$lsof" -h 2>&1 | grep -q -- '+|-e s'; then
        for arg in "" relative; do
            check_output usage -w -e "$arg" || exit 1
            check_output usage -e "$arg" || exit 1
        done
        # A syntactically valid but unmounted -e path remains a hard error.
        check_output usage -e "$missing" || exit 1
        check_output usage -w -e "$missing" || exit 1
        # A path too long makes Readlink() fail: a warning-level runtime error.
        long_abs=/${long_path}
        check_output usage -e "$long_abs" || exit 1
        check_output quiet -w -e "$long_abs" || exit 1
    fi
    # Readlink() failures are runtime soft errors, not argument syntax errors.
    for option in +d +D; do
        check_output usage "$option" "$long_path" || exit 1
        check_output quiet -w "$option" "$long_path" || exit 1
    done
    # Mixing inclusions and exclusions is also a syntax error, not a runtime
    # failure, so usage is shown even when warnings are suppressed.
    for list in '0,^1' '0,^1-2'; do
        check_output usage -w -d "$list" || exit 1
        check_output usage -d "$list" || exit 1
    done
    # Hard errors must win in either order within one FD list.
    check_output usage -w -d '0,^1,3-1' || exit 1
    check_output usage -w -d '0,3-1,^1' || exit 1
    # Following directory symlinks must terminate even when they form cycles.
    if command -v python3 >/dev/null 2>&1; then
        mkdir "$work/tree" || exit 1
        ln -s . "$work/tree/back1" || exit 1
        ln -s . "$work/tree/back2" || exit 1
        ln -s .. "$work/tree/parent" || exit 1
        python3 - "$lsof" "$work" <<'PY' || exit 1
import os
import subprocess
import sys

tree = os.path.join(sys.argv[2], "tree")
# Exercise hash growth as well as repeated links to already visited directories.
for i in range(160):
    os.mkdir(os.path.join(tree, f"dir{i}"))
    os.symlink(f"dir{i}", os.path.join(tree, f"alias{i}"))
with open(os.path.join(sys.argv[2], "file")) as f, \
        open(os.path.join(tree, "dir159", "file"), "w") as nested:
    for prefix in ([], ["+d", sys.argv[2]]):
        result = subprocess.run(
            [sys.argv[1], "-w", "-a", "-p", str(os.getpid()), "-Ff"] +
            prefix + ["-x", "l", "+D", tree],
            capture_output=True, text=True, timeout=5)
        assert result.returncode in (0, 1), (result.returncode, result.stderr)
        for fd in (f.fileno(), nested.fileno()):
            assert f"f{fd}\n" in result.stdout, result.stdout
print("PASS: recursive symlink search terminates and finds linked files")
PY
    fi
    echo "soft-error argument tests passed"
} > "$report" 2>&1
