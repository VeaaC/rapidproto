#pragma once

// The schema parser: token stream to AST, built from the same combinators as the lexer, over
// Range<Token>. It follows the protobuf.com grammar for files, messages, fields, enums, oneofs,
// maps, extends, options and literals; a service is skipped as a balanced brace block. Error
// offsets are token indices into the input range, and the import resolver maps them to byte
// offsets through Token::byte_offset.

#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/lexer.hpp"  // Token, TokenKind
#include "rapidproto/range.hpp"
#include "rapidproto/result.hpp"

namespace rapidproto {

// Passed to the declaration parsers: the syntax level sets each field's presence and repeated
// encoding and each enum's openness. The feature pass refines editions files later.
struct ParseContext {
    SyntaxLevel syntax_level = SyntaxLevel::Proto2;  // absent syntax/edition decl => proto2
};

// OptionValue = ScalarValue | MessageLiteral | ListLiteral
Result<Parsed<OptionValue, Token>> parse_value(Range<Token> in);

// OptionDecl = "option" OptionName "=" OptionValue ";"
Result<Parsed<Option, Token>> parse_option_decl(Range<Token> in);

// CompactOptions = "[" Option { "," Option } "]"  (inline field/enum-value options)
Result<Parsed<std::vector<Option>, Token>> parse_compact_options(Range<Token> in);

// EnumDecl = [ "export" | "local" ] "enum" ident "{" { EnumElement } "}"
Result<Parsed<EnumNode, Token>> parse_enum(Range<Token> in, const ParseContext& ctx);

// FieldDecl = [ "required"|"optional"|"repeated" ] TypeName ident "=" intLit [CompactOptions] ";"
// Presence and repeated encoding come from `ctx`. Type resolution corrects them for message
// fields, and the feature pass sets them for editions.
Result<Parsed<FieldNode, Token>> parse_field(Range<Token> in, const ParseContext& ctx);

// MapFieldDecl = "map" "<" KeyType "," TypeName ">" ident "=" intLit [CompactOptions] ";"
Result<Parsed<MapFieldNode, Token>> parse_map_field(Range<Token> in);

// MessageDecl = [ "export"|"local" ] "message" ident "{" { MessageElement } "}". The body's nested
// messages, groups (a nested message plus an is_group field), extends and extension ranges are read
// with it. A group's message becomes a nested message of this one, even when the group is declared
// in a oneof or an extend.
Result<Parsed<MessageNode, Token>> parse_message(Range<Token> in, const ParseContext& ctx);

// File = [ SyntaxDecl ] { FileElement }. The top-level entry point: determines the syntax level
// from an optional syntax/edition declaration (absent => proto2), then parses file elements.
// `service` blocks are parsed past and dropped (gRPC out of scope). A token no file element
// accepts is an error, so on success nothing remains. An error names the farthest token the parse
// reached, `unexpected '<token>'`, unless one raised there says more.
Result<Parsed<FileNode, Token>> parse_file(Range<Token> in);

}  // namespace rapidproto
