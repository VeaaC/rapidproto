// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#include "rapidproto/arenagen/generator.hpp"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rapidproto/arenagen/layout.hpp"
#include "rapidproto/arenagen/modes.hpp"
#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/emit.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/codegen/printer.hpp"
#include "rapidproto/codegen/wire.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/version.hpp"

namespace rapidproto::arenagen {
namespace {

using codegen::cpp_type_name;
using codegen::CppNameTable;
using codegen::Printer;
using codegen::relative_type_name;

// ── small string helpers ─────────────────────────────────────────────────────────────────────────

// A numeric or bool scalar keyword's C++ storage type, from the shared codegen table. Callers pass
// only those keywords (string and bytes become ArenaString, enums and messages go elsewhere); any
// other keyword comes back unchanged rather than as an empty type.
std::string cpp_scalar(std::string_view type) {
    const std::string_view cpp = codegen::cpp_numeric_type(type);
    return std::string(cpp.empty() ? type : cpp);
}

std::string capitalize(std::string_view name) {
    std::string out(name);
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

std::string mask_word_type(std::size_t mask_size) {
    switch (mask_size) {
        case 1:
            return "std::uint8_t";
        case 2:
            return "std::uint16_t";
        case 4:
            return "std::uint32_t";
        default:
            return "std::uint64_t";  // 8, or each element of a >64-bit array
    }
}

constexpr std::size_t kWordBytes = 8;  // a uint64 mask word; >8 mask bytes means a uint64[] array
constexpr int kWordBits = 64;

// A `(mask & bit)` test for bit index `bit`, honoring single- vs multi-word masks.
std::string bit_test(const std::string& mask, const MessageLayout& layout, int bit) {
    if (layout.mask_size > kWordBytes) {
        return "(" + mask + "[" + std::to_string(bit / kWordBits) + "] & (std::uint64_t{1} << " +
               std::to_string(bit % kWordBits) + "))";
    }
    return "(" + mask + " & (" + mask_word_type(layout.mask_size) + "{1} << " +
           std::to_string(bit) + "))";
}

// ── type-name helpers ────────────────────────────────────────────────────────────────────────────

// Refs to long-lived inputs; Emit is a short-lived, non-copied bundle threaded through emission.
struct Emit {
    // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
    Printer& printer;
    const CppNameTable& names;
    const LayoutSet& layouts;
    const SynthNames& synth;
    // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

std::string member_id(const Emit& emit, const MemberPlan& m) {
    return m.field != nullptr ? emit.names.local.at(m.field) : emit.names.local.at(m.map_field);
}

// The private storage member for a field or map node. SynthNames::storage dedups it in the class
// scope, so it isn't always `m_` plus the member's id.
std::string storage_id(const Emit& emit, const MemberPlan& m) {
    const void* node = m.field != nullptr ? static_cast<const void*>(m.field)
                                          : static_cast<const void*>(m.map_field);
    return emit.synth.storage.at(node);
}

// The oneof union's type name, `rp_<oneof>_union`, built from the raw proto name. sanitize()
// escapes every user name that starts with `rp_`, so it can't collide and needs no dedup.
std::string oneof_union_type(const OneofNode& oneof) {
    return "rp_" + oneof.name + "_union";
}

std::string repeated_elem_type(const Emit& emit, const FieldNode& field) {
    if (field.is_message_type || field.is_enum_type) {
        return cpp_type_name(emit.names, field.resolved_type_fqn);
    }
    if (field.type_name == "string" || field.type_name == "bytes") {
        return "::rapidproto::ArenaString";
    }
    return cpp_scalar(field.type_name);
}

// The C++ type of a member's storage. A bit-only bool has none; emit_storage skips it.
std::string storage_type(const Emit& emit, const MemberPlan& m) {
    switch (m.kind) {
        case FieldKind::InlineScalar:
            return cpp_scalar(m.field->type_name);
        case FieldKind::InlineEnum:
            return cpp_type_name(emit.names, m.target_fqn);
        case FieldKind::BorrowString:
            return "::rapidproto::ArenaString";
        case FieldKind::InlineFixedSubMsg:
            return cpp_type_name(emit.names, m.target_fqn);
        case FieldKind::PointerSubMsg:
            return "const " + cpp_type_name(emit.names, m.target_fqn) + "*";
        case FieldKind::Repeated:
            return "::rapidproto::ArrayView<" + repeated_elem_type(emit, *m.field) + ">";
        case FieldKind::Map:
            return "::rapidproto::MapView<" + emit.synth.entry_type.at(m.map_field) + ">";
        case FieldKind::Raw:
            return m.field->is_repeated ? "::rapidproto::ArrayView<::rapidproto::ArenaString>"
                                        : "::rapidproto::ArenaString";
    }
    return "";
}

std::string oneof_member_storage(const Emit& emit, const OneofMemberPlan& m) {
    switch (m.kind) {
        case FieldKind::InlineEnum:
            return cpp_type_name(emit.names, m.target_fqn);
        case FieldKind::BorrowString:
            return "::rapidproto::ArenaString";
        case FieldKind::InlineFixedSubMsg:
            return cpp_type_name(emit.names, m.target_fqn);
        case FieldKind::PointerSubMsg:
            return "const " + cpp_type_name(emit.names, m.target_fqn) + "*";
        case FieldKind::InlineScalar:
        case FieldKind::Repeated:  // a oneof has no repeated or map member, and profiles reject
        case FieldKind::Map:       // raw there, so the planner never produces these; the scalar
        case FieldKind::Raw:       // spelling keeps the switch total without a default
            return cpp_scalar(m.field->type_name);
    }
    return cpp_scalar(m.field->type_name);  // unreachable; keeps -Wreturn-type quiet
}

// ── nested map-entry struct ──────────────────────────────────────────────────────────────────────
void emit_map_entry(const Emit& emit, const MemberPlan& m, const std::string& enclosing) {
    Printer& p = emit.printer;
    assert(m.entry.has_value());
    const EntryPlan& e = *m.entry;
    const std::string key_store = e.key_kind == FieldKind::BorrowString
                                      ? "::rapidproto::ArenaString"
                                      : cpp_scalar(m.map_field->key_type);
    std::string val_store;
    switch (e.value_kind) {
        case FieldKind::BorrowString:
            val_store = "::rapidproto::ArenaString";
            break;
        case FieldKind::InlineEnum:
        case FieldKind::InlineFixedSubMsg:
        case FieldKind::PointerSubMsg:
            val_store = cpp_type_name(emit.names, e.value_fqn);
            break;
        case FieldKind::InlineScalar:
        case FieldKind::Repeated:  // a map value is never repeated/map/raw; the scalar spelling
        case FieldKind::Map:       // keeps the switch total without a default
        case FieldKind::Raw:
            val_store = cpp_scalar(m.map_field->value_type);
    }
    const std::string key_decl = key_store + " rp_key;";
    const std::string val_decl =
        (e.value_kind == FieldKind::PointerSubMsg ? "const " + val_store + "* rp_value;"
                                                  : val_store + " rp_value;");

    p.print("struct $N$ {\n", {{"N", emit.synth.entry_type.at(m.map_field)}});
    p.indent();
    // Read-only accessors over private storage, so user code can't change a decoded entry. The
    // enclosing message's decoder, a friend, fills it.
    if (e.key_kind == FieldKind::BorrowString) {
        p.print("std::string_view key() const noexcept { return rp_key.view(); }\n");
    } else {
        p.print("$T$ key() const noexcept { return rp_key; }\n", {{"T", key_store}});
    }
    switch (e.value_kind) {
        case FieldKind::BorrowString:
            p.print("std::string_view value() const noexcept { return rp_value.view(); }\n");
            break;
        case FieldKind::PointerSubMsg:
            p.print("const $T$* value() const noexcept { return rp_value; }\n", {{"T", val_store}});
            break;
        case FieldKind::InlineFixedSubMsg:
            p.print("const $T$* value() const noexcept { return &rp_value; }\n",
                    {{"T", val_store}});
            break;
        case FieldKind::InlineScalar:
        case FieldKind::InlineEnum:
        case FieldKind::Repeated:  // repeated/map/raw: never a map value (see val_store above)
        case FieldKind::Map:
        case FieldKind::Raw:
            p.print("$T$ value() const noexcept { return rp_value; }\n", {{"T", val_store}});
    }
    p.print("friend class $E$;\n", {{"E", enclosing}});
    p.outdent();
    p.print(" private:\n");
    p.indent();
    if (e.key_offset <= e.value_offset) {  // storage in compact (offset) order
        p.print("$d$\n", {{"d", key_decl}});
        p.print("$d$\n", {{"d", val_decl}});
    } else {
        p.print("$d$\n", {{"d", val_decl}});
        p.print("$d$\n", {{"d", key_decl}});
    }
    p.outdent();
    p.print("};\n");
}

// ── oneof ────────────────────────────────────────────────────────────────────────────────────────
void emit_oneof_visit_tags(const Emit& emit, const OneofPlan& o) {
    Printer& p = emit.printer;
    // The member tag types, one per member and named after it, each with a `Value` typedef. They
    // mirror the streaming decoder's field tag types, so the oneof reader uses the same
    // combine/handles_one dispatch: unhandled members are ignored, and one (auto, auto) catch-all
    // is allowed. The unset state is std::monostate, outside this struct, so it can't clash with a
    // member named `none`.
    p.print("struct $S$ {\n", {{"S", emit.synth.case_tag.at(o.oneof)}});
    p.indent();
    for (const OneofMemberPlan& member : o.members) {
        std::string vt;
        if (member.kind == FieldKind::BorrowString) {
            vt = "std::string_view";
        } else if (member.kind == FieldKind::InlineFixedSubMsg ||
                   member.kind == FieldKind::PointerSubMsg) {
            // Bare (decayed) type: handlers take `const <T>&` (the arena object, no copy), but the
            // dispatch traits compare decayed parameter types, so Value must not be a reference.
            vt = cpp_type_name(emit.names, member.target_fqn);
        } else {
            vt = oneof_member_storage(emit, member);  // scalar / enum
        }
        p.print("struct $m$ { using Value = $V$; };\n",
                {{"m", emit.names.local.at(member.field)}, {"V", vt}});
    }
    p.outdent();
    p.print("};\n");
}

// The union of a oneof's members. Its no-op default constructor leaves no member active; the
// decoder sets one, and the oneof reader dispatches on the discriminant. Trivially destructible
// and copyable. It goes in the private section, unlike the visit-tag struct, since no accessor
// exposes it.
//
// The union makes the enclosing message non-trivially default-constructible, so the decoder must
// value-initialize each message to zero the discriminant (unset). Arena::create<T>() does that
// with `::new (mem) T()`, and a repeated element is assigned from `T{}`; default-initialization
// would leave the discriminant indeterminate.
void emit_oneof_union(const Emit& emit, const OneofPlan& o) {
    Printer& p = emit.printer;
    p.print("union $U$ {\n", {{"U", oneof_union_type(*o.oneof)}});
    p.indent();
    for (const OneofMemberPlan& member : o.members) {
        p.print("$T$ $m$;\n", {{"T", oneof_member_storage(emit, member)},
                               {"m", emit.names.local.at(member.field)}});
    }
    p.print("$U$() noexcept {}\n", {{"U", oneof_union_type(*o.oneof)}});
    p.outdent();
    p.print("};\n");
}

void emit_oneof_accessors(const Emit& emit, const OneofPlan& o, const std::string& owner) {
    Printer& p = emit.printer;
    const std::string tag = emit.synth.case_tag.at(o.oneof);
    // The oneof reader, named after the oneof and deduped in the class scope like every member,
    // since a oneof name can equal the message's own name. It takes one handler per member and/or
    // one (auto, auto) catch-all and calls the active member's handler; an unhandled member is
    // ignored. The dispatch is the streaming decoder's combine/handles_one, called through
    // invoke_handler. Handlers return void, as does the reader, since the message is already
    // decoded and there is nothing to abort. A `[](std::monostate)` handler takes the unset state.
    p.print("template <class... rp_Fs> void $n$(rp_Fs&&... rp_fs) const {\n",
            {{"n", emit.names.local.at(o.oneof)}});
    p.indent();
    for (const OneofMemberPlan& member : o.members) {
        const std::string& id = emit.names.local.at(member.field);
        std::string tagref = tag;
        tagref += "::";
        tagref += id;
        std::string args = tagref;
        args += ", typename ";
        args += tagref;
        args += "::Value";
        // The member tag type as a user writes it, relative to the namespace: several corpus
        // messages share a local name, so a bare one cannot say which reader rejected the handler.
        std::string member_tag = owner;
        member_tag += "::";
        member_tag += tagref;
        std::string what = "oneof member '";
        what += member_tag;
        what += '\'';
        std::string expected = member_tag;
        expected += "::Value";
        // The catch-all docs/arena.md shows for a oneof: every member takes one value.
        codegen::emit_dispatch_guards(p, "rp_Fs", args, what, member_tag, expected,
                                      "(auto, auto) -> void");
    }
    std::string oneof_name = owner;
    oneof_name += "::";
    oneof_name += emit.names.local.at(o.oneof);
    std::string unset = "the unset case of oneof '";
    unset += oneof_name;
    unset += '\'';
    codegen::emit_dispatch_guards(p, "rp_Fs", "std::monostate", unset, "std::monostate", "", "");
    // Per-handler stray guard: every handler must name one of this oneof's member tags or
    // std::monostate, or be a catch-all. Catches a handler pasted from another oneof's reader,
    // which no per-member guard would see.
    std::string tags;
    for (const OneofMemberPlan& member : o.members) {
        tags += tag;
        tags += "::";
        tags += emit.names.local.at(member.field);
        tags += ", ";
    }
    tags += "std::monostate";
    p.print(
        "static_assert((true && ... && !::rapidproto::is_stray_handler<rp_Fs, $tags$>),"
        " \"a handler matches no member of oneof '$o$'\");\n",
        {{"tags", tags}, {"o", oneof_name}});
    p.print("auto rp_d = ::rapidproto::combine(static_cast<rp_Fs&&>(rp_fs)...);\n");
    p.print("switch ($c$) {\n", {{"c", emit.synth.case_member.at(o.oneof)}});
    p.indent();
    int index = 1;
    for (const OneofMemberPlan& member : o.members) {
        const std::string& id = emit.names.local.at(member.field);
        std::string val;
        if (member.kind == FieldKind::PointerSubMsg) {
            val = "*";  // stored as a pointer -> hand over a const ref
        }
        val += emit.synth.storage.at(o.oneof);
        val += '.';
        val += id;
        if (member.kind == FieldKind::BorrowString) {
            val += ".view()";
        }
        p.print("case $i$:\n", {{"i", std::to_string(index++)}});
        p.indent();
        p.print(
            "if constexpr ((false || ... ||"
            " ::rapidproto::handles_one<rp_Fs, $S$::$id$, typename $S$::$id$::Value>)) {\n",
            {{"S", tag}, {"id", id}});
        p.print("::rapidproto::invoke_handler(rp_d, $S$::$id${}, $val$);\n",
                {{"S", tag}, {"id", id}, {"val", val}});
        p.print("}\n");
        p.print("break;\n");
        p.outdent();
    }
    p.print("default:\n");
    p.indent();
    p.print(
        "if constexpr ((false || ... || ::rapidproto::handles_one<rp_Fs, std::monostate>)) {\n");
    p.print("::rapidproto::invoke_handler(rp_d, std::monostate{});\n");
    p.print("}\n");
    p.print("break;\n");
    p.outdent();
    p.outdent();
    p.print("}\n");
    p.outdent();
    p.print("}\n");
}

// ── field accessors ──────────────────────────────────────────────────────────────────────────────
void emit_field_accessor(const Emit& emit, const MessageLayout& layout, const MemberPlan& m) {
    Printer& p = emit.printer;
    const std::string id = member_id(emit, m);
    // A scalar, enum or string field with explicit presence returns std::optional<T>, empty when
    // absent; an implicit or required one returns the bare value. A message field's `const T*`
    // accessor returns null when absent. No has_<f>() is emitted.
    switch (m.kind) {
        case FieldKind::InlineScalar:
            if (m.is_bool && m.presence_bit >= 0) {
                p.print(
                    "std::optional<bool> $id$() const noexcept { return $p$ != 0 ?"
                    " std::optional<bool>($b$ != 0) : std::nullopt; }\n",
                    {{"id", id},
                     {"p", bit_test(emit.synth.mask.at(layout.fqn), layout, m.presence_bit)},
                     {"b", bit_test(emit.synth.mask.at(layout.fqn), layout, m.value_bit)}});
            } else if (m.is_bool) {
                p.print("bool $id$() const noexcept { return $b$ != 0; }\n",
                        {{"id", id},
                         {"b", bit_test(emit.synth.mask.at(layout.fqn), layout, m.value_bit)}});
            } else if (m.presence_bit >= 0) {
                p.print(
                    "std::optional<$T$> $id$() const noexcept { return $p$ != 0 ?"
                    " std::optional<$T$>($s$) : std::nullopt; }\n",
                    {{"s", storage_id(emit, m)},
                     {"T", cpp_scalar(m.field->type_name)},
                     {"id", id},
                     {"p", bit_test(emit.synth.mask.at(layout.fqn), layout, m.presence_bit)}});
            } else {
                p.print("$T$ $id$() const noexcept { return $s$; }\n",
                        {{"s", storage_id(emit, m)},
                         {"T", cpp_scalar(m.field->type_name)},
                         {"id", id}});
            }
            break;
        case FieldKind::InlineEnum:
            if (m.presence_bit >= 0) {
                p.print(
                    "std::optional<$T$> $id$() const noexcept { return $p$ != 0 ?"
                    " std::optional<$T$>($s$) : std::nullopt; }\n",
                    {{"s", storage_id(emit, m)},
                     {"T", cpp_type_name(emit.names, m.target_fqn)},
                     {"id", id},
                     {"p", bit_test(emit.synth.mask.at(layout.fqn), layout, m.presence_bit)}});
            } else {
                p.print("$T$ $id$() const noexcept { return $s$; }\n",
                        {{"s", storage_id(emit, m)},
                         {"T", cpp_type_name(emit.names, m.target_fqn)},
                         {"id", id}});
            }
            break;
        case FieldKind::BorrowString:
            if (m.presence_bit >= 0) {
                p.print(
                    "std::optional<std::string_view> $id$() const noexcept { return $p$ != 0 ?"
                    " std::optional<std::string_view>($s$.view()) : std::nullopt; }\n",
                    {{"s", storage_id(emit, m)},
                     {"id", id},
                     {"p", bit_test(emit.synth.mask.at(layout.fqn), layout, m.presence_bit)}});
            } else {
                p.print("std::string_view $id$() const noexcept { return $s$.view(); }\n",
                        {{"s", storage_id(emit, m)}, {"id", id}});
            }
            break;
        case FieldKind::InlineFixedSubMsg:
            if (m.presence_bit >= 0) {
                p.print("const $T$* $id$() const noexcept { return $b$ != 0 ? &$s$ : nullptr; }\n",
                        {{"s", storage_id(emit, m)},
                         {"T", cpp_type_name(emit.names, m.target_fqn)},
                         {"id", id},
                         {"b", bit_test(emit.synth.mask.at(layout.fqn), layout, m.presence_bit)}});
            } else {  // required: always present
                p.print("const $T$* $id$() const noexcept { return &$s$; }\n",
                        {{"s", storage_id(emit, m)},
                         {"T", cpp_type_name(emit.names, m.target_fqn)},
                         {"id", id}});
            }
            break;
        case FieldKind::PointerSubMsg:
            p.print("const $T$* $id$() const noexcept { return $s$; }\n",
                    {{"s", storage_id(emit, m)},
                     {"T", cpp_type_name(emit.names, m.target_fqn)},
                     {"id", id}});
            break;
        case FieldKind::Repeated:
            if (repeated_elem_type(emit, *m.field) == "::rapidproto::ArenaString") {
                // Stored as ArrayView<ArenaString>; the accessor yields std::string_view elements.
                p.print(
                    "::rapidproto::StringArrayView $id$() const noexcept {"
                    " return ::rapidproto::StringArrayView($s$); }\n",
                    {{"s", storage_id(emit, m)}, {"id", id}});
            } else {
                p.print("$T$ $id$() const noexcept { return $s$; }\n",
                        {{"s", storage_id(emit, m)}, {"T", storage_type(emit, m)}, {"id", id}});
            }
            break;
        case FieldKind::Map:
            p.print("$T$ $id$() const noexcept { return $s$; }\n",
                    {{"s", storage_id(emit, m)}, {"T", storage_type(emit, m)}, {"id", id}});
            break;
        case FieldKind::Raw:
            // The payload(s), for the field type's own decode(): a StringArrayView when repeated,
            // optional<ByteView> with explicit presence (absent when the data is null; see
            // raw_member in layout.cpp), and a bare ByteView when required, which a successful
            // decode always sets.
            if (m.field->is_repeated) {
                p.print(
                    "::rapidproto::StringArrayView $id$() const noexcept {"
                    " return ::rapidproto::StringArrayView($s$); }\n",
                    {{"s", storage_id(emit, m)}, {"id", id}});
            } else if (m.field->presence == FieldPresence::Explicit) {
                p.print(
                    "std::optional<::rapidproto::ByteView> $id$() const noexcept {"
                    " return $s$.data() != nullptr ?"
                    " std::optional<::rapidproto::ByteView>($s$.view()) : std::nullopt; }\n",
                    {{"s", storage_id(emit, m)}, {"id", id}});
            } else {
                p.print("::rapidproto::ByteView $id$() const noexcept { return $s$.view(); }\n",
                        {{"s", storage_id(emit, m)}, {"id", id}});
            }
            break;
    }
}

// ── storage ──────────────────────────────────────────────────────────────────────────────────────
void emit_storage(const Emit& emit, const MessageLayout& layout) {
    std::vector<std::pair<std::size_t, std::string>> slots;
    for (const MemberPlan& m : layout.members) {
        if (m.size > 0) {
            slots.emplace_back(m.offset, storage_type(emit, m) + " " + storage_id(emit, m) + ";");
        }
    }
    for (const OneofPlan& o : layout.oneofs) {
        slots.emplace_back(o.disc_offset,
                           "std::uint8_t " + emit.synth.case_member.at(o.oneof) + ";");
        slots.emplace_back(o.union_offset,
                           oneof_union_type(*o.oneof) + " " + emit.synth.storage.at(o.oneof) + ";");
    }
    if (layout.mask_size > 0) {
        const std::string& mask = emit.synth.mask.at(layout.fqn);
        const std::string decl =
            layout.mask_size > 8
                ? "std::uint64_t " + mask + "[" + std::to_string(layout.mask_size / 8) + "];"
                : mask_word_type(layout.mask_size) + " " + mask + ";";
        slots.emplace_back(layout.mask_offset, decl);
    }
    std::stable_sort(slots.begin(), slots.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [off, decl] : slots) {
        emit.printer.print("$d$\n", {{"d", decl}});
    }
}

// ── message ──────────────────────────────────────────────────────────────────────────────────────

// The types `message`'s own members need visible, by how visible (collect_must_precede adds those
// of the classes nested in it):
//  - `complete`: a sub-message stored by value, in the class, a oneof's union or a map entry. Its
//    type must already be defined.
//  - `enclosing`: a sub-message behind a pointer or in a repeated field, whose type only has to
//    be nameable. A direct sibling is nameable through its forward declaration, but a type nested
//    in a sibling (`Sibling::Inner`) only once that sibling is complete. So an `enclosing` entry
//    orders siblings only when it is nested in one, which keeps siblings that point at each other
//    compiling through their forward declarations.
// Enums order nothing: `is_enum` marks one, and the header names it through the common header.
void collect_own_targets(const LayoutSet& layouts, const MessageNode& message,
                         std::unordered_set<std::string>& complete,
                         std::unordered_set<std::string>& enclosing) {
    const MessageLayout& layout = *layouts.find(message.fqn);
    const auto classify = [&](FieldKind kind, const std::string& fqn, bool is_enum) {
        if (fqn.empty() || is_enum) {
            return;
        }
        switch (kind) {
            case FieldKind::InlineFixedSubMsg:  // inlined by value -> the type must be complete
                complete.insert(fqn);
                break;
            case FieldKind::PointerSubMsg:
            case FieldKind::Repeated:  // ArrayView<T>: T must be nameable
                enclosing.insert(fqn);
                break;
            case FieldKind::InlineEnum:
            case FieldKind::InlineScalar:
            case FieldKind::BorrowString:
            case FieldKind::Map:  // the caller classifies the entry's value kind separately
            case FieldKind::Raw:  // raw payloads are ArenaString views; no target type is named
                break;
        }
    };
    for (const MemberPlan& m : layout.members) {
        classify(m.kind, m.target_fqn, m.field != nullptr && m.field->is_enum_type);
        if (m.kind == FieldKind::Map && m.entry.has_value()) {
            classify(m.entry->value_kind, m.entry->value_fqn,  // map key is always scalar
                     m.map_field != nullptr && m.map_field->value_is_enum);
        }
    }
    for (const OneofPlan& o : layout.oneofs) {
        for (const OneofMemberPlan& member : o.members) {
            classify(member.kind, member.target_fqn,
                     member.field != nullptr && member.field->is_enum_type);
        }
    }
}

// collect_own_targets over `message` and every message nested in it.
void collect_must_precede(const LayoutSet& layouts, const MessageNode& message,
                          std::unordered_set<std::string>& complete,
                          std::unordered_set<std::string>& enclosing) {
    collect_own_targets(layouts, message, complete, enclosing);
    for (const MessageNode& nested : message.nested_messages) {
        collect_must_precede(layouts, nested, complete, enclosing);
    }
}

// Orders sibling messages so that every type a sibling needs visible is emitted before it, by a
// post-order DFS over the "B must precede A" edges. Siblings that each need the other first, such
// as two that each use a type nested in the other, have no order that compiles: rapidprotoc
// refuses the schema (find_order_cycle), and topo_order_siblings still returns an order. When
// `cycle` is given, it receives such a pair, or nullopt.
std::vector<const MessageNode*> ordered_siblings(
    const LayoutSet& layouts, const std::vector<MessageNode>& siblings,
    std::optional<std::pair<const MessageNode*, const MessageNode*>>* cycle = nullptr) {
    std::vector<std::unordered_set<std::string>> complete(siblings.size());
    std::vector<std::unordered_set<std::string>> enclosing(siblings.size());
    for (std::size_t i = 0; i < siblings.size(); ++i) {
        collect_must_precede(layouts, siblings[i], complete[i], enclosing[i]);
    }
    const auto depends_on = [&](std::size_t a, std::size_t b) {  // must B precede A?
        const std::string& root = siblings[b].fqn;
        const auto under = [&](const std::string& t) {  // t is strictly nested under B
            return t.size() > root.size() && t.compare(0, root.size(), root) == 0 &&
                   t[root.size()] == '.';
        };
        // A by-value target needs B whether it is B or is nested under it; a nameable target needs
        // B only when nested under it, since B's forward declaration covers B itself.
        return std::any_of(complete[a].begin(), complete[a].end(),
                           [&](const std::string& t) { return t == root || under(t); }) ||
               std::any_of(enclosing[a].begin(), enclosing[a].end(), under);
    };
    std::vector<const MessageNode*> order = codegen::topo_order_siblings(siblings, depends_on);
    if (cycle != nullptr) {
        *cycle = codegen::find_order_violation(siblings, order, depends_on);
    }
    return order;
}

// The first pair of sibling messages, at any depth, that each need the other defined first, or
// nullopt.
std::optional<std::pair<const MessageNode*, const MessageNode*>> sibling_order_cycle(
    const LayoutSet& layouts, const std::vector<MessageNode>& siblings) {
    std::optional<std::pair<const MessageNode*, const MessageNode*>> cycle;
    ordered_siblings(layouts, siblings, &cycle);
    for (const MessageNode& message : siblings) {
        if (cycle.has_value()) {
            break;
        }
        cycle = sibling_order_cycle(layouts, message.nested_messages);
    }
    return cycle;
}

// Where a class definition sits. C++ lets a nested class be defined inside its enclosing class or,
// once that class is complete, at namespace scope (`class Point::Segment { ... };`). A nested
// class is defined inside unless it can't be, and then it is put off and defined after the
// top-level class (plan_class says when).
struct Nesting {
    std::vector<const MessageNode*> open;  // the classes being defined around this point
    // The classes put off and not defined yet, each with its path from the namespace.
    std::vector<std::pair<const MessageNode*, std::string>>* pending;
};

// Whether `target` is `root` or a type nested in it.
bool at_or_under(const std::string& target, const std::string& root) {
    return target == root ||
           (target.size() > root.size() && target.compare(0, root.size(), root) == 0 &&
            target[root.size()] == '.');
}

// Plans `message` as defined inside the `open` classes, with the `pending` classes put off, and
// returns what keeps it from being defined there, or null if nothing does. The classes nested in
// it that it puts off are appended to `pending`, at any depth inside the ones that stay in it.
//
// Its nested classes are planned first, inside it, and one that waits is put off whole. A member
// of its own waits for an open class it stores (`message Point { message Segment { Point from =
// 1; } }`), and for a pending class it stores or names a type nested in. A pending class itself is
// declared, so a pointer to it needs nothing.
const MessageNode* plan_class(const LayoutSet& layouts, const MessageNode& message,
                              std::vector<const MessageNode*>& open,
                              std::vector<const MessageNode*>& pending) {
    open.push_back(&message);
    for (const MessageNode* nested : ordered_siblings(layouts, message.nested_messages)) {
        const std::size_t mark = pending.size();
        if (plan_class(layouts, *nested, open, pending) != nullptr) {
            // Put off whole: what it puts off inside itself is planned again where it's defined.
            pending.resize(mark);
            pending.push_back(nested);
        }
    }
    open.pop_back();
    std::unordered_set<std::string> stored;
    std::unordered_set<std::string> named;
    collect_own_targets(layouts, message, stored, named);
    for (const MessageNode* o : open) {
        if (stored.count(o->fqn) != 0) {
            return o;
        }
    }
    for (const MessageNode* p : pending) {
        const std::string& root = p->fqn;
        const auto stores = [&root](const std::string& t) { return at_or_under(t, root); };
        const auto names = [&root](const std::string& t) {
            return t != root && at_or_under(t, root);
        };
        if (std::any_of(stored.begin(), stored.end(), stores) ||
            std::any_of(named.begin(), named.end(), names)) {
            return p;
        }
    }
    return nullptr;
}

// What keeps `message` from being defined inside the `open` classes, with the `pending` classes
// put off (plan_class), or null if nothing does.
const MessageNode* blocker(const LayoutSet& layouts, const MessageNode& message,
                           std::vector<const MessageNode*> open,
                           std::vector<const MessageNode*> pending) {
    return plan_class(layouts, message, open, pending);
}

// The classes in `pending`, without their paths.
std::vector<const MessageNode*> pending_classes(
    const std::vector<std::pair<const MessageNode*, std::string>>& pending) {
    std::vector<const MessageNode*> out;
    out.reserve(pending.size());
    for (const auto& entry : pending) {
        out.push_back(entry.first);
    }
    return out;
}

// The index of the first pending class that nothing else pending blocks, or nullopt.
std::optional<std::size_t> next_ready(const LayoutSet& layouts,
                                      const std::vector<const MessageNode*>& pending) {
    for (std::size_t i = 0; i < pending.size(); ++i) {
        std::vector<const MessageNode*> others = pending;
        others.erase(others.begin() + static_cast<std::ptrdiff_t>(i));
        if (blocker(layouts, *pending[i], {}, std::move(others)) == nullptr) {
            return i;
        }
    }
    return std::nullopt;
}

// `path` is the class's path from the namespace, such as `Outer::Inner`. A class defined after its
// enclosing class (`later`) is introduced by that path, one defined inside it by its bare name.
void emit_message_body(const Emit& emit, const MessageNode& message, const std::string& path,
                       bool later, Nesting& at);  // recursion

// Index a layout's members by their field/map node pointer, for accessor/arm lookup by node.
std::unordered_map<const void*, const MemberPlan*> by_node_map(const MessageLayout& layout) {
    std::unordered_map<const void*, const MemberPlan*> by_node;
    for (const MemberPlan& m : layout.members) {
        by_node.emplace(m.field != nullptr ? static_cast<const void*>(m.field)
                                           : static_cast<const void*>(m.map_field),
                        &m);
    }
    return by_node;
}

void emit_message_body(const Emit& emit, const MessageNode& message, const std::string& path,
                       bool later, Nesting& at) {
    Printer& p = emit.printer;
    const MessageLayout& layout = *emit.layouts.find(message.fqn);
    const std::string type = emit.names.local.at(&message);

    p.print("class $T$ {\n", {{"T", later ? path : type}});
    at.open.push_back(&message);
    p.print(" public:\n");
    p.indent();

    // A nested enum is defined once, in the common header's mirror; the class only aliases it, so
    // the spelling a user already writes still resolves and both decoders name one type.
    for (const EnumNode& nested : message.enums) {
        p.print("using $E$ = $A$;\n", {{"E", emit.names.local.at(&nested)},
                                       {"A", cpp_type_name(emit.names, nested.fqn)}});
    }
    // Forward-declare nested messages first, so a reference between siblings (a pointer, repeated
    // field, map value or oneof member, even a cycle) names a declared type whatever the definition
    // order. A nested type can only be forward-declared here, inside the enclosing class; top-level
    // messages get file-scope forward declarations. A member stored by value still needs the full
    // definition first, which ordered_siblings provides.
    for (const MessageNode& nested : message.nested_messages) {
        p.print("class $N$;\n", {{"N", emit.names.local.at(&nested)}});
    }
    for (const MessageNode* nested : ordered_siblings(emit.layouts, message.nested_messages)) {
        std::string nested_path = path;
        nested_path += "::";
        nested_path += emit.names.local.at(nested);
        if (blocker(emit.layouts, *nested, at.open, pending_classes(*at.pending)) != nullptr) {
            at.pending->emplace_back(nested, std::move(nested_path));
        } else {
            emit_message_body(emit, *nested, nested_path, false, at);
        }
    }
    for (const OneofPlan& o : layout.oneofs) {
        emit_oneof_visit_tags(emit, o);
    }
    for (const MemberPlan& m : layout.members) {
        if (m.kind == FieldKind::Map) {
            emit_map_entry(emit, m, type);
        }
    }

    // Accessors in declaration order: fields, then maps, then oneofs. A dropped field has no member
    // and no accessor, so code that reads it doesn't compile.
    const std::unordered_map<const void*, const MemberPlan*> by_node = by_node_map(layout);
    for (const FieldNode& field : message.fields) {
        if (const auto it = by_node.find(&field); it != by_node.end()) {
            emit_field_accessor(emit, layout, *it->second);
        }
    }
    for (const MapFieldNode& map : message.map_fields) {
        if (const auto it = by_node.find(&map); it != by_node.end()) {
            emit_field_accessor(emit, layout, *it->second);
        }
    }
    for (const OneofPlan& o : layout.oneofs) {
        emit_oneof_accessors(emit, o, relative_type_name(emit.names, layout.fqn));
    }
    if (layout.unknown_bit >= 0) {  // has_unknown_fields(), when the profile selects this message
        p.print("bool $h$() const noexcept { return $b$ != 0; }\n",
                {{"h", emit.synth.unknown.at(&message)},
                 {"b", bit_test(emit.synth.mask.at(layout.fqn), layout, layout.unknown_bit)}});
    }

    // decode() decodes the whole message into `arena`; the private rp_decode_into, the wire loop,
    // fills a message already allocated. Both are defined out of line (emit_decode_def). decode()
    // calls rp_decode_into directly, and a parent's decoder reaches a sub-message's through the
    // ::rapidproto::arena_detail::decode_into forwarder, befriended below.
    p.print(
        "[[nodiscard]] static const $T$* decode(::rapidproto::ByteView input, ::rapidproto::Arena&"
        " arena, ::rapidproto::ArenaDecodeError* err = nullptr) noexcept;\n",
        {{"T", type}});

    p.outdent();
    p.print(" private:\n");
    p.indent();
    p.print(
        "template <class rp_T> friend bool ::rapidproto::arena_detail::decode_into(rp_T&,"
        " ::rapidproto::ByteView, ::rapidproto::Arena&, int,"
        " ::rapidproto::ArenaDecodeError*) noexcept;\n");
    p.print(
        "static bool rp_decode_into($T$& out, ::rapidproto::ByteView body, ::rapidproto::Arena& "
        "arena,"
        " int depth, ::rapidproto::ArenaDecodeError* err) noexcept;\n",
        {{"T", type}});
    for (const OneofPlan& o : layout.oneofs) {
        emit_oneof_union(emit, o);
    }
    emit_storage(emit, layout);
    p.outdent();
    p.print("};\n");
    at.open.pop_back();
}

// Define the classes put off while defining a top-level class (see Nesting), each once nothing it
// needs is still pending. A class defined here can put off classes nested in it in turn. If none is
// ready the schema can't be expressed, which find_order_cycle reports first; the first is taken.
void emit_later_definitions(const Emit& emit,
                            std::vector<std::pair<const MessageNode*, std::string>>& pending) {
    while (!pending.empty()) {
        const std::size_t next = next_ready(emit.layouts, pending_classes(pending)).value_or(0);
        const auto [message, path] = pending[next];
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(next));
        emit.printer.print("\n");
        Nesting at{{}, &pending};
        emit_message_body(emit, *message, path, true, at);
    }
}

// Places `message` and its nested classes as emit_message_body does, without writing them; the
// nested classes it puts off go to `pending`. The caller has checked `message` itself.
void place(const LayoutSet& layouts, const MessageNode& message,
           std::vector<const MessageNode*>& open, std::vector<const MessageNode*>& pending) {
    open.push_back(&message);
    for (const MessageNode* nested : ordered_siblings(layouts, message.nested_messages)) {
        if (blocker(layouts, *nested, open, pending) != nullptr) {
            pending.push_back(nested);
        } else {
            place(layouts, *nested, open, pending);
        }
    }
    open.pop_back();
}

// Two classes in `file` that no placement can define, each waiting for the other, or nullopt: a
// top-level class that waits for a class nested in it, as in
// `message A { A.B.C c = 1; message B { A a = 1; message C {} } }`, or classes put off that
// wait for each other.
std::optional<std::pair<const MessageNode*, const MessageNode*>> placement_problem(
    const LayoutSet& layouts, const FileNode& file) {
    for (const MessageNode* top : ordered_siblings(layouts, file.messages)) {
        if (const MessageNode* b = blocker(layouts, *top, {}, {}); b != nullptr) {
            return std::make_pair(top, b);
        }
        std::vector<const MessageNode*> open;
        std::vector<const MessageNode*> pending;
        place(layouts, *top, open, pending);
        while (!pending.empty()) {
            const std::optional<std::size_t> ready = next_ready(layouts, pending);
            if (!ready) {
                // Follow the waits until one is on a class inside the waiting one, or comes back
                // to a class already seen: that pair each needs the other first.
                std::vector<const MessageNode*> seen;
                const MessageNode* at = pending.front();
                for (;;) {
                    seen.push_back(at);
                    std::vector<const MessageNode*> others = pending;
                    others.erase(std::find(others.begin(), others.end(), at));
                    const MessageNode* waits_for = blocker(layouts, *at, {}, others);
                    if (std::find(others.begin(), others.end(), waits_for) == others.end() ||
                        std::find(seen.begin(), seen.end(), waits_for) != seen.end()) {
                        return std::make_pair(at, waits_for);
                    }
                    at = waits_for;
                }
            }
            const MessageNode* next = pending[*ready];
            pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(*ready));
            place(layouts, *next, open, pending);
        }
    }
    return std::nullopt;
}

// Assign every synthesized identifier for `message` a name unique within its class scope (seeded
// with the already-deduped field/map/nested-type names), appending `_` on collision.
void synth_for_message(const CppNameTable& names, const LayoutSet& layouts,
                       const MessageNode& message, SynthNames& out) {
    const MessageLayout& layout = *layouts.find(message.fqn);
    std::unordered_set<std::string> taken;
    // The class's own name is taken too: C++ forbids a member named like its class ([class.mem]).
    // Real schemas hit this with a oneof: `message Callback { oneof callback { ... } }`
    // capitalizes to a `Callback` tag struct inside `class Callback`.
    taken.insert(names.local.at(&message));
    for (const EnumNode& e : message.enums) {
        taken.insert(names.local.at(&e));
    }
    for (const MessageNode& n : message.nested_messages) {
        taken.insert(names.local.at(&n));
    }
    for (const FieldNode& f : message.fields) {
        taken.insert(names.local.at(&f));
    }
    for (const MapFieldNode& mp : message.map_fields) {
        taken.insert(names.local.at(&mp));
    }
    for (const OneofNode& o : message.oneofs) {
        taken.insert(names.local.at(&o));  // the oneof reader shares this class scope
        for (const FieldNode& f : o.fields) {
            taken.insert(names.local.at(&f));
        }
    }
    taken.insert("decode");
    const auto dedup = [&taken](std::string name) {
        return codegen::dedup_suffix(taken, std::move(name));
    };
    // capitalize() can turn a name sanitize() passed into a macro name: a map or oneof named `rP_x`
    // passes (sanitize tests `rp_` and `RP_`, not `rP_`) and capitalizes to `RP_x`. So every name
    // built from a proto name is checked again, whether it came from the raw name or a sanitized
    // id, but only for macro expansion. The rest of the reserved set is legal here (`oneof value`
    // gives `Value`), and escaping it would rename public tag structs (see expands_as_macro).
    const auto synth = [](std::string name) {
        if (codegen::expands_as_macro(name)) {
            name += '_';
        }
        return name;
    };
    for (const MemberPlan& m : layout.members) {
        if (m.kind == FieldKind::Map) {
            out.entry_type[m.map_field] =
                dedup(synth(capitalize(names.local.at(m.map_field)) + "Entry"));
        }
    }
    for (const OneofPlan& o : layout.oneofs) {
        // The visit-tag struct, such as `Pick`, built from the raw proto name, which sanitize()
        // never sees; synth() stops a `struct EOF`, which would macro-expand.
        out.case_tag[o.oneof] = dedup(synth(capitalize(o.oneof->name)));
    }
    if (layout.unknown_bit >= 0) {
        out.unknown[&message] = dedup("has_unknown_fields");
    }
    // Storage last, so on a collision with a public name above, the private member takes the `_`
    // and the public name keeps its spelling. Dedup also keeps the generated `m_` names (storage, a
    // oneof's case and union, the presence mask) apart from each other.
    for (const MemberPlan& m : layout.members) {
        if (m.size > 0) {
            const void* node = m.field != nullptr ? static_cast<const void*>(m.field)
                                                  : static_cast<const void*>(m.map_field);
            out.storage[node] = dedup("m_" + names.local.at(node));
        }
    }
    for (const OneofPlan& o : layout.oneofs) {
        // Built from the oneof's deduped id, not its raw name. A collision goes through dedup:
        // `oneof mask { ... }` stores its union in `m_rp_mask`, so the presence mask below becomes
        // `m_rp_mask_`.
        const std::string& oneof_id = names.local.at(o.oneof);
        out.case_member[o.oneof] = dedup("m_rp_" + oneof_id + "_case");
        out.storage[o.oneof] = dedup("m_rp_" + oneof_id);
    }
    if (layout.mask_size > 0) {
        out.mask[message.fqn] = dedup("m_rp_mask");
    }
    for (const MessageNode& n : message.nested_messages) {
        synth_for_message(names, layouts, n, out);
    }
}

// ── decode emission ──────────────────────────────────────────────────────────────────────────────

// A scalar keyword's wire facts (wire type, read function, value conversion) from the table in
// codegen/wire.hpp; its string_view fields go straight to the Printer. Resolution guarantees that
// `type` is a scalar keyword; a debug build asserts it.
const codegen::ScalarWire& scalar_wire(std::string_view type) {
    const codegen::ScalarWire* w = codegen::find_scalar_wire(type);
    assert(w != nullptr && "scalar_wire called on a non-scalar type");
    return *w;
}

// The wire type a message field's tag carries: `Len`, or `SGroup` for a delimited (group) field.
std::string message_wire(const FieldNode& field) {
    return field.message_encoding == MessageEncoding::Delimited ? "SGroup" : "Len";
}

std::string mask_word_one(const MessageLayout& layout, int bit) {
    const bool multi = layout.mask_size > kWordBytes;
    const std::string word = multi ? "std::uint64_t" : mask_word_type(layout.mask_size);
    return word + "{1} << " + std::to_string(multi ? bit % kWordBits : bit);
}
std::string mask_word_ref(const std::string& mask, const MessageLayout& layout, int bit) {
    return layout.mask_size > kWordBytes
               ? "out." + mask + "[" + std::to_string(bit / kWordBits) + "]"
               : "out." + mask;
}
std::string set_bit_stmt(const std::string& mask, const MessageLayout& layout, int bit) {
    const std::string word =
        layout.mask_size > kWordBytes ? "std::uint64_t" : mask_word_type(layout.mask_size);
    const std::string ref = mask_word_ref(mask, layout, bit);
    return ref + " = static_cast<" + word + ">(" + ref + " | (" + mask_word_one(layout, bit) +
           "));";
}
std::string clear_bit_stmt(const std::string& mask, const MessageLayout& layout, int bit) {
    const std::string word =
        layout.mask_size > kWordBytes ? "std::uint64_t" : mask_word_type(layout.mask_size);
    const std::string ref = mask_word_ref(mask, layout, bit);
    return ref + " = static_cast<" + word + ">(" + ref + " & static_cast<" + word + ">(~(" +
           mask_word_one(layout, bit) + ")));";
}

// The transient required-presence bitmask `rp_req` is a single uint64 for <=64 required fields,
// else a uint64[] (a message can legally have more than 64 required fields).
std::string req_word_ref(int index, std::size_t total) {
    return total > kWordBits ? "rp_req[" + std::to_string(index / kWordBits) + "]" : "rp_req";
}
int req_bit_no(int index, std::size_t total) {
    return total > kWordBits ? index % kWordBits : index;
}

// Forward declarations: the value-threaded read emitters live with the map-entry emitter below.
void emit_vt_scalar_read(const Emit& emit, FieldKind kind, std::string_view proto_type,
                         const std::string& enum_fqn, const std::string& target,
                         const std::string& cur, const std::string& end, const std::string& beg);
void emit_vt_value_read(const Emit& emit, const FieldNode& field, const std::string& target,
                        const std::string& cur, const std::string& end, const std::string& beg);
void emit_vt_len_read(const Emit& emit, const std::string& view);
void emit_vt_message_read(const Emit& emit, const FieldNode& field, const std::string& view);

std::string elem_wire_enum(const FieldNode& field) {  // the native wire type of a repeated element
    if (field.is_message_type) {
        return message_wire(field);
    }
    if (field.is_enum_type) {
        return "Varint";
    }
    if (field.type_name == "string" || field.type_name == "bytes") {
        return "Len";
    }
    return std::string(scalar_wire(field.type_name).wire);
}

// Set the presence bit (Explicit) or the transient required bit; nothing for Implicit/pointer.
void emit_presence_set(const Emit& emit, const MessageLayout& layout, const MemberPlan& m,
                       const std::unordered_map<const FieldNode*, int>& required_bit) {
    if (m.presence_bit >= 0) {
        emit.printer.print(
            "$s$\n", {{"s", set_bit_stmt(emit.synth.mask.at(layout.fqn), layout, m.presence_bit)}});
    } else if (m.field != nullptr) {
        const auto it = required_bit.find(m.field);
        if (it != required_bit.end()) {
            emit.printer.print(
                "$ref$ |= std::uint64_t{1} << $b$;\n",
                {{"ref", req_word_ref(it->second, required_bit.size())},
                 {"b", std::to_string(req_bit_no(it->second, required_bit.size()))}});
        }
    }
}

// The decode of a singular sub-message, length-delimited or group: fail if it was seen, read the
// payload, decode it into the member stored by value or a new arena object, set presence.
// Tag-consumed: no wire check, no `case`, no `continue`. The general singular arm and the threaded
// label share it.
void emit_message_decode_body(const Emit& emit, const MessageLayout& layout, const MemberPlan& m,
                              const std::unordered_map<const FieldNode*, int>& required_bit) {
    Printer& p = emit.printer;
    const FieldNode& field = *m.field;
    const std::string id = emit.names.local.at(&field);
    // Seen means a non-null pointer, the presence bit, or the transient required bit. Protobuf
    // merges a singular sub-message that appears twice (as when two encoded messages are
    // concatenated); the arena decoder doesn't merge, so it fails on such input rather than keep
    // the last occurrence.
    std::string seen;
    if (m.kind == FieldKind::PointerSubMsg) {
        seen = "out." + storage_id(emit, m) + " != nullptr";
    } else if (m.presence_bit >= 0) {
        seen = "(" + mask_word_ref(emit.synth.mask.at(layout.fqn), layout, m.presence_bit) +
               " & (" + mask_word_one(layout, m.presence_bit) + ")) != 0";
    } else {  // a required inline-fixed sub-message (no resting presence bit)
        const int ri = required_bit.at(m.field);
        seen = "(" + req_word_ref(ri, required_bit.size()) + " & (std::uint64_t{1} << " +
               std::to_string(req_bit_no(ri, required_bit.size())) + ")) != 0";
    }
    const std::string sub = cpp_type_name(emit.names, m.target_fqn);
    p.print("if ($seen$) { ::rapidproto::rp_fail_repeated_singular(err, $n$); return false; }\n",
            {{"seen", seen}, {"n", std::to_string(field.number)}});
    emit_vt_message_read(emit, field, "rp_v");
    if (m.kind == FieldKind::InlineFixedSubMsg) {
        p.print(
            "if (!::rapidproto::arena_detail::decode_into(out.$s$, rp_v, arena, depth + 1, "
            "err)) { return false; }\n",
            {{"s", storage_id(emit, m)}, {"id", id}});
    } else {
        p.print("$S$* const rp_sub = arena.create<$S$>();\n", {{"S", sub}});
        p.print("if (rp_sub == nullptr) { ::rapidproto::rp_fail_oom(err); return false; }\n");
        p.print(
            "if (!::rapidproto::arena_detail::decode_into(*rp_sub, rp_v, arena, depth + 1, "
            "err)) { return false; }\n");
        p.print("out.$s$ = rp_sub;\n", {{"s", storage_id(emit, m)}, {"id", id}});
    }
    emit_presence_set(emit, layout, m, required_bit);
}

// A singular field's switch case (scalar/enum/string/bool/inline-or-pointer message).
void emit_singular_arm(const Emit& emit, const MessageLayout& layout, const MemberPlan& m,
                       const std::unordered_map<const FieldNode*, int>& required_bit) {
    Printer& p = emit.printer;
    const FieldNode& field = *m.field;
    p.print("case $n$: {\n", {{"n", std::to_string(field.number)}});
    p.indent();
    if (m.kind == FieldKind::InlineScalar && m.is_bool) {
        p.print("if (rp_tag.wire_type == ::rapidproto::WireType::Varint) {\n");
        p.indent();
        p.print("std::uint64_t rp_raw = 0;\n");
        p.print(
            "const std::uint8_t* const rp_np = ::rapidproto::wire::read_varint(rp_c, rp_cend,"
            " &rp_raw, &rp_we);\n");
        p.print(
            "if (rp_np == nullptr) { ::rapidproto::rp_fail_wire_at(err, rp_we,"
            " static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(body))); return false; "
            "} rp_c "
            "= rp_np;\n");
        p.print("if (::rapidproto::varint_to_bool(rp_raw)) { $set$ } else { $clr$ }\n",
                {{"set", set_bit_stmt(emit.synth.mask.at(layout.fqn), layout, m.value_bit)},
                 {"clr", clear_bit_stmt(emit.synth.mask.at(layout.fqn), layout, m.value_bit)}});
        emit_presence_set(emit, layout, m, required_bit);
        p.print("continue;\n");
        p.outdent();
        p.print("}\n");
    } else if (m.kind == FieldKind::InlineScalar || m.kind == FieldKind::InlineEnum ||
               m.kind == FieldKind::BorrowString) {
        std::string wire;  // scalar_wire is only valid for an actual scalar keyword
        if (m.kind == FieldKind::BorrowString) {
            wire = "Len";
        } else if (m.kind == FieldKind::InlineEnum) {
            wire = "Varint";
        } else {
            wire = scalar_wire(field.type_name).wire;
        }
        p.print("if (rp_tag.wire_type == ::rapidproto::WireType::$w$) {\n", {{"w", wire}});
        p.indent();
        emit_vt_value_read(emit, field, "out." + storage_id(emit, m), "rp_c", "rp_cend",
                           "::rapidproto::wire::byte_ptr(body)");
        emit_presence_set(emit, layout, m, required_bit);
        p.print("continue;\n");
        p.outdent();
        p.print("}\n");
    } else if (m.kind == FieldKind::InlineFixedSubMsg || m.kind == FieldKind::PointerSubMsg) {
        const std::string wire = message_wire(field);
        p.print("if (rp_tag.wire_type == ::rapidproto::WireType::$w$) {\n", {{"w", wire}});
        p.indent();
        emit_message_decode_body(emit, layout, m, required_bit);
        p.print("continue;\n");
        p.outdent();
        p.print("}\n");
    }
    p.print("break;\n");
    p.outdent();
    p.print("}\n");
}

void emit_growable_setup(const Emit& emit, const std::string& id, const std::string& elem);

// A repeated field accumulates into a growable arena array, filled in one pass, that doubles by
// copying when full. Maps share the array and its grow-and-return-slot code (emit_growable_setup).
void emit_repeated_setup(const Emit& emit, const FieldNode& field) {
    emit_growable_setup(emit, emit.names.local.at(&field), repeated_elem_type(emit, field));
}

// Reads one element at rp_c and appends it to the field's growable array.
void emit_repeated_element(const Emit& emit, const FieldNode& field) {
    Printer& p = emit.printer;
    const std::string id = emit.names.local.at(&field);
    p.print("$E$* const rp_slot = rp_slot_$id$();\n",
            {{"E", repeated_elem_type(emit, field)}, {"id", id}});
    p.print("if (rp_slot == nullptr) { ::rapidproto::rp_fail_oom(err); return false; }\n");
    if (field.is_message_type) {
        const std::string sub = cpp_type_name(emit.names, field.resolved_type_fqn);
        emit_vt_message_read(emit, field, "rp_v");
        p.print("*rp_slot = $S${};\n", {{"S", sub}});
        p.print(
            "if (!::rapidproto::arena_detail::decode_into(*rp_slot, rp_v, arena, depth + 1, err)) "
            "{ return false; }\n");
    } else {
        emit_vt_value_read(emit, field, "*rp_slot", "rp_c", "rp_cend",
                           "::rapidproto::wire::byte_ptr(body)");
    }
}

// Packed fill, from the span the caller read into `rp_p`. The array grows at most once to hold the
// span's element count, exact for fixed-width elements (span.size() / width) and an upper bound for
// varints (at least one byte each, so span.size()), and the fill then runs without per-element
// capacity checks. A varint array is trimmed to its length afterwards with Arena::shrink_last,
// which does nothing if anything was allocated after the array, and rp_cap is reset so a later
// occurrence of the field grows the array again. Counting the varints first would size the array
// exactly, but that second pass over the span measured slower on long arrays of multibyte varints.
void emit_packed_fill(const Emit& emit, const FieldNode& field) {
    Printer& p = emit.printer;
    const std::string id = emit.names.local.at(&field);
    const std::string elem = repeated_elem_type(emit, field);
    const std::string wire = elem_wire_enum(field);  // Varint / I32 / I64
    const bool varint = wire == "Varint";
    if (varint) {
        // A span of at least wire::kPackedKernelMinSpan bytes goes to the out-of-line
        // arena_detail::decode_packed_varints_large, a shorter one to the inline byte loop,
        // decode_packed_varints_small (arena_runtime.hpp says why). The threshold is
        // decode_packed_varints's own, so the out-of-line call always runs a kernel. Both take
        // `acc + n` by value, so `acc`'s address never escapes and it isn't spilled. The
        // conversion is a named functor, so each template instantiates once per protobuf type
        // rather than per field; enums use conv_enum, a cast that keeps any value, as an open enum
        // does.
        const std::string conv = field.is_enum_type
                                     ? "::rapidproto::wire::conv_enum<" + elem + ">"
                                     : std::string(scalar_wire(field.type_name).packed_conv);
        p.print("const std::size_t rp_ub = rp_p.size();\n");
        p.print("if (rp_ub != 0 && rp_cap_$id$ < rp_n_$id$ + rp_ub) {\n", {{"id", id}});
        p.indent();
        p.print("const std::size_t rp_nc = rp_n_$id$ + rp_ub;\n", {{"id", id}});
        p.print("$E$* const rp_nb = arena.allocate_array<$E$>(rp_nc);\n", {{"E", elem}});
        p.print("if (rp_nb == nullptr) { ::rapidproto::rp_fail_oom(err); return false; }\n");
        p.print(
            "for (std::size_t rp_i = 0; rp_i < rp_n_$id$; ++rp_i) { rp_nb[rp_i] = "
            "rp_acc_$id$[rp_i]; "
            "}\n",
            {{"id", id}});
        p.print("rp_acc_$id$ = rp_nb;\n", {{"id", id}});
        p.print("rp_cap_$id$ = rp_nc;\n", {{"id", id}});
        p.outdent();
        p.print("}\n");
        p.print("const std::uint8_t* rp_vp = ::rapidproto::wire::byte_ptr(rp_p);\n");
        p.print("const std::uint8_t* const rp_ve = rp_vp + rp_p.size();\n");
        p.print("if (rp_p.size() >= ::rapidproto::wire::kPackedKernelMinSpan) {\n");
        p.indent();
        p.print(
            "const std::size_t rp_dc = ::rapidproto::arena_detail::decode_packed_varints_large<$E$,"
            " $conv$>(rp_vp, rp_ve, rp_acc_$id$ + rp_n_$id$, err);\n",
            {{"E", elem}, {"id", id}, {"conv", conv}});
        p.print("if (rp_dc == static_cast<std::size_t>(-1)) { return false; }\n");
        p.print("rp_n_$id$ += rp_dc;\n", {{"id", id}});
        p.outdent();
        p.print("} else {\n");
        p.indent();
        p.print(
            "const std::size_t rp_dc = ::rapidproto::arena_detail::decode_packed_varints_small<$E$,"
            " $conv$>(rp_vp, rp_ve, rp_acc_$id$ + rp_n_$id$, err);\n",
            {{"E", elem}, {"id", id}, {"conv", conv}});
        p.print("if (rp_dc == static_cast<std::size_t>(-1)) { return false; }\n");
        p.print("rp_n_$id$ += rp_dc;\n", {{"id", id}});
        p.outdent();
        p.print("}\n");
        p.print(
            "arena.shrink_last(rp_acc_$id$, rp_cap_$id$ * sizeof($E$), rp_n_$id$ * sizeof($E$));\n",
            {{"id", id}, {"E", elem}});
        p.print("rp_cap_$id$ = rp_n_$id$;\n", {{"id", id}});
        return;
    }
    const char* div = "";
    if (wire == "I32") {
        div = " / 4";
    } else if (wire == "I64") {
        div = " / 8";
    }
    p.print("const std::size_t rp_ub = rp_p.size()$d$;\n", {{"d", div}});
    p.print("if (rp_ub != 0 && rp_cap_$id$ < rp_n_$id$ + rp_ub) {\n", {{"id", id}});
    p.indent();
    p.print("const std::size_t rp_nc = rp_n_$id$ + rp_ub;\n", {{"id", id}});
    p.print("$E$* const rp_nb = arena.allocate_array<$E$>(rp_nc);\n", {{"E", elem}});
    p.print("if (rp_nb == nullptr) { ::rapidproto::rp_fail_oom(err); return false; }\n");
    p.print(
        "for (std::size_t rp_i = 0; rp_i < rp_n_$id$; ++rp_i) { rp_nb[rp_i] = rp_acc_$id$[rp_i]; "
        "}\n",
        {{"id", id}});
    p.print("rp_acc_$id$ = rp_nb;\n", {{"id", id}});
    p.print("rp_cap_$id$ = rp_nc;\n", {{"id", id}});
    p.outdent();
    p.print("}\n");
    // Fixed-width values are little-endian on the wire, so on a little-endian host the packed span
    // is the array's bytes, copied with one memcpy. Only a span of whole elements is copied; a
    // partial last element falls through to the per-element loop, which reports the truncation at
    // its offset. A big-endian host always takes that loop, which swaps the bytes.
    p.print("if constexpr (::rapidproto::arena_detail::kFixedIsNativeLE) {\n");
    p.indent();
    p.print("if (rp_p.size() % sizeof($E$) == 0) {\n", {{"E", elem}});
    p.indent();
    p.print(
        "if (rp_ub != 0) { std::memcpy(rp_acc_$id$ + rp_n_$id$, rp_p.data(), rp_p.size()); "
        "}\n",
        {{"id", id}});
    p.print("rp_n_$id$ += rp_ub;\n", {{"id", id}});
    p.print("continue;\n");
    p.outdent();
    p.print("}\n");
    p.outdent();
    p.print("}\n");
    // Packed fixed on a big-endian host or a partial span: read element by element from the span,
    // the cursor passed by value.
    p.print("const std::uint8_t* rp_vp = ::rapidproto::wire::byte_ptr(rp_p);\n");
    p.print("const std::uint8_t* const rp_vbeg = rp_vp;\n");
    p.print("const std::uint8_t* const rp_ve = rp_vp + rp_p.size();\n");
    p.print("while (rp_vp < rp_ve) {\n");
    p.indent();
    emit_vt_value_read(emit, field, "rp_acc_" + id + "[rp_n_" + id + "]", "rp_vp", "rp_ve",
                       "rp_vbeg");
    p.print("++rp_n_$id$;\n", {{"id", id}});
    p.outdent();
    p.print("}\n");
}

void emit_repeated_arm(const Emit& emit, const FieldNode& field) {
    Printer& p = emit.printer;
    const std::string elem_wire = elem_wire_enum(field);
    const bool packable = codegen::is_packable_wire(elem_wire);
    p.print("case $n$: {\n", {{"n", std::to_string(field.number)}});
    p.indent();
    p.print("if (rp_tag.wire_type == ::rapidproto::WireType::$w$) {\n", {{"w", elem_wire}});
    p.indent();
    emit_repeated_element(emit, field);
    p.print("continue;\n");
    p.outdent();
    p.print("}\n");
    if (packable) {
        p.print("if (rp_tag.wire_type == ::rapidproto::WireType::Len) {\n");
        p.indent();
        emit_vt_len_read(emit, "rp_p");
        emit_packed_fill(emit, field);
        p.print("continue;\n");
        p.outdent();
        p.print("}\n");
    }
    p.print("break;\n");
    p.outdent();
    p.print("}\n");
}

void emit_repeated_finalize(const Emit& emit, const FieldNode& field) {
    const std::string id = emit.names.local.at(&field);
    emit.printer.print(
        "out.$s$ = ::rapidproto::ArrayView<$E$>(rp_acc_$id$, rp_n_$id$);\n",
        {{"s", emit.synth.storage.at(&field)}, {"id", id}, {"E", repeated_elem_type(emit, field)}});
}

// ── raw fields (modes.hpp) ───────────────────────────────────────────────────────────────────────

// Only a repeated raw member needs setup: the growable array of per-element payload views. A
// singular raw payload writes straight into its member.
void emit_raw_setup(const Emit& emit, const MemberPlan& m) {
    if (m.field->is_repeated) {
        emit_growable_setup(emit, emit.names.local.at(m.field), "::rapidproto::ArenaString");
    }
}

// A raw field's case. It decodes as the field would if decoded, with the same wire-type check (a
// mismatched record falls to the shared skip), RepeatedSingularMessage rejection and required bit,
// but keeps the payload as an ArenaString that borrows from the input, like a string or bytes
// field, for the user to pass to the field type's own decode(). The payload is the length-delimited
// body, or a group's body without its SGROUP/EGROUP tags.
void emit_raw_arm(const Emit& emit, const MessageLayout& layout, const MemberPlan& m,
                  const std::unordered_map<const FieldNode*, int>& required_bit) {
    Printer& p = emit.printer;
    const FieldNode& field = *m.field;
    const std::string id = emit.names.local.at(&field);
    const std::string wire = message_wire(field);
    p.print("case $n$: {\n", {{"n", std::to_string(field.number)}});
    p.indent();
    p.print("if (rp_tag.wire_type == ::rapidproto::WireType::$w$) {\n", {{"w", wire}});
    p.indent();
    if (!field.is_repeated) {
        // Seen means non-null data, as the accessor reads it (raw_member in layout.cpp).
        p.print(
            "if (out.$s$.data() != nullptr) {"
            " ::rapidproto::rp_fail_repeated_singular(err, $n$); return false; }\n",
            {{"s", storage_id(emit, m)}, {"id", id}, {"n", std::to_string(field.number)}});
    }
    emit_vt_message_read(emit, field, "rp_v");
    if (field.is_repeated) {
        p.print("::rapidproto::ArenaString* const rp_slot = rp_slot_$id$();\n", {{"id", id}});
        p.print("if (rp_slot == nullptr) { ::rapidproto::rp_fail_oom(err); return false; }\n");
        p.print("*rp_slot = ::rapidproto::ArenaString::make(rp_v, arena);\n");
    } else {
        p.print("out.$s$ = ::rapidproto::ArenaString::make(rp_v, arena);\n",
                {{"s", storage_id(emit, m)}, {"id", id}});
    }
    emit_presence_set(emit, layout, m, required_bit);
    p.print("continue;\n");
    p.outdent();
    p.print("}\n");
    p.print("break;\n");
    p.outdent();
    p.print("}\n");
}

void emit_raw_finalize(const Emit& emit, const MemberPlan& m) {
    if (m.field->is_repeated) {
        const std::string id = emit.names.local.at(m.field);
        emit.printer.print(
            "out.$s$ = ::rapidproto::ArrayView<::rapidproto::ArenaString>(rp_acc_$id$, "
            "rp_n_$id$);\n",
            {{"s", storage_id(emit, m)}, {"id", id}});
    }
}

// A growable arena array {acc, n, cap} and a grow-and-return-slot lambda, for repeated fields and
// maps.
void emit_growable_setup(const Emit& emit, const std::string& id, const std::string& elem) {
    Printer& p = emit.printer;
    p.print("$E$* rp_acc_$id$ = nullptr;\n", {{"E", elem}, {"id", id}});
    p.print("std::size_t rp_n_$id$ = 0;\n", {{"id", id}});
    p.print("std::size_t rp_cap_$id$ = 0;\n", {{"id", id}});
    p.print("const auto rp_slot_$id$ = [&]() noexcept -> $E$* {\n", {{"E", elem}, {"id", id}});
    p.indent();
    p.print("if (rp_n_$id$ == rp_cap_$id$) {\n", {{"id", id}});
    p.indent();
    p.print("const std::size_t rp_nc = rp_cap_$id$ == 0 ? std::size_t{4} : rp_cap_$id$ * 2;\n",
            {{"id", id}});
    p.print("$E$* const rp_nb = arena.allocate_array<$E$>(rp_nc);\n", {{"E", elem}});
    p.print("if (rp_nb == nullptr) { return nullptr; }\n");
    p.print(
        "for (std::size_t rp_i = 0; rp_i < rp_n_$id$; ++rp_i) { rp_nb[rp_i] = rp_acc_$id$[rp_i]; "
        "}\n",
        {{"id", id}});
    p.print("rp_acc_$id$ = rp_nb;\n", {{"id", id}});
    p.print("rp_cap_$id$ = rp_nc;\n", {{"id", id}});
    p.outdent();
    p.print("}\n");
    p.print("return &rp_acc_$id$[rp_n_$id$++];\n", {{"id", id}});
    p.outdent();
    p.print("};\n");
}

void emit_map_setup(const Emit& emit, const MemberPlan& m) {
    emit_growable_setup(emit, emit.names.local.at(m.map_field),
                        emit.synth.entry_type.at(m.map_field));
}

// Emits the read of one scalar, enum or string value at `cur`. The rapidproto::wire:: free
// functions take the cursor by value and return the advanced one, so `cur` and `end` stay in
// registers. On failure the read reports the wire error at `cur - beg`, where it started; only on
// success does `cur` advance. The caller puts it in a scope of its own (an if or else-if arm), so
// the rp_raw/rp_v/rp_np temporaries don't collide across reads.
// NOLINTBEGIN(bugprone-easily-swappable-parameters): enum FQN, target lvalue, and the cursor triple
// cur/end/beg are distinct string operands of the emitted read.
void emit_vt_scalar_read(const Emit& emit, FieldKind kind, std::string_view proto_type,
                         const std::string& enum_fqn, const std::string& target,
                         const std::string& cur, const std::string& end, const std::string& beg) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    Printer& p = emit.printer;
    const std::string fail =
        "if (rp_np == nullptr) { ::rapidproto::rp_fail_wire_at(err, rp_we,"
        " static_cast<std::size_t>(" +
        cur + " - " + beg + ")); return false; }\n";
    if (kind == FieldKind::BorrowString) {
        p.print("::rapidproto::ByteView rp_v;\n");
        p.print(
            "const std::uint8_t* const rp_np ="
            " ::rapidproto::wire::read_length_delimited($c$, $e$, &rp_v, &rp_we);\n",
            {{"c", cur}, {"e", end}});
        p.print(fail);
        p.print("$c$ = rp_np;\n", {{"c", cur}});
        // Borrows a view into the input, which can't fail: decode() rejects input over UINT32_MAX
        // bytes, so the length fits in 32 bits, and nothing is allocated.
        p.print("$t$ = ::rapidproto::ArenaString::make(rp_v, arena);\n", {{"t", target}});
    } else if (kind == FieldKind::InlineEnum) {
        p.print("std::uint64_t rp_raw = 0;\n");
        p.print(
            "const std::uint8_t* const rp_np = ::rapidproto::wire::read_varint($c$, $e$, &rp_raw,"
            " &rp_we);\n",
            {{"c", cur}, {"e", end}});
        p.print(fail);
        p.print("$c$ = rp_np;\n", {{"c", cur}});
        p.print("$t$ = static_cast<$E$>(::rapidproto::varint_to_int32(rp_raw));\n",
                {{"t", target}, {"E", cpp_type_name(emit.names, enum_fqn)}});
    } else {
        const codegen::ScalarWire& info = scalar_wire(proto_type);
        const codegen::WireRead rd = codegen::wire_read(info.wire);
        const std::string vt{rd.reader};
        const std::string rawty{rd.raw_type};
        p.print("$R$ rp_raw = 0;\n", {{"R", rawty}});
        p.print(
            "const std::uint8_t* const rp_np = ::rapidproto::wire::$vt$($c$, $e$, &rp_raw, "
            "&rp_we);\n",
            {{"vt", vt}, {"c", cur}, {"e", end}});
        p.print(fail);
        p.print("$c$ = rp_np;\n", {{"c", cur}});
        p.print("$t$ = $pre$rp_raw$post$;\n",
                {{"t", target}, {"pre", info.pre}, {"post", info.post}});
    }
}

// Emits a scalar, enum or string read (emit_vt_scalar_read) on the cursor names cur/end/beg: the
// main loop's rp_c/rp_cend/byte_ptr(body), or a packed span's cursor.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): target lvalue and cursor triple
void emit_vt_value_read(const Emit& emit, const FieldNode& field, const std::string& target,
                        const std::string& cur, const std::string& end, const std::string& beg) {
    if (!field.is_message_type && !field.is_enum_type &&
        (field.type_name == "string" || field.type_name == "bytes")) {
        emit_vt_scalar_read(emit, FieldKind::BorrowString, field.type_name, /*enum_fqn=*/"", target,
                            cur, end, beg);
    } else if (field.is_enum_type) {
        emit_vt_scalar_read(emit, FieldKind::InlineEnum, field.type_name, field.resolved_type_fqn,
                            target, cur, end, beg);
    } else {
        emit_vt_scalar_read(emit, FieldKind::InlineScalar, field.type_name, /*enum_fqn=*/"", target,
                            cur, end, beg);
    }
}

// Emits a length-delimited read at rp_c into a new ByteView `view`, advancing rp_c: a message
// payload, a packed span or a map entry.
void emit_vt_len_read(const Emit& emit, const std::string& view) {
    emit.printer.print(
        "::rapidproto::ByteView $v$;\n"
        "{ const std::uint8_t* const rp_np ="
        " ::rapidproto::wire::read_length_delimited(rp_c, rp_cend, &$v$, &rp_we);"
        " if (rp_np == nullptr) { ::rapidproto::rp_fail_wire_at(err, rp_we,"
        " static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(body))); return false; } "
        "rp_c = "
        "rp_np; }\n",
        {{"v", view}});
}

// Emits the read of a message field's payload at rp_c into a new ByteView `view`, advancing rp_c:
// the length-delimited body, or a group's body up to its EGROUP.
void emit_vt_message_read(const Emit& emit, const FieldNode& field, const std::string& view) {
    if (message_wire(field) != "SGroup") {
        emit_vt_len_read(emit, view);
        return;
    }
    emit.printer.print(
        "::rapidproto::ByteView $v$;\n"
        "{ std::size_t rp_fo = 0; const std::uint8_t* const rp_np ="
        " ::rapidproto::wire::read_group(rp_c, rp_cend, ::rapidproto::wire::byte_ptr(body), "
        "rp_tag.field_number, &$v$, &rp_we,"
        " &rp_fo); if (rp_np == nullptr) { ::rapidproto::rp_fail_wire_at(err, rp_we, rp_fo);"
        " return false; } rp_c = rp_np; }\n",
        {{"v", view}});
}

std::string kv_wire(FieldKind kind, std::string_view proto_type) {
    if (kind == FieldKind::BorrowString || kind == FieldKind::InlineFixedSubMsg ||
        kind == FieldKind::PointerSubMsg) {
        return "Len";
    }
    if (kind == FieldKind::InlineEnum) {
        return "Varint";
    }
    // NOLINTNEXTLINE(modernize-return-braced-init-list): std::string(string_view) is explicit
    return std::string(scalar_wire(proto_type).wire);
}

void emit_map_arm(const Emit& emit, const MemberPlan& m) {
    Printer& p = emit.printer;
    const MapFieldNode& map = *m.map_field;
    assert(m.entry.has_value());
    const EntryPlan& e = *m.entry;
    const std::string id = emit.names.local.at(&map);
    const std::string et = emit.synth.entry_type.at(&map);
    p.print("case $n$: {\n", {{"n", std::to_string(map.number)}});
    p.indent();
    p.print("if (rp_tag.wire_type == ::rapidproto::WireType::Len) {\n");
    p.indent();
    emit_vt_len_read(emit, "rp_ent");  // the entry payload, read from the main cursor rp_c
    p.print("$ET$* const rp_slot = rp_slot_$id$();\n", {{"ET", et}, {"id", id}});
    p.print("if (rp_slot == nullptr) { ::rapidproto::rp_fail_oom(err); return false; }\n");
    p.print("*rp_slot = $ET${};\n", {{"ET", et}});
    // The entry loop passes its own cursor over the entry payload by value, so it stays in a
    // register. Offsets count from the entry payload; rp_we is the main loop's shared error slot.
    p.print("const std::uint8_t* rp_ec = ::rapidproto::wire::byte_ptr(rp_ent);\n");
    p.print("const std::uint8_t* const rp_ee = rp_ec + rp_ent.size();\n");
    // The offset base is byte_ptr(rp_ent), rp_ec's initial value. The cold fail paths recompute
    // it, a free reinterpret_cast, rather than hold it live across the hot loop.
    const std::string beg = "::rapidproto::wire::byte_ptr(rp_ent)";
    p.print("::rapidproto::Tag rp_et{};\n");
    if (e.value_kind == FieldKind::InlineFixedSubMsg || e.value_kind == FieldKind::PointerSubMsg) {
        // A message value that appears twice in one entry is a singular sub-message protobuf
        // would merge, so it fails like one (emit_message_decode_body). The flag is per entry: two
        // entries with the same key are ordinary duplicates, and the last one wins.
        p.print("bool rp_vseen = false;\n");
    }
    p.print("for (;;) {\n");
    p.indent();
    p.print("::rapidproto::wire::TagState rp_st = ::rapidproto::wire::TagState::End;\n");
    p.print(
        "const std::uint8_t* const rp_etp ="  // entry-loop tag ptr (distinct from the outer rp_tp)
        " ::rapidproto::wire::read_tag_or_end(rp_ec, rp_ee, &rp_et, &rp_we, &rp_st);\n");
    p.print("if (rp_st == ::rapidproto::wire::TagState::End) { break; }\n");
    p.print(
        "if (rp_st == ::rapidproto::wire::TagState::Error) { ::rapidproto::rp_fail_wire_at(err, "
        "rp_we,"
        " static_cast<std::size_t>(rp_ec - " +
        beg + ")); return false; }\n");
    p.print("rp_ec = rp_etp;\n");
    p.print("if (rp_et.field_number == 1 && rp_et.wire_type == ::rapidproto::WireType::$kw$) {\n",
            {{"kw", kv_wire(e.key_kind, map.key_type)}});
    p.indent();
    emit_vt_scalar_read(emit, e.key_kind, map.key_type, /*enum_fqn=*/"", "rp_slot->rp_key", "rp_ec",
                        "rp_ee", beg);
    p.outdent();
    p.print(
        "} else if (rp_et.field_number == 2 && rp_et.wire_type == ::rapidproto::WireType::$vw$) "
        "{\n",
        {{"vw", kv_wire(e.value_kind, map.value_type)}});
    p.indent();
    if (e.value_kind == FieldKind::InlineFixedSubMsg || e.value_kind == FieldKind::PointerSubMsg) {
        const std::string sub = cpp_type_name(emit.names, e.value_fqn);
        // Reported against the map's field number, not the entry's `value` (always 2): the entry
        // is a type the user never wrote, and 2 would read as their own field 2.
        p.print(
            "if (rp_vseen) { ::rapidproto::rp_fail_repeated_singular(err, $n$); return false; }\n",
            {{"n", std::to_string(map.number)}});
        p.print("rp_vseen = true;\n");
        p.print("::rapidproto::ByteView rp_v;\n");
        p.print(
            "{ const std::uint8_t* const rp_np ="
            " ::rapidproto::wire::read_length_delimited(rp_ec, rp_ee, &rp_v, &rp_we);"
            " if (rp_np == nullptr) { ::rapidproto::rp_fail_wire_at(err, rp_we,"
            " static_cast<std::size_t>(rp_ec - " +
            beg + ")); return false; } rp_ec = rp_np; }\n");
        if (e.value_kind == FieldKind::InlineFixedSubMsg) {
            p.print(
                "if (!::rapidproto::arena_detail::decode_into(rp_slot->rp_value, rp_v, arena, "
                "depth + 1, err)) { return false; }\n");
        } else {
            p.print("$S$* const rp_mv = arena.create<$S$>();\n", {{"S", sub}});
            p.print("if (rp_mv == nullptr) { ::rapidproto::rp_fail_oom(err); return false; }\n");
            p.print(
                "if (!::rapidproto::arena_detail::decode_into(*rp_mv, rp_v, arena, depth + 1, "
                "err)) { return false; }\n");
            p.print("rp_slot->rp_value = rp_mv;\n");
        }
    } else {
        emit_vt_scalar_read(emit, e.value_kind, map.value_type, e.value_fqn, "rp_slot->rp_value",
                            "rp_ec", "rp_ee", beg);
    }
    p.outdent();
    p.print("} else {\n");
    p.indent();
    p.print("std::size_t rp_fo = 0;\n");
    p.print(
        "const std::uint8_t* const rp_sp ="
        " ::rapidproto::wire::skip_value(rp_ec, rp_ee, " +
        beg + ", rp_et, 0, &rp_we, &rp_fo);\n");
    p.print(
        "if (rp_sp == nullptr) { ::rapidproto::rp_fail_wire_at(err, rp_we, rp_fo); return false; "
        "}\n");
    p.print("rp_ec = rp_sp;\n");
    p.outdent();
    p.print("}\n");
    p.outdent();
    p.print("}\n");  // for (;;) map entry
    p.print("continue;\n");
    p.outdent();
    p.print("}\n");  // if Len
    p.print("break;\n");
    p.outdent();
    p.print("}\n");  // case
}

void emit_map_finalize(const Emit& emit, const MemberPlan& m) {
    const std::string id = emit.names.local.at(m.map_field);
    const std::string et = emit.synth.entry_type.at(m.map_field);
    emit.printer.print(
        "out.$s$ = ::rapidproto::MapView<$ET$>(::rapidproto::ArrayView<$ET$>(rp_acc_$id$,"
        " rp_n_$id$));\n",
        {{"s", storage_id(emit, m)}, {"id", id}, {"ET", et}});
}

// The wire type a oneof member's tag carries, which its threaded label and probes also use.
std::string oneof_member_wire(const OneofMemberPlan& member) {
    if (member.kind == FieldKind::BorrowString) {
        return "Len";
    }
    if (member.kind == FieldKind::InlineEnum) {
        return "Varint";
    }
    if (member.kind == FieldKind::InlineFixedSubMsg || member.kind == FieldKind::PointerSubMsg) {
        return message_wire(*member.field);
    }
    return std::string(scalar_wire(member.field->type_name).wire);
}

// The tag-consumed decode of one oneof member, shared by the general arm's wire check and a
// threaded label: store the value in the union (a message member first fails if the oneof still
// holds it), then set the discriminant. That store alone makes the last member win.
void emit_oneof_member_body(const Emit& emit, const OneofPlan& o, const OneofMemberPlan& member,
                            int index) {
    Printer& p = emit.printer;
    const FieldNode& field = *member.field;
    const std::string id = emit.names.local.at(&field);
    const std::string ofield = "out." + emit.synth.storage.at(o.oneof) + "." + id;
    if (member.kind == FieldKind::InlineFixedSubMsg || member.kind == FieldKind::PointerSubMsg) {
        const std::string sub = cpp_type_name(emit.names, member.target_fqn);
        // A message member that appears again while the oneof holds it is one protobuf would
        // merge, so it fails like a singular sub-message field. The test is on the case value,
        // not a seen flag: another member in between clears the oneof, protobuf then starts the
        // later occurrence fresh, and so does the store below.
        p.print(
            "if (out.$c$ == $i$) { ::rapidproto::rp_fail_repeated_singular(err, $n$);"
            " return false; }\n",
            {{"c", emit.synth.case_member.at(o.oneof)},
             {"i", std::to_string(index)},
             {"n", std::to_string(field.number)}});
        emit_vt_message_read(emit, field, "rp_v");
        if (member.kind == FieldKind::InlineFixedSubMsg) {
            p.print("$of$ = $S${};\n", {{"of", ofield}, {"S", sub}});
            p.print(
                "if (!::rapidproto::arena_detail::decode_into($of$, rp_v, arena, depth + 1, err)) "
                "{ return false; }\n",
                {{"of", ofield}});
        } else {
            p.print("$S$* const rp_sub = arena.create<$S$>();\n", {{"S", sub}});
            p.print("if (rp_sub == nullptr) { ::rapidproto::rp_fail_oom(err); return false; }\n");
            p.print(
                "if (!::rapidproto::arena_detail::decode_into(*rp_sub, rp_v, arena, depth + 1, "
                "err)) { return false; }\n");
            p.print("$of$ = rp_sub;\n", {{"of", ofield}});
        }
    } else {
        emit_vt_value_read(emit, field, ofield, "rp_c", "rp_cend",
                           "::rapidproto::wire::byte_ptr(body)");
    }
    p.print("out.$c$ = $i$;\n",
            {{"c", emit.synth.case_member.at(o.oneof)}, {"i", std::to_string(index)}});
}

// The general-switch arm for a oneof member that doesn't thread (a group, or a number past the
// 2-byte tag range): a case and wire check around the shared body. A threaded member gets a
// wire-guarded goto to its label instead (emit_threaded_general_case).
void emit_oneof_arm(const Emit& emit, const OneofPlan& o, const OneofMemberPlan& member,
                    int index) {
    Printer& p = emit.printer;
    p.print("case $n$: {\n", {{"n", std::to_string(member.field->number)}});
    p.indent();
    p.print("if (rp_tag.wire_type == ::rapidproto::WireType::$w$) {\n",
            {{"w", oneof_member_wire(member)}});
    p.indent();
    emit_oneof_member_body(emit, o, member, index);
    p.print("continue;\n");
    p.outdent();
    p.print("}\n");
    p.print("break;\n");
    p.outdent();
    p.print("}\n");
}

// Whether a field gets a threaded rp_do_<n> label: a repeated non-group field with a 1-byte tag,
// or a singular field codegen::is_threadable_singular admits, one with a 1- or 2-byte tag that
// isn't a group (that predicate says why). The caller skips raw fields, and oneof members are
// collected separately.
bool is_threaded(const FieldNode& field) {
    if (field.is_repeated) {
        return field.number >= 1 && field.number <= codegen::kMaxOneByteTagField &&
               elem_wire_enum(field) != "SGroup";
    }
    return codegen::is_threadable_singular(field);
}

// The WireType enumerator a singular scalar/enum/string field's tag carries.
std::string fast_singular_wire(const MemberPlan& m) {
    if (m.kind == FieldKind::BorrowString) {
        return "Len";
    }
    if (m.kind == FieldKind::InlineEnum) {
        return "Varint";
    }
    return std::string(scalar_wire(m.field->type_name).wire);  // InlineScalar, incl. bool -> Varint
}

// The wire type a threaded field's label rp_do_<n> is entered on: a singular field's own wire type
// (`Len` for a message), or a repeated field's element wire type. The packed `Len` form has its own
// rp_do_<n>_p label.
std::string primary_fast_wire(const MemberPlan& m) {
    if (m.field->is_repeated) {
        return elem_wire_enum(*m.field);
    }
    if (m.kind == FieldKind::InlineFixedSubMsg || m.kind == FieldKind::PointerSubMsg) {
        // A threaded singular message is always length-delimited: is_threadable_singular excludes
        // groups before any reaches here. The assert sits here, where the wire type is derived,
        // because emit_hub_and_labels' wire assert can't see this route: a wrongly admitted group
        // would arrive there already spelled "Len".
        assert(m.field->message_encoding != MessageEncoding::Delimited &&
               "primary_fast_wire: delimited fields never thread");
        return "Len";
    }
    return fast_singular_wire(m);
}

// The value decode of a threaded singular scalar, enum or string field: read the value, set
// presence. It goes inside a label (rp_do_<n>) whose entry has consumed the tag, so there is no
// `case`, no `++rp_c` for the tag and no `continue`.
void emit_fast_singular_value(const Emit& emit, const MessageLayout& layout, const MemberPlan& m,
                              const std::unordered_map<const FieldNode*, int>& required_bit) {
    Printer& p = emit.printer;
    assert(m.field != nullptr && "a fast singular member is always a plain field, never a map");
    const FieldNode& field = *m.field;
    if (m.kind == FieldKind::InlineScalar && m.is_bool) {
        p.print("std::uint64_t rp_raw = 0;\n");
        p.print(
            "const std::uint8_t* const rp_np = ::rapidproto::wire::read_varint(rp_c, rp_cend,"
            " &rp_raw, &rp_we);\n");
        p.print(
            "if (rp_np == nullptr) { ::rapidproto::rp_fail_wire_at(err, rp_we,"
            " static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(body))); return false; "
            "} rp_c "
            "= rp_np;\n");
        p.print("if (::rapidproto::varint_to_bool(rp_raw)) { $set$ } else { $clr$ }\n",
                {{"set", set_bit_stmt(emit.synth.mask.at(layout.fqn), layout, m.value_bit)},
                 {"clr", clear_bit_stmt(emit.synth.mask.at(layout.fqn), layout, m.value_bit)}});
    } else {
        emit_vt_value_read(emit, field, "out." + storage_id(emit, m), "rp_c", "rp_cend",
                           "::rapidproto::wire::byte_ptr(body)");
    }
    emit_presence_set(emit, layout, m, required_bit);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): assembles the per-field wire dispatch
void emit_decode_into_body(const Emit& emit, const MessageNode& message,
                           const MessageLayout& layout) {
    Printer& p = emit.printer;
    const std::unordered_map<const void*, const MemberPlan*> by_node = by_node_map(layout);
    std::unordered_map<const FieldNode*, int> required_bit;
    std::vector<const FieldNode*> required_fields;
    for (const FieldNode& f : message.fields) {
        if (f.presence == FieldPresence::Required) {
            required_bit[&f] = static_cast<int>(required_fields.size());
            required_fields.push_back(&f);
        }
    }

    p.print(
        "if (depth > ::rapidproto::kMaxDecodeDepth) { ::rapidproto::rp_fail_recursion(err);"
        " return false; }\n");
    // Setup, in declaration order (layout.members is in memory order): a growable array for each
    // repeated field and map; for a repeated raw field, an array of payload views. A singular raw
    // field and a dropped one, which has no plan, need none.
    for (const FieldNode& f : message.fields) {
        const auto it = by_node.find(&f);
        if (it == by_node.end()) {
            continue;  // dropped
        }
        if (it->second->kind == FieldKind::Raw) {
            emit_raw_setup(emit, *it->second);
        } else if (f.is_repeated) {
            emit_repeated_setup(emit, f);
        }
    }
    for (const MapFieldNode& mp : message.map_fields) {
        const auto it = by_node.find(&mp);
        if (it == by_node.end()) {
            continue;  // dropped
        }
        assert(it->second->kind == FieldKind::Map);  // raw maps are rejected at mode resolution
        emit_map_setup(emit, *it->second);
    }
    const auto req_words = (required_fields.size() + kWordBits - 1) / kWordBits;
    if (required_fields.size() > static_cast<std::size_t>(kWordBits)) {
        p.print("std::uint64_t rp_req[$w$] = {};\n", {{"w", std::to_string(req_words)}});
    } else if (!required_fields.empty()) {
        p.print("std::uint64_t rp_req = 0;\n");
    }
    // The wire loop. The cursor rp_c goes by value through the rapidproto::wire:: read and skip
    // functions, so it stays in a register. Fail offsets count from byte_ptr(body), and rp_we is
    // the error slot every arm and entry loop shares.
    p.print("const std::uint8_t* rp_c = ::rapidproto::wire::byte_ptr(body);\n");
    p.print("const std::uint8_t* const rp_cend = rp_c + body.size();\n");
    p.print("::rapidproto::Tag rp_tag{};\n");
    p.print("::rapidproto::WireError rp_we = ::rapidproto::WireError::None;\n");
    p.print("for (;;) {\n");
    p.indent();
    // Field-order threading: codegen::emit_hub_and_labels (emit.hpp) writes the hub, the labels and
    // the probes, and the hooks below write each label's body. Raw fields don't thread. The end of
    // the input breaks out of the loop rather than returning, so the required-field checks after
    // it still run.
    //
    // The threaded fields, in any order (emit_hub_and_labels sorts them by field number), and the
    // MemberPlan of each, which the hooks look up by number.
    std::vector<codegen::ThreadField> threaded;
    std::unordered_map<int, const MemberPlan*> threaded_plan;
    for (const FieldNode& f : message.fields) {
        const auto it = by_node.find(&f);
        if (it == by_node.end() || it->second->kind == FieldKind::Raw || !is_threaded(f)) {
            continue;
        }
        const MemberPlan* m = it->second;
        const std::string tw = primary_fast_wire(*m);  // singular canonical / repeated element wire
        const bool packable = f.is_repeated && codegen::is_packable_wire(tw);
        threaded.push_back({f.number, f.is_repeated, packable, tw, nullptr,
                            f.repeated_encoding == RepeatedEncoding::Packed});
        threaded_plan.emplace(f.number, m);
    }
    // Oneof members thread too, each with a label, and a hub case when its tag is one byte. The
    // probes skip a member's own siblings, which a conformant encoder never writes next. Members
    // that don't thread (groups, numbers past the 2-byte range) keep a general arm.
    struct OneofThreadInfo {
        const OneofPlan* plan;
        const OneofMemberPlan* member;
        int index;  // 1-based member position = the discriminant value the body stores
    };
    std::unordered_map<int, OneofThreadInfo> threaded_oneof;
    for (const OneofPlan& o : layout.oneofs) {
        for (std::size_t mi = 0; mi < o.members.size(); ++mi) {
            const OneofMemberPlan& member = o.members[mi];
            if (!codegen::is_threadable_singular(*member.field)) {
                continue;
            }
            threaded.push_back(
                {member.field->number, false, false, oneof_member_wire(member), o.oneof});
            threaded_oneof.emplace(member.field->number,
                                   OneofThreadInfo{&o, &member, static_cast<int>(mi) + 1});
        }
    }
    // Number -> the ThreadField its label is emitted from. The general switch's wire-guarded gotos
    // reuse these, so a case's guard can't disagree with its label's wire type.
    std::unordered_map<int, codegen::ThreadField> threaded_by_number;
    for (const codegen::ThreadField& tf : threaded) {
        threaded_by_number.emplace(tf.number, tf);
    }
    const auto is_msg_kind = [](const MemberPlan& m) {
        return m.kind == FieldKind::InlineFixedSubMsg || m.kind == FieldKind::PointerSubMsg;
    };
    codegen::ThreadedLoopHooks hooks;
    hooks.emit_body = [&](const codegen::ThreadField& tf) {
        if (const auto ot = threaded_oneof.find(tf.number); ot != threaded_oneof.end()) {
            emit_oneof_member_body(emit, *ot->second.plan, *ot->second.member, ot->second.index);
            return;
        }
        const MemberPlan* m = threaded_plan.at(tf.number);
        if (!tf.repeated) {
            if (is_msg_kind(*m)) {
                emit_message_decode_body(emit, layout, *m, required_bit);
            } else {
                emit_fast_singular_value(emit, layout, *m, required_bit);
            }
        } else {
            emit_repeated_element(emit, *m->field);
        }
    };
    hooks.emit_packed_body = [&](const codegen::ThreadField& tf) {
        emit_vt_len_read(emit, "rp_p");
        emit_packed_fill(emit, *threaded_plan.at(tf.number)->field);
    };
    codegen::emit_hub_and_labels(p, std::move(threaded), hooks, "break;");
    // The general path: every tag the hub doesn't take (multi-byte, unknown, a wrong wire type) and
    // every field that doesn't thread (groups, raw fields, maps and others), plus the wire-guarded
    // gotos into the threaded labels. wire::read_tag_or_end reads the next tag or reports the end.
    p.print("::rapidproto::wire::TagState rp_state = ::rapidproto::wire::TagState::End;\n");
    p.print(
        "const std::uint8_t* const rp_tp ="
        " ::rapidproto::wire::read_tag_or_end(rp_c, rp_cend, &rp_tag, &rp_we, &rp_state);\n");
    p.print("if (rp_state == ::rapidproto::wire::TagState::End) { break; }\n");
    p.print(
        "if (rp_state == ::rapidproto::wire::TagState::Error) { ::rapidproto::rp_fail_wire_at(err, "
        "rp_we,"
        " static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(body))); return false; }\n");
    p.print("rp_c = rp_tp;\n");
    p.print("switch (rp_tag.field_number) {\n");
    p.indent();
    for (const FieldNode& f : message.fields) {
        const auto it = by_node.find(&f);
        if (it == by_node.end()) {
            // Dropped: an explicit no-op case rather than the default arm, so the record falls to
            // the shared skip, which checks it, without setting the unknown-fields bit.
            p.print("case $n$: break;  // dropped by the decode profile\n",
                    {{"n", std::to_string(f.number)}});
            continue;
        }
        // A threaded field's case: a wire-guarded goto into its label (emit_threaded_general_case).
        const auto tt = threaded_by_number.find(f.number);
        if (tt != threaded_by_number.end()) {
            codegen::emit_threaded_general_case(p, tt->second);
        } else if (it->second->kind == FieldKind::Raw) {
            emit_raw_arm(emit, layout, *it->second, required_bit);
        } else if (f.is_repeated) {
            emit_repeated_arm(emit, f);
        } else {
            emit_singular_arm(emit, layout, *it->second, required_bit);
        }
    }
    for (const MapFieldNode& mp : message.map_fields) {
        const auto it = by_node.find(&mp);
        if (it == by_node.end()) {
            p.print("case $n$: break;  // dropped by the decode profile\n",
                    {{"n", std::to_string(mp.number)}});
            continue;
        }
        emit_map_arm(emit, *it->second);
    }
    for (const OneofPlan& o : layout.oneofs) {
        for (std::size_t mi = 0; mi < o.members.size(); ++mi) {
            const OneofMemberPlan& member = o.members[mi];
            const int idx = static_cast<int>(mi) + 1;  // the discriminant, as in
                                                       // OneofThreadInfo::index
            const auto tt = threaded_by_number.find(member.field->number);
            if (tt != threaded_by_number.end()) {
                // Threaded member: wire-guarded goto into its label, like every threaded field.
                codegen::emit_threaded_general_case(p, tt->second);
            } else {
                emit_oneof_arm(emit, o, member, idx);
            }
        }
    }
    if (layout.unknown_bit >= 0) {
        p.print("default: { $s$ break; }\n",
                {{"s", set_bit_stmt(emit.synth.mask.at(layout.fqn), layout, layout.unknown_bit)}});
    } else {
        p.print("default: break;\n");
    }
    p.outdent();
    p.print("}\n");  // switch
    p.print("std::size_t rp_fo = 0;\n");
    p.print(
        "const std::uint8_t* const rp_sp ="
        " ::rapidproto::wire::skip_value(rp_c, rp_cend, ::rapidproto::wire::byte_ptr(body), "
        "rp_tag, 0, "
        "&rp_we, &rp_fo);\n");
    p.print(
        "if (rp_sp == nullptr) { ::rapidproto::rp_fail_wire_at(err, rp_we, rp_fo); return false; "
        "}\n");
    p.print("rp_c = rp_sp;\n");
    p.outdent();
    p.print("}\n");  // for (;;)
    for (const FieldNode& f : message.fields) {
        const auto it = by_node.find(&f);
        if (it == by_node.end()) {
            continue;  // dropped
        }
        if (it->second->kind == FieldKind::Raw) {
            emit_raw_finalize(emit, *it->second);
        } else if (f.is_repeated) {
            emit_repeated_finalize(emit, f);
        }
    }
    for (const MapFieldNode& mp : message.map_fields) {
        const auto it = by_node.find(&mp);
        if (it == by_node.end()) {
            continue;  // dropped
        }
        emit_map_finalize(emit, *it->second);
    }
    for (const FieldNode* f : required_fields) {
        const int i = required_bit.at(f);
        p.print(
            "if (($ref$ & (std::uint64_t{1} << $b$)) == 0) {"
            " ::rapidproto::rp_fail_missing_required(err, $n$); return false; }\n",
            {{"ref", req_word_ref(i, required_fields.size())},
             {"b", std::to_string(req_bit_no(i, required_fields.size()))},
             {"n", std::to_string(f->number)}});
    }
    p.print("return true;\n");
}

// The out-of-line decode() and rp_decode_into() for `message` and its nested messages, emitted
// after every class shell so every field type is complete, cyclic references included.
//
// The rest of the declarator after the declarator-id is looked up inside the class, where a nested
// type named `A` hides the top-level `A`. So the `out` parameter is spelled with the absolute
// `::pkg::A::B` name, and anything else added after the declarator-id (another parameter, a
// trailing return type) must be `::`-rooted too.
void emit_decode_def(const Emit& emit, const MessageNode& message) {
    Printer& p = emit.printer;
    const std::string qualifier = cpp_type_name(emit.names, message.fqn);
    const MessageLayout& layout = *emit.layouts.find(message.fqn);
    p.print(
        "// NOLINTNEXTLINE(readability-function-cognitive-complexity): generated field dispatch\n");
    // out/arena are [[maybe_unused]]: an empty message writes nothing to `out`, and a scalar-only
    // message allocates nothing from `arena`. RP_FLATTEN on every decoder (layout.cpp's flatten
    // budget says why), plus RP_NOINLINE when the flatten budget marked the message (layout.cpp): a
    // parent's flatten then stops here, and this decoder still inlines its own callees, with GCC
    // down to the next marked message.
    p.print(
        "RP_FLATTEN $NI$inline bool $Q$::rp_decode_into([[maybe_unused]] $Q$& out,"
        " ::rapidproto::ByteView body, [[maybe_unused]] ::rapidproto::Arena& arena,"
        " int depth, ::rapidproto::ArenaDecodeError* err) noexcept {\n",
        {{"NI", layout.noinline_decode ? "RP_NOINLINE " : ""}, {"Q", qualifier}});
    p.indent();
    emit_decode_into_body(emit, message, layout);
    p.outdent();
    p.print("}\n");
    p.print(
        "inline const $Q$* $Q$::decode(::rapidproto::ByteView input, ::rapidproto::Arena& arena,"
        " ::rapidproto::ArenaDecodeError* err) noexcept {\n",
        {{"Q", qualifier}});
    p.indent();
    // Every repeated/map entry costs >=1 input byte, so a <=UINT32_MAX input bounds every element
    // count to the uint32 ArrayView/MapView size (and every string length); reject a larger input.
    p.print(
        "if (input.size() > UINT32_MAX) { ::rapidproto::rp_fail_input_too_large(err); return "
        "nullptr; }\n");
    p.print("$Q$* const rp_root = arena.create<$Q$>();\n", {{"Q", qualifier}});
    p.print("if (rp_root == nullptr) { ::rapidproto::rp_fail_oom(err); return nullptr; }\n");
    p.print("if (!rp_decode_into(*rp_root, input, arena, 0, err)) { return nullptr; }\n");
    p.print("return rp_root;\n");
    p.outdent();
    p.print("}\n\n");
    for (const MessageNode& nested : message.nested_messages) {
        emit_decode_def(emit, nested);
    }
}

}  // namespace

