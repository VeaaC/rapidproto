#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# The `names` stage: checks end to end that the CLI and the CMake helper agree about generated
# files.
#
#   1. Prediction parity: in fallback mode (no generator binary at configure) the helper predicts
#      the header path the CLI writes; 18 shapes compare the two rules.
#   2. The CLI's refusals: inputs it can't name unambiguously, bad decode profiles, and schemas
#      the C++ headers can't express.
#   3. NAMESPACE_PREFIX passed through the helper, empty values refused, and values CMake reads as
#      false (`N`, `OFF`) taken as given.
#   4. The declared outputs in both modes: in query mode (--list-outputs) a second build is a
#      no-op and every deleted output comes back; fallback mode declares a smaller set. Also the
#      configure-time refusals (a broken schema, a broken install, a generator with no location,
#      a failing or crashing generator, a cross build, a shared OUT_DIR, a repeated target name),
#      a directory with an unbalanced `[`, and the fallback for a generated entry.
#   5. A compile of generated output under a dotted member-reserved prefix.
#
# `rapidproto_generate()` declares those paths as a custom command's OUTPUT, so where the two
# disagree the declared output is never created and the target regenerates on every build (Ninja
# doesn't even error). The two rules live in different languages, `_rapidproto_output_header` in
# cmake/rapidproto-generate.cmake and `canonical_entry_name` with `header_path` in the CLI, so
# only this check keeps them in step. A symlinked entry whose link name differs from its target's
# is the kind of shape that splits them: resolve the link on one side only and the names differ.
#
# Each case below is a shape where the two rules could diverge. The check runs the real CLI, sees
# which header appeared, asks the real helper what it predicted, and compares.
#
#   tests/check_generate_names.sh <rapidprotoc>
#
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${1:-$ROOT/build/gcc/rapidprotoc}"
HELPER="$ROOT/cmake/rapidproto-generate.cmake"

if [[ ! -x "$BIN" ]]; then
  echo "error: $BIN is not executable"; echo "note: build rapidprotoc first"; exit 1
fi
# Absolute: the `relative` cases below run the CLI from $WORK, where a relative $BIN would not
# resolve.
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
if ! command -v cmake >/dev/null 2>&1; then
  echo "error: cmake not found"; exit 1
fi

WORK="$(mktemp -d "$ROOT/build/generate-names.XXXXXX")" || {
  echo "error: cannot create a work directory under $ROOT/build"; exit 1; }
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/real" "$WORK/link" "$WORK/nested/sub"
printf 'syntax = "proto3";\nmessage Aaa { int32 x = 1; }\n' >"$WORK/real/aaa.proto"
printf 'syntax = "proto3";\nmessage Sub { int32 x = 1; }\n' >"$WORK/nested/sub/deep.proto"
ln -s ../real/aaa.proto "$WORK/link/alias.proto"   # link name differs from its target's
ln -s aaa.proto "$WORK/real/sibling.proto"         # link beside its target, under the import dir
ln -sfn nested "$WORK/nesteddir_link"              # a symlinked import directory
mkdir -p "$WORK/top" "$WORK/dotdir/..x"
ln -sfn ../nested "$WORK/top/lnk"                  # a symlinked directory inside an import dir
printf 'syntax = "proto3";\nmessage Dx { int32 x = 1; }\n' >"$WORK/dotdir/..x/a.proto"
ln -sfn ..x "$WORK/dotdir/..l"                     # names that start with `..` but go down
ln -sfn dotdir "$WORK/dotdir_link"
printf 'syntax = "proto3";\nmessage Dotted { int32 x = 1; }\n' >"$WORK/nested/a.proto.proto"

# case = <proto path>|<import dirs, space-separated>[|generated|relative]. Paths are relative to
# $WORK and passed absolute, as rapidproto_generate does. `generated` means the entry doesn't exist
# when the helper predicts and is created before the CLI runs: a .proto another build rule makes,
# where the helper sees a path CMake can't resolve yet. It is the only way to see that REALPATH
# leaves an absent path unresolved while the CLI resolves it at build time. Those entries are
# spelled under the real directory, with the import dir its link, so the path as given lies under no
# import dir and both sides fall back to the resolved paths.
#
# Every case must be able to fail. A symlinked import dir with a top-level entry can't (the right
# answer and the fallback answer are both the basename), so that fixture is one directory deep.
cases=(
  "real/aaa.proto|real"                        # plain: entry under its import dir
  "nested/sub/deep.proto|nested"               # under the import dir, in a subdirectory
  "link/alias.proto|link"                      # symlinked entry, target outside the dir: as given
  "real/sibling.proto|real"                    # symlinked entry resolving inside the import dir
  "nesteddir_link/sub/deep.proto|nesteddir_link"  # symlinked import dir, entry one level down
  "top/lnk/sub/deep.proto|top"                 # through a linked dir: as given, not resolved
  "nested/sub/deep.proto|nesteddir_link"       # spelled under the target of the import dir's link
  "real/aaa.proto|nested"                      # entry under an import dir that does not hold it
  "nested/sub/gen.proto|nesteddir_link|generated"  # not on disk when the helper predicts
  "nested/deep/x/gen2.proto|nesteddir_link|generated"  # ...with whole directories missing
  # Two overlapping import dirs: the rule is the first match in -I order, so these two cases differ
  # only in that order and pin both it and the loop's early exit.
  "nested/sub/deep.proto|nested nested/sub"
  "nested/sub/deep.proto|nested/sub nested"
  "nested/a.proto.proto|nested"                # ".proto" mid-name: only the trailing one is stripped
  "dotdir/..l/a.proto|dotdir"                  # `..l`, a link, as given: not a step up
  "dotdir/..x/a.proto|dotdir_link"             # `..x` with links resolved: not a step up either
  # Relative spellings. Every case above passes an absolute path, as CMake does, so none of them
  # sees what the CLI does with a relative one, which nothing else checks. The CLI names an entry
  # under no -I by its absolute path, so it falls back to a basename (what the helper predicts for
  # the same file) rather than the given path, which would become the header's location and could
  # point outside the out-dir.
  "real/aaa.proto|nested|relative"              # under no -I: basename, not `real/aaa.rp.hpp`
  "nested/sub/deep.proto|nested|relative"       # under an -I: keeps its import-relative subpath
  "top/lnk/sub/deep.proto|top|relative"         # through a linked dir, spelled relative
)

