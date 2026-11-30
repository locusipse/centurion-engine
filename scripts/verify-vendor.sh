#!/usr/bin/env bash
# Verifies that a committed vendor/ tree is byte-for-byte identical to its
# pinned upstream archive: downloads the archive, checks its SHA256, extracts
# it and compares every file. Needs network access.
#
# Usage: scripts/verify-vendor.sh <archive-url> <sha256> <vendor-dir>
#   e.g. scripts/verify-vendor.sh \
#          https://codeload.github.com/libsdl-org/SDL/tar.gz/refs/tags/release-3.4.20 \
#          5cb56d4223a41283f3c2baf6f1263fba171692409ae405a50417a7c8e7e28deb \
#          vendor/sdl3/7699
set -euo pipefail

url="${1:?usage: verify-vendor.sh <archive-url> <sha256> <vendor-dir>}"
expected="${2:?usage: verify-vendor.sh <archive-url> <sha256> <vendor-dir>}"
tree="${3:?usage: verify-vendor.sh <archive-url> <sha256> <vendor-dir>}"

[[ -d "${tree}" ]] || { echo "verify-vendor: no such directory: ${tree}" >&2; exit 1; }

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

curl -fsSL -o "${work}/archive.tgz" "${url}"
actual="$(shasum -a 256 "${work}/archive.tgz" | cut -d' ' -f1)"
if [[ "${actual}" != "${expected}" ]]; then
  echo "verify-vendor: archive SHA256 ${actual} does not match pinned ${expected}" >&2
  exit 1
fi

mkdir "${work}/src"
if [[ "${url}" == *.zip ]]; then
  # A zip (the SQLite amalgamation) holds one top-level directory, like a tarball.
  mkdir "${work}/unzipped"
  unzip -q "${work}/archive.tgz" -d "${work}/unzipped"
  shopt -s dotglob
  mv "${work}"/unzipped/*/* "${work}/src/"
  shopt -u dotglob
else
  tar -xzf "${work}/archive.tgz" -C "${work}/src" --strip-components=1
fi

if ! diff -r "${work}/src" "${tree}"; then
  echo "verify-vendor: ${tree} differs from ${url}" >&2
  exit 1
fi

# Confirm git tracks every file and symlink, including ones hidden by upstream
# .gitignore files.
root="$(git -C "${tree}" rev-parse --show-toplevel)"
tracked="$(git -C "${root}" ls-files -- "$(cd "${tree}" && pwd -P | sed "s|^$(cd "${root}" && pwd -P)/||")" | wc -l | tr -d ' ')"
files="$(cd "${work}/src" && find . \( -type f -o -type l \) | wc -l | tr -d ' ')"
if [[ "${tracked}" -ne "${files}" ]]; then
  echo "verify-vendor: archive has ${files} files but git tracks ${tracked} under ${tree}; use git add -f" >&2
  exit 1
fi

# Confirm the committed bytes (the index) equal the archive's, not only the
# working tree. Upstream .gitattributes files inside a vendored tree (for
# example `* text=auto`) make git rewrite line endings when a file is
# added, so a fresh clone would differ from the archive.
prefix="$(cd "${tree}" && pwd -P | sed "s|^$(cd "${root}" && pwd -P)/||")"
mismatched=0
while IFS= read -r -d '' file; do
  rel="${file#./}"
  expected_blob="$(git -C "${root}" hash-object --no-filters "${work}/src/${rel}")"
  staged_blob="$(git -C "${root}" ls-files -s -- "${prefix}/${rel}" | awk '{print $2}')"
  if [[ "${expected_blob}" != "${staged_blob}" ]]; then
    echo "verify-vendor: ${prefix}/${rel} is committed with different bytes (line endings?)" >&2
    mismatched=$((mismatched + 1))
  fi
done < <(cd "${work}/src" && find . -type f -print0)
# A symlink is committed as mode 120000 with its link text as the blob.
# git hash-object reads through a link, so staging one by hand with it
# commits the target's contents instead.
while IFS= read -r -d '' link; do
  rel="${link#./}"
  expected_blob="$(printf '%s' "$(readlink "${work}/src/${rel}")" | git -C "${root}" hash-object --stdin)"
  staged="$(git -C "${root}" ls-files -s -- "${prefix}/${rel}" | awk '{print $1 " " $2}')"
  if [[ "${staged}" != "120000 ${expected_blob}" ]]; then
    echo "verify-vendor: ${prefix}/${rel} is not committed as the symlink the archive holds" >&2
    mismatched=$((mismatched + 1))
  fi
done < <(cd "${work}/src" && find . -type l -print0)
if [[ "${mismatched}" -ne 0 ]]; then
  echo "verify-vendor: ${mismatched} file(s) differ in the index; stage files with git hash-object -w --no-filters" \
    "and symlinks with printf '%s' \"\$(readlink <link>)\" | git hash-object -w --stdin, then git update-index --cacheinfo" >&2
  exit 1
fi

echo "verify-vendor: ${tree} matches the pinned archive (${files} files, all tracked)"
