#!/usr/bin/env bash
#
# The gate: the checks a change must pass before it is committed. CONTRIBUTING.md describes each
# stage and tier; this is the map.
#
#   ./check.sh            the default gate, the stages in DEFAULT_STAGES below
#   ./check.sh fix        apply clang-format and rustfmt, then run the default gate
#   ./check.sh quick      apply clang-format and rustfmt, then build and test with gcc only
#   ./check.sh format     only the format stage's checks, without configuring the presets or writing
#                         stage logs; the pre-commit hook (.githooks/pre-commit) runs it
#   ./check.sh compilers  only the stages whose results can depend on the CPU
#   ./check.sh deep       outside the default gate: ASan and UBSan over the test suite, a line
#                         coverage floor, a fuzz run per target, the corpus sweep, the C++ and
#                         Rust compile samples, and a check that the regen scripts reproduce the
#                         goldens
#
#   RAPIDPROTO_GATE_STAGES='gcc tidy'  run only these stages
#   RAPIDPROTO_GATE_SKIP='tidy'        run the default stages minus these (not with the above)
#   RAPIDPROTO_GATE_SERIAL=1|0         one stage at a time (the default under GITHUB_ACTIONS)
#   RAPIDPROTO_TIDY_SHARD=i/N          lint only slice i of N of the tidy stage's files
#   FUZZ_TIME=30, COV_FLOOR=85         deep: seconds per fuzz target, line coverage floor in %
#   JOBS, CLANG_FORMAT, CLANG_TIDY     build parallelism and tool names
#   WASI_SDK=/opt/wasi-sdk             rust stage: the wasi-sdk that check-wasm.sh builds with
#
# The stages run concurrently, except those in SEQUENTIAL_STAGES, which use build/gcc and run one
# after another once the others have finished. Each stage's output goes to build/gate-logs/<stage>
# and is printed in a fixed order at the end; quick and deep print as they go. The exit status is
# non-zero if any check failed.

set -uo pipefail

# Needs bash 4.4 for `mapfile -d` (and namerefs, globstar). Under bash 3.2, macOS's default,
# globstar fails without stopping the script, the ** globs match too little, and mapfile and
# `local -n` fail only when reached.
if ((BASH_VERSINFO[0] < 4 || (BASH_VERSINFO[0] == 4 && BASH_VERSINFO[1] < 4))); then
  echo "error: check.sh needs bash 4.4 or newer; this is ${BASH_VERSION}" >&2
  echo "note: run tests/system_build_test.sh instead, which works with bash 3.2" >&2
  exit 2
fi
cd "$(dirname "$0")"

CLANG_FORMAT="${CLANG_FORMAT:-clang-format-20}"
CLANG_TIDY="${CLANG_TIDY:-clang-tidy-20}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
export CLANG_TIDY   # for tidy_one, which xargs runs in a child bash

# Our own sources, found by glob, so a new file under these roots is formatted from the moment it
# exists. Golden directories and build/ are never globbed.
shopt -s globstar nullglob
# clang-tidy lints only LIB_SRC and TEST_SRC. The CLI drivers (src/main.cpp,
# src/rapidprotoc/main.cpp, tests/diffgen/main.cpp), the benches, the fuzz harnesses, the examples,
# the Conan test package and the tests/*.hpp helpers are formatted but not linted: their argument
# parsing, timing and harness code would trip the strict checks without finding bugs.
# src/wellknown_generated.cpp is generated; this list keeps it out of both formatting and linting.
TIDY_EXEMPT_SRC=(src/main.cpp src/rapidprotoc/main.cpp src/wellknown_generated.cpp)
_exempt() {  # is $1 in the given exemption list ($2...)?
  local f="$1"; shift
  local e
  for e in "$@"; do [[ "$f" == "$e" ]] && return 0; done
  return 1
}
HEADERS=(include/rapidproto/**/*.hpp)
LIB_SRC=()
for _s in src/**/*.cpp; do _exempt "$_s" "${TIDY_EXEMPT_SRC[@]}" || LIB_SRC+=("$_s"); done
TEST_SRC=(tests/test_*.cpp)
CLI_SRC=(src/main.cpp src/rapidprotoc/main.cpp tests/diffgen/main.cpp)
EXTRA_SRC=(tests/bench_*.cpp tests/fuzz/**/*.cpp examples/**/*.cpp examples/**/*.hpp
           test_package/*.cpp)
# Every tests/*.hpp except the vendored Catch2 header: test helpers and bench headers.
TEST_HDR=()
for _h in tests/*.hpp; do
  [[ "$_h" == tests/catch_amalgamated.hpp ]] || TEST_HDR+=("$_h")
done
# Private headers under src/, none today. HEADERS covers include/ only; without this glob such a
# header would never be format-checked. (tidy_one's --header-filter covers src/ for linting.)
SRC_HDR=(src/**/*.hpp)
FORMAT_FILES=("${HEADERS[@]}" "${SRC_HDR[@]}" "${LIB_SRC[@]}" "${TEST_SRC[@]}" "${CLI_SRC[@]}" "${EXTRA_SRC[@]}" "${TEST_HDR[@]}")
# nullglob must not reach the rest of the file: under it, `for f in tests/fuzz/*.cpp` over a moved
# directory runs zero times and the fuzz stage reports success.
shopt -u globstar nullglob

section() { printf '\n=== %s ===\n' "$1"; }

# An unknown or extra argument is an error, so a typo such as `deeep` can't run the default gate
# in place of the tier that was meant.
case "${1:-}" in
  ""|fix|quick|format|deep|compilers) ;;
  *) echo "error: unknown argument '$1'" >&2
     echo "usage: ./check.sh [fix | quick | format | compilers | deep]" >&2
     exit 2 ;;