fail=0
for case in "${cases[@]}"; do
  IFS='|' read -r rel_proto rel_import mode <<<"$case"
  proto="$WORK/$rel_proto"
  mode="${mode:-}"
  # One or more import dirs, in -I order; the helper takes them as a CMake list.
  imports=()
  for dir in $rel_import; do imports+=("$WORK/$dir"); done
  cli_includes=()
  for dir in "${imports[@]}"; do cli_includes+=(-I "$dir"); done
  helper_dirs=$(printf '%s;' "${imports[@]}"); helper_dirs="${helper_dirs%;}"

  # For a generated entry the helper predicts before the file exists: CMake resolves paths at
  # configure time and the CLI at build time. Its directories must be absent too, since REALPATH
  # gives up at the first missing component, and a case whose parents exist can't catch a helper
  # that resolves only one level up.
  if [[ "$mode" == generated ]]; then
    rm -f "$proto"
    rmdir -p --ignore-fail-on-non-empty "$(dirname "$proto")" 2>/dev/null || true
  fi

  cat >"$WORK/predict.cmake" <<CMAKE
include("$HELPER")
_rapidproto_output_header(h "$proto" ".rp.hpp" "" "$helper_dirs")
message("\${h}")
CMAKE
  if ! predicted=$(cmake -P "$WORK/predict.cmake" 2>&1); then
    echo "error: the CMake helper failed on $rel_proto:"; tail -3 <<<"$predicted"; fail=1; continue
  fi
  predicted="${predicted#/}"  # out_dir is empty above, so the result starts with the separator

  if [[ "$mode" == generated ]]; then
    mkdir -p "$(dirname "$proto")"
    printf 'syntax = "proto3";\nmessage Gen { int32 x = 1; }\n' >"$proto"
  fi

  out="$WORK/out"
  rm -rf "$out"
  if [[ "$mode" == relative ]]; then
    # Spelled relative, from $WORK; the helper still gets the absolute path, as CMake gives it.
    rel_includes=()
    for dir in $rel_import; do rel_includes+=(-I "$dir"); done
    cli_log=$(cd "$WORK" && "$BIN" --arena "${rel_includes[@]}" --out-dir "$out" "$rel_proto" 2>&1)
  else
    cli_log=$("$BIN" --arena "${cli_includes[@]}" --out-dir "$out" "$proto" 2>&1)
  fi
  if [[ -n "$cli_log" ]] && grep -qE "(^|: )error: " <<<"$cli_log"; then
    echo "error: rapidprotoc failed on $rel_proto:"; tail -3 <<<"$cli_log"; fail=1; continue
  fi
  # The decoder header, relative to the out-dir. The CLI writes one per file in the closure, so
  # every case here uses an entry with no imports; the headers under rapidproto/ are the runtime it
  # also drops, never decoders.
  written=$(cd "$out" 2>/dev/null && find . -name '*.rp.hpp' -not -path './rapidproto/*' | sed 's|^\./||')
  if [[ -z "$written" ]]; then
    echo "error: rapidprotoc wrote no decoder header for $rel_proto"; fail=1; continue
  fi
  if [[ $(wc -l <<<"$written") -ne 1 ]]; then
    echo "error: rapidprotoc wrote more than one decoder header for $rel_proto:"
    sed 's/^/   /' <<<"$written"; fail=1; continue
  fi

  if [[ "$written" != "$predicted" ]]; then
    echo "error: $rel_proto (-I $rel_import): rapidprotoc wrote '$written'," \
         "the helper predicts '$predicted'"
    fail=1
  fi
done

