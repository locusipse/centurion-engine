#!/usr/bin/env bash
# toolchain-probe.sh — verify the pinned toolchain, and watch for reflection.
#
# docs/toolchain-parity.md carries two standing instructions that are easy to
# write down and easy to never do again:
#
#   1. "Re-pin to LLVM 23 as soon as it reaches a stable release" — i.e. notice
#      when the toolchain moves off the pin this project was verified against.
#   2. "Re-run these two probes on every toolchain bump" — i.e. notice the day
#      P2996 reflection becomes available, because that is the day the introspection
#      seam becomes a one-file change worth making.
#
# Both are checks a machine should be doing. This script does them, and
# `make toolchain-check` runs it as one of the local gates.
#
# Exit status:
#   0  toolchain matches the pin (reflection availability is REPORTED, not
#      required — its absence is the documented status quo)
#   1  toolchain drifted off the pin, or is missing
#
# Reflection becoming available is deliberately NOT a failure. Failing on good
# news trains people to ignore the check.

set -uo pipefail

# The pinned major from docs/toolchain-parity.md. Bump this in the same change
# that updates that document, never before it.
readonly PINNED_LLVM_MAJOR=23

readonly LLVM_PREFIX="${ETCLI_LLVM_PREFIX:-/opt/homebrew/opt/llvm}"
readonly CXX="${LLVM_PREFIX}/bin/clang++"

fail() {
	printf 'toolchain-probe: %s\n' "$1" >&2
	exit 1
}

# --- the compiler exists ---------------------------------------------------
if [ ! -x "$CXX" ]; then
	fail "no clang++ at ${CXX}. Install the pinned LLVM (brew install llvm) or
  set ETCLI_LLVM_PREFIX to a different prefix — docs/toolchain-parity.md
  § Platform prefixes."
fi

version_line="$("$CXX" --version | head -1)"
# Homebrew prints "Homebrew clang version 22.1.8"; apt.llvm.org prints
# "Ubuntu clang version 22.1.8". Take the first dotted version on the line.
version="$(printf '%s' "$version_line" | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -1)"
major="${version%%.*}"

printf 'toolchain-probe: %s\n' "$version_line"

# --- the pin still holds ---------------------------------------------------
if [ "$major" != "$PINNED_LLVM_MAJOR" ]; then
	fail "LLVM major ${major} does not match the pin (${PINNED_LLVM_MAJOR}).

  This is not automatically a problem — it is the moment to decide. Re-run
  this script's reflection probes against the new toolchain, re-read
  docs/toolchain-parity.md § Pinned versions, and if the new major is good:
  update PINNED_LLVM_MAJOR here and the version table there IN THE SAME
  CHANGE. Do not bump one without the other."
fi

# --- reflection availability (reported, never required) --------------------
#
# Two independent probes, because they can land separately: the compiler may
# parse ^^T before libc++ ships <meta>, and a partial implementation is not
# something to act on.
probe_dir="$(mktemp -d)"
trap 'rm -rf "$probe_dir"' EXIT

cat >"${probe_dir}/splice.cpp" <<'PROBE'
struct s {
  int a;
};
auto main() -> int {
  constexpr auto r = ^^s;
  (void)r;
}
PROBE

cat >"${probe_dir}/meta.cpp" <<'PROBE'
#include <meta>
auto main() -> int {}
PROBE

splice_ok=no
meta_ok=no
"$CXX" -std=c++26 -stdlib=libc++ -fsyntax-only "${probe_dir}/splice.cpp" >/dev/null 2>&1 && splice_ok=yes
"$CXX" -std=c++26 -stdlib=libc++ -fsyntax-only "${probe_dir}/meta.cpp" >/dev/null 2>&1 && meta_ok=yes

printf 'toolchain-probe: reflection operator (^^T) ... %s\n' "$splice_ok"
printf 'toolchain-probe: <meta> header ............... %s\n' "$meta_ok"

if [ "$splice_ok" = yes ] && [ "$meta_ok" = yes ]; then
	cat <<'ANNOUNCE'

  ============================================================
  P2996 REFLECTION IS AVAILABLE ON THIS TOOLCHAIN.

  This is what the introspection seam has been waiting for. The seam in
  src/etcli-introspect.cppm can now grow a `describe` default
  definition over std::meta::members_of, and every consumer's
  hand-written specialization can be deleted.

  Next steps are written down in docs/roadmap.md § M4.
  Update docs/toolchain-parity.md § "Reflection: not available
  on this pin" — it is now out of date.
  ============================================================

ANNOUNCE
elif [ "$splice_ok" = yes ] || [ "$meta_ok" = yes ]; then
	cat <<'PARTIAL'

  Note: reflection support is PARTIAL on this toolchain — one probe passed
  and one did not. Do not start the reflection swap on a partial
  implementation; wait for both, and record the split in
  docs/toolchain-parity.md so the next reader knows it was observed.

PARTIAL
fi

exit 0
