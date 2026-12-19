#include <catch_amalgamated.hpp>

#include "parse_helpers.hpp"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/lexer.hpp"
#include "rapidproto/parser.hpp"
#include "rapidproto/range.hpp"
#include "rapidproto/result.hpp"

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

using rapidproto::test::parse_ok;
using rapidproto::test::parse_rejects;

// True if the message body fails to parse, either outright or by leaving input unconsumed.
bool rejects(const std::string& body) {
    const ParseContext ctx;
    return parse_rejects("message Holder { " + body + " }",
                         [&](Range<Token> in) { return parse_message(in, ctx); });
}

// Index of the first cardinality keyword, i.e. where a oneof label error must be reported.
std::size_t first_label_token(const std::vector<Token>& tokens) {
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const TokenKind k = tokens[i].kind;
        if (k == TokenKind::KwOptional || k == TokenKind::KwRepeated ||
            k == TokenKind::KwRequired) {
            return i;
        }
    }
    return tokens.size();
}

// A oneof, parsed through its enclosing message: the oneof parser is internal to parser.cpp
// because a `group` member synthesizes a message that belongs to the message, not the oneof.
MessageNode message_ok(const std::string& body) {
    const ParseContext ctx;  // proto2, the default
    return parse_ok("message Holder { " + body + " }",
                    [&](Range<Token> in) { return parse_message(in, ctx); });
}

OneofNode oneof_ok(const std::string& src) {
    MessageNode m = message_ok(src);
    REQUIRE(m.oneofs.size() == 1);
    return std::move(m.oneofs[0]);
}

FieldNode field_ok(std::string src, SyntaxLevel syntax) {
    ParseContext ctx;
    ctx.syntax_level = syntax;
    return parse_ok(std::move(src), [&](Range<Token> in) { return parse_field(in, ctx); });
}

bool field_rejects(std::string src, SyntaxLevel syntax) {
    ParseContext ctx;
    ctx.syntax_level = syntax;
    return parse_rejects(std::move(src), [&](Range<Token> in) { return parse_field(in, ctx); });
}

}  // namespace

// Presence truth table

TEST_CASE("field presence: proto2") {
    CHECK(field_ok("required int32 x = 1;", SyntaxLevel::Proto2).presence ==
          FieldPresence::Required);
    CHECK(field_ok("optional int32 x = 1;", SyntaxLevel::Proto2).presence ==
          FieldPresence::Explicit);
    CHECK(field_ok("int32 x = 1;", SyntaxLevel::Proto2).presence == FieldPresence::Explicit);

    const FieldNode rep = field_ok("repeated int32 x = 1;", SyntaxLevel::Proto2);
    CHECK(rep.is_repeated);
}

TEST_CASE("field presence: proto3") {
    // No keyword + scalar -> implicit.
    CHECK(field_ok("int32 x = 1;", SyntaxLevel::Proto3).presence == FieldPresence::Implicit);
    // `optional` -> explicit.
    CHECK(field_ok("optional int32 x = 1;", SyntaxLevel::Proto3).presence ==
          FieldPresence::Explicit);
    // No keyword + message/enum type: implicit at parse time; the type-resolution pass promotes
    // message-typed fields to explicit once the reference is resolved.
    CHECK(field_ok("Foo x = 1;", SyntaxLevel::Proto3).presence == FieldPresence::Implicit);

    const FieldNode rep = field_ok("repeated int32 x = 1;", SyntaxLevel::Proto3);
    CHECK(rep.is_repeated);
}

TEST_CASE("field presence: editions default is explicit") {
    // Editions default field_presence is EXPLICIT; the feature pass refines it.
    CHECK(field_ok("int32 x = 1;", SyntaxLevel::Edition).presence == FieldPresence::Explicit);
}

// Repeated encoding truth table

TEST_CASE("repeated encoding: packable scalar defaults") {
    CHECK(field_ok("repeated int32 x = 1;", SyntaxLevel::Proto2).repeated_encoding ==
          RepeatedEncoding::Expanded);
    CHECK(field_ok("repeated int32 x = 1;", SyntaxLevel::Proto3).repeated_encoding ==
          RepeatedEncoding::Packed);
    CHECK(field_ok("repeated int32 x = 1;", SyntaxLevel::Edition).repeated_encoding ==
          RepeatedEncoding::Packed);
}

TEST_CASE("repeated encoding: non-packable types are expanded") {
    CHECK(field_ok("repeated string x = 1;", SyntaxLevel::Proto3).repeated_encoding ==
          RepeatedEncoding::Expanded);
    CHECK(field_ok("repeated bytes x = 1;", SyntaxLevel::Proto3).repeated_encoding ==
          RepeatedEncoding::Expanded);
}