# ...and the CLI refuses what it can't name unambiguously. The comparisons above can't see these,
# since they live in the driver: removing the checks from main.cpp would leave every name match
# green while headers overwrite each other or land wherever a `..` points.
mkdir -p "$WORK/cwd" "$WORK/c1" "$WORK/c2" "$WORK/isub" "$WORK/iup" "$WORK/sh1" "$WORK/sh2"
printf 'syntax = "proto3";\nmessage S1 { int32 a = 1; }\n' >"$WORK/sh1/b.proto"
printf 'syntax = "proto3";\nmessage S2 { int32 b = 1; }\n' >"$WORK/sh2/b.proto"
printf 'syntax = "proto3";\nmessage C1 { int32 a = 1; }\n' >"$WORK/c1/dup.proto"
printf 'syntax = "proto3";\nmessage C2 { int32 b = 1; }\n' >"$WORK/c2/dup.proto"
printf 'syntax = "proto3";\nmessage U { int32 x = 1; }\n' >"$WORK/iup/u.proto"
printf 'syntax = "proto3";\nimport "../iup/u.proto";\nmessage R { U u = 1; }\n' >"$WORK/isub/root.proto"
printf '# lean\ndrop C1.nope\n' >"$WORK/c1/bad.modes"
printf 'syntax = "proto3";\nmessage A { B.Inner x = 1; message Inner {} }\nmessage B { A.Inner y = 1; message Inner {} }\n' >"$WORK/c1/nest.proto"
printf 'syntax = "proto3";\nmessage O {\n message A { B.BI x = 1; message AI {} }\n message B { C.CI y = 1; message BI {} }\n message C { A.AI z = 1; message CI {} }\n}\n' >"$WORK/c1/chain.proto"
printf 'syntax = "proto3";\nmessage A { B b = 1; message AI { int32 v = 1; } }\nmessage B { A.AI ai = 1; }\n' >"$WORK/c1/byval.proto"
printf 'syntax = "proto3";\nmessage A { A.B.C c = 1; message B { A a = 1; message C { int32 v = 1; } } }\n' >"$WORK/c1/inner.proto"
printf 'syntax = "proto3";\nmessage A { int32 x = 1; message B { oneof o { C.D d = 1; } message C { message D { C c = 1; } } } }\n' >"$WORK/c1/union.proto"
printf 'syntax = "proto3";\nmessage A { int32 x = 1;\n message X { A a = 1; message Y { X x = 1; C.D d = 2; message C { message D { C c = 1; } } } }\n message P { A a = 1; X.Y y = 2; } }\n' >"$WORK/c1/waits.proto"

# After the five naming refusals come refusals of other kinds that only a run of the CLI reaches.
# <label>|<expected error fragment>|<expected note fragment, or empty>|<args...>
refusals=(
  "two schemas, one header|both generate|note: add an -I directory|--out-dir $WORK/cwd/o1 $WORK/c1/dup.proto $WORK/c2/dup.proto"
  "two schemas, one name|relative to the include paths|note: pick -I directories|-I $WORK/c1 -I $WORK/c2 --out-dir $WORK/cwd/o2 $WORK/c1/dup.proto $WORK/c2/dup.proto"
  "an entry an earlier -I shadows|is shadowed by|note: pass|-I $WORK/sh1 -I $WORK/sh2 --out-dir $WORK/cwd/o15 $WORK/sh2/b.proto"
  "a missing entry named like another|cannot read||-I $WORK/c1 -I $WORK/sh1 --out-dir $WORK/cwd/o16 $WORK/c1/dup.proto $WORK/sh1/dup.proto"
  "import escaping the out-dir|would land outside --out-dir|note: pass an -I directory above it|-I $WORK/isub --out-dir $WORK/cwd/o3 $WORK/isub/root.proto"
  "profile flag without the arena decoder|applies only to the arena decoder|note: add --arena|--stream --drop C1.a --out-dir $WORK/cwd/o4 $WORK/c1/dup.proto"
  "directory as a decode profile|is a directory||--field-modes $WORK/c1 --out-dir $WORK/cwd/o5 $WORK/c1/dup.proto"
  "decode profile entry naming nothing|bad.modes:2:6: error: no field or type named 'C1.nope'||--field-modes $WORK/c1/bad.modes --out-dir $WORK/cwd/o6 $WORK/c1/dup.proto"
  "siblings using each other's nested types|'A' and 'B' each need the other defined first|note: move a type|--stream --out-dir $WORK/cwd/o7 $WORK/c1/nest.proto"
  "the same, for the arena decoder|'A' and 'B' each need the other defined first|note: move a type|--out-dir $WORK/cwd/o8 $WORK/c1/nest.proto"
  "a chain of three nested siblings|'O.A' and 'O.C' each need the other defined first|note: move a type|--out-dir $WORK/cwd/o9 $WORK/c1/chain.proto"
  "a sibling stored by value in the arena decoder|'A' and 'B' each need the other defined first|note: move a type|--out-dir $WORK/cwd/o10 $WORK/c1/byval.proto"
  "a message using a type nested in a class that stores it|'A' and 'A.B' each need the other defined first|note: move a type|--out-dir $WORK/cwd/o12 $WORK/c1/inner.proto"
  "a union member that needs its class first|'A.B' and 'A.B.C.D' each need the other defined first|note: move a type|--out-dir $WORK/cwd/o13 $WORK/c1/union.proto"
  "classes put off waiting on each other|'A.X.Y' and 'A.X.Y.C.D' each need the other defined first|note: move a type|--out-dir $WORK/cwd/o14 $WORK/c1/waits.proto"
  "the same refusal in a dry run|'A' and 'B' each need the other defined first|note: move a type|--list-outputs --out-dir $WORK/cwd/o11 $WORK/c1/nest.proto"
)
# The missing-entry case with a file that exists but doesn't open. Root opens any file.
if [[ $(id -u) != 0 ]]; then
  mkdir -p "$WORK/ur"
  printf 'syntax = "proto3";\nmessage U {}\n' >"$WORK/ur/dup.proto"
  chmod 000 "$WORK/ur/dup.proto"
  refusals+=("an entry that doesn't open, named like another|cannot read||-I $WORK/c1 -I $WORK/ur --out-dir $WORK/cwd/o17 $WORK/c1/dup.proto $WORK/ur/dup.proto")
