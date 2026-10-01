#!/usr/bin/env bash
# An allocation failure must end the program with "Error: fatal: out of memory"
# on stderr and exit status 2, not with an uncaught exception and an abort:
#   1. at startup: the engine under an address-space limit too small for its
#      preallocated book;
#   2. while running: fatal_alloc_probe, which requests an impossible allocation
#      after the same process setup as the executables.
#
#   tests/check_fatal_errors.sh ENGINE PROBE [DATA_DIR]
#
# Not for sanitizer builds: they reserve far more address space than the limit
# and handle impossible allocations themselves.
set -uo pipefail

engine="${1:?usage: check_fatal_errors.sh ENGINE PROBE [DATA_DIR]}"
probe="${2:?usage: check_fatal_errors.sh ENGINE PROBE [DATA_DIR]}"
dir="${3:-$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/data}"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
failed=0

# expect NAME STATUS EXPECTED_STDOUT
expect() {
  local name="$1" status="$2" expected_out="$3"
  if [[ "$status" -eq 2 ]] && [[ "$(cat "$tmp/err")" == "Error: fatal: out of memory" ]] &&
     [[ "$(cat "$tmp/out")" == "$expected_out" ]]; then
    echo "PASS $name"
  else
    echo "FAIL $name (exit status $status)"
    sed 's/^/  stdout: /' "$tmp/out"
    sed 's/^/  stderr: /' "$tmp/err"
    failed=1
  fi
}

(ulimit -v 65536; "$engine" < "$dir/spec_example.in" > "$tmp/out" 2> "$tmp/err")
expect "out of memory at startup (64 MiB address-space limit)" "$?" ""

"$probe" > "$tmp/out" 2> "$tmp/err"
expect "out of memory while running" "$?" "before the failed allocation"

exit "$failed"