TEST_CASE("repeated encoding: a user type takes the syntax default until it is resolved") {
    // The parser can't tell an enum from a message yet: type resolution puts a message back to
    // Expanded, and an enum keeps the default.
    CHECK(field_ok("repeated Foo x = 1;", SyntaxLevel::Proto3).repeated_encoding ==
          RepeatedEncoding::Packed);
    CHECK(field_ok("repeated Foo x = 1;", SyntaxLevel::Proto2).repeated_encoding ==
          RepeatedEncoding::Expanded);
}

TEST_CASE("field: editions over-permissively accepts optional/required keywords") {
    // Editions removed these keywords, but the parser accepts them; the feature pass sets an
    // editions field's presence anyway.
    CHECK(field_ok("required int32 x = 1;", SyntaxLevel::Edition).presence ==
          FieldPresence::Required);
    CHECK(field_ok("optional int32 x = 1;", SyntaxLevel::Edition).presence ==
          FieldPresence::Explicit);
}

TEST_CASE("field: numbers are not range-checked (parser only)") {
    CHECK(field_ok("int32 x = 19000;", SyntaxLevel::Proto3).number == 19000);  // reserved range
    CHECK(field_ok("int32 x = 536870911;", SyntaxLevel::Proto3).number == 536870911);  // 2^29 - 1
}

// Type names, numbers, options

TEST_CASE("field: scalar/qualified/leading-dot type names retained as written") {
    CHECK(field_ok("int32 x = 1;", SyntaxLevel::Proto3).type_name == "int32");
    CHECK(field_ok("foo.Bar x = 1;", SyntaxLevel::Proto3).type_name == "foo.Bar");
    CHECK(field_ok(".foo.Bar x = 1;", SyntaxLevel::Proto3).type_name == ".foo.Bar");
}

TEST_CASE("field: number and compact options") {
    const FieldNode f =
        field_ok("repeated int32 x = 5 [packed = false, deprecated = true];", SyntaxLevel::Proto3);
    CHECK(f.name == "x");
    CHECK(f.number == 5);
    REQUIRE(f.options.size() == 2);
    CHECK(f.options[0].name[0].name == "packed");
    CHECK(f.options[1].name[0].name == "deprecated");
}

TEST_CASE("field: keyword-spelled field names are allowed") {
    CHECK(field_ok("int32 message = 1;", SyntaxLevel::Proto3).name == "message");
    CHECK(field_ok("int32 optional = 1;", SyntaxLevel::Proto2).name == "optional");
}

TEST_CASE("field: malformed declarations are rejected") {
    CHECK(field_rejects("int32 x 1;", SyntaxLevel::Proto3));     // missing '='
    CHECK(field_rejects("int32 = 1;", SyntaxLevel::Proto3));     // missing name
    CHECK(field_rejects("int32 x = 1", SyntaxLevel::Proto3));    // missing ';'
    CHECK(field_rejects("int32 x = -1;", SyntaxLevel::Proto3));  // field number cannot be negative
}

// Maps

TEST_CASE("map field: key/value types, number, options") {
    const MapFieldNode m =
        parse_ok("map<string, Foo> entries = 7 [deprecated = true];", parse_map_field);
    CHECK(m.name == "entries");
    CHECK(m.key_type == "string");
    CHECK(m.value_type == "Foo");
    CHECK(m.number == 7);
    REQUIRE(m.options.size() == 1);
    CHECK(m.options[0].name[0].name == "deprecated");
}

TEST_CASE("map field: scalar value and qualified value types") {
    CHECK(parse_ok("map<int32, int64> m = 1;", parse_map_field).value_type == "int64");
    CHECK(parse_ok("map<int64, foo.Bar> m = 1;", parse_map_field).key_type == "int64");
    CHECK(parse_ok("map<int64, .foo.Bar> m = 1;", parse_map_field).value_type == ".foo.Bar");
    CHECK(parse_ok("map<sint32, int32> m = 1;", parse_map_field).key_type == "sint32");
    CHECK(parse_ok("map<fixed64, int32> m = 1;", parse_map_field).key_type == "fixed64");
}

TEST_CASE("map field: key-type validity is not enforced (parser only)") {
    // map<Foo, Bar> has an invalid key type, but the parser stores it as written;
    // resolve_types rejects it.
    const MapFieldNode m = parse_ok("map<Foo, Bar> m = 1;", parse_map_field);
    CHECK(m.key_type == "Foo");
    CHECK(m.value_type == "Bar");
}

TEST_CASE("map field: malformed declarations are rejected") {
    // map_rejects, not `rejects`: the file-scope `rejects` wraps its argument in a Holder message,
    // while this one hands the source to parse_map_field as is.
    auto map_rejects = [](std::string src) {
        return parse_rejects(std::move(src), parse_map_field);
    };
    CHECK(map_rejects("map<string> m = 1;"));         // missing value type
    CHECK(map_rejects("map string, int32> m = 1;"));  // missing '<'
    CHECK(map_rejects("map<string, int32> m = 1"));   // missing ';'
}