fi
for spec in "${refusals[@]}"; do
  IFS='|' read -r label want note args <<<"$spec"
  # shellcheck disable=SC2086  # args is an argument list meant to be word-split
  if "$BIN" $args >"$WORK/refuse.log" 2>&1; then
    echo "error: $label: rapidprotoc accepted it"; fail=1
  elif ! grep -qF "$want" "$WORK/refuse.log" || ! grep -qF "$note" "$WORK/refuse.log"; then
    echo "error: $label: refused without the expected diagnostic ('$want', '$note'):"
    tail -3 "$WORK/refuse.log"; fail=1
  fi
done
# A refused run is inert: every check runs before the first write.
stray=$(find "$WORK/cwd" -name '*.rp*.hpp' 2>/dev/null)
if [[ -n "$stray" ]]; then
  echo "error: a refused run still wrote:"; sed 's/^/   /' <<<"$stray"; fail=1
fi
# The by-value case is the arena decoder's alone: the streaming decoder names a sibling through its
# forward declaration, so --stream alone accepts the schema.
if ! "$BIN" --stream --out-dir "$WORK/stream_only" "$WORK/c1/byval.proto" >"$WORK/refuse.log" 2>&1; then
  echo "error: --stream refused byval.proto, which only the arena decoder can't express:"
  tail -3 "$WORK/refuse.log"; fail=1
fi

# Write a fixture project into <dir>: the generator target in one of its two real shapes,
# `imported` (find_package users: the query path) or `alias` (in-tree or FetchContent: the
# fallback path), an explicit IMPORTED_LOCATION for broken-install shapes, or `none` for no
# generator target; then the include and the caller's lines. Every fixture goes through this
# function, so their boilerplate can't drift apart.
write_fixture() {
  local dir="$1" shape="$2"
  shift 2
  mkdir -p "$dir"
  {
    echo 'cmake_minimum_required(VERSION 3.16)'
    echo 'project(fixture CXX)'  # a fixed name: one taken from the directory would carry its
                                # spelling (spaces, leaked variables) into the language list
    case "$shape" in
      imported)
        echo "add_executable(rapidproto::rapidprotoc IMPORTED GLOBAL)"
        echo "set_target_properties(rapidproto::rapidprotoc PROPERTIES IMPORTED_LOCATION \"$BIN\")"
        ;;
      alias)
        printf 'int main() { return 0; }\n' >"$dir/dummy.cpp"
        echo "add_executable(rapidprotoc_local dummy.cpp)"
        echo "add_executable(rapidproto::rapidprotoc ALIAS rapidprotoc_local)"
        ;;
      none) ;;  # no generator target at all
      *)  # an explicit location, e.g. a path that does not exist
        echo "add_executable(rapidproto::rapidprotoc IMPORTED GLOBAL)"
        echo "set_target_properties(rapidproto::rapidprotoc PROPERTIES IMPORTED_LOCATION \"$shape\")"
        ;;
    esac
    echo "include(\"$HELPER\")"
    printf '%s\n' "$@"
  } >"$dir/CMakeLists.txt"
}

# Configure <dir> expecting a failure whose output contains <fragment>, and not [unwanted] if
# given; a clean configure or another diagnostic is a finding. The reason for each expected
# failure is at its call site.
expect_configure_failure() {
  local dir="$1" fragment="$2" label="$3" unwanted="${4:-}" out
  if out=$(cmake -S "$dir" -B "$dir/b" 2>&1); then
    echo "error: $label: configured, but must be refused"
    fail=1
  elif ! grep -q "$fragment" <<<"$out"; then
    echo "error: $label: refused without the expected diagnostic ('$fragment'):"
    tail -3 <<<"$out"
    fail=1
  elif [[ -n "$unwanted" ]] && grep -q "$unwanted" <<<"$out"; then
    echo "error: $label: refused, but the output also has '$unwanted'"
    fail=1
  fi
}

# ...and the helper passes NAMESPACE_PREFIX through as written. Nothing else in the tree uses the
# keyword, so this covers both halves: the value reaching the CLI at all (CMake reads `N`, `no`,
# `off` and `0` as false, so a truth test would drop them), and the refusal of an explicit empty
# one.
#
# Configure only, then read the generated build system: that is where the flag ends up, and it
# needs no compiler. A full build would take minutes to check an argument.
cmake_case() {
  local label="$1" arg="$2" want="$3"
  # A separate statement: in `local a="$1" b="$a"`, bash expands both words before `local`
  # assigns either, so `b` would pick up an outer `a` left over from an earlier loop.
  local dir="$WORK/cm_$label"
  mkdir -p "$dir"
  printf 'syntax = "proto3";\npackage cmp;\nmessage M { int32 x = 1; }\n' >"$dir/m.proto"
  write_fixture "$dir" imported "rapidproto_generate(gen PROTOS m.proto IMPORT_DIRS . $arg)"
  # `REFUSED:<fragment>`: the configure must fail with <fragment> in its output.
  local out refused=""
  if [[ "$want" == REFUSED:* ]]; then refused="${want#REFUSED:}"; fi
  if ! out=$(cmake -S "$dir" -B "$dir/b" 2>&1); then
    if [[ -n "$refused" ]] && grep -qF -- "$refused" <<<"$out"; then
      echo "ok   [cmake $label]"; return
    fi
    if [[ -n "$refused" ]]; then
      echo "error: cmake $label: refused without '$refused'"; tail -3 <<<"$out"; fail=1; return
    fi
    echo "error: cmake $label: configure failed"; tail -3 <<<"$out"; fail=1; return
  fi
  if [[ -n "$refused" ]]; then
    echo "error: cmake $label: configured, but must be refused"; fail=1; return
  fi
  if grep -rqF --include=build.ninja --include=build.make --include=link.txt --include='*.make' \
       -- "$want" "$dir/b" 2>/dev/null; then
    echo "ok   [cmake $label]"
  else
    echo "error: cmake $label: the generated build system never passes '$want'"; fail=1
  fi
}

