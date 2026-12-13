#pragma once

// Lexer: source text to a flat token stream.
//
// Whitespace and comments are dropped. String literals are escape-decoded into Token::str_value,
// and adjacent string literals merge into one token. A numeric literal is classified as int or
// float here; the parser reads its value. Keywords get their own TokenKind from a lookup table,
// but the parser still accepts a keyword wherever a name is expected, since protobuf allows
// keywords as names.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "rapidproto/result.hpp"

namespace rapidproto {

enum class TokenKind : std::uint8_t {
    // Literals / names
    Identifier,
    IntLiteral,
    FloatLiteral,
    StringLiteral,

    // Keywords. An assert in src/lexer.cpp compares the keyword table's size with the
    // KwSyntax..KwNan range, so an enumerator added without a table entry, which would lex as an
    // identifier, fails every debug run of the lexer tests. A static_assert can't do it because
    // the table's size isn't constexpr. parser.cpp's is_keyword tests the same range.
    KwSyntax,  // first keyword: the range starts here
    KwEdition,
    KwPackage,
    KwImport,
    KwWeak,
    KwPublic,
    KwOption,
    KwExport,
    KwLocal,
    KwMessage,
    KwEnum,
    KwService,
    KwExtend,
    KwExtensions,
    KwRpc,
    KwReturns,
    KwStream,
    KwGroup,
    KwOneof,
    KwRequired,
    KwOptional,
    KwRepeated,
    KwInt32,
    KwInt64,
    KwUint32,
    KwUint64,
    KwSint32,
    KwSint64,
    KwFixed32,
    KwFixed64,
    KwSfixed32,
    KwSfixed64,
    KwFloat,
    KwDouble,
    KwBool,
    KwString,
    KwBytes,
    KwReserved,
    KwMap,
    KwTo,
    KwMax,
    KwInf,
    KwNan,  // last keyword: the range ends here

    // Symbols: the spec's 15 punctuation tokens plus `Plus`. The spec has '+' only inside a numeric
    // exponent, but an option value may start with '+', so the lexer emits it and the parser
    // decides where it's allowed.
    Semicolon,  // ;
    Comma,      // ,
    Dot,        // .
    Colon,      // :
    Slash,      // /
    Equals,     // =
    Minus,      // -
    Plus,       // +
    LAngle,     // <
    RAngle,     // >
    LParen,     // (
    RParen,     // )
    LBracket,   // [
    RBracket,   // ]
    LBrace,     // {
    RBrace,     // }
};

struct Token {
    TokenKind kind;
    std::string_view text;        // the token's span in the source buffer
    std::string str_value;        // decoded value (string literals only; empty otherwise)
    std::size_t byte_offset = 0;  // offset of `text` within the source buffer
};

// The lexed token stream plus the source it views into. `source` is held behind a pointer so the
// string never moves, and Token::text stays valid when the LexResult or its Result is moved.
struct LexResult {
    std::vector<Token> tokens;
    std::unique_ptr<std::string> source;
};

// Lex `source` (consumed). On success the tokens reference *result.source.
Result<LexResult> lex(std::string source);

}  // namespace rapidproto
