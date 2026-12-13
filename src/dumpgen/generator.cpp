// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#include "rapidproto/dumpgen/generator.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "rapidproto/arenagen/generator.hpp"
#include "rapidproto/arenagen/layout.hpp"
#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/emit.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/codegen/printer.hpp"
#include "rapidproto/codegen/wire.hpp"  // codegen::sibling_include
#include "rapidproto/version.hpp"

namespace rapidproto::dumpgen {
namespace {

using arenagen::SynthNames;
using codegen::cpp_type_name;
using codegen::CppNameTable;
using codegen::Printer;

// A sentinel address that tells "the profile drops this field" (skip it) from "no plan to consult,
// emit as declared" (nullptr) in the member lookup below. Never dereferenced.
const arenagen::MemberPlan kDropped;

// The sub-namespace of the file's package namespace that holds the generated internals. The dump
// header adds nothing public to the package namespace: `rapidproto::dump` reaches a message through
// its dumper<T> specialization in `rapidproto::dump_detail`.
constexpr std::string_view kDetailNs = "rp_dump_detail";

// The namespace of a message type's core dumper (rp_dump_write, which takes the Writer): the
// package namespace of its defining file, plus kDetailNs. Every recursive call is qualified with
// it, because argument-dependent lookup doesn't search a sub-namespace.
//
// The namespace comes from the name table's `type_ns`, recorded when the type was indexed, not
// from the FQN, which doesn't say where the package ends and nesting begins (naming.hpp). So it
// always matches the message_namespace() the header opens.
std::string dump_detail_ns(const CppNameTable& names, const std::string& fqn) {
    const auto it = names.type_ns.find(fqn);
    if (it == names.type_ns.end()) {
        // A generator bug (resolve() indexes every message), not bad input. The same policy as
        // cpp_type_name's unresolved_type_name: no plausible-but-wrong qualified call; an
        // undeclared identifier carrying the FQN fails to compile at the use site instead.
        std::string loud = "rp_type_ns_not_in_name_table__";
        for (const char ch : fqn) {
            loud += (ch == '.') ? '_' : ch;
        }
        return loud;
    }
    return "::" + codegen::join_ns(it->second, kDetailNs);
}

// How the debug writer treats a field's value, derived from the FieldNode; it follows the arena
// accessor's return-type categories.
enum class ValueKind : std::uint8_t {
    Scalar,   // integral -> numeric literal
    Bool,     // -> true/false, via write_bool
    Float,    // float/double -> a literal that reads back as the same value, via write_float
    String,   // string -> JSON-escaped quoted
    Bytes,    // bytes -> lowercase hex quoted
    Enum,     // -> "NAME" (numeric fallback), via rp_dump_enum_name
    Message,  // -> nested object (const T* accessor)
};

// The kind for a scalar type keyword. Shared by fields and map values so both render a `bool` or a
// `double` the same way.
ValueKind scalar_kind(std::string_view type_name) {
    if (type_name == "bool") {
        return ValueKind::Bool;
    }
    if (type_name == "float" || type_name == "double") {
        return ValueKind::Float;
    }
    if (type_name == "string") {
        return ValueKind::String;
    }
    if (type_name == "bytes") {
        return ValueKind::Bytes;
    }
    return ValueKind::Scalar;
}

ValueKind value_kind(const FieldNode& f) {
    if (f.is_message_type) {
        // A group is a message field with another wire encoding. Its arena accessor is the same
        // `const T*`, so it dumps as a Message with no special case.
        return ValueKind::Message;
    }
    if (f.is_enum_type) {
        return ValueKind::Enum;
    }
    return scalar_kind(f.type_name);
}

// Whether a scalar, string or enum field's arena accessor returns std::optional<T>: true with
// explicit presence (proto2 optional, proto3 optional). Implicit (proto3 singular) and required
// fields return the bare value; message fields always return const T*, null when absent. Repeated
// fields and maps are handled separately.
bool is_optional_accessor(const FieldNode& f) {
    return f.presence == FieldPresence::Explicit && !f.is_repeated;
}

// ── value writers ────────────────────────────────────────────────────────────────────────────────

// Writes the statement(s) that render one value `expr`, of the arena accessor's element type, into
// `w`. Enums route through rp_dump_enum_name. `detail_ns` is the callee's core-dumper namespace
// (dump_detail_ns), which only the Message arm uses, for its fully qualified recursive call. It is
// passed explicitly, never defaulted, so a new call site that reaches the Message arm can't
// silently emit a global-scope `::rp_dump_write`.
void emit_write_value(Printer& p, ValueKind kind, const std::string& expr,
                      const std::string& detail_ns) {
    switch (kind) {
        case ValueKind::Scalar:
            p.print("::rapidproto::dump_detail::write_int(w.os(), $e$);\n", {{"e", expr}});
            break;
        case ValueKind::Bool:
            p.print("::rapidproto::dump_detail::write_bool(w.os(), $e$);\n", {{"e", expr}});
            break;
        case ValueKind::Float:
            p.print("::rapidproto::dump_detail::write_float(w.os(), $e$);\n", {{"e", expr}});
            break;
        case ValueKind::String:
            p.print("w.string($e$);\n", {{"e", expr}});
            break;
        case ValueKind::Bytes:
            p.print("w.bytes($e$);\n", {{"e", expr}});
            break;
        case ValueKind::Enum:
            // rp_dump_enum_name returns the value's name, or nullptr for a value the enum doesn't
            // declare, which is written as UNKNOWN(<n>) straight to the stream. The value is bound
            // once so the accessor isn't called twice.
            p.print("{ const auto rp_e = $e$;\n", {{"e", expr}});
            p.print(
                "if (const char* rp_nm = ::rapidproto::dump_detail::rp_dump_enum_name(rp_e)) {"
                " w.os() << '\"' << rp_nm << '\"'; }\n");
            p.print(
                "else { w.os() << \"\\\"UNKNOWN(\";"
                " ::rapidproto::dump_detail::write_int(w.os(), static_cast<std::int32_t>(rp_e));"
                " w.os() << \")\\\"\"; } }\n");
            break;
        case ValueKind::Message:
            p.print("$ns$::rp_dump_write($e$, w);\n", {{"ns", detail_ns}, {"e", expr}});
            break;
    }
}

// ── enum name tables ─────────────────────────────────────────────────────────────────────────────

// Collects every enum defined in `m` and its nested messages. rp_dump_enum_name is emitted once, in
// the file that defines the enum, like the enum itself: a file that only uses an imported enum gets
// it through the import's .rp.dump.hpp, and a second definition would clash when both headers meet
// in one translation unit.
void collect_defined_enums(const MessageNode& m, std::vector<const EnumNode*>& out) {
    for (const EnumNode& e : m.enums) {
        out.push_back(&e);
    }
    for (const MessageNode& n : m.nested_messages) {
        collect_defined_enums(n, out);
    }
}

// Emits `const char* rp_dump_enum_name(E)`: a switch that returns the name the dump prints for each
// declared value, as a string literal, and nullptr for any other value, which the caller writes as
// UNKNOWN(<n>).
void emit_enum_name_fn(Printer& p, const CppNameTable& names, const std::string& fqn,
                       const EnumNode& node) {
    const std::string type = cpp_type_name(names, fqn);
    p.print("inline const char* rp_dump_enum_name($T$ rp_e) {\n", {{"T", type}});
    p.indent();
    p.print("switch (static_cast<std::int32_t>(rp_e)) {\n");
    p.indent();
    // Each value prints as the C++ enumerator the generated `enum class` declares for it, from the
    // shared helper: prefix-stripped where the enum allows it (STATE_ON -> ON) and deduped within
    // the enum, so two proto names that sanitize alike stay distinguishable in a dump.
    const std::vector<std::string> value_names = codegen::enum_value_names(node);
    std::unordered_set<std::int32_t> seen;  // an alias enum (allow_alias) repeats a number
    for (std::size_t i = 0; i < node.values.size(); ++i) {
        if (!seen.insert(node.values[i].number).second) {
            continue;
        }
        p.print("case $n$: return \"$name$\";\n",
                {{"n", std::to_string(node.values[i].number)}, {"name", value_names[i]}});
    }
    p.outdent();
    p.print("}\n");
    p.print("return nullptr;  // unknown (open enum): the caller renders UNKNOWN(<n>)\n");
    p.outdent();
    p.print("}\n");
}

// ── per-message dumper ───────────────────────────────────────────────────────────────────────────

// The `m.<accessor>()` call for a field (accessor id == the deduped local name in `names`).
std::string accessor_call(const CppNameTable& names, const FieldNode& f) {
    return "m." + names.local.at(&f) + "()";
}

// `kind` is value_kind(f), except that a raw message field passes Bytes: its accessor returns the
// payload as a ByteView (optional with explicit presence, a StringArrayView when repeated), which
// the dump writes as lowercase hex rather than as a nested object.
void emit_singular_field(Printer& p, const CppNameTable& names, const FieldNode& f,
                         ValueKind kind) {
    const std::string call = accessor_call(names, f);
    if (kind == ValueKind::Message) {
        // const T* accessor: skip when null, else write the key and recurse unless the path is
        // skipped.
        p.print("if (const auto* rp_p = $c$) {\n", {{"c", call}});
        p.indent();
        p.print("if (w.begin_field(rp_first, \"$k$\")) {\n", {{"k", f.name}});
        p.indent();
        p.print("w.push_path(\"$k$\");\n", {{"k", f.name}});
        emit_write_value(p, kind, "*rp_p", dump_detail_ns(names, f.resolved_type_fqn));
        p.print("w.pop_path();\n");
        p.outdent();
        p.print("}\n");
        p.outdent();
        p.print("}\n");
        return;
    }
    if (is_optional_accessor(f)) {
        // std::optional<T> accessor: skip when nullopt.
        p.print("if (const auto rp_v = $c$) {\n", {{"c", call}});
        p.indent();
        p.print("if (w.begin_field(rp_first, \"$k$\")) {\n", {{"k", f.name}});
        p.indent();
        emit_write_value(p, kind, "*rp_v", {});  // never Message: handled above
        p.outdent();
        p.print("}\n");
        p.outdent();
        p.print("}\n");
        return;
    }
    if (f.presence == FieldPresence::Implicit) {
        // Implicit presence (proto3 singular): unset can't be told from the default, so a field at
        // its default (0, false, "", the zero enum) is left out, as protobuf's JSON does.
        // decltype(rp_v){} is that default for the accessor's value type.
        //
        // Floats test the bits instead: `-0.0 != 0.0` is false, so `!=` would drop a negative zero,
        // which protobuf serializes and its JSON prints. `!=` on floats also trips -Wfloat-equal,
        // an error for users who build with -Werror.
        if (kind == ValueKind::Float) {
            p.print(
                "if (const auto rp_v = $c$;"
                " !::rapidproto::dump_detail::is_positive_zero(rp_v)) {\n",
                {{"c", call}});
        } else {
            p.print("if (const auto rp_v = $c$; rp_v != decltype(rp_v){}) {\n", {{"c", call}});
        }
        p.indent();
        p.print("if (w.begin_field(rp_first, \"$k$\")) {\n", {{"k", f.name}});
        p.indent();
        emit_write_value(p, kind, "rp_v", {});  // never Message: handled above
        p.outdent();
        p.print("}\n");
        p.outdent();
        p.print("}\n");
        return;
    }
    // Required: always present on the wire, so always written, even at the default value, unless
    // its path is skipped.
    p.print("if (w.begin_field(rp_first, \"$k$\")) {\n", {{"k", f.name}});
    p.indent();
    emit_write_value(p, kind, call, {});  // never Message: handled above
    p.outdent();
    p.print("}\n");
}

void emit_repeated_field(Printer& p, const CppNameTable& names, const FieldNode& f,
                         ValueKind kind) {
    const std::string call = accessor_call(names, f);
    // An empty repeated field is left out. Iterating the ArrayView yields `const T&` for a message
    // element, and the value or string_view otherwise.
    p.print("if (const auto& rp_r = $c$; !rp_r.empty()) {\n", {{"c", call}});
    p.indent();
    p.print("if (w.begin_field(rp_first, \"$k$\")) {\n", {{"k", f.name}});
    p.indent();
    // Message elements share the field's path (no index), so descendants can be skipped by e.g.
    // "people.address.city"; repeated scalar/string elements are not path-addressable (no push).
    if (kind == ValueKind::Message) {
        p.print("w.push_path(\"$k$\");\n", {{"k", f.name}});
    }
    p.print("w.group('[', ']', [&] {\n");
    p.indent();
    p.print("bool rp_efirst = true;\n");
    p.print("for (const auto& rp_el : rp_r) {\n");
    p.indent();
    p.print("w.entry_sep(rp_efirst);\n");
    emit_write_value(
        p, kind, "rp_el",
        kind == ValueKind::Message ? dump_detail_ns(names, f.resolved_type_fqn) : std::string{});
    p.print("if (w.overflowed()) { break; }\n");
    p.outdent();
    p.print("}\n");
    p.outdent();
    p.print("});\n");
    if (kind == ValueKind::Message) {
        p.print("w.pop_path();\n");
    }
    p.outdent();
    p.print("}\n");
    p.outdent();
    p.print("}\n");
}

void emit_map_field(Printer& p, const CppNameTable& names, const MapFieldNode& mp) {
    // The map accessor returns MapView<Entry>; each Entry has .key()/.value(). A map is written as
    // an object keyed by the stringified key, and left out when empty. The value kind comes from
    // the map's value type.
    ValueKind vkind = ValueKind::Scalar;
    if (mp.value_is_message) {
        vkind = ValueKind::Message;
    } else if (mp.value_is_enum) {
        vkind = ValueKind::Enum;
    } else {
        vkind = scalar_kind(mp.value_type);
    }
    const ValueKind kkind = scalar_kind(mp.key_type);
    p.print("if (const auto& rp_mp = m.$acc$(); !rp_mp.empty()) {\n",
            {{"acc", names.local.at(&mp)}});
    p.indent();
    p.print("if (w.begin_field(rp_first, \"$k$\")) {\n", {{"k", mp.name}});
    p.indent();
    if (vkind ==
        ValueKind::Message) {  // message-valued entries' fields sit under the map field's path
        p.print("w.push_path(\"$k$\");\n", {{"k", mp.name}});
    }
    p.print("w.group('{', '}', [&] {\n");
    p.indent();
    p.print("bool rp_efirst = true;\n");
    p.print("for (const auto& rp_ent : rp_mp) {\n");
    p.indent();
    p.print("w.entry_sep(rp_efirst);\n");
    // The object key is always a JSON string. proto restricts a map key to the integral types, bool
    // and string, so there are three renderings inside the quotes: an escaped string, the
    // `true`/`false` literal, and an integral key's decimal form.
    if (kkind == ValueKind::String) {
        p.print("w.string(rp_ent.key()); w.os() << \": \";\n");
    } else if (kkind == ValueKind::Bool) {
        p.print(
            "w.os() << '\"'; ::rapidproto::dump_detail::write_bool(w.os(), rp_ent.key());"
            " w.os() << \"\\\": \";\n");
    } else {
        p.print(
            "w.os() << '\"'; ::rapidproto::dump_detail::write_int(w.os(), rp_ent.key());"
            " w.os() << \"\\\": \";\n");
    }
    if (vkind == ValueKind::Message) {
        // value() is const V* for a message entry.
        p.print(
            "if (const auto* rp_vp = rp_ent.value()) { $ns$::rp_dump_write(*rp_vp, w); }"
            " else { w.os() << \"null\"; }\n",
            {{"ns", dump_detail_ns(names, mp.resolved_value_type_fqn)}});
    } else {
        emit_write_value(p, vkind, "rp_ent.value()", {});  // never Message: handled above
    }
    p.print("if (w.overflowed()) { break; }\n");
    p.outdent();
    p.print("}\n");
    p.outdent();
    p.print("});\n");
    if (vkind == ValueKind::Message) {
        p.print("w.pop_path();\n");
    }
    p.outdent();
    p.print("}\n");
    p.outdent();
    p.print("}\n");
}

void emit_oneof(Printer& p, const CppNameTable& names, const OneofNode& o,
                const std::string& oneof_tag) {
    // The arena oneof reader takes at most one (auto, auto) catch-all, and this passes one. It gets
    // the active member's tag type (`rp_tag`) and value; comparing the tag type with each member
    // tag (<Oneof>::<member>) finds the member, which is then written like a field. The unset state
    // (std::monostate) has no handler, so an unset oneof writes nothing.
    //
    // A oneof member is never dropped or raw: a profile entry naming one is an error, and a type
    // entry passes over oneof members (arenagen/modes.cpp).
    //
    // The reader is deduped in its class scope, since it can collide with the class's own name,
    // so its name comes from the shared table rather than from the proto name.
    p.print("m.$o$([&](auto rp_tag, const auto& rp_v) {\n", {{"o", names.local.at(&o)}});
    p.indent();
    p.print("using rp_Tag = std::decay_t<decltype(rp_tag)>;\n");
    for (const FieldNode& f : o.fields) {
        const ValueKind kind = value_kind(f);
        const std::string member_tag = oneof_tag + "::" + names.local.at(&f);
        p.print("if constexpr (std::is_same_v<rp_Tag, $tag$>) {\n", {{"tag", member_tag}});
        p.indent();
        p.print("if (w.begin_field(rp_first, \"$k$\")) {\n", {{"k", f.name}});
        p.indent();
        if (kind == ValueKind::Message) {
            p.print("w.push_path(\"$k$\");\n", {{"k", f.name}});
        }
        emit_write_value(p, kind, "rp_v",
                         kind == ValueKind::Message ? dump_detail_ns(names, f.resolved_type_fqn)
                                                    : std::string{});
        if (kind == ValueKind::Message) {
            p.print("w.pop_path();\n");
        }
        p.outdent();
        p.print("}\n");
        p.outdent();
        p.print("}\n");
    }
    p.outdent();
    p.print("});\n");
}

// Forward-declares the core rp_dump_write(const T&, Writer&) for `m` and every nested message, so
// a dumper can call one defined later in the file: A and B dumping each other, or a message that
// uses a type nested in a later one. The calls are qualified, and a qualified call needs a prior
// declaration ("no member named rp_dump_write" otherwise).
void emit_message_fwd_decls(Printer& p, const CppNameTable& names, const MessageNode& m) {
    for (const MessageNode& n : m.nested_messages) {
        emit_message_fwd_decls(p, names, n);
    }
    p.print("inline void rp_dump_write(const $T$& m, ::rapidproto::dump_detail::Writer& w);\n",
            {{"T", cpp_type_name(names, m.fqn)}});
}

// Emits the singular and repeated fields and the maps of one message, following its arena plan:
// a field or map missing from the plan's members was dropped and has no accessor, so it is
// skipped, and a raw message field holds a ByteView payload, written as hex rather than as a
// nested object. A null `layout` means no plan, and every field is emitted as declared.
void emit_fields_and_maps(Printer& p, const CppNameTable& names, const MessageNode& m,
                          const arenagen::MessageLayout* layout) {
    std::unordered_map<const void*, const arenagen::MemberPlan*> by_node;
    if (layout != nullptr) {
        for (const arenagen::MemberPlan& member : layout->members) {
            by_node.emplace(member.field != nullptr ? static_cast<const void*>(member.field)
                                                    : static_cast<const void*>(member.map_field),
                            &member);
        }
    }
    // nullptr: emit as declared (no plan); &kDropped: the profile dropped it (skip); else the plan.
    const auto member_for = [&](const void* node) -> const arenagen::MemberPlan* {
        if (layout == nullptr) {
            return nullptr;
        }
        const auto it = by_node.find(node);
        return it != by_node.end() ? it->second : &kDropped;
    };
    for (const FieldNode& f : m.fields) {
        const arenagen::MemberPlan* member = member_for(&f);
        if (member == &kDropped) {
            continue;  // dropped by the profile: no accessor exists
        }
        const bool raw = member != nullptr && member->kind == arenagen::FieldKind::Raw;
        const ValueKind kind = raw ? ValueKind::Bytes : value_kind(f);
        if (f.is_repeated) {
            emit_repeated_field(p, names, f, kind);
        } else {
            emit_singular_field(p, names, f, kind);
        }
    }
    for (const MapFieldNode& mp : m.map_fields) {
        if (member_for(&mp) == &kDropped) {
            continue;  // dropped by the profile; a map is never raw
        }
        emit_map_field(p, names, mp);
    }
}

// The core dumper for one message and, recursively, its nested messages: the rp_dump_write, taking
// the Writer, that every other dumper calls. Emitted inside the file's rp_dump_detail namespace.
void emit_message_core(Printer& p, const CppNameTable& names, const SynthNames& synth,
                       const arenagen::LayoutSet& layouts, const MessageNode& m) {
    // Nested messages first. The forward declarations, emitted for the whole file up front, let a
    // definition call any other message's dumper whatever the emission order.
    for (const MessageNode& n : m.nested_messages) {
        emit_message_core(p, names, synth, layouts, n);
    }
    const std::string type = cpp_type_name(names, m.fqn);
    p.print("inline void rp_dump_write(const $T$& m, ::rapidproto::dump_detail::Writer& w) {\n",
            {{"T", type}});
    p.indent();
    p.print("(void)m;\n");  // a zero-field message never reads `m`; keeps {} warning-free
    p.print("w.group('{', '}', [&] {\n");
    p.indent();
    p.print("bool rp_first = true;\n");
    // A message has has_unknown_fields() iff its layout has an unknown_bit, the test the arena
    // generator uses. Only the bit is kept, not the unknown fields, so the dump can say there were
    // some but not what they were.
    const arenagen::MessageLayout* layout = layouts.find(m.fqn);
    if (layout != nullptr && layout->unknown_bit >= 0) {
        // The key is the accessor's name: has_unknown_fields, with `_` appended when another member
        // took that name.
        p.print(
            "if (m.$h$()) { w.entry_sep(rp_first);"
            " w.os() << \"\\\"$h$\\\": true\"; }\n",
            {{"h", synth.unknown.at(&m)}});
    }
    emit_fields_and_maps(p, names, m, layout);
    for (const OneofNode& o : m.oneofs) {
        emit_oneof(p, names, o, type + "::" + synth.case_tag.at(&o));
    }
    p.print("(void)rp_first;\n");  // no fields -> unused; keeps an empty message ({}) warning-free
    p.outdent();
    p.print("});\n");
    p.outdent();
    p.print("}\n\n");
}

// Emits the hook `rapidproto::dump` dispatches through, for `m` and each nested message: a
// `dumper<T>` specialization in the runtime's detail namespace, whose write() forwards to the
// core dumper in rp_dump_detail.
void emit_message_public(Printer& p, const CppNameTable& names, const MessageNode& m) {
    for (const MessageNode& n : m.nested_messages) {
        emit_message_public(p, names, n);
    }
    const std::string type = cpp_type_name(names, m.fqn);
    const std::string detail = dump_detail_ns(names, m.fqn);

    // A class template rather than overloads: `dump` is a template, and a qualified call inside it
    // binds where `dump` is defined, so an overload declared in a header included later would
    // never be found.
    p.print("template <>\nstruct dumper<$T$> {\n", {{"T", type}});
    p.indent();
    p.print("static void write(const $T$& m, Writer& w) { $ns$::rp_dump_write(m, w); }\n",
            {{"T", type}, {"ns", detail}});
    p.outdent();
    p.print("};\n\n");
}

}  // namespace

std::string generate_header(const FileNode& file, const CppNameTable& names,
                            const arenagen::LayoutSet& layouts) {
    Printer p;
    const SynthNames synth = arenagen::build_synth_names(names, layouts, file);
    p.print(
        "// Generated by rapidprotoc $v$. DO NOT EDIT.\n"
        "// Debug dumper. Depends on rapidproto/dump_runtime.hpp (Apache-2.0).\n",
        {{"v", kVersion}});
    p.print("#pragma once\n\n");
    // Only what the generated dump code names: std::int32_t (the enum UNKNOWN(<n>) fallback),
    // w.os() streaming, and the decay_t/is_same_v dispatch. Everything else comes in through
    // dump_runtime.hpp below.
    p.print("#include <cstdint>\n");
    p.print("#include <ostream>\n");
    p.print("#include <type_traits>\n\n");
    // Including the debug header alone is enough to decode and dump: it includes the arena header,
    // with the decoder and the message and enum types, and the IWYU export counts those as
    // provided here.
    p.print("#include \"$h$\"  // IWYU pragma: export\n",
            {{"h", codegen::sibling_include(file.filename, ".rp.hpp")}});
    p.print("#include \"rapidproto/dump_runtime.hpp\"\n");
    // A field may use an imported type, whose dumper is in that file's debug header. Including
    // each import's debug header declares its rp_dump_detail namespace before the qualified calls
    // into it, and keeps every debug header self-contained, as the arena header's import includes
    // do for it.
    codegen::emit_import_includes(p, file, ".rp.dump.hpp");
    p.print("\n");

    // rp_dump_enum_name(E) for each enum this file defines (collect_defined_enums), in
    // rapidproto::dump_detail: every dumper calls it by one qualified name, overload resolution on
    // the enum type picks the function, and nothing lands in the runtime's public namespace.
    std::vector<const EnumNode*> defined_enums;
    defined_enums.reserve(file.enums.size());
    for (const EnumNode& e : file.enums) {
        defined_enums.push_back(&e);
    }
    for (const MessageNode& m : file.messages) {
        collect_defined_enums(m, defined_enums);
    }
    if (!defined_enums.empty()) {
        p.print("namespace rapidproto::dump_detail {\n\n");
        for (const EnumNode* e : defined_enums) {
            emit_enum_name_fn(p, names, e->fqn, *e);
            p.print("\n");
        }
        p.print("}  // namespace rapidproto::dump_detail\n\n");
    }

    // The core dumpers, in the package namespace's kDetailNs (dump_detail_ns).
    const std::string ns = codegen::message_namespace(names, file);
    p.print("namespace $ns$ {\n\n", {{"ns", ns}});
    if (!file.messages.empty()) {
        p.print("namespace $d$ {\n\n", {{"d", kDetailNs}});
        for (const MessageNode& m : file.messages) {
            emit_message_fwd_decls(p, names, m);
        }
        p.print("\n");
        for (const MessageNode& m : file.messages) {
            emit_message_core(p, names, synth, layouts, m);
        }
        p.print("}  // namespace $d$\n\n", {{"d", kDetailNs}});
    }
    p.print("}  // namespace $ns$\n\n", {{"ns", ns}});
    // The dumper<T> hooks, reopening the runtime's namespace after every core is defined.
    if (!file.messages.empty()) {
        p.print("namespace rapidproto::dump_detail {\n\n");
        for (const MessageNode& m : file.messages) {
            emit_message_public(p, names, m);
        }
        p.print("}  // namespace rapidproto::dump_detail\n");
    }
    return p.str();
}

}  // namespace rapidproto::dumpgen
