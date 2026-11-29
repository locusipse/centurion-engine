#!/usr/bin/env bash
# Verifies that CTest registered exactly the Catch2 cases compiled into the
# test binaries, and that there is at least one. A missing or duplicate
# discovery entry can otherwise still produce a green run.
#
# Usage: scripts/check-test-discovery.sh <preset>
set -euo pipefail

preset="${1:?usage: check-test-discovery.sh <preset>}"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${root}/build/${preset}"
manifest="${build}/test-executables.txt"

[[ -f "${manifest}" ]] || { echo "discovery: missing ${manifest}; configure and build first" >&2; exit 1; }

compiled=0
while IFS= read -r exe; do
  [[ -n "${exe}" ]] || continue
  [[ -x "${exe}" ]] || { echo "discovery: test binary not built: ${exe}" >&2; exit 1; }
  count="$("${exe}" --list-tests --verbosity quiet | grep -c .)"
  compiled=$((compiled + count))
done < "${manifest}"

# Unit cases only: integration suites are counted by their own gate.
registered="$(cd "${root}" && ctest --preset "${preset}" -N -L unit | sed -n 's/^Total Tests: //p')"

if [[ "${compiled}" -eq 0 ]]; then
  echo "discovery: no test cases compiled" >&2
  exit 1
fi
if [[ "${compiled}" -ne "${registered}" ]]; then
  echo "discovery: ${compiled} cases compiled but ${registered} registered with CTest" >&2
  exit 1
fi
echo "discovery: ${registered} cases registered, matching the test binaries"