// Oneofs

TEST_CASE("oneof: fields are always explicit, with options") {
    const OneofNode o = oneof_ok(
        "oneof choice { option deprecated = true; int32 a = 1; Foo b = 2; string c = 3; }");
    CHECK(o.name == "choice");
    REQUIRE(o.options.size() == 1);
    CHECK(o.options[0].name[0].name == "deprecated");
    REQUIRE(o.fields.size() == 3);
    CHECK(o.fields[0].name == "a");
    CHECK(o.fields[0].number == 1);
    CHECK(o.fields[1].type_name == "Foo");
    CHECK(o.fields[0].presence == FieldPresence::Explicit);
    CHECK(o.fields[1].presence == FieldPresence::Explicit);
    CHECK(o.fields[2].presence == FieldPresence::Explicit);
    CHECK_FALSE(o.fields[0].is_repeated);
}

TEST_CASE("oneof: the body follows the spec's OneofElement, which has no empty statement") {
    // MessageElement lists EmptyDecl and OneofElement doesn't; protoc agrees ("Expected type
    // name."). An empty oneof body passes: `{ OneofElement }` admits zero elements, and we follow
    // the grammar where protoc is stricter.
    CHECK(rejects("oneof p { int32 i = 1; ; }"));
    CHECK(rejects("oneof p { ; }"));
    CHECK_FALSE(rejects("oneof p { }"));  // grammar-legal; protoc enforces a prose rule we do not
    // MessageElement does list EmptyDecl, so `;` stays legal in a message body.
    CHECK_FALSE(rejects("; int32 a = 1; ;"));
    // The label check looks only at a member's first token, so a `.`-rooted type name that starts
    // with a label keyword is still a legal type.
    CHECK_FALSE(rejects("oneof p { .optional.Foo f = 1; }"));
}

TEST_CASE("oneof: a group member synthesizes a message in the ENCLOSING scope") {
    // protoc accepts `group` inside a oneof. A oneof is not a scope, so the synthesized message
    // belongs to the message while the delimited field joins the oneof.
    const MessageNode m =
        message_ok("oneof pick { int32 i = 1; group G = 2 { optional int32 x = 3; } }");
    REQUIRE(m.oneofs.size() == 1);
    REQUIRE(m.oneofs[0].fields.size() == 2);
    CHECK(m.oneofs[0].fields[0].name == "i");
    const FieldNode& group_field = m.oneofs[0].fields[1];
    CHECK(group_field.name == "g");       // the field is the lowercased group name
    CHECK(group_field.type_name == "G");  // ... referring to the synthesized message
    CHECK(group_field.number == 2);
    CHECK(group_field.is_group);
    CHECK(group_field.message_encoding == MessageEncoding::Delimited);
    CHECK(group_field.presence == FieldPresence::Explicit);  // every oneof member is explicit
    CHECK_FALSE(group_field.is_repeated);
    // The message lands beside the oneof, not inside it.
    REQUIRE(m.nested_messages.size() == 1);
    CHECK(m.nested_messages[0].name == "G");
    REQUIRE(m.nested_messages[0].fields.size() == 1);
    CHECK(m.nested_messages[0].fields[0].name == "x");
}

TEST_CASE("oneof: a member must not carry a label") {
    // protoc says "Fields in oneofs must not have labels", and the spec's oneof productions have
    // no slot for one. parse_group accepts a label (at message scope the spec requires one), so
    // the oneof body refuses it itself.
    for (const char* src :
         {"oneof p { optional group G = 2 { optional int32 x = 3; } }",
          "oneof p { repeated group G = 2 { optional int32 x = 3; } }",
          "oneof p { required group G = 2 { optional int32 x = 3; } }",
          "oneof p { optional int32 y = 1; }", "oneof p { repeated int32 y = 1; }"}) {
        auto lr = lex("message Holder { " + std::string(src) + " }");
        REQUIRE(lr.is_ok());
        const LexResult lexed = std::move(lr).value();
        const ParseContext ctx;
        auto r = parse_message(Range<Token>(lexed.tokens), ctx);
        REQUIRE(r.is_err());
        // The position too: a parser error's `byte_offset` holds a token index, and it must be
        // the label's rather than the brace's or the end of input's.
        CHECK(r.error().byte_offset == first_label_token(lexed.tokens));
        CHECK(r.error().message.find("must not have a label") != std::string::npos);
    }
}

TEST_CASE("oneof: field-level compact options") {
    const OneofNode o = oneof_ok("oneof c { int32 a = 1 [deprecated = true]; }");
    REQUIRE(o.fields.size() == 1);
    REQUIRE(o.fields[0].options.size() == 1);
    CHECK(o.fields[0].options[0].name[0].name == "deprecated");
}