cmake_case falsy-value   "NAMESPACE_PREFIX N"  "--namespace-prefix N"
cmake_case ordinary      "NAMESPACE_PREFIX my.decoders" "--namespace-prefix my.decoders"
cmake_case empty-refused 'NAMESPACE_PREFIX ""' 'REFUSED:NAMESPACE_PREFIX needs a value'
# The other one-value keywords refuse an explicit empty value the same way, since an unset
# variable would otherwise fall back to the default without notice.
cmake_case empty-generator 'GENERATOR ""' 'REFUSED:GENERATOR needs a value'
cmake_case empty-outdir    'OUT_DIR ""' 'REFUSED:OUT_DIR needs a value'
# The helper's other checks also take a value CMake reads as false as a value. An OUT_DIR ending in
# -NOTFOUND is used as given (absolute here, so the case doesn't depend on how a relative OUT_DIR
# resolves), and `GENERATOR OFF`, a profile keyword such as `DROP N` without the arena decoder and
# a stray `N` are refused like any other wrong value.
cmake_case falsy-outdir    'OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/o-NOTFOUND' \
  "--out-dir $WORK/cm_falsy-outdir/b/o-NOTFOUND"
cmake_case falsy-generator 'GENERATOR OFF' 'REFUSED:GENERATOR must be stream, arena, or both'
for kw in FIELD_MODES DROP RAW UNKNOWN; do
  cmake_case "falsy-$kw" "GENERATOR stream $kw N" \
    'REFUSED:FIELD_MODES/DROP/RAW/UNKNOWN/UNKNOWN_PRESENT'
done
cmake_case falsy-stray     'GENERATOR arena N' 'REFUSED:unexpected arguments: N'

# Declared outputs (query mode)
#
# With an imported generator (every find_package user, and this fixture) the helper asks the CLI
# (`--list-outputs`) for the output list, so everything the CLI writes must be a declared OUTPUT:
# the listed schemas' headers, an imported schema's, the embedded well-known types' closure
# (api.proto pulls in type, source_context and any) and the runtime copies. Both directions are
# checked: a second build is a no-op (an over-declared OUTPUT that is never written leaves the
# command always out of date, which also disarms the delete check below), and the build puts
# back each generated file that is deleted.
outputs_dir="$WORK/outputs"
mkdir -p "$outputs_dir/proto"
printf 'syntax = "proto3";\npackage d;\nenum K { K0 = 0; }\nmessage D { int32 x = 1; }\n' \
  >"$outputs_dir/proto/dep.proto"
printf 'syntax = "proto3";\npackage u;\nimport "dep.proto";\nimport "google/protobuf/api.proto";\nmessage U { d.D dd = 1; d.K k = 2; google.protobuf.Api a = 3; }\n' \
  >"$outputs_dir/proto/use.proto"
write_fixture "$outputs_dir" imported \
  'rapidproto_generate(schema PROTOS proto/use.proto IMPORT_DIRS proto GENERATOR both DUMP)'

# Ninja when available: its depfile handling rejects a wrong first OUTPUT (the target then
# rebuilds forever), which Make doesn't see.
gen_flag=()
command -v ninja >/dev/null 2>&1 && gen_flag=(-G Ninja)
if ! cmake "${gen_flag[@]}" -S "$outputs_dir" -B "$outputs_dir/b" >/dev/null 2>&1 ||
   ! first_build="$(cmake --build "$outputs_dir/b" --target schema_generate 2>&1)"; then
  echo "error: declared outputs: the fixture project doesn't configure or build"; exit 1
fi
# The two rebuild checks below look for the helper's COMMENT, so the build that ran the generator
# must print it; otherwise a reworded COMMENT would turn both checks green without testing
# anything.
if ! grep -q "rapidproto: schema" <<<"$first_build"; then
  echo "error: declared outputs: the generating build never printed 'rapidproto: schema'"
  echo "note: the rebuild checks look for the helper's COMMENT; update them if it changed"
  exit 1
fi
rebuild="$(cmake --build "$outputs_dir/b" --target schema_generate 2>&1)"
if grep -q "rapidproto: schema" <<<"$rebuild"; then
  echo "error: declared outputs: the schema target regenerates on every build"
  echo "note: check that each declared OUTPUT is written and the first one is the depfile's anchor"
  fail=1