SynthNames build_synth_names(const CppNameTable& names, const LayoutSet& layouts,
                             const FileNode& file) {
    SynthNames out;
    for (const MessageNode& message : file.messages) {
        synth_for_message(names, layouts, message, out);
    }
    return out;
}

std::string generate_header(const FileNode& file, const CppNameTable& names,
                            const LayoutSet& layouts, const FieldModes* modes) {
    Printer printer;
    const SynthNames synth = build_synth_names(names, layouts, file);
    const Emit emit{printer, names, layouts, synth};
    const bool profiled = modes != nullptr && modes->active();
    printer.print("// Generated by rapidprotoc $v$. DO NOT EDIT.\n", {{"v", kVersion}});
    printer.print("// Arena decoders. Depends on rapidproto/arena_runtime.hpp (Apache-2.0).\n");
    if (profiled) {
        // Which profile built this header, in readable form: the first place to look when two
        // files disagree about a message's shape.
        std::string lines;
        for (const std::string& line : modes->normalized) {
            lines += lines.empty() ? line : ", " + line;
        }
        printer.print("// Decode profile $id$: $lines$\n",
                      {{"id", modes->profile_id}, {"lines", lines}});
    }
    printer.print("#pragma once\n\n");
    printer.print("#include <cstdint>\n");
    printer.print("#include <optional>\n");  // explicit-presence accessors return std::optional<T>
    printer.print("#include <string_view>\n");
    printer.print("#include <type_traits>\n");
    printer.print("#include <variant>\n\n");  // std::monostate = a oneof reader's unset state
    printer.print("#include \"rapidproto/arena_runtime.hpp\"\n");
    // The schema's enums, nested ones included, are defined in this file's common header, shared
    // with the streaming decoder. The IWYU export lets a file that includes only this header use
    // them as if this header provided them.
    printer.print("#include \"$c$\"  // IWYU pragma: export\n",
                  {{"c", codegen::common_sibling_include(file.filename)}});
    codegen::emit_import_includes(printer, file, ".rp.hpp");
    printer.print("\n");

    const std::string ns = codegen::message_namespace(names, file);
    printer.print(profiled ? "namespace $ns$ {\n" : "namespace $ns$ {\n\n", {{"ns", ns}});
    if (profiled) {
        // The profile id as an inline namespace: users still write pkg::Msg, but the mangled
        // names carry the profile (modes.hpp says what that buys).
        printer.print("inline namespace rp_modes_$id$ {\n\n", {{"id", modes->profile_id}});
    }
    // Top-level enums live in the common header under their own root, one C++ type shared with the
    // streaming decoder. Each is aliased into this namespace, so `<prefix>::arena::<pkg>::Enum`
    // resolves and both decoders spell one enum the same way. Nested enums are aliased from inside
    // their message's class.
    for (const auto& node : file.enums) {
        printer.print("using $e$;\n", {{"e", cpp_type_name(names, node.fqn)}});
    }
    if (!file.enums.empty()) {
        printer.print("\n");
    }
    for (const auto& message : file.messages) {  // forward-declare for pointer cross-references
        printer.print("class $T$;\n", {{"T", names.local.at(&message)}});
    }
    if (!file.messages.empty()) {
        printer.print("\n");
    }
    for (const MessageNode* message : ordered_siblings(emit.layouts, file.messages)) {
        const std::string name = names.local.at(message);
        std::vector<std::pair<const MessageNode*, std::string>> pending;
        Nesting at{{}, &pending};
        emit_message_body(emit, *message, name, false, at);
        emit_later_definitions(emit, pending);
        printer.print("static_assert(::std::is_trivially_destructible_v<$T$>);\n\n", {{"T", name}});
    }
    for (const MessageNode* message : ordered_siblings(emit.layouts, file.messages)) {
        emit_decode_def(emit, *message);
    }
    if (profiled) {
        printer.print("}  // namespace rp_modes_$id$\n", {{"id", modes->profile_id}});
    }
    printer.print("}  // namespace $ns$\n", {{"ns", ns}});
    return printer.str();
}

std::string generate_header(const FileNode& file, const ResolvedFileSet& set,
                            const SymbolTable& symbols, const std::string& namespace_prefix) {
    const CppNameTable names =
        codegen::build_cpp_names(file, set.files, codegen::effective_ns_prefix(namespace_prefix),
                                 std::string(codegen::kArenaRoot));
    const LayoutSet layouts = plan_layouts(set, symbols);
    return generate_header(file, names, layouts);
}

std::optional<std::pair<const MessageNode*, const MessageNode*>> find_order_cycle(
    const FileNode& file, const LayoutSet& layouts) {
    if (auto cycle = sibling_order_cycle(layouts, file.messages)) {
        return cycle;
    }
    return placement_problem(layouts, file);
}

}  // namespace rapidproto::arenagen