esac
if [[ $# -gt 1 ]]; then
  echo "error: expected at most one argument, got '$*'" >&2
  echo "usage: ./check.sh [fix | quick | format | compilers | deep]" >&2
  exit 2
fi

# `compilers` is the one definition of the stages whose results can depend on the CPU; ci.yml's
# arm64 job and release.yml's arm64 build run it. It sets RAPIDPROTO_GATE_STAGES and goes through
# the usual validation. Combining it with either stage variable is an error.
GATE_SELECTION_DESC="RAPIDPROTO_GATE_STAGES"   # names the selection in skip logs; modes retitle it
if [[ "${1:-}" == "compilers" ]]; then
  # Refused here so the error names the mode; the generic check further down would blame
  # RAPIDPROTO_GATE_STAGES, which the caller never set.
  if [[ -n "${RAPIDPROTO_GATE_STAGES+set}" ]]; then
    echo "error: './check.sh compilers' selects its own stages; unset RAPIDPROTO_GATE_STAGES" >&2
    exit 2
  fi
  if [[ -n "${RAPIDPROTO_GATE_SKIP+set}" ]]; then
    echo "error: './check.sh compilers' selects its own stages; unset RAPIDPROTO_GATE_SKIP" >&2
    exit 2
  fi
  export RAPIDPROTO_GATE_STAGES='gcc clang cf fuzz'
  GATE_SELECTION_DESC="./check.sh compilers"
fi

ensure_targets() {  # $1 = build dir; $@ = the targets this stage uses
  local dir=$1; shift
  local out target targets generator
  # A plain `cmake --build --target X` doesn't prove X is still a target: Make takes a leftover
  # file <dir>/X as up to date and exits 0, so a renamed target, or one dropped by a stale
  # -DRAPIDPROTO_BUILD_TESTS=OFF, would leave the stage running a frozen binary. Hence the `help`
  # listing, captured and then grepped: `... | grep -q` under pipefail can report a match as a
  # failure when grep exits before the writer is done.
  # Ninja rejects an unknown target itself, even when a file of that name exists, so the listing is
  # checked only for the other generators.
  generator=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "$dir/CMakeCache.txt" 2>/dev/null)
  if [[ "$generator" != Ninja* ]]; then
    targets=$(cmake --build "$dir" --target help 2>/dev/null)
    for target in "$@"; do
      if ! grep -qE "(^|\.\.\. )$target\$" <<<"$targets"; then
        echo "error: '$target' is not a target of $dir"
        echo "note: re-run cmake, or update check.sh if the target was renamed"
        return 1
      fi
    done
  fi
  # Built by name, because a target excluded from `all` (EXCLUDE_FROM_ALL) is still listed but a
  # plain `cmake --build` never rebuilds it.
  if ! out=$(cmake --build "$dir" --target "$@" -j"$JOBS" 2>&1); then
    echo "error: cannot build $* in $dir:"
    tail -20 <<<"$out"
    return 1
  fi
}

# Stages that use build/gcc's binaries build them first instead of trusting what is on disk:
# rapidprotoc embeds the runtime headers when it is built, so a stale one tests old runtime code.
ensure_gcc_binaries() { ensure_targets build/gcc "$@"; }

# Placed above the mode branches to cover quick, deep and fix too. With this variable set, the test
# binary rewrites the goldens it should verify, and a broken golden passes. `-v` because the tests
# check getenv() != nullptr, which an empty value passes.
if [[ -v RAPIDPROTO_REGEN_GOLDEN ]]; then
  echo "warning: ignoring RAPIDPROTO_REGEN_GOLDEN; the gate never rewrites goldens" >&2
  echo "note: run tests/regen_goldens.sh to regenerate them" >&2
  unset RAPIDPROTO_REGEN_GOLDEN
fi

# Apply clang-format to every authored C++ file and rustfmt to the Rust workspace; shared by `fix`
# and `quick`.
apply_format() {
  section "clang-format and rustfmt (apply)"
  if ! "$CLANG_FORMAT" -i "${FORMAT_FILES[@]}"; then
    echo "error: $CLANG_FORMAT failed, and may have reformatted some files already"
    return 1
  fi
  echo "formatted ${#FORMAT_FILES[@]} files"
  if ! (cd rust && cargo fmt --version) >/dev/null 2>&1; then
    echo "note: cargo fmt (rustfmt) not found; the Rust files were not formatted"
  elif ! (cd rust && cargo fmt --all); then
    echo "error: cargo fmt failed"
    return 1
  else
    echo "formatted the Rust workspace"
  fi
}

# The format stage, and `./check.sh format`: clang-format's dry run over every authored C++ file,
# then rustfmt's over the Rust workspace.
job_format() {
  local rc=0
  if ! "$CLANG_FORMAT" --version >/dev/null 2>&1; then
    echo "error: cannot run $CLANG_FORMAT"
    return 1
  fi
  if "$CLANG_FORMAT" --dry-run --Werror "${FORMAT_FILES[@]}"; then
    echo "clang-format clean"
  else
    echo "error: C++ files need formatting"
    rc=1
  fi
  if ! (cd rust && cargo fmt --version) >/dev/null 2>&1; then
    echo "note: cargo fmt (rustfmt) not found; the Rust formatting was not checked"
  elif (cd rust && cargo fmt --all --check); then
    echo "rustfmt clean"
  else
    echo "error: cargo fmt --all --check failed"
    rc=1
  fi
  [[ $rc -ne 0 ]] && echo "note: run ./check.sh fix"
  return "$rc"
}

# Runs a test binary and grades it, for quick and job_build_test. An assertion failure, a failure at
# exit after a clean Catch2 summary, and a run with no report each get their own message, and every
# test source must still contribute a test case.
run_test_binary() {  # $1 = binary path, $2 = label for messages
  local binary=$1 label=$2 test_out test_rc contrib_out
  test_out=$("$binary" 2>&1); test_rc=$?
  # Both checks: Catch2 prints its summary before the process exits, so an at-exit failure (a
  # LeakSanitizer report, a crash in a static destructor) leaves "All tests passed" in the output of
  # a run that returned non-zero.
  if [[ $test_rc -eq 0 ]] && grep -qE 'All tests passed' <<<"$test_out"; then
    grep -oE 'All tests passed.*' <<<"$test_out"
    # An emptied or #if 0'd tests/test_*.cpp is still compiled and passes; this catches it.
    if ! contrib_out=$(tests/check_test_contribution.sh "$binary" 2>&1); then
      echo "$contrib_out"
      return 1
    fi
    tail -1 <<<"$contrib_out"
    return 0
  fi
  echo "error: tests failed ($label):"
  # -A3 keeps the value lines after 'with expansion:'. The totals are printed apart from the
  # `head` cap, which -A3's extra lines would push them past.
  grep -E -A3 'FAILED|with expansion' <<<"$test_out" | head -40
  grep -E '^[[:space:]]*(test cases|assertions):' <<<"$test_out"
  # Catch2's output explains an assertion failure; the other two shapes need their own lines.
  if grep -qE 'All tests passed' <<<"$test_out"; then
    echo "   the binary exited $test_rc after Catch2 reported success; its last lines:"
    tail -10 <<<"$test_out"
  elif [[ -z "$(grep -E 'FAILED|assertions:' <<<"$test_out")" ]]; then
    echo "   the binary exited $test_rc without a Catch2 report; its last lines:"
    tail -10 <<<"$test_out"
  fi
  return 1
}

if [[ "${1:-}" == "fix" ]]; then
  apply_format || exit 1
fi

# format: the format stage alone. It configures nothing and writes no stage logs, so the pre-commit
# hook can run it while a gate runs.
if [[ "${1:-}" == "format" ]]; then
  job_format
  exit
fi

# quick: apply formatting, then build and test with gcc. Every other stage is skipped.
if [[ "${1:-}" == "quick" ]]; then
  apply_format || exit 1
  section "build + test (gcc)"
  if ! cmake --preset gcc -DRAPIDPROTO_BUILD_TESTS=ON >/dev/null 2>&1; then
    echo "error: cmake --preset gcc failed"
    echo "note: run it by hand to see its output"
    exit 1
  fi
  build_out=$(cmake --build --preset gcc -j"$JOBS" 2>&1)
  if [[ $? -ne 0 ]] || grep -qE 'error:|warning:' <<<"$build_out"; then
    echo "error: the gcc build has errors or warnings:"
    grep -E 'error:|warning:' <<<"$build_out" | head -30
    exit 1
  fi
  echo "build clean (gcc)"
  # After the build, as in job_build_test: ensure_targets builds the target itself, and before the
  # full build it would compile the tree with the warnings unseen. Here it only proves the target
  # still exists.
  ensure_targets build/gcc rapidproto_tests || exit 1
  run_test_binary ./build/gcc/rapidproto_tests gcc || exit 1
  echo "quick: gcc build and tests passed; run ./check.sh before committing"
  exit 0
fi

# deep: sanitizers, coverage, fuzzing, the corpus checks and the golden regen check. It isn't in
# the default gate, because its three instrumented builds and fuzz runs take too long for every
# change; CI runs it on every pull request and push to main. Needs clang-20 with libFuzzer and the
# sanitizer runtimes, llvm-cov-20, llvm-profdata-20, and g++-13 for the gcc builds of the corpus
# checks and the golden regen. The Rust compile sample needs cargo and rustc and skips without
# them. Each section builds what it uses instead of guessing whether a binary is stale; when nothing
# changed, the cmake builds take a second or two.

if [[ "${1:-}" == "deep" ]]; then
  CXX=clang++-20; CC=clang-20
  FUZZ_TIME=${FUZZ_TIME:-30}   # seconds per fuzz target
  # A whole number above 0: libFuzzer reads 0, or a value it can't parse, as no limit, and each
  # target would run until CI's six-hour job limit.
  if ! [[ "$FUZZ_TIME" =~ ^[1-9][0-9]*$ ]]; then
    echo "error: FUZZ_TIME must be a positive whole number of seconds, got '$FUZZ_TIME'" >&2
    exit 2
  fi
  COV_FLOOR=${COV_FLOOR:-85}   # minimum library line-coverage %
  # awk reads a non-numeric floor as 0, which every coverage figure clears.
  if ! [[ "$COV_FLOOR" =~ ^[0-9]+(\.[0-9]+)?$ ]]; then
    echo "error: COV_FLOOR must be a number, got '$COV_FLOOR'" >&2
    exit 2
  fi
  deep_fail=0
  deep_skipped=()   # checks that skipped their work, each with the reason

  section "ASan + UBSan (full suite)"
  # -DRAPIDPROTO_BUILD_TESTS=ON explicitly: a cached OFF from an earlier configure drops the target.
  # The build output is kept so a failure says which step broke.
  if san_build=$(cmake -S . -B build/san -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER="$CC" \
       -DCMAKE_CXX_COMPILER="$CXX" -DRAPIDPROTO_SANITIZE=ON -DRAPIDPROTO_BUILD_TESTS=ON 2>&1) \
     && san_build=$(ensure_targets build/san rapidproto_tests 2>&1); then
    # DEBUGINFOD_URLS= because LeakSanitizer's symbolizer otherwise asks a debuginfod server about
    # every module without local debug info (Ubuntu sets the variable in every shell), and with the
    # server unreachable each lookup waits out a 90 s timeout. Only a failing run symbolizes.
    san_out=$(DEBUGINFOD_URLS= UBSAN_OPTIONS=print_stacktrace=1 ASAN_OPTIONS=detect_leaks=1 \
      ./build/san/rapidproto_tests 2>&1); san_rc=$?
    # Both conditions: LeakSanitizer reports at exit, after "All tests passed" is printed, so only
    # the exit status catches a leak. This is the only leak check over the test suite.
    if [[ $san_rc -eq 0 ]] && grep -qE 'All tests passed' <<<"$san_out"; then
      echo "sanitizers clean"
    else
      # Printed here, since after a CI job ends its log is all there is.
      echo "error: the sanitizer run failed (exit $san_rc):"
      # The head, because ASan prints the error and stack first and 20 lines of shadow-byte legend
      # last; then the SUMMARY lines, which for a leak come at the end.
      head -40 <<<"$san_out"
      grep -E '^(SUMMARY|==[0-9]+==ERROR)' <<<"$san_out" | head -5
      deep_fail=1
    fi
  else
    echo "error: the sanitizer build failed:"; tail -20 <<<"$san_build"; deep_fail=1
  fi

  section "coverage (library line floor ${COV_FLOOR}%)"
  # -DRAPIDPROTO_BUILD_TESTS=ON for the same reason as build/san.
  if cov_build=$(cmake -S . -B build/cov -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER="$CC" \
       -DCMAKE_CXX_COMPILER="$CXX" -DRAPIDPROTO_COVERAGE=ON -DRAPIDPROTO_BUILD_TESTS=ON 2>&1) \
     && cov_build=$(ensure_targets build/cov rapidproto_tests 2>&1); then
    # A failing or crashing run fails the tier even when coverage stays above the floor.
    cov_out=$(LLVM_PROFILE_FILE=build/cov/cov.profraw ./build/cov/rapidproto_tests 2>&1); cov_rc=$?
    if [[ $cov_rc -ne 0 ]]; then
      echo "error: the coverage run failed (exit $cov_rc):"; tail -20 <<<"$cov_out"; deep_fail=1
    fi
    # Graded only after a successful merge: a failed one (an unwritten, corrupt or
    # version-mismatched .profraw) leaves the previous run's cov.profdata on disk.
    if ! merge_out=$(llvm-profdata-20 merge -sparse build/cov/cov.profraw \
         -o build/cov/cov.profdata 2>&1); then
      echo "error: llvm-profdata merge failed; coverage not graded:"
      tail -10 <<<"$merge_out"; deep_fail=1
    else
      cov=$(llvm-cov-20 report ./build/cov/rapidproto_tests -instr-profile=build/cov/cov.profdata \
              -ignore-filename-regex='(tests/|build/|wellknown_generated|catch_amalgamated)' 2>/dev/null \
              | awk '/^TOTAL/{print $10}')
      echo "library line coverage: ${cov:-unknown}"
      if [[ -z "$cov" ]]; then
        echo "error: llvm-cov reported no line coverage"; deep_fail=1
      elif awk -v c="${cov%\%}" -v f="$COV_FLOOR" 'BEGIN{exit !(c+0 >= f+0)}'; then
        echo "at or above floor (${COV_FLOOR}%)"
      else
        echo "error: line coverage $cov is below the ${COV_FLOOR}% floor"; deep_fail=1
      fi
    fi
  else
    echo "error: the coverage build failed:"; tail -20 <<<"$cov_build"; deep_fail=1
  fi

  # Stages one target's seeds fresh under build/fuzz/seeds/<target>, since the fixture directories
  # hold more than seeds: tests/wire_fixtures also has .txtpb, .proto and .py files, and
  # tests/corpus has subdirectories whose files are flattened into one directory. Restaging every
  # run leaves no seed behind from a fixture that moved.
  stage_fuzz_seeds() {
    # Every variable here is local: the caller's loop variable `f` must survive the call.
    local target=$1 dir="build/fuzz/seeds/$1" seed dst
    # A directory that can't be removed would keep the previous run's seeds: mkdir -p succeeds on
    # it, and the copies below ignore errors.
    if ! rm -rf "$dir"; then
      echo "error: cannot clear $dir"
      deep_fail=1; return 1
    fi
    if ! mkdir -p "$dir"; then
      echo "error: cannot create $dir"
      deep_fail=1; return 1
    fi
    if [[ "$target" == parser ]]; then
      # Every test schema, its path flattened into the name. Two paths can flatten to one name (a
      # future tests/corpus/arena/modes.proto would land on arena_modes.proto); the loop warns.
      local staged=0
      while IFS= read -r seed; do
        dst="$dir/${seed//\//_}"
        [[ -e "$dst" ]] && echo "warning: $seed flattens to the name of a staged seed"
        cp "$seed" "$dst" && staged=$((staged + 1))
      done < <(find tests/corpus -name '*.proto')
      # Counted, because the synthetic seeds below make the directory non-empty in any case.
      if [[ $staged -eq 0 ]]; then
        echo "error: no .proto files under tests/corpus to seed fuzz_parser"
        deep_fail=1; return 1
      fi
      # No test schema nests deep enough to reach the parser's depth cap (kMaxParseDepth in
      # src/parser.cpp). Each recursion point (list literal, message literal, message body) gets a
      # seed just under the cap, for the mutator to extend, and one far past it, about twice the
      # depth that overflows an 8 MB stack under ASan. Without DepthGuard, that one crashes on the
      # first run.
      local cap tag list lit message levels
      cap=$(sed -n 's/^constexpr int kMaxParseDepth = \([0-9][0-9]*\);.*/\1/p' src/parser.cpp)
      if [[ -z "$cap" ]]; then
        echo "error: cannot read kMaxParseDepth from src/parser.cpp"
        deep_fail=1; return 1
      fi
      for levels in "under $((cap - 1)) $((cap - 1)) $((cap - 1))" \
                    "past $((cap + 4000)) $((cap + 1200)) $((cap + 600))"; do
        read -r tag list lit message <<<"$levels"
        printf 'option x = %s' "$(printf '[%.0s' $(seq 1 "$list"))" >"$dir/zz_list_$tag.proto"
        printf 'option x = %s' "$(printf '{a:%.0s' $(seq 1 "$lit"))" >"$dir/zz_literal_$tag.proto"
        printf '%s' "$(printf 'message M{%.0s' $(seq 1 "$message"))" >"$dir/zz_message_$tag.proto"
      done
    else
      # Counted, because the payload seeds copied below would make the directory non-empty without
      # any fixture.
      local staged=0 fixture
      for fixture in tests/wire_fixtures/*.bin; do
        [[ -f "$fixture" ]] && cp "$fixture" "$dir/" && staged=$((staged + 1))
      done
      if [[ $staged -eq 0 ]]; then
        echo "error: no tests/wire_fixtures/*.bin to seed fuzz_$target"
        deep_fail=1; return 1
      fi
      # Payloads from `tests/differential.py --write-seeds`, if present: thousands of valid
      # messages that reach decoder paths the fixtures don't. Optional and not counted.
      if [[ -d build/fuzz/payload-seeds ]]; then
        cp build/fuzz/payload-seeds/* "$dir/" 2>/dev/null || true
      fi
    fi
    return 0
  }

  section "fuzz smoke (${FUZZ_TIME}s per target)"
  mkdir -p build/fuzz
  # The schema reader's target links the library's source files; the three decode targets are
  # header-only.
  parser_tus=(src/lexer.cpp src/parser.cpp src/features.cpp src/resolve.cpp src/interpret.cpp
              src/source.cpp src/resolver.cpp src/wellknown_generated.cpp)
  for f in wire arena stream parser; do
    extra_tus=()
    [[ "$f" == parser ]] && extra_tus=("${parser_tus[@]}")
    # Without -fno-sanitize-recover, UBSan prints its report and carries on, and the run exits 0.
    if "$CXX" -std=c++17 -O1 -g -Iinclude -Itests -fsanitize=fuzzer,address,undefined \
         -fno-sanitize-recover=all \
         "tests/fuzz/fuzz_$f.cpp" "${extra_tus[@]}" -o "build/fuzz/fuzz_$f" 2>/dev/null; then
      # build/fuzz/corpus/<target> persists across runs, so each run starts from what earlier runs
      # found.
      mkdir -p "build/fuzz/corpus/$f"
      stage_fuzz_seeds "$f" || continue   # already reported
      # DEBUGINFOD_URLS= as for the sanitizer run: libFuzzer symbolizes each new function it
      # reaches, and a debuginfod lookup can block for 90 s and use up the time budget. Local -g
      # debug info still symbolizes.
      if DEBUGINFOD_URLS= "./build/fuzz/fuzz_$f" "build/fuzz/corpus/$f" "build/fuzz/seeds/$f" \
           -max_total_time="$FUZZ_TIME" -timeout=10 -artifact_prefix=build/fuzz/ \
           >"build/fuzz/log_$f" 2>&1; then
        echo "fuzz_$f: clean ($(grep -oE 'cov: [0-9]+' "build/fuzz/log_$f" | tail -1))"
      else
        echo "error: fuzz_$f failed (log: build/fuzz/log_$f, input saved under build/fuzz/):"
        grep -iE 'ERROR|runtime error|SUMMARY' "build/fuzz/log_$f" | head -5; deep_fail=1
      fi
    else
      echo "error: cannot build fuzz_$f"; deep_fail=1
    fi
  done

  # The corpus checks run a plain gcc build of rapidprotoc and rapidproto_tests, built here as
  # job_corpus builds them; the instrumented builds above are the wrong binaries for them.
  section "corpus sweep and compile samples"
  cmake --preset gcc -DRAPIDPROTO_BUILD_TESTS=ON >/dev/null 2>&1
  ensure_gcc_binaries rapidprotoc rapidproto_tests || deep_fail=1
  if [[ -x ./build/gcc/rapidprotoc ]]; then
    corpus_rc=0
    python3 tests/corpus_gate.py --rapidprotoc ./build/gcc/rapidprotoc --jobs "$JOBS" || corpus_rc=$?
    # 77 means no corpus was fetched, which is a skip; CI's deep job never fetches one.
    [[ $corpus_rc -ne 0 && $corpus_rc -ne 77 ]] && deep_fail=1
    [[ $corpus_rc -eq 77 ]] && deep_skipped+=("corpus sweep (no fetched corpus)")
    # The [corpus] resolver cases too, as job_corpus runs them.
    if [[ -x ./build/gcc/rapidproto_tests ]]; then
      corpus_cases_rc=0
      corpus_out=$(./build/gcc/rapidproto_tests "[corpus]~[sweep]" 2>&1) || corpus_cases_rc=$?
      if [[ $corpus_cases_rc -ne 0 && $corpus_cases_rc -ne 4 ]]; then
        echo "error: the corpus resolver cases exited $corpus_cases_rc:"; tail -5 <<<"$corpus_out"
        deep_fail=1
      fi
      if grep -qE '^[[:space:]]*(assertions|test cases):.*[0-9]+ failed|FAILED' <<<"$corpus_out"; then
        echo "error: the corpus resolver cases failed:"; tail -20 <<<"$corpus_out"; deep_fail=1
      else
        tail -1 <<<"$corpus_out"
      fi
    fi
    # The sweep generates code for every schema and compiles none of it. The C++ compile sample
    # compiles a bounded subset with both decoders in one file, the only way to catch a name
    # collision between them.
    compile_rc=0
    python3 tests/corpus_compile.py --rapidprotoc ./build/gcc/rapidprotoc --jobs "$JOBS" \
      || compile_rc=$?
    [[ $compile_rc -ne 0 && $compile_rc -ne 77 ]] && deep_fail=1
    [[ $compile_rc -eq 77 ]] && deep_skipped+=("corpus compile (no fetched corpus)")
  else
    echo "error: cannot build build/gcc/rapidprotoc for the corpus checks"; deep_fail=1
  fi
  # The Rust compile sample builds rapidproto-rust and the runtime itself, after finding a corpus.
  rust_compile_rc=0
  python3 tests/corpus_compile_rust.py --jobs "$JOBS" || rust_compile_rc=$?
  [[ $rust_compile_rc -ne 0 && $rust_compile_rc -ne 77 ]] && deep_fail=1
  [[ $rust_compile_rc -eq 77 ]] &&
    deep_skipped+=("Rust corpus compile (no fetched corpus, cargo or rustc)")

  # Nothing else runs the regen scripts, the only source of goldens. Run them and compare the
  # tree: if they still reproduce the committed goldens, nothing changes. Skipped when the golden
  # paths already have uncommitted changes, since a diff afterwards would say nothing.
  section "goldens reproduce from the regen scripts"
  # Everything tests/regen_goldens.sh writes: tests/, and the Rust goldens rapidproto_tests writes
  # under rust/ (the directories in CMakeLists.txt's RAPIDPROTO_RUSTGEN_GOLDEN_DIR and
  # RAPIDPROTO_RUST_EXAMPLE_DIR, and the golden crate's lib.rs). Exact paths there, since rust/ also
  # holds untracked build output that the restore below must not delete.
  golden_paths=(tests/ rust/rustgen-golden/goldens/ rust/rustgen-golden/src/lib.rs
                rust/rapidproto/src/example/weather.rs)
  # `git status --porcelain` also sees a file a regen script creates, which `git diff` would miss.
  # Its exit status is checked each time: a git that can't run prints nothing, which reads as
  # clean.
  goldens_dirty() {
    local out
    out=$(git status --porcelain -- "${golden_paths[@]}") \
      || { echo "error: git status failed"; return 2; }
    [[ -n "$out" ]]
  }
  # Puts each golden path back as HEAD has it, and removes the files a regen created, which would
  # make every later run skip this check. One path at a time: given a path that HEAD lacks, a single
  # `git checkout` restores nothing.
  restore_goldens() {
    local path
    for path in "${golden_paths[@]}"; do
      if git cat-file -e "HEAD:$path" 2>/dev/null; then
        git checkout -q HEAD -- "$path" || echo "error: cannot restore $path from HEAD"
      fi
      git clean -fdq -- "$path" || echo "error: cannot remove the untracked files in $path"
    done
  }
  goldens_dirty; dirty_rc=$?
  if [[ $dirty_rc -eq 2 ]]; then
    deep_fail=1
  elif [[ $dirty_rc -eq 0 ]]; then
    echo "skipped: tests/ or the Rust goldens have uncommitted changes"
    deep_skipped+=("golden regen (uncommitted changes)")
  elif ! tests/regen_goldens.sh >/dev/null 2>&1; then
    echo "error: tests/regen_goldens.sh failed"; deep_fail=1
    restore_goldens
  else
    goldens_dirty; dirty_rc=$?
    if [[ $dirty_rc -eq 1 ]]; then
      echo "the regen scripts reproduce the committed goldens"
    else
      [[ $dirty_rc -eq 2 ]] || {
        echo "error: the regen scripts no longer reproduce the committed goldens:"
        git status --porcelain -- "${golden_paths[@]}" | head -5
      }
      restore_goldens
      deep_fail=1
    fi
  fi

  section "deep summary"
  if [[ ${#deep_skipped[@]} -gt 0 ]]; then
    printf 'skipped: %s\n' "${deep_skipped[@]}"
  fi
  if [[ "$deep_fail" != 0 ]]; then
    echo "deep: failed, see the errors above"
  elif [[ ${#deep_skipped[@]} -gt 0 ]]; then
    echo "deep: ${#deep_skipped[@]} skipped, every other check passed"
  else
    echo "deep: all checks passed"
  fi
  exit "$deep_fail"
fi

# The stage logs are kept after the run, to be read again without rerunning the gate. Each run gets
# its own directory, so an overlapping second run can't delete the first one's logs; build/gate-logs
# links to the newest. Every default-gate stage writes there, and an unwritable build/ is reported
# once here rather than as a failure of every stage.
if ! mkdir -p build; then
  echo "error: cannot create build/" >&2; exit 2
fi
if ! LOG="$(mktemp -d build/gate-logs.XXXXXX)"; then   # mktemp, not $$: PIDs repeat in containers
  echo "error: cannot create a log directory under build/" >&2; exit 2
fi
# Only a leftover real directory can fail to be removed here, and build/gate-logs would then still
# hold an earlier run's logs. $LOG is removed on these exits, which come before the reaper below.
if ! rm -rf build/gate-logs; then   # ln -sfn onto an existing directory would link inside it
  echo "error: cannot replace build/gate-logs" >&2
  rm -rf "$LOG"; exit 2
fi
if ! ln -sfn "$(basename "$LOG")" build/gate-logs; then
  echo "error: cannot link build/gate-logs to $LOG" >&2; rm -rf "$LOG"; exit 2
fi
# Keep the three newest log directories, this run's included. One whose .live PID still runs is
# skipped: a running gate can be silent for minutes inside one stage, so its mtime is no guide.
echo $$ >"$LOG/.live"   # PID, not a bare marker: a SIGKILLed run runs no trap to clear it
while IFS= read -r old_log; do
  if [[ -f "$old_log/.live" ]] && kill -0 "$(cat "$old_log/.live" 2>/dev/null)" 2>/dev/null; then
    continue   # a running gate's logs
  fi
  rm -rf "$old_log"   # a killed run's marker is stale; reap it, or such directories pile up
done < <(ls -dt build/gate-logs.* 2>/dev/null | tail -n +4)
# When CI stops the job (a cancellation, or a runner out of memory), check.sh gets SIGTERM. Print
# the stage logs captured so far, which would otherwise be lost.
trap 'echo "error: check.sh interrupted; printing the stage logs captured so far"
      rm -f "$LOG/.live"
      for f in "$LOG"/*; do [[ -f "$f" ]] && { echo "--- ${f##*/} ---"; cat "$f"; }; done
      exit 143' TERM INT
trap 'rm -f "$LOG/.live"' EXIT

# Configure both presets once, before any stage, so concurrent stages never configure the same build
# directory. -DRAPIDPROTO_BUILD_TESTS=ON as for build/san: with a cached OFF, rapidproto_tests and
# the examples aren't targets, and the stages that run them would fail.
cmake --preset gcc   -DRAPIDPROTO_BUILD_TESTS=ON >"$LOG/cfg-gcc"   2>&1 & cfg_gcc=$!
cmake --preset clang -DRAPIDPROTO_BUILD_TESTS=ON >"$LOG/cfg-clang" 2>&1 & cfg_clang=$!
wait "$cfg_gcc"; rc_cfg_gcc=$?
wait "$cfg_clang"; rc_cfg_clang=$?
if [[ $rc_cfg_gcc -ne 0 || $rc_cfg_clang -ne 0 ]]; then
  section "cmake configure"
  cat "$LOG/cfg-gcc" "$LOG/cfg-clang"
  echo "error: cmake configure failed"
  exit 1
fi

# Stages. Each prints to its log and returns 0 when clean, 1 on a problem, or 77 (corpus,
# differential and rust only) when it had to skip its work. job_format is defined above, for
# `./check.sh format`.

# Check every relative link and anchor in the markdown docs (tests/check_doc_links.py); a renamed
# heading breaks them silently. Then scan for code spellings the generator no longer emits.
job_doc_links() {
  python3 tests/check_doc_links.py || return 1
  # Nothing compiles the code in the docs, so a rename leaves old spellings behind. The scan covers
  # tracked .md, .cmake, .cpp, .hpp and .proto files (a fixture's comments go stale like docs),
  # except CHANGELOG.md, whose older entries describe the code as it was, and the goldens. The list
  # comes from git ls-files, so untracked worktrees under the tree don't affect the result.
  local stale=0 found=0 hit rc
  local -a scan_files
  mapfile -d '' -t scan_files < <(git ls-files -z -- '*.md' '*.cmake' '*.cpp' '*.hpp' '*.proto' \
    ':!:CHANGELOG.md' ':!:*golden*')
  if [[ ${#scan_files[@]} -eq 0 ]]; then
    echo "error: git ls-files listed no files to scan"
    return 1
  fi

  # grep exits 2 on an error; treat that as a failed scan, not as no match. The stderr file's
  # mktemp is checked too: without the file, the redirect fails with status 1, which reads as no
  # match.
  local rot_err
  if ! rot_err=$(mktemp); then
    echo "error: cannot create a temp file for the doc scans"
    return 1
  fi
  rot_scan() {  # <description> <grep args...>: sets `hit`; returns 0 on a match
    local what="$1"; shift
    # stderr kept apart: a grep warning is not a hit
    hit=$("$@" 2>"$rot_err"); rc=$?
    if [[ $rc -ge 2 ]]; then
      echo "error: the $what scan failed (grep exit $rc):"
      sed 's/^/   /' "$rot_err" | head -3
      stale=1
      return 1
    fi
    [[ $rc -eq 0 ]]
  }

  # The old dumper API: `rapidproto::dump::` (now the function `rapidproto::dump`) and
  # `rp_dump_string`. Its partner `rp_dump_write` isn't listed, since dumpgen still emits it
  # through a `$ns$` placeholder. The two always appeared together, which is enough to catch
  # prose about the old API.
  for pat in 'rp_dump_string' 'rapidproto::dump::'; do
    if rot_scan "removed-spelling ($pat)" grep -nF "$pat" "${scan_files[@]}"; then
      echo "error: '$pat' is no longer generated:"
      sed 's/^/   /' <<<"$hit" | head -5
      stale=1; found=1
    fi
  done

  # No pattern can find the spellings from before the per-decoder roots (a bare `pkg::Msg` and
  # `pkg::stream::Msg`): they look like current C++ and Rust code. Instead each page must still name
  # the namespace roots it teaches; a page reverted to the old wording loses them. README must name
  # at least the arena root its quick start uses.
  local required doc roots root
  for required in \
      'docs/arena.md:rp::arena::' \
      'docs/streaming.md:rp::stream::' \
      'docs/using-both-models.md:rp::arena:: rp::stream::' \
      'README.md:rp::arena::'; do
    doc="${required%%:*}"; roots="${required#*:}"
    for root in $roots; do
      if ! grep -qF "$root" "$doc"; then
        echo "error: $doc never mentions the namespace root '$root'"
        stale=1; found=1
      fi
    done
  done

  rm -f "$rot_err"
  [[ $found -eq 0 ]] ||
    echo "note: update the docs, or the lists in job_doc_links (check.sh) if they are out of date"
  [[ $stale -eq 0 ]]
}

job_fixtures() {
  # bash -n on every tracked script: some run in no stage on this platform
  # (tests/system_build_test.sh runs only in the macOS jobs), so a syntax error would otherwise
  # reach main. bash -n checks syntax only; the macOS jobs show the script runs under bash 3.2.
  local _sh _sh_count=0
  while IFS= read -r _sh; do
    if ! bash -n "$_sh" 2>&1; then
      echo "error: $_sh does not parse"
      return 1
    fi
    _sh_count=$((_sh_count + 1))
  done < <(git ls-files '*.sh' '.githooks/*')
  # A floor, because process substitution hides git's exit status, and a failed listing would
  # check nothing and pass.
  if [[ $_sh_count -lt 10 ]]; then
    echo "error: git ls-files found only $_sh_count shell scripts, expected at least 10"
    return 1
  fi
  # The Python tools too, for the same reason: several run in no stage (bench.py runs only by hand
  # or in bench.yml).
  local _py _py_count=0
  while IFS= read -r _py; do
    if ! python3 -m py_compile "$_py" 2>&1; then
      echo "error: $_py does not compile"
      return 1
    fi
    _py_count=$((_py_count + 1))
  done < <(git ls-files '*.py')
  if [[ $_py_count -lt 8 ]]; then
    echo "error: git ls-files found only $_py_count Python files, expected at least 8"
    return 1
  fi

  # Every tests/test_*.cpp must be in add_executable(rapidproto_tests ...): a test file missing
  # there is compiled and run by nothing, and the suite still passes. TEST_SRC is the format and
  # tidy stages' glob. The match runs on that block with # comments stripped; a source that is
  # commented out, or listed in another target, doesn't count.
  local block missing=() tu
  block=$(sed -n '/add_executable(rapidproto_tests/,/^[[:space:]]*)[[:space:]]*$/p' CMakeLists.txt \
            | sed 's/#.*//')
  # The range must end on a closing parenthesis on its own line; otherwise sed runs to the end of
  # the file and the match covers every target.
  if [[ -z "$(grep -E '[^[:space:]]' <<<"$block")" ]] \
     || ! grep -qE '^[[:space:]]*\)[[:space:]]*$' <<<"$block"; then
    echo "error: cannot read the add_executable(rapidproto_tests ...) list in CMakeLists.txt"
    echo "note: end it with a closing parenthesis on a line of its own"
    return 1
  fi
  for tu in "${TEST_SRC[@]}"; do
    grep -qE "(^|[[:space:]])$tu([[:space:]]|$)" <<<"$block" || missing+=("$tu")
  done
  if [[ ${#missing[@]} -gt 0 ]]; then
    echo "error: test sources missing from add_executable(rapidproto_tests ...) in CMakeLists.txt:"
    printf '   %s\n' "${missing[@]}"
    return 1
  fi
  echo "test sources: ${#TEST_SRC[@]} files, each listed in add_executable(rapidproto_tests)"

  # Every public header must be #included by src/header_self_contained.cpp, the file through which
  # clang-tidy lints the headers. (CMake compiles each header alone from its own glob.) HEADERS is
  # the format stage's list.
  local hdr listed_hdrs missing_hdrs=()
  listed_hdrs=$(sed -n 's|^#include "\(rapidproto/.*\.hpp\)".*|include/\1|p' \
                  src/header_self_contained.cpp)
  for hdr in "${HEADERS[@]}"; do
    grep -qxF "$hdr" <<<"$listed_hdrs" || missing_hdrs+=("$hdr")
  done
  if [[ -z "$listed_hdrs" ]]; then
    echo "error: found no rapidproto/ includes in src/header_self_contained.cpp"
    return 1
  fi
  if [[ ${#missing_hdrs[@]} -gt 0 ]]; then
    echo "error: public headers missing from src/header_self_contained.cpp:"
    printf '   %s\n' "${missing_hdrs[@]}"
    return 1
  fi
  echo "clang-tidy header list: covers all ${#HEADERS[@]} public headers"

  # src/wellknown_generated.cpp must be what embed_wellknown.py makes of wellknown/*.proto;
  # test_wellknown catches a removed file, not an edited one.
  python3 wellknown/embed_wellknown.py --check || return 1

  tests/check_fixture_coverage.sh
}

job_build_test() {  # $1 = preset; parallel build, then run the test binary
  local preset=$1 build_out rc
  build_out=$(cmake --build --preset "$preset" -j"$JOBS" 2>&1); rc=$?
  if [[ $rc -ne 0 ]] || grep -qE 'error:|warning:' <<<"$build_out"; then
    echo "error: the $preset build has errors or warnings:"
    grep -E 'error:|warning:' <<<"$build_out" | head -30
    return 1
  fi
  echo "build clean ($preset)"
  # The binaries this stage runs, checked and rebuilt by name: the plain build above succeeds
  # without a target that was renamed or dropped from `all`, and leaves its old binary on disk.
  ensure_targets "build/$preset" rapidproto_tests rapidproto_example_consumer \
    rapidproto_example_lean || return 1
  run_test_binary "./build/$preset/rapidproto_tests" "$preset" || return 1
  # The two programs in examples/consumer, built through rapidproto_generate():
  # rapidproto_example_consumer decodes with the arena and streaming decoders in one file, and
  # rapidproto_example_lean with an arena decoder generated under a decode profile.
  local example out
  for example in rapidproto_example_consumer rapidproto_example_lean; do
    local path="./build/$preset/examples/consumer/$example"
    # ensure_targets proved the target builds; this checks the file is where the loop expects it.
    if [[ ! -x "$path" ]]; then
      echo "error: $path is missing after the $preset build"; return 1
    fi
    if out=$("$path" 2>&1); then
      echo "$example: decoded ok ($preset)"
    else
      echo "error: $example exited $? ($preset):"
      head -20 <<<"$out"
      return 1
    fi
  done
  # gcc only, with this build's rapidprotoc: the streaming decoder's worst compile case (many
  # fields, each with its own handler) must build. Timing it is a manual run of
  # tests/streamgen_compile_bench.sh.
  if [[ "$preset" == gcc ]]; then
    local stress_out link_out
    if ! stress_out=$(tests/streamgen_compile_bench.sh --check clang++-20 2>&1); then
      echo "$stress_out"
      return 1
    fi
    tail -1 <<<"$stress_out"
    # Decode profile identity: files with the same profile link, files with different ones don't.
    if ! link_out=$(tests/arena_modes_link.sh ./build/gcc/rapidprotoc clang++-20 2>&1); then
      echo "$link_out"
      return 1
    fi
    tail -1 <<<"$link_out"
  fi
}

job_compile_fail() {
  local cf_cxx=clang++-20 out rc=0
  ensure_gcc_binaries rapidprotoc || return 1
  command -v "$cf_cxx" >/dev/null 2>&1 || cf_cxx=c++
  if out=$(tests/streamgen_compile_fail.sh "$cf_cxx" 2>&1); then tail -1 <<<"$out"; else echo "$out"; rc=1; fi
  if out=$(tests/arenagen_compile_fail.sh "$cf_cxx" 2>&1); then tail -1 <<<"$out"; else echo "$out"; rc=1; fi
  # RAPIDPROTOC set to the binary ensure_gcc_binaries just built: dumpgen_compile_fail.sh takes it
  # from the environment, and a value inherited from the caller would test another generator.
  if out=$(RAPIDPROTOC="$PWD/build/gcc/rapidprotoc" tests/dumpgen_compile_fail.sh "$cf_cxx" 2>&1); then tail -1 <<<"$out"; else echo "$out"; rc=1; fi
  return "$rc"
}

# Generated headers are compiled with the user's code, often at a newer standard than the C++17 the
# library targets, and a field named `concept` or `requires` is a warning at 17 but an error at 20.
# No other stage compiles generated code at C++20. It also includes build/gcc/generated/include,
# which configuring build/gcc writes.
job_cxx20_smoke() {
  local cxx=g++-13 rc=0 out
  command -v "$cxx" >/dev/null 2>&1 || cxx=c++
  local tu="build/cxx20_smoke.cpp"
  # The write is checked: $tu persists across runs, and after a failed write the stage would compile
  # the previous run's file. A single printf, because a failed redirect on a compound command
  # ({ }, for, while) drops a leading `!`: `if ! { ...; } >"$tu"` would never take this branch.
  if ! printf '%s\n' \
       '#include "arenagen_golden/arena_naming.rp.hpp"   // the C++ keyword fixture lives here' \
       '#include "streamgen_golden/naming.rp.stream.hpp"' \
       'int main() {}' >"$tu"; then
    echo "error: cannot write $tu"; return 1
  fi
  for std in c++20 c++23; do
    if ! out=$("$cxx" -std=$std -Iinclude -Itests -Ibuild/gcc/generated/include -fsyntax-only "$tu" 2>&1); then
      echo "error: generated headers do not compile at -std=$std:"
      head -10 <<<"$out"
      rc=1
    fi
  done
  [[ $rc -eq 0 ]] && echo "generated headers compile at c++20 and c++23"
  return $rc
}

# rapidproto_generate() declares the CLI's output paths as a custom command's OUTPUT. At configure
# it asks the CLI (--list-outputs) when the generator and every input exist, and predicts the paths
# otherwise. Prediction and CLI must agree, or a declared output is never written and the target
# regenerates on every build.
job_generate_names() {
  ensure_gcc_binaries rapidprotoc || return 1
  tests/check_generate_names.sh build/gcc/rapidprotoc
}

# A syntax-only compile of the fuzz harnesses (tests/fuzz/*.cpp). The cmake build doesn't compile
# them, since they need the libFuzzer driver that only the deep tier links. Without this stage, a
# harness broken by an API change would show up only there.
job_fuzz_compile() {
  local cxx=clang++-20 rc=0 out
  command -v "$cxx" >/dev/null 2>&1 || cxx=c++
  for f in tests/fuzz/*.cpp; do
    if ! out=$("$cxx" -std=c++17 -Iinclude -Itests -fsyntax-only "$f" 2>&1); then
      echo "error: $f does not compile:"
      head -15 <<<"$out"
      rc=1
    fi
  done
  [[ $rc -eq 0 ]] && echo "fuzz harnesses compile"
  return "$rc"
}

# Run clang-tidy on one file; on diagnostics, write them to a per-file log under $TIDY_D.
tidy_one() {
  local f=$1 out
  # --header-filter on the command line too, because clang-tidy before 20.1.8 ignores the config
  # file's HeaderFilterRegex (see .clang-tidy). It covers src/ too, for private headers.
  local rc
  out=$("$CLANG_TIDY" -p build/clang --quiet \
    --header-filter='(include/rapidproto|src)/.*\.hpp' "$f" 2>/dev/null); rc=$?
  # A crash or a bad invocation exits non-zero without a diagnostic; that counts as a failure. A
  # non-zero status alone doesn't: some clang-tidy versions exit non-zero beside their warnings
  # (the pinned clang-tidy-20 exits 0 with them), and the grep below handles those.
  if [[ $rc -ne 0 && -z "$(grep -E 'warning:|error:' <<<"$out")" ]]; then
    # `|| return 1`: if the report can't be written, xargs must fail rather than the file read as
    # clean.
    echo "error: $CLANG_TIDY exited $rc on $f without printing a diagnostic" \
      >"$TIDY_D/$(tr / _ <<<"$f")" || return 1
    return 0
  fi
  out=$(grep -E 'warning:|error:' <<<"$out")
  if [[ -n "$out" ]]; then
    { printf '%s:\n' "$f"; head -20 <<<"$out"; } >"$TIDY_D/$(tr / _ <<<"$f")" || return 1
  fi
}
export -f tidy_one

job_tidy() {
  # Run the binary rather than look it up: a missing or broken clang-tidy is then one error here
  # instead of one per file from tidy_one. `command -v` also accepts a file in PATH that isn't
  # executable or doesn't work.
  if ! "$CLANG_TIDY" --version >/dev/null 2>&1; then
    echo "error: cannot run $CLANG_TIDY"
    echo "note: install it, or skip the stage with RAPIDPROTO_GATE_SKIP=tidy"
    return 1
  fi
  if [[ ! -f build/clang/compile_commands.json ]]; then
    echo "error: build/clang/compile_commands.json is missing"
    return 1
  fi
  # Checked, since this file runs without `set -e`. An existing directory that isn't writable passes
  # mkdir -p; tidy_one catches it when the write fails.
  TIDY_D="$LOG/tidy.d"
  if ! mkdir -p "$TIDY_D"; then echo "error: cannot create $TIDY_D"; return 1; fi
  export TIDY_D
  # Lint the files in parallel, each into its own log, then collect the logs.
  # RAPIDPROTO_TIDY_SHARD=i/N keeps every Nth file, starting with the i-th; CI spreads the shards
  # over runners. Unset, every file is linted.
  local shard="${RAPIDPROTO_TIDY_SHARD:-1/1}" tu_index=0 tu
  local shard_index="${shard%/*}" shard_count="${shard#*/}"
  # Range-checked, since the modulo below would take 0/3 as 3/3 and 5/4 as 1/4. 10# because a
  # leading zero means octal: 08/3 fails the comparison, and 010/12 would select slice 8.
  if [[ $shard_index =~ ^[0-9]+$ ]]; then shard_index=$((10#$shard_index)); fi
  if [[ $shard_count =~ ^[0-9]+$ ]]; then shard_count=$((10#$shard_count)); fi
  if [[ ! $shard_index =~ ^[0-9]+$ || ! $shard_count =~ ^[0-9]+$ ]] \
     || [[ $shard_count -lt 1 || $shard_index -lt 1 || $shard_index -gt $shard_count ]]; then
    echo "error: RAPIDPROTO_TIDY_SHARD must be i/N with 1 <= i <= N, got '$shard'"; return 1
  fi
  local tus=()
  for tu in "${LIB_SRC[@]}" "${TEST_SRC[@]}"; do
    tu_index=$((tu_index + 1))
    [[ $((tu_index % shard_count)) -eq $((shard_index % shard_count)) ]] && tus+=("$tu")
  done
  # An empty selection is an error: nothing would be linted.
  if [[ ${#tus[@]} -eq 0 ]]; then
    echo "error: shard $shard selects none of the $tu_index files"; return 1
  fi
  # tidy_one reports by writing a log, so no logs looks like a clean run, and so does a fan-out
  # that never ran. Hence xargs' status: 1 for a bad -P, 123 when a child fails (it couldn't
  # write its log), 125 when a child is killed by a signal.
  if ! printf '%s\n' "${tus[@]}" | xargs -P"$JOBS" -I{} bash -c 'tidy_one "$@"' _ {}; then
    echo "error: xargs failed; some files may not have been linted"
    cat "$TIDY_D"/* 2>/dev/null
    return 1
  fi
  if compgen -G "$TIDY_D/*" >/dev/null; then
    cat "$TIDY_D"/*
    echo "error: clang-tidy reported problems in the files above"
    return 1
  fi
  echo "tidy clean (${#tus[@]} files, shard $shard)"
}

# The fetched corpus: every schema through rapidprotoc (tests/corpus_gate.py says what that
# checks), plus the [corpus] resolver cases. `~[sweep]` leaves out the lex and parse sweep, a
# subset of what rapidprotoc already checked. It builds the binaries it uses and needs no gcc stage
# before it (CI's corpus job runs it alone). With nothing fetched it skips (exit 77), as
# corpus_gate.py decides.
job_corpus() {
  local rc=0 out
  ensure_gcc_binaries rapidprotoc rapidproto_tests || return 1
  local sweep_rc=0
  python3 tests/corpus_gate.py --rapidprotoc ./build/gcc/rapidprotoc --jobs "$JOBS" || sweep_rc=$?
  [[ $sweep_rc -eq 77 ]] && return 77
  [[ $sweep_rc -ne 0 ]] && rc=1
  # Graded on Catch2's exit status and totals, never on a word such as "skipped", which a schema
  # path can contain.
  local cases_rc=0
  out=$(./build/gcc/rapidproto_tests "[corpus]~[sweep]" 2>&1) || cases_rc=$?
  # 4 (all test cases skipped) is the unfetched corpus. Any other non-zero status fails, including
  # 2 for "No tests ran" after a renamed tag.
  if [[ $cases_rc -ne 0 && $cases_rc -ne 4 ]]; then
    echo "error: the corpus resolver cases exited $cases_rc:"; tail -5 <<<"$out"; rc=1
  fi
  if grep -qE '^[[:space:]]*(assertions|test cases):.*[0-9]+ failed|FAILED' <<<"$out"; then
    echo "error: the corpus tests failed:"
    grep -E 'FAILED|with expansion|assertions:' <<<"$out" | head -30
    rc=1
  else
    grep -oE '(All tests passed.*|test cases:.*)' <<<"$out" | head -1
  fi
  return "$rc"
}

# The differential test (tests/differential.py): protobuf builds random messages, the generated
# decoders decode the same bytes, and every field is compared. It skips itself (exit 77) without
# protoc or protobuf's Python bindings, which are optional; no behavior should rely on it alone.
# With cargo and rustc it checks the generated Rust decoders too, and a Rust build failure fails it.
job_differential() {
  ensure_gcc_binaries rapidprotoc rapidproto_diffgen || return 1
  python3 tests/differential.py --build-dir ./build/gcc --jobs "$JOBS"
}

# Rust CI's lint, test and bench jobs, run from rust/ci.sh as CI runs them, then check-wasm.sh, the
# wasm-blob job's check. Rust CI's other jobs need nightly with Miri or cargo-fuzz, the MSRV
# toolchain, cargo-docs-rs, or macOS and Windows. The commands use the toolchain rustup picks
# (RUSTUP_TOOLCHAIN overrides it); CI's is the latest stable. Cargo builds with JOBS jobs.
job_rust() {
  if ! command -v cargo >/dev/null 2>&1; then
    echo "note: cargo not found; the Rust checks were skipped"
    return 77
  fi
  local rc=0
  CARGO_BUILD_JOBS="$JOBS" rust/ci.sh lint test bench || rc=1
  if [[ ! -x "${WASI_SDK:-/opt/wasi-sdk}/bin/clang++" ]]; then
    echo "note: wasi-sdk not found (WASI_SDK, or /opt/wasi-sdk); check-wasm.sh was skipped"
  elif ! rust/rapidproto-build/wasm/check-wasm.sh; then
    rc=1
  fi
  return "$rc"
}

# The stage table. Validation, the run loops, the print order and the summary all read these
# lists. A new stage needs a key in STAGE_KEYS, a title, a job, and one entry in each pair below:
# DEFAULT_STAGES or NON_DEFAULT_STAGES, and PARALLEL_STAGES or SEQUENTIAL_STAGES. Both pairs are
# checked to partition STAGE_KEYS before any stage runs.
readonly STAGE_KEYS=(format docs fixtures gcc clang cf fuzz tidy rust corpus cxx20 names
                     differential)

# What a bare ./check.sh runs. corpus is left out: sweeping some 8000 third-party schemas is too
# slow for every change. The deep tier and CI's corpus job run it.
readonly DEFAULT_STAGES=(format docs fixtures gcc clang cf fuzz tidy rust cxx20 names differential)
# The stages outside the default gate.
readonly NON_DEFAULT_STAGES=(corpus)
# How the stages run: the first list concurrently, the second one at a time after it, in this
# order, since those stages use build/gcc. The print loop takes its order from these too.
readonly PARALLEL_STAGES=(format docs fixtures gcc clang fuzz tidy rust)
readonly SEQUENTIAL_STAGES=(cf corpus cxx20 names differential)
# One partition check for both pairs: the two lists' lengths add up to the number of keys, every
# entry is a key, and every key is in one of the lists. Otherwise a stage could never run, run
# twice, go missing from the summary, or get the wrong skip message. The length test needs a
# duplicate-free STAGE_KEYS, which is checked first.
if [[ $(printf '%s\n' "${STAGE_KEYS[@]}" | sort -u | wc -l) -ne ${#STAGE_KEYS[@]} ]]; then
  echo "error: STAGE_KEYS contains a duplicate key" >&2
  exit 2
fi
_check_partition() {
  local -n _half_a=$1 _half_b=$2
  if [[ $(( ${#_half_a[@]} + ${#_half_b[@]} )) -ne ${#STAGE_KEYS[@]} ]]; then
    echo "error: $1 and $2 list ${#_half_a[@]}+${#_half_b[@]} stages," \
         "STAGE_KEYS has ${#STAGE_KEYS[@]}" >&2
    echo "note: list each stage key once, in one of the two" >&2
    exit 2
  fi
  local _key
  for _key in "${_half_a[@]}" "${_half_b[@]}"; do
    if [[ " ${STAGE_KEYS[*]} " != *" $_key "* ]]; then
      echo "error: stage '$_key' is in $1 or $2 but not in STAGE_KEYS" >&2
      exit 2
    fi
  done
  for _key in "${STAGE_KEYS[@]}"; do
    if [[ " ${_half_a[*]} ${_half_b[*]} " != *" $_key "* ]]; then
      echo "error: stage '$_key' is in STAGE_KEYS but in neither $1 nor $2" >&2
      exit 2
    fi
  done
}
_check_partition PARALLEL_STAGES SEQUENTIAL_STAGES
_check_partition DEFAULT_STAGES NON_DEFAULT_STAGES

stage_title() {
  case $1 in
    format)       echo "clang-format and rustfmt (check)" ;;
    docs)         echo "doc links + stale spellings" ;;
    fixtures)     echo "script syntax, registrations and fixture coverage" ;;
    gcc)          echo "build + test (gcc)" ;;
    clang)        echo "build + test (clang)" ;;
    cf)           echo "compile-fail (generated decoder rejects misuse)" ;;
    fuzz)         echo "fuzz harness compile-check" ;;
    tidy)         echo "clang-tidy (library = strict, tests = relaxed)" ;;
    rust)         echo "Rust CI's lint, test and bench jobs + check-wasm.sh" ;;
    corpus)       echo "corpus sweep" ;;
    cxx20)        echo "generated headers at c++20/c++23" ;;
    names)        echo "cmake helper predicts the CLI's header paths" ;;
    differential) echo "differential test against protobuf" ;;
  esac
}

stage_job() {
  case $1 in
    format)       job_format ;;
    docs)         job_doc_links ;;
    fixtures)     job_fixtures ;;
    gcc)          job_build_test gcc ;;
    clang)        job_build_test clang ;;
    cf)           job_compile_fail ;;
    fuzz)         job_fuzz_compile ;;
    tidy)         job_tidy ;;
    rust)         job_rust ;;
    corpus)       job_corpus ;;
    cxx20)        job_cxx20_smoke ;;
    names)        job_generate_names ;;
    differential) job_differential ;;
    # Without this arm, a key missing above would fall through with status 0 and an empty log.
    *) echo "error: no job defined for stage '$1'"; return 1 ;;
  esac
}

# Which stages run: DEFAULT_STAGES, unless one of the two variables below says otherwise. An
# unknown key is an error, so a typo or a comma can't skip stages and pass. Values are normalized
# first, since stage_enabled matches single spaces and a tab- or newline-separated list would
# enable nothing. `+set` makes an empty value an error rather than a fallback to the defaults.
_validate_stage_list() {  # $1 = variable name, $2 = its value (already normalized)
  local name=$1 value=$2 want key known
  if [[ -z "$value" ]]; then
    echo "error: $name is empty" >&2
    echo "note: valid stages, separated by spaces: ${STAGE_KEYS[*]}" >&2
    exit 2
  fi
  for want in $value; do
    known=0
    for key in "${STAGE_KEYS[@]}"; do [[ "$want" == "$key" ]] && known=1; done
    if [[ $known -eq 0 ]]; then
      echo "error: unknown stage '$want' in $name" >&2
      echo "note: valid stages, separated by spaces: ${STAGE_KEYS[*]}" >&2
      exit 2
    fi
  done
}
if [[ -n "${RAPIDPROTO_GATE_STAGES+set}" ]]; then
  RAPIDPROTO_GATE_STAGES="$(tr -s '[:space:]' ' ' <<<"$RAPIDPROTO_GATE_STAGES" | sed 's/^ *//; s/ *$//')"
  _validate_stage_list RAPIDPROTO_GATE_STAGES "$RAPIDPROTO_GATE_STAGES"
fi
# RAPIDPROTO_GATE_SKIP runs the default stages minus these. ci.yml's gate job uses it, so a new
# default stage runs in CI without a second list to update.
if [[ -n "${RAPIDPROTO_GATE_SKIP+set}" ]]; then
  if [[ -n "${RAPIDPROTO_GATE_STAGES+set}" ]]; then
    echo "error: set RAPIDPROTO_GATE_STAGES or RAPIDPROTO_GATE_SKIP, not both" >&2
    exit 2
  fi
  RAPIDPROTO_GATE_SKIP="$(tr -s '[:space:]' ' ' <<<"$RAPIDPROTO_GATE_SKIP" | sed 's/^ *//; s/ *$//')"
  _validate_stage_list RAPIDPROTO_GATE_SKIP "$RAPIDPROTO_GATE_SKIP"
fi

stage_enabled() {
  [[ " ${RAPIDPROTO_GATE_SKIP:-} " == *" $1 "* ]] && return 1
  [[ " ${RAPIDPROTO_GATE_STAGES:-${DEFAULT_STAGES[*]}} " == *" $1 "* ]]
}

# Records each stage's outcome and duration in files beside its log, since a concurrent stage runs
# in a subshell and can't set a variable here. A stage that records nothing shows up as missing.
run_stage() {  # $1 = stage key
  local key=$1 start rc
  if ! stage_enabled "$key"; then
    if [[ " ${RAPIDPROTO_GATE_SKIP:-} " == *" $key "* ]]; then
      echo "stage skipped (listed in RAPIDPROTO_GATE_SKIP)" >"$LOG/$key"
    elif [[ -n "${RAPIDPROTO_GATE_STAGES:-}" ]]; then
      echo "stage skipped (not in $GATE_SELECTION_DESC)" >"$LOG/$key"
    else
      echo "stage skipped (not in the default gate)" >"$LOG/$key"
    fi
    echo skipped >"$LOG/$key.rc"
    return 0
  fi
  start=$SECONDS
  stage_job "$key" >"$LOG/$key" 2>&1
  rc=$?
  # 77: the stage ran but had to skip its work for a documented reason (no protoc, no protobuf
  # bindings, no fetched corpus, no cargo), which the summary reports apart from passes and
  # failures. Only corpus, differential and rust use it; from any other stage, 77 is a failure.
  if [[ $rc -eq 77 && ( $key == corpus || $key == differential || $key == rust ) ]]; then
    echo selfskip >"$LOG/$key.rc"
    echo "$((SECONDS - start))" >"$LOG/$key.dur"
    return 0
  fi
  echo "$rc" >"$LOG/$key.rc"
  echo "$((SECONDS - start))" >"$LOG/$key.dur"
  # Never leave a failing stage with an empty log: the summary would name it with nothing to read.
  [[ $rc -ne 0 && ! -s "$LOG/$key" ]] &&
    echo "error: stage '$key' exited $rc without any output" >"$LOG/$key"
  return "$rc"
}

# Run the stages, each into its own log. By default the parallel block runs concurrently, taking as
# long as its slowest stage. Under GITHUB_ACTIONS its stages run one at a time: their memory peaks
# add up, and the parser's combinator templates make -g compiles memory-hungry (see the combinator
# rule in architecture.md). RAPIDPROTO_GATE_SERIAL=1 or 0 overrides the default either way.

serial_gate=$([[ "${RAPIDPROTO_GATE_SERIAL:-${GITHUB_ACTIONS:+1}}" == "1" ]] && echo 1 || echo 0)
if [[ "$serial_gate" == 1 ]]; then
  # Progress lines go straight to stdout while stage output stays in the logs, so if the runner
  # kills the job, the last line names the stage that was running.
  for key in "${PARALLEL_STAGES[@]}"; do
    stage_enabled "$key" && echo "serial gate: $key"   # no progress line for a stage we skip
    run_stage "$key"
  done
else
  stage_pids=()
  for key in "${PARALLEL_STAGES[@]}"; do
    run_stage "$key" & stage_pids+=("$!")
  done
  # Outcomes are read from $LOG/<key>.rc, not from wait.
  for pid in "${stage_pids[@]}"; do wait "$pid" || true; done
fi

# The sequential stages run after the others, never beside them: cf, corpus, names and differential
# run build/gcc's tools, and building those here would race the gcc stage's `cmake --build` in the
# same directory. cxx20 needs only the goldens and build/gcc's configure output.
for key in "${SEQUENTIAL_STAGES[@]}"; do
  [[ "$serial_gate" == 1 ]] && stage_enabled "$key" && echo "serial gate: $key"
  run_stage "$key"
done

# Print each stage's log in a fixed order, the sequential stages first (their logs are short and
# often the point). The order comes from the two lists, which between them hold every stage.

for key in "${SEQUENTIAL_STAGES[@]}" "${PARALLEL_STAGES[@]}"; do
  section "$(stage_title "$key")"
  cat "$LOG/$key"
done

fail=0
failed_stages=(); ran=0; skipped=(); selfskipped=()
for key in "${STAGE_KEYS[@]}"; do
  rc="$(cat "$LOG/$key.rc" 2>/dev/null || echo missing)"
  case "$rc" in
    0)        ran=$((ran + 1)) ;;
    skipped)  skipped+=("$key") ;;
    selfskip) ran=$((ran + 1)); selfskipped+=("$key") ;;
    # "missing" lands here too: a stage that never recorded a result must not read as a pass.
    *)       ran=$((ran + 1)); fail=1; failed_stages+=("$key") ;;
  esac
done

section "summary"
for key in "${STAGE_KEYS[@]}"; do
  dur="$(cat "$LOG/$key.dur" 2>/dev/null || true)"
  [[ -n "$dur" ]] && printf '  %-13s %4ss\n' "$key" "$dur"
done
echo "ran $ran/${#STAGE_KEYS[@]} stages${skipped:+ (skipped: ${skipped[*]})}"
[[ ${#selfskipped[@]} -gt 0 ]] && echo "self-skipped (missing tool or data): ${selfskipped[*]}"
echo "stage logs: $LOG"
if [[ "$fail" == "0" ]]; then
  # A self-skipped stage counts as run, but not as passed.
  if [[ ${#selfskipped[@]} -gt 0 ]]; then
    noun=stages; [[ $ran -eq 1 ]] && noun=stage
    echo "$((ran - ${#selfskipped[@]})) of $ran $noun passed, ${#selfskipped[@]} self-skipped"
  else
    case $ran in
      0) echo "no stage ran" ;;
      1) echo "1 stage passed" ;;
      *) echo "all $ran stages passed" ;;
    esac
  fi
else
  echo "failed: ${failed_stages[*]}"
fi
exit "$fail"
