#!/usr/bin/env bash
# Runs an executable on every tests/data/<name>.in and compares its stdout and
# stderr byte for byte with <name>.out and <name>.err. The executable must also
# exit with status 0: every dataset is valid or recoverable input. (A dataset
# meant to end with another status would need its own expected-status file;
# none does.)
#
#   tests/check_datasets.sh EXECUTABLE [DATA_DIR]
#
# Exit status 0 if every dataset passes, 1 otherwise.
set -uo pipefail

exe="${1:?usage: check_datasets.sh EXECUTABLE [DATA_DIR]}"
dir="${2:-$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/data}"
[[ -x "$exe" ]] || { echo "error: $exe is not an executable" >&2; exit 1; }

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

failed=0
for input in "$dir"/*.in; do
  name="$(basename "$input" .in)"
  "$exe" < "$input" > "$tmp/out" 2> "$tmp/err"
  status=$?
  if [[ $status -eq 0 ]] && cmp -s "$tmp/out" "$dir/$name.out" && cmp -s "$tmp/err" "$dir/$name.err"; then
    echo "PASS $name"
  else
    if ((status > 128)); then
      echo "FAIL $name (killed by signal $((status - 128)))"
    elif ((status != 0)); then
      echo "FAIL $name (exit status $status)"
    else
      echo "FAIL $name"
    fi
    diff "$dir/$name.out" "$tmp/out" | sed 's/^/  stdout: /'
    diff "$dir/$name.err" "$tmp/err" | sed 's/^/  stderr: /'
    failed=1
  fi
done
exit "$failed"

