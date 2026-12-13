// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// Identifier rules for the Rust emitter: keyword escaping, the `rp_` reservation, dedup by
// identity, case conversion, and the names of enum consts, classify variants and oneof variants.
// Only the enum prefix rule (enum_value_prefix) comes from the shared codegen layer. Escaping lives
// here rather than in codegen/naming.hpp because Rust's keywords and `r#` raw identifiers differ
// from C++'s.

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/emit.hpp"  // enum_value_prefix

namespace rapidproto::rustgen {

// Rust's strict and reserved keywords in the 2015 to 2024 editions. A proto identifier equal to
// one of these is not a legal bare Rust identifier.
inline bool is_rust_keyword(std::string_view s) {
    static const std::unordered_set<std::string_view> kKeywords = {
        // strict
        "as", "break", "const", "continue", "crate", "dyn", "else", "enum", "extern", "false", "fn",
        "for", "if", "impl", "in", "let", "loop", "match", "mod", "move", "mut", "pub", "ref",
        "return", "self", "Self", "static", "struct", "super", "trait", "true", "type", "unsafe",
        "use", "where", "while", "async", "await",
        // reserved, `try` since 2018 and `gen` since 2024
        "abstract", "become", "box", "do", "final", "gen", "macro", "override", "priv", "typeof",
        "unsized", "virtual", "yield", "try"};
    return kKeywords.count(s) != 0;
}

// `self`, `Self`, `super`, `crate` cannot be written as raw identifiers (`r#self` is rejected), so
// a collision with one is escaped with a trailing `_` instead of `r#`.
inline bool is_raw_ineligible(std::string_view s) {
    return s == "self" || s == "Self" || s == "super" || s == "crate";
}

// A proto identifier -> a legal Rust identifier: a keyword becomes `r#kw` (or `kw_` for the four
// that cannot be raw); `_` alone becomes `_x` (a bare `_` is a wildcard, not an identifier);
// anything else is unchanged. Case is the caller's responsibility (apply it before escaping).
inline std::string escape_rust_ident(std::string name) {
    if (name == "_") {
        return "_x";
    }
    if (is_raw_ineligible(name)) {
        return name + "_";
    }
    if (is_rust_keyword(name)) {
        return "r#" + name;
    }
    return name;
}

// A schema-derived name that shares a namespace with the generator's own names never starts with
// `rp_` followed by anything but `_`: such a name gains a `_` after the prefix (`rp_x` -> `rp__x`).
// That shape belongs to the generator: a message's `rp_presence`/`rp_unknown` storage and
// `rp_decode_into` worker, which accessors share a namespace with, and a generated body's locals,
// which an enum newtype's constructor would capture. A name already starting `rp__` keeps its
// spelling; if it meets a reserved `rp_x` -> `rp__x` in one scope, the scope's dedup separates them
// like any other collision.
inline std::string reserve_rp_prefix(std::string name) {
    if (name.rfind("rp_", 0) == 0 && name.rfind("rp__", 0) != 0) {
        name.insert(3, 1, '_');
    }
    return name;
}

// Rust's primitive type names. They aren't keywords (a struct may be called `u8`), but a schema
// type of that name would shadow the primitive for every generated reference in its module:
// `&'a [u8]`, `u32::MAX`, an `enum i32` newtype wrapping itself.
inline bool is_rust_primitive(std::string_view s) {
    static const std::unordered_set<std::string_view> kPrimitives = {
        "bool", "char", "str", "i8",  "i16",  "i32",   "i64", "i128", "isize",
        "u8",   "u16",  "u32", "u64", "u128", "usize", "f32", "f64"};
    return kPrimitives.count(s) != 0;
}

// A schema-derived type name (a message's arena and stream structs, an enum newtype):
// keyword-escaped, with a primitive name gaining a trailing `_`, so no generated item is named like
// a primitive. Not yet deduped.
inline std::string type_ident(std::string_view raw) {
    std::string name = escape_rust_ident(std::string(raw));
    if (is_rust_primitive(name)) {
        name += '_';
    }
    return name;
}

// The identifier an escaped name denotes: the raw identifier `r#type` is the identifier `type`.
// Dedup sets and derived names (`<T>Visitor`, `<T>Class`, `<snake>_stream`) work on this, never on
// the spelling.
inline std::string_view ident_identity(std::string_view name) {
    return name.rfind("r#", 0) == 0 ? name.substr(2) : name;
}

// Makes the escaped identifier `name` unique within `taken`, which holds identities (so `r#type`
// collides with a plain `type`), by appending `_` to the bare name until it is free, and records
// it. A suffixed name needs no re-escaping, since no keyword ends in `_`. codegen::dedup_suffix
// compares spellings, so it would let `r#type_` and `type_`, one identifier, through.
inline std::string dedup_ident(std::unordered_set<std::string>& taken, const std::string& name) {
    std::string bare(ident_identity(name));
    if (taken.insert(bare).second) {
        return name;
    }
    bare += '_';
    while (!taken.insert(bare).second) {
        bare += '_';
    }
    return bare;
}

// `SCREAMING_SNAKE` or `snake_case` -> `PascalCase`: each `_`-separated run is lower-cased, then
// its first character upper-cased. Only `_` splits words: `HTTP2_SERVER` -> `Http2Server`, and
// `myX` -> `Myx`. Through pascal_ident it names classify variants, oneof enums and oneof variants
// (Rust enum variants are UpperCamelCase; a non-camel name warns).
inline std::string to_pascal_case(std::string_view s) {
    std::string out;
    bool start_word = true;
    for (const char c : s) {
        if (c == '_') {
            start_word = true;
            continue;
        }
        if (start_word) {
            out += (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c;
            start_word = false;
        } else {
            out += (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
        }
    }
    return out;
}

// A proto name -> a legal Rust UpperCamelCase identifier, for every classify variant, oneof enum
// and oneof variant; the caller dedups it with dedup_ident. PascalCase, then a `V` in front of an
// empty or digit-headed result (`_` and `__` give an empty one, `_2D` gives `2d` and so `V2d`),
// then keyword-escaped (`self` -> `Self_`).
inline std::string pascal_ident(std::string_view raw) {
    std::string name = to_pascal_case(raw);
    if (name.empty() || (name.front() >= '0' && name.front() <= '9')) {
        name.insert(name.begin(), 'V');
    }
    return escape_rust_ident(name);
}

// `PascalCase`/`camelCase`/`ALLCAPS` -> `snake_case`, for the per-message module a message's nested
// types live in and the `<snake>_stream` macro names. A `_` is inserted before an uppercase letter
// that follows a lowercase/digit, or that begins a word after an acronym run
// (`HTTPServer` -> `http_server`, `MyMsg` -> `my_msg`).
inline std::string to_snake_case(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c >= 'A' && c <= 'Z') {
            const bool prev_lower_or_digit = i > 0 && ((s[i - 1] >= 'a' && s[i - 1] <= 'z') ||
                                                       (s[i - 1] >= '0' && s[i - 1] <= '9'));
            const bool acronym_boundary = i > 0 && i + 1 < s.size() && s[i - 1] >= 'A' &&
                                          s[i - 1] <= 'Z' && s[i + 1] >= 'a' && s[i + 1] <= 'z';
            if (prev_lower_or_digit || acronym_boundary) {
                out += '_';
            }
            out += static_cast<char>(c - ('A' - 'a'));
        } else {
            out += c;
        }
    }
    return out;
}

// Whether the enum's conventional `<ENUMNAME>_` prefix can be stripped from every value: all values
// carry it and each remainder can start an identifier (non-empty, no leading digit). Unlike the C++
// rule, a keyword remainder still allows stripping, since Rust escapes it with `r#`. All or nothing
// per enum, so a conventionally named enum reads `Color::RED`.
inline bool rust_prefix_strippable(const EnumNode& node, std::string_view prefix) {
    if (node.values.empty()) {
        return false;
    }
    return std::all_of(node.values.begin(), node.values.end(), [&](const EnumValueNode& value) {
        const std::string_view name = value.name;
        if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) {
            return false;
        }
        const char head = name[prefix.size()];
        return head < '0' || head > '9';  // a leading-digit remainder is not a valid identifier
    });
}

