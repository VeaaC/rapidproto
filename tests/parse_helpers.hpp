// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The two parse primitives the front-end suites build on: lex and parse the whole file, requiring
// success and full consumption for the ok path, and "rejected" meaning "errored or left tokens
// unconsumed" for the negative one. Each suite keeps only a one-line wrapper. Two places restate
// the pipeline inline: test_integration.cpp's corpus sweep collects every file's failure instead
// of stopping at the first, and test_parser_errors.cpp's depth sections pin the error message,
// which these helpers can't return.

#include <string>
#include <utility>

#include "catch_amalgamated.hpp"
#include "rapidproto/lexer.hpp"
#include "rapidproto/parser.hpp"
#include "rapidproto/range.hpp"

namespace rapidproto::test {

// Lex `src`, parse the whole file, require success + full consumption, return the FileNode.
inline FileNode parse_file_ok(std::string src) {
    auto lr = lex(std::move(src));
    REQUIRE(lr.is_ok());
    const LexResult lexed = std::move(lr).value();
    auto r = parse_file(Range<Token>(lexed.tokens));
    REQUIRE(r.is_ok());
    CHECK(r.value().remaining.empty());
    return std::move(r.value().value);
}

// Whether the whole-file parse rejects `src`: an error, or tokens left unconsumed.
inline bool parse_file_rejects(std::string src) {
    auto lr = lex(std::move(src));
    REQUIRE(lr.is_ok());
    const LexResult lexed = std::move(lr).value();
    auto r = parse_file(Range<Token>(lexed.tokens));
    return r.is_err() || !r.value().remaining.empty();
}

// The generic sub-parser pair: run `fn` (any parser entry point) over the lexed tokens.
// Same ok/rejected definitions as the whole-file forms above.
template <typename Fn>
auto parse_ok(std::string src, Fn fn) {
    auto lr = lex(std::move(src));
    REQUIRE(lr.is_ok());
    const LexResult lexed = std::move(lr).value();
    auto r = fn(Range<Token>(lexed.tokens));
    REQUIRE(r.is_ok());
    CHECK(r.value().remaining.empty());  // consumed every token
    return std::move(r.value().value);
}

template <typename Fn>
bool parse_rejects(std::string src, Fn fn) {
    auto lr = lex(std::move(src));
    REQUIRE(lr.is_ok());
    const LexResult lexed = std::move(lr).value();
    auto r = fn(Range<Token>(lexed.tokens));
    return r.is_err() || !r.value().remaining.empty();
}

}  // namespace rapidproto::test
