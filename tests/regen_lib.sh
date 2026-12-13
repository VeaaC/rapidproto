# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Shared helpers for the three regen scripts (regen_goldens.sh, regen_arenagen_goldens.sh,
# regen_dumpgen_goldens.sh): building a fresh rapidprotoc and syncing the goldens. Sourced, not
# executed; callers run under `set -euo pipefail` from the repo root.

# Build <target> under build/gcc, refusing a renamed or dropped target. Under Makefiles,
# `cmake --build --target X` runs `make X`, which for a removed target with build/gcc/X still on
# disk prints "Nothing to be done" and exits 0, so the goldens would come from that stale binary.
# Ninja rejects an unknown target itself, and its `help` lists only the targets nothing depends
# on, which leaves out everything `all` builds. The check runs only for the other generators.
ensure_gcc_target() {
  local target=$1 generator targets
  generator=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' build/gcc/CMakeCache.txt 2>/dev/null) || true
  if [[ "$generator" != Ninja* ]]; then
    targets=$(cmake --build --preset gcc --target help 2>/dev/null) || true
    if ! grep -qE "(^|\\.\\.\\. )${target}\$" <<<"$targets"; then
      echo "error: '${target}' is not a target of build/gcc" >&2
      echo "note: run cmake --preset gcc" >&2
      exit 1
    fi
  fi
  cmake --build --preset gcc --target "$target" -j"${JOBS:-$(nproc)}" >/dev/null
}

# The generator CLI. The option defaults ON for a top-level build; passing it keeps a cache
# configured otherwise from deciding.
ensure_rapidprotoc() {
  cmake --preset gcc -DRAPIDPROTO_BUILD_TESTS=ON >/dev/null
  ensure_gcc_target rapidprotoc
}

# Copy freshly generated files over the checked-in goldens:
#   sync_goldens <golden-dir> <tmp-dir> <primary-glob> [colocate-glob...]
# Overwrites every checked-in primary golden, keeping subdirectories. Fails when a checked-in
# golden wasn't regenerated (the script needs a new entry) and when the find matches nothing (a
# moved directory or a stale pattern). Then deletes and re-copies the colocated files (shared
# common headers, the dump goldens' arena siblings): they have no list to check against, so a
# schema dropped from the script must not leave a stale one behind.
sync_goldens() {
  local golden=$1 tmp=$2 primary=$3
  shift 3
  local miss=0 g rel c
  while IFS= read -r g; do
    rel="${g#"$golden"/}"
    if [[ -f "$tmp/$rel" ]]; then
      cp "$tmp/$rel" "$g"
    else
      echo "error: $g was not regenerated" >&2
      echo "note: add its schema to ${0##*/}" >&2
      miss=1
    fi
  done < <(find "$golden" -name "$primary")
  if [[ $(find "$golden" -name "$primary" | wc -l) -eq 0 ]]; then
    echo "error: no goldens matching '$primary' under $golden" >&2
    return 1
  fi
  [[ $miss -eq 0 ]] || return 1
  if [[ $# -gt 0 ]]; then
    local find_expr=(-name "$1")
    shift
    local glob
    for glob in "$@"; do
      find_expr+=(-o -name "$glob")
    done
    find "$golden" \( "${find_expr[@]}" \) -delete
    while IFS= read -r c; do
      rel="${c#"$tmp"/}"
      mkdir -p "$golden/$(dirname "$rel")"
      cp "$c" "$golden/$rel"
    done < <(find "$tmp" \( "${find_expr[@]}" \))
  fi
}
