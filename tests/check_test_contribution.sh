#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Checks that every tests/test_*.cpp contributes at least one test case to the suite binary. The
# fixtures stage only proves each file is listed and compiled, so an emptied file, a deleted
# TEST_CASE or an `#if 0` around one would stay green. The floor is per file, so it needs no
# update when tests are added.
#
#   tests/check_test_contribution.sh <rapidproto_tests>
#
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1
bin="${1:?usage: check_test_contribution.sh <rapidproto_tests>}"

# Any filter includes hidden tests (Catch2 excludes them only when no filter parses), so `*` would
# do; `[.]` spells out the intent. An unparseable spec falls back to the default without an error,
# and under it the all-hidden test_integration.cpp ([.corpus]) would read as contributing
# nothing. The hidden-tag check below catches that fallback.
if ! listing=$("$bin" --list-tests -r xml '*,[.]' 2>&1); then
  echo "error: $bin --list-tests failed:"
  tail -3 <<<"$listing"
  exit 1
fi
mapfile -t contributing < <(sed -n 's|.*<File>\(.*\)</File>.*|\1|p' <<<"$listing" | sort -u)
# An empty or reshaped listing (Catch2 renaming its XML elements) and an empty source glob mean
# the scan broke, not that sources lost their cases. Checked before the hidden-tag check, so an
# empty listing is blamed on the listing rather than the spec.
if [[ ${#contributing[@]} -lt 10 ]]; then
  echo "error: the test listing names ${#contributing[@]} source files, expected at least 10"
  echo "note: check that the binary lists its tests and that Catch2's XML elements are unchanged"
  exit 1
fi
# Anchored to the Tags element, so a test named with the literal text `[.]` doesn't count as a
# hidden case.
if ! grep -q '<Tags>[^<]*\[\.\]' <<<"$listing"; then
  echo "error: no hidden-tagged case in the listing, so '*,[.]' fell back to the default filter"
  echo "note: if the suite no longer has a hidden case, change this check"
  exit 1
fi

missing=()
total=0
for src in tests/test_*.cpp; do
  total=$((total + 1))
  base=$(basename "$src")
  hit=0
  for f in "${contributing[@]}"; do
    if [[ "$f" == */tests/"$base" ]]; then
      hit=1
      break
    fi
  done
  [[ $hit -eq 1 ]] || missing+=("$src")
done
if [[ $total -lt 10 ]]; then
  echo "error: tests/test_*.cpp matched $total files, expected at least 10"
  exit 1
fi
# Every source caseless means the path comparison broke (the listing's paths no longer end in
# tests/<basename>), not that the whole suite vanished.
if [[ ${#missing[@]} -eq $total ]]; then
  echo "error: no test source matches a path in the listing; the listing's path shape changed"
  exit 1
fi
# The -gt guard rather than a bare expansion: "${missing[@]}" on an empty array errors under
# set -u on bash 4.0-4.3 (mapfile above rules out anything older).
[[ ${#missing[@]} -gt 0 ]] && for src in "${missing[@]}"; do
  echo "error: $src contributes no test case"
  echo "note: restore its TEST_CASEs, or add it to rapidproto_tests in CMakeLists.txt"
done
[[ ${#missing[@]} -eq 0 ]] || exit 1
echo "test contribution: all $total test sources contribute cases"