fi
# ...and after an input edit, one regeneration only: an anchor whose mtime doesn't advance with
# the run (a shared header skipped as identical) leaves the target always older than the edited
# proto, which is how the same defect shows under Make.
touch "$outputs_dir/proto/use.proto"
cmake --build "$outputs_dir/b" --target schema_generate >/dev/null 2>&1
rebuild="$(cmake --build "$outputs_dir/b" --target schema_generate 2>&1)"
if grep -q "rapidproto: schema" <<<"$rebuild"; then
  echo "error: declared outputs: the second build after an input edit regenerates again"
  echo "note: write the anchor (the first planned output) with write_file, not write_shared_file"
  fail=1
fi
mapfile -t generated < <(cd "$outputs_dir/b" && find . -name '*.hpp' | sort)
# A fixture that generated nothing would pass every check below without testing anything.
if [[ ${#generated[@]} -lt 20 ]]; then
  echo "error: declared outputs: found ${#generated[@]} headers, expected at least 20"
  exit 1
fi
for rel in "${generated[@]}"; do
  rm -f "$outputs_dir/b/$rel"
  cmake --build "$outputs_dir/b" --target schema_generate >/dev/null 2>&1
  if [[ ! -f "$outputs_dir/b/$rel" ]]; then
    echo "error: declared outputs: ${rel#./} is written by rapidprotoc but isn't a declared OUTPUT"
    fail=1
    # Restore for the rest of the loop: an undeclared deletion does not dirty the target, so only
    # an input edit re-runs the generator.
    touch "$outputs_dir/proto/use.proto"
    cmake --build "$outputs_dir/b" --target schema_generate >/dev/null 2>&1
  fi
done

# A schema error surfaces at configure, with the CLI's own diagnostic: the query runs the real
# resolver, so a build system learns of a broken schema before any build starts.
badschema_dir="$WORK/badschema"
mkdir -p "$badschema_dir/proto"
printf 'syntax = "proto3";\nmessage B { unknown.Type t = 1; }\n' >"$badschema_dir/proto/bad.proto"
write_fixture "$badschema_dir" imported \
  'rapidproto_generate(schema PROTOS proto/bad.proto IMPORT_DIRS proto)'
# Its location and `error:` stay on one line: CMake rewraps a message's unindented lines.
expect_configure_failure "$badschema_dir" "bad.proto:2:26: error: unknown type" \
  "query mode, broken schema"

# Two targets sharing one OUT_DIR are refused at configure rather than left to whichever target
# builds last. The schemas are disjoint, so the only overlap is the runtime copies: secondary
# outputs that CMake's own conflict check misses, since it checks only a custom command's first
# OUTPUT.
clash_dir="$WORK/clash"
mkdir -p "$clash_dir/proto"
printf 'syntax = "proto3";\npackage a1;\nmessage A { int32 x = 1; }\n' >"$clash_dir/proto/a.proto"
printf 'syntax = "proto3";\npackage b1;\nmessage B { int32 x = 1; }\n' >"$clash_dir/proto/b.proto"
write_fixture "$clash_dir" imported \
  "rapidproto_generate(t1 PROTOS proto/a.proto IMPORT_DIRS proto OUT_DIR \"$clash_dir/gen\")" \
  "rapidproto_generate(t2 PROTOS proto/b.proto IMPORT_DIRS proto OUT_DIR \"$clash_dir/gen\")"
expect_configure_failure "$clash_dir" "rapidproto_generate(t1) writes" "shared OUT_DIR (query mode)"

# One entry in a directory with an unbalanced `[` configures in query mode. CMake merges a list's
# elements after such a bracket, so the query's arguments must not pass through one list. (The
# build dir stays outside it: CMake's own output lists break there.)
bracket_dir="$WORK/src[1"
mkdir -p "$bracket_dir/proto"
printf 'syntax = "proto3";\npackage k;\nmessage K { int32 x = 1; }\n' >"$bracket_dir/proto/k.proto"
write_fixture "$bracket_dir" imported \
  'rapidproto_generate(schema PROTOS proto/k.proto IMPORT_DIRS proto)'
if ! out=$(cmake -S "$bracket_dir" -B "$WORK/bracket-build" 2>&1); then
  echo "error: query mode under a '[' directory: configure failed:"; tail -3 <<<"$out"; fail=1
fi

# A broken install, an imported generator whose binary is missing, is a configure error rather
# than a quiet fallback to the smaller declaration set.
broken_dir="$WORK/broken"
mkdir -p "$broken_dir/proto"
printf 'syntax = "proto3";\npackage k;\nmessage K { int32 x = 1; }\n' >"$broken_dir/proto/k.proto"
write_fixture "$broken_dir" "$WORK/does-not-exist/rapidprotoc" \
  'rapidproto_generate(schema PROTOS proto/k.proto IMPORT_DIRS proto)'
expect_configure_failure "$broken_dir" "broken or was moved" "broken install"

# An imported target with no location at all, as only a hand-written Targets file leaves it.
noloc_dir="$WORK/noloc"
mkdir -p "$noloc_dir/proto"
printf 'syntax = "proto3";\npackage k;\nmessage K { int32 x = 1; }\n' >"$noloc_dir/proto/k.proto"
write_fixture "$noloc_dir" "" 'rapidproto_generate(schema PROTOS proto/k.proto IMPORT_DIRS proto)'
expect_configure_failure "$noloc_dir" "has no IMPORTED_LOCATION" "no generator location"

# A generator that crashes during the query: the reason, and what it printed before dying. SIGKILL
# rather than SIGABRT, which would leave a core dump of the shell on every run.
crash_dir="$WORK/crash"
mkdir -p "$crash_dir/proto"
printf 'syntax = "proto3";\npackage k;\nmessage K { int32 x = 1; }\n' >"$crash_dir/proto/k.proto"
printf '#!/bin/sh\necho "dying on purpose" >&2\nkill -KILL $$\n' >"$crash_dir/crash.sh"
chmod +x "$crash_dir/crash.sh"
write_fixture "$crash_dir" "$crash_dir/crash.sh" \
  'rapidproto_generate(schema PROTOS proto/k.proto IMPORT_DIRS proto)'
expect_configure_failure "$crash_dir" "dying on purpose" "crashing generator"
expect_configure_failure "$crash_dir" "crash.sh: " "crashing generator's reason"

# A generator that fails without a word: its exit status stands in for the diagnostics.
mute_dir="$WORK/mute"
mkdir -p "$mute_dir/proto"
printf 'syntax = "proto3";\npackage k;\nmessage K { int32 x = 1; }\n' >"$mute_dir/proto/k.proto"
printf '#!/bin/sh\nexit 3\n' >"$mute_dir/mute.sh"
chmod +x "$mute_dir/mute.sh"
write_fixture "$mute_dir" "$mute_dir/mute.sh" \
  'rapidproto_generate(schema PROTOS proto/k.proto IMPORT_DIRS proto)'
expect_configure_failure "$mute_dir" "mute.sh exited with status 3" "silently failing generator"

# In a cross build, a generator this build compiles is for the target platform and can't run.
cross_dir="$WORK/cross"
mkdir -p "$cross_dir/proto"
printf 'syntax = "proto3";\npackage k;\nmessage K { int32 x = 1; }\n' >"$cross_dir/proto/k.proto"
write_fixture "$cross_dir" alias 'set(CMAKE_CROSSCOMPILING TRUE)' \
  'rapidproto_generate(schema PROTOS proto/k.proto IMPORT_DIRS proto)'
expect_configure_failure "$cross_dir" "so it can't run in this cross build" "cross build, fetched"

# A cross build with no generator target at all gets the missing-target error and nothing else,
# not CMake's own error for reading a property of a target that doesn't exist.
crossnone_dir="$WORK/crossnone"
mkdir -p "$crossnone_dir/proto"
printf 'syntax = "proto3";\npackage k;\nmessage K { int32 x = 1; }\n' >"$crossnone_dir/proto/k.proto"
write_fixture "$crossnone_dir" none 'set(CMAKE_CROSSCOMPILING TRUE)' \
  'rapidproto_generate(nope PROTOS proto/k.proto IMPORT_DIRS proto)'
expect_configure_failure "$crossnone_dir" "there is no rapidproto::rapidprotoc target" \
  "cross build, no generator target" "get_target_property"

# One target name twice: the default OUT_DIR comes from the name, so the outputs collide, and the
# error has to blame the name rather than the OUT_DIR the user never gave.
dupname_dir="$WORK/dupname"
mkdir -p "$dupname_dir/proto"
printf 'syntax = "proto3";\npackage k;\nmessage K { int32 x = 1; }\n' >"$dupname_dir/proto/k.proto"
write_fixture "$dupname_dir" imported \
  'rapidproto_generate(schema PROTOS proto/k.proto IMPORT_DIRS proto)' \
  'rapidproto_generate(schema PROTOS proto/k.proto IMPORT_DIRS proto)'
expect_configure_failure "$dupname_dir" "an earlier call made this target" "repeated target name"

# An entry another build rule produces doesn't exist at configure, so the query can't run; the
# helper falls back (configure succeeds, entry headers predicted) rather than failing on a shape
# the fallback has always served.
genentry_dir="$WORK/genentry"
mkdir -p "$genentry_dir"
write_fixture "$genentry_dir" imported \
  'add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/made.proto"' \
  '  COMMAND "${CMAKE_COMMAND}" -E echo_append "" > /dev/null)' \
  'rapidproto_generate(schema PROTOS "${CMAKE_CURRENT_BINARY_DIR}/made.proto" IMPORT_DIRS .)'
if ! cmake -S "$genentry_dir" -B "$genentry_dir/b" >/dev/null 2>&1; then
  echo "error: generated entry: a .proto another rule makes (absent at configure) fails to" \
       "configure"
  fail=1
fi

# Declared outputs (fallback mode)
#
# With a non-imported generator (the in-tree ALIAS and FetchContent, where this build compiles
# the tool, so there is nothing to ask at configure), the helper declares the listed schemas'
# headers, their common headers and the constant-path runtime copies, and nothing else. The
# fixture has the real shape: an ordinary executable target behind the rapidproto alias.
# Configure only; the declaration set is decided at configure and read back from the build files.
fallback_dir="$WORK/fallback"
mkdir -p "$fallback_dir/proto"
printf 'syntax = "proto3";\npackage d;\nmessage D { int32 x = 1; }\n' >"$fallback_dir/proto/dep.proto"
printf 'syntax = "proto3";\npackage u;\nimport "dep.proto";\nmessage U { d.D d = 1; }\n' >"$fallback_dir/proto/use.proto"
write_fixture "$fallback_dir" alias \
  'rapidproto_generate(schema PROTOS proto/use.proto IMPORT_DIRS proto GENERATOR both)'
if ! cmake -S "$fallback_dir" -B "$fallback_dir/b" >/dev/null 2>&1; then
  echo "error: fallback mode: the fixture doesn't configure"; fail=1
else
  rules=$(cat "$fallback_dir/b/CMakeFiles/schema_generate.dir/build.make" 2>/dev/null \
            "$fallback_dir/b/build.ninja" 2>/dev/null)
  # Each of the constant runtime copies, not only the first.
  for want in use.rp.hpp use.rp.stream.hpp use.rp.common.hpp \
              rapidproto/runtime.hpp rapidproto/arena_runtime.hpp; do
    if ! grep -q "$want" <<<"$rules"; then
      echo "error: fallback mode: $want is not a declared output"; fail=1
    fi
  done
  if grep -q "dep.rp" <<<"$rules"; then
    echo "error: fallback mode: an imported schema's header is declared"
    echo "note: the fallback can't know the closure; declare only the listed schemas' headers"
    fail=1
  fi
fi

# DUMP in fallback mode declares the dump header and dump_runtime.hpp (the third runtime copy).
fbdump_dir="$WORK/fbdump"
mkdir -p "$fbdump_dir/proto"
printf 'syntax = "proto3";\npackage fd;\nmessage M { int32 x = 1; }\n' >"$fbdump_dir/proto/d.proto"
write_fixture "$fbdump_dir" alias \
  'rapidproto_generate(schema PROTOS proto/d.proto IMPORT_DIRS proto GENERATOR arena DUMP)'
if ! cmake -S "$fbdump_dir" -B "$fbdump_dir/b" >/dev/null 2>&1; then
  echo "error: fallback dump: the fixture doesn't configure"; fail=1
else
  rules=$(cat "$fbdump_dir/b/CMakeFiles/schema_generate.dir/build.make" 2>/dev/null \
            "$fbdump_dir/b/build.ninja" 2>/dev/null)
  for want in d.rp.hpp d.rp.dump.hpp rapidproto/dump_runtime.hpp; do
    if ! grep -q "$want" <<<"$rules"; then
      echo "error: fallback dump: $want is not a declared output"; fail=1
    fi
  done
fi

# The shared-OUT_DIR refusal holds in fallback mode too (the overlap check comes before the two
# modes split): two non-imported-generator targets with one OUT_DIR fail to configure.
fbclash_dir="$WORK/fbclash"
mkdir -p "$fbclash_dir/proto"
printf 'syntax = "proto3";\npackage fa;\nmessage A { int32 x = 1; }\n' >"$fbclash_dir/proto/a.proto"
printf 'syntax = "proto3";\npackage fb;\nmessage B { int32 x = 1; }\n' >"$fbclash_dir/proto/b.proto"
write_fixture "$fbclash_dir" alias \
  "rapidproto_generate(t1 PROTOS proto/a.proto IMPORT_DIRS proto OUT_DIR \"$fbclash_dir/gen\")" \
  "rapidproto_generate(t2 PROTOS proto/b.proto IMPORT_DIRS proto OUT_DIR \"$fbclash_dir/gen\")"
expect_configure_failure "$fbclash_dir" "rapidproto_generate(t1) writes" \
  "shared OUT_DIR (fallback mode)"

# Prefix verbatim and dotted, compiled
#
# A member-reserved word as a prefix component is accepted and written verbatim, and a dotted
# prefix splits into nested namespaces; the unit tests pin both as strings only. This is the
# compile half: an unbalanced namespace or a mis-qualified reference in any generator would pass
# every substring check and still not compile.
pfx_cc=g++
command -v "$pfx_cc" >/dev/null 2>&1 || pfx_cc=c++
pfx_dir="$WORK/prefix_compile"
mkdir -p "$pfx_dir"
printf 'syntax = "proto3";\npackage pc;\nenum E { E0 = 0; }\nmessage M { int32 x = 1; E e = 2; M m = 3; }\n' >"$pfx_dir/m.proto"
if ! "$BIN" --arena --stream --dump --namespace-prefix Value.decode -I "$pfx_dir" --out-dir "$pfx_dir/gen" "$pfx_dir/m.proto" >/dev/null 2>&1; then
  echo "error: prefix compile: rapidprotoc failed under --namespace-prefix Value.decode"; fail=1
else
  printf '#include "m.rp.hpp"\n#include "m.rp.stream.hpp"\n#include "m.rp.dump.hpp"\nint main() { return static_cast<int>(::Value::decode::common::pc::E::E0); }\n' >"$pfx_dir/tu.cpp"
  if ! "$pfx_cc" -std=gnu++17 -fsyntax-only -I "$pfx_dir/gen" "$pfx_dir/tu.cpp" 2>"$pfx_dir/cc.log"; then
    echo "error: prefix compile: output under a dotted member-reserved prefix doesn't compile:"
    head -5 "$pfx_dir/cc.log"; fail=1
  fi
fi

[[ $fail -eq 0 ]] || exit 1
echo "generate names: ${#cases[@]} entry shapes, ${#refusals[@]} refusals," \
     "${#generated[@]} outputs restored; the keyword-value, fallback, configure-error and" \
     "prefix-compile cases pass"
