#!/usr/bin/env bash
# The swift-caller example's test (README.md): builds the Swift package, runs its tests against the golden frames, then
# runs the daemon, the Swift worker and the Swift caller as real processes.
#
# Usage: test.sh <centurion-workflow> <scratch directory>
set -euo pipefail

workflow="${1:?usage: test.sh <centurion-workflow> <scratch directory>}"
scratch="${2:?usage: test.sh <centurion-workflow> <scratch directory>}"
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

swift build --package-path "${here}" --scratch-path "${scratch}" -q
swift test --package-path "${here}" --scratch-path "${scratch}" -q
caller="$(swift build --package-path "${here}" --scratch-path "${scratch}" --show-bin-path)/swift-caller"

# A short directory: socket paths are limited to 103 bytes.
run="$(mktemp -d /tmp/esc-XXXXXX)"
pids=()
cleanup() {
  for pid in "${pids[@]}"; do kill "${pid}" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf "${run}"
}
trap cleanup EXIT

database="${run}/engine.db"
"${workflow}" --database "${database}" serve --remote-contracts "${here}/contracts.json" 2>"${run}/daemon.log" &
pids+=($!)
for _ in $(seq 200); do [[ -S "${database}.sock" ]] && break; sleep 0.05; done
[[ -S "${database}.sock" ]] || { cat "${run}/daemon.log" >&2; echo "the daemon did not start" >&2; exit 1; }

"${caller}" worker "${database}.sock" 2>"${run}/worker.log" &
pids+=($!)

out="$("${caller}" start "${database}.sock" app "${here}/caption.lua" '{"photo":"IMG_0001.HEIC","tags":["beach","sunset"]}')"
echo "${out}"
expect() {
  [[ "${out}" == *"$1"* ]] || { echo "expected $1 in: ${out}" >&2; cat "${run}"/*.log >&2; exit 1; }
}
expect '"status":"completed"'
expect '"end":"terminal"'
expect '"caption":"IMG_0001: beach, sunset"'
expect '"by":"swift"'

# Scope `app` over the socket and `--principal app` on the CLI are one owner (ADR-0027).
run_id="$(sed -n 's/.*"id":"\([^"]*\)".*/\1/p' <<<"${out}")"
shown="$("${workflow}" --database "${database}" --principal app run show "${run_id}")"
[[ "${shown}" == *completed* ]] || { echo "run show as app: ${shown}" >&2; exit 1; }
listed="$("${workflow}" --database "${database}" --principal other run list)"
[[ "${listed}" != *"${run_id}"* ]] || { echo "another principal lists the run: ${listed}" >&2; exit 1; }
echo "swift-caller: ok"
