#!/usr/bin/env bash
# Checks the dataset checker itself: it must accept the real engine, and reject
# an executable whose stdout and stderr are exactly right but which exits with
# status 1, or is killed by a signal. The two fakes run the real engine first,
# so only their exit status differs.
#
#   tests/check_datasets_selftest.sh ENGINE [DATA_DIR]
set -uo pipefail

engine="$(readlink -f "${1:?usage: check_datasets_selftest.sh ENGINE [DATA_DIR]}")"
here="$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")"
dir="${2:-$here/data}"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

printf '#!/usr/bin/env bash\n"%s"\nexit 1\n' "$engine" > "$tmp/exits_1"
printf '#!/usr/bin/env bash\nulimit -c 0\n"%s"\nkill -SEGV $$\n' "$engine" > "$tmp/killed"
chmod +x "$tmp/exits_1" "$tmp/killed"

failed=0
# expect NAME EXECUTABLE EXPECTED_STATUS EXPECTED_REASON
expect() {
  local name="$1" exe="$2" expected="$3" reason="$4" status
  bash "$here/check_datasets.sh" "$exe" "$dir" > "$tmp/log" 2>&1
  status=$?
  if [[ $status -eq $expected ]] && { [[ -z "$reason" ]] || grep -q "$reason" "$tmp/log"; }; then
    echo "PASS $name"
  else
    echo "FAIL $name (checker exit status $status)"
    sed 's/^/  /' "$tmp/log"
    failed=1
  fi
}

expect "accepts the real engine" "$engine" 0 ""
expect "rejects correct streams with exit status 1" "$tmp/exits_1" 1 "(exit status 1)"
expect "rejects correct streams from a process killed by SIGSEGV" "$tmp/killed" 1 "(killed by signal 11)"
exit "$failed"