// The newtype const name for each value, in declaration order: prefix stripped where the enum
// allows, Rust-escaped, deduped within the enum (two names colliding gain trailing `_`) and against
// the `classify` method of the same `impl` (consts and methods share its value namespace). Kept in
// the value's as-written case (proto enum values are SCREAMING_SNAKE by convention, which is also
// Rust's convention for associated consts).
inline std::vector<std::string> enum_const_names(const EnumNode& node) {
    const std::string prefix = codegen::enum_value_prefix(node.name);
    const bool strip = rust_prefix_strippable(node, prefix);
    std::unordered_set<std::string> taken = {"classify"};
    std::vector<std::string> out;
    out.reserve(node.values.size());
    for (const auto& value : node.values) {
        std::string_view raw = value.name;
        if (strip) {
            raw.remove_prefix(prefix.size());
        }
        out.push_back(dedup_ident(taken, escape_rust_ident(std::string(raw))));
    }
    return out;
}

// The classify-enum variant name for each value, in declaration order: PascalCase of the (prefix-
// stripped) value, Rust-escaped, deduped within the enum and against the reserved `Unknown` variant
// the classify enum always carries (a proto `UNKNOWN` value must not shadow it).
inline std::vector<std::string> enum_variant_names(const EnumNode& node) {
    const std::string prefix = codegen::enum_value_prefix(node.name);
    const bool strip = rust_prefix_strippable(node, prefix);
    std::unordered_set<std::string> taken;
    taken.insert("Unknown");  // the reserved `Unknown(i32)` variant
    std::vector<std::string> out;
    out.reserve(node.values.size());
    for (const auto& value : node.values) {
        std::string_view raw = value.name;
        if (strip) {
            raw.remove_prefix(prefix.size());
        }
        out.push_back(dedup_ident(taken, pascal_ident(raw)));
    }
    return out;
}

// The variant name for each field of a oneof, in declaration order: PascalCase of the field name,
// escaped and deduped within the oneof (`my_x` and `MY_X` both give `MyX`, so the second becomes
// `MyX_`). No prefix stripping (a oneof has no enum-style value prefix) and no reserved seed (a
// oneof enum is closed, with no synthesized `Unknown` variant).
inline std::vector<std::string> oneof_variant_names(const OneofNode& oneof) {
    std::unordered_set<std::string> taken;
    std::vector<std::string> out;
    out.reserve(oneof.fields.size());
    for (const FieldNode& field : oneof.fields) {
        out.push_back(dedup_ident(taken, pascal_ident(field.name)));
    }
    return out;
}

}  // namespace rapidproto::rustgen
