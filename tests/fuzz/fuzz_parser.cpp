// libFuzzer harness for the schema front-end over arbitrary bytes: the lexer, the parser and the
// semantic passes (editions features, FQN computation, type resolution, decode-relevant option
// interpretation). The three decode targets beside it don't reach the front-end.
//
// A schema is trusted input (SECURITY.md puts a malicious `.proto` out of scope, unlike encoded
// messages), but the front-end must still never crash or hit UB: a malformed schema gets a
// diagnostic.
//
// No filesystem: the bytes are one already-read file, so no import resolution runs. That path is
// I/O and path handling rather than parsing, and driving it would make each input depend on what's
// on disk.
//
// Build:
//   clang++-20 -std=c++17 -O1 -g -Iinclude -fsanitize=fuzzer,address,undefined \
//     -fno-sanitize-recover=all \
//     tests/fuzz/fuzz_parser.cpp src/lexer.cpp src/parser.cpp src/features.cpp src/resolve.cpp \
//     src/interpret.cpp src/source.cpp src/resolver.cpp src/wellknown_generated.cpp \
//     -o build/fuzz/fuzz_parser
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "rapidproto/ast.hpp"
#include "rapidproto/lexer.hpp"
#include "rapidproto/parser.hpp"
#include "rapidproto/range.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    std::string source(reinterpret_cast<const char*>(data), size);

    auto lexed = rapidproto::lex(std::move(source));
    if (lexed.is_err()) {
        return 0;
    }
    const rapidproto::LexResult tokens = std::move(lexed).value();

    auto parsed = rapidproto::parse_file(rapidproto::Range<rapidproto::Token>(tokens.tokens));
    if (parsed.is_err()) {
        return 0;
    }
    // Trailing tokens mean the file isn't fully parsed; rapidprotoc rejects that, so the semantic
    // passes never see such an AST.
    if (!parsed.value().remaining.empty()) {
        return 0;
    }

    // The semantic passes run over a file set, so wrap the parsed file in one the way the resolver
    // would. `analyze` edits the AST in place (features, FQNs, resolved type references), the part
    // most worth driving with malformed input.
    rapidproto::ResolvedFileSet set;
    set.files.push_back(std::move(parsed).value().value);
    set.files.front().filename = "fuzz.proto";
    set.file_index.emplace(set.files.front().filename, 0);
    (void)rapidproto::analyze(set);
    return 0;
}
