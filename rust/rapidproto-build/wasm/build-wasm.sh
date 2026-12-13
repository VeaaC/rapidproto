#!/usr/bin/env bash
# Builds the Rust generator in the two forms rapidproto-build ships, from this repository's C++
# sources:
#   * wasm/rustgen.wasm, a standalone wasm32-wasi command module (the `wasm` feature), and
#   * cpp/, the source files and project headers its build script compiles (the `native` feature),
#     so the crate builds natively wherever it comes from.
# Both are committed; check-wasm.sh rebuilds them in CI and compares them with the committed ones.
#
# The blob is byte-reproducible: -ffile-prefix-map replaces the repository and sysroot paths with
# fixed ones, and -Wl,--strip-all drops the name and debug sections. The generator is built with
# -fno-exceptions because wasmi, the build crate's interpreter, has no wasm exception handling (the
# sources return Result and never throw).
#
# Usage: build-wasm.sh [OUT_DIR]   (default: the crate directory)
# Env:   WASI_SDK   wasi-sdk install prefix (default: /opt/wasi-sdk)
set -euo pipefail

# The pinned wasi-sdk. The blob's bytes depend on the toolchain, so another wasi-sdk would make
# check-wasm.sh report a stale blob when the generator hasn't changed. Bumping this changes the
# blob, and bumping project(VERSION) changes the version.hpp copied to cpp/; rebuild and commit
# after either.
EXPECTED_WASI_SDK="34.0"

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(git -C "$here" rev-parse --show-toplevel)"
wasi="${WASI_SDK:-/opt/wasi-sdk}"
out_dir="${1:-$(dirname "$here")}"
cxx="$wasi/bin/clang++"

if [[ ! -x "$cxx" ]]; then
    echo "error: wasi-sdk clang++ not found at $cxx" >&2
    echo "note: set WASI_SDK to your wasi-sdk install prefix" >&2
    exit 1
fi

# The VERSION file's first line starts with the version, such as "34.0"; later lines hold the
# components' hashes.
have_wasi="$(sed -n '1p' "$wasi/VERSION" 2>/dev/null | cut -d' ' -f1)"
if [[ "$have_wasi" != "$EXPECTED_WASI_SDK" ]]; then
    echo "error: wasi-sdk at $wasi is version '${have_wasi:-unknown}'; rustgen.wasm is built" \
         "with $EXPECTED_WASI_SDK" >&2
    echo "note: install wasi-sdk $EXPECTED_WASI_SDK, or point WASI_SDK at it" >&2
    exit 1
fi

# The generator's source files. The blob adds the wasm entry point, the native build the C ABI one.
generator=(
    src/lexer.cpp
    src/interpret.cpp
    src/parser.cpp
    src/features.cpp
    src/resolve.cpp
    src/resolver.cpp
    src/source.cpp
    src/wellknown_generated.cpp
    src/codegen/naming.cpp
    src/arenagen/layout.cpp
    src/arenagen/modes.cpp
    src/rustgen/generator.cpp
    src/rustgen/frame.cpp
)

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# version.hpp, the one cmake-generated header the sources need, made from the template and the
# project(VERSION) that cmake uses, so no configure step is needed.
version="$(sed -n 's/^project([^)]*VERSION \([0-9][0-9.]*\).*/\1/p' "$repo/CMakeLists.txt")"
if [[ -z "$version" ]]; then
    echo "error: could not read project(VERSION ...) from CMakeLists.txt" >&2
    exit 1
fi
mkdir -p "$work/gen-include/rapidproto"
sed "s/@PROJECT_VERSION@/$version/" "$repo/cmake/version.hpp.in" \
    > "$work/gen-include/rapidproto/version.hpp"

flags=(
    -std=c++17 -O2 -DNDEBUG -fno-exceptions -fno-rtti
    -I "$repo/include" -I "$work/gen-include"
    -ffile-prefix-map="$repo=." -ffile-prefix-map="$wasi=/wasi"
    -ffile-prefix-map="$work/gen-include=." -ffile-prefix-map="$work=/build"
)

objs=()
for tu in "${generator[@]}" src/rustgen/wasm_entry.cpp; do
    obj="$work/$(echo "$tu" | tr '/' '_').o"
    "$cxx" "${flags[@]}" -c "$repo/$tu" -o "$obj"
    objs+=("$obj")
done
# wasm-ld's default stack of 64 KiB is too small for the parser's and resolver's recursion on a
# deep schema; 8 MiB matches a typical native thread stack. Their depth limits bound the recursion,
# and the larger stack lets a deep but legal schema reach them without overflowing first.
blob="$out_dir/wasm/rustgen.wasm"
mkdir -p "$(dirname "$blob")"
"$cxx" "${flags[@]}" -Wl,--strip-all -Wl,-z,stack-size=8388608 "${objs[@]}" -o "$blob"
echo "built $blob ($(stat -c%s "$blob") bytes, version $version)"

# The native build's sources, at their repository paths: its .cpp files and every project header
# they include, as the preprocessor finds them (-MM leaves out system headers).
native=("${generator[@]/#/$repo/}" "$repo/src/rustgen/native_entry.cpp")
"$cxx" "${flags[@]}" -MM "${native[@]}" > "$work/deps"
cpp="$out_dir/cpp"
rm -rf "$cpp"
count=0
while read -r dep; do
    case "$dep" in
        "$repo"/*) rel="${dep#"$repo"/}" ;;
        "$work/gen-include"/*) rel="include/${dep#"$work/gen-include"/}" ;;
        *) echo "error: dependency outside the repository: $dep" >&2; exit 1 ;;
    esac
    mkdir -p "$(dirname "$cpp/$rel")"
    cp "$dep" "$cpp/$rel"
    count=$((count + 1))
done < <(tr -s ' \\' '\n\n' < "$work/deps" | grep -v -e ':$' -e '^$' | sort -u)
echo "copied $count files to $cpp"
