// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// Emission helpers the generators share: enum naming and the common header, the dispatch guards,
// sibling ordering, and the decode loop's shape (field-order threading).
//
// rustgen includes this header, so it, the codegen headers it includes and naming.cpp are copied
// into rust/rapidproto-build/cpp/; rust/rapidproto-build/wasm/build-wasm.sh refreshes the copy.

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/codegen/printer.hpp"
#include "rapidproto/codegen/wire.hpp"
#include "rapidproto/runtime.hpp"  // WireType, for composing 2-byte tag bytes at codegen time
#include "rapidproto/version.hpp"

namespace rapidproto::codegen {

// The prefix that Google and buf style put on enum values: the enum name in SCREAMING_SNAKE_CASE
// plus '_', split at case boundaries with acronyms kept whole (`HttpStatus` and `HTTPStatus` both
// give `HTTP_STATUS_`). If the values don't carry it, nothing is stripped. rustgen uses it too, so
// a change renames Rust constants as well as C++ enumerators.
inline std::string enum_value_prefix(std::string_view name) {
    std::string out;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (c >= 'A' && c <= 'Z' && !out.empty()) {
            const char prev = name[i - 1];
            const bool after_lower_or_digit =
                (prev >= 'a' && prev <= 'z') || (prev >= '0' && prev <= '9');
            const bool acronym_boundary = prev >= 'A' && prev <= 'Z' && i + 1 < name.size() &&
                                          name[i + 1] >= 'a' && name[i + 1] <= 'z';
            if (after_lower_or_digit || acronym_boundary) {
                out += '_';
            }
        }
        out += (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c;
    }
    out += '_';
    return out;
}

// True when every value starts with `prefix` and every remainder is an identifier that sanitize()
// leaves unchanged: non-empty, no leading digit, and not a keyword, reserved name, `rp_` name or
// macro name. One failing value keeps the full names for the whole enum. The rule is to strip only
// when no stripped name would need an escape (`STATUS_EOF` keeps its prefix rather than become
// `EOF_`); changing it renames enumerators in generated code. rustgen strips by its own rule,
// rust_prefix_strippable.
inline bool enum_prefix_strippable(const EnumNode& node, std::string_view prefix) {
    if (node.values.empty()) {
        return false;
    }
    return std::all_of(node.values.begin(), node.values.end(), [&](const EnumValueNode& value) {
        const std::string_view name = value.name;
        if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) {
            return false;
        }
        const std::string_view rest = name.substr(prefix.size());
        if (rest.front() >= '0' && rest.front() <= '9') {
            return false;  // a leading-digit remainder is not a valid identifier
        }
        return sanitize(rest) == rest;
    });
}

// The C++ enumerator name for each value of `node`, in declaration order:
//
//  1. Strip the enum's `<ENUM_NAME>_` prefix where enum_prefix_strippable allows it, so a
//     conventionally named enum reads `Status::OK` rather than `Status::STATUS_OK`. A value
//     without the prefix, a numeric remainder (`VERSION_2`), or a remainder that needs an escape
//     (`STATUS_EOF`) keeps every name in the enum whole.
//  2. sanitize() each name.
//  3. Dedup within the enum: `decode` and `decode_` both sanitize to `decode_`, since `decode` is
//     reserved, and must not declare one enumerator twice.
//
// The debug dumper prints values with these names, so they match the enumerators emit_enum
// declares; deriving them again without step 3 would print two distinct values alike.
inline std::vector<std::string> enum_value_names(const EnumNode& node) {
    const std::string prefix = enum_value_prefix(node.name);
    const bool strip = enum_prefix_strippable(node, prefix);
    // `taken` needs no seeding with the rp_known_* and rp_non_exhaustive_* enumerators emit_enum
    // appends: sanitize() gives every name starting with `rp_` a trailing `_`, and dedup only adds
    // more, so no name here can equal one.
    std::unordered_set<std::string> taken;
    std::vector<std::string> out;
    out.reserve(node.values.size());
    for (const auto& value : node.values) {
        std::string_view raw = value.name;
        if (strip) {
            raw.remove_prefix(prefix.size());
        }
        out.push_back(dedup_suffix(taken, sanitize(raw)));
    }
    return out;
}

// Emit `enum class <Name> : std::int32_t { <values>, rp_known_{min,max},
// rp_non_exhaustive_{min,max} };` for `node`, with the names from enum_value_names. The names live
// only in generated code (the decoders and the dumper's output); the wire carries numbers.
//
// The fixed underlying type lets the enum hold any wire value, declared or not. The
// rp_non_exhaustive_* enumerators at INT32_MIN and INT32_MAX make -Wall warn on a switch without
// `default:` (docs/semantics.md#enums). `trailing_blank` adds a blank line after the enum, which
// the common header puts between its top-level enums.
inline void emit_enum(Printer& printer, const CppNameTable& names, const EnumNode& node,
                      bool trailing_blank) {
    printer.print("enum class $E$ : std::int32_t {\n", {{"E", names.local.at(&node)}});
    printer.indent();
    const std::vector<std::string> value_names = enum_value_names(node);
    for (std::size_t i = 0; i < node.values.size(); ++i) {
        printer.print("$name$ = $n$,\n",
                      {{"name", value_names[i]}, {"n", std::to_string(node.values[i].number)}});
    }
    // The lowest and highest declared numbers (docs/semantics.md#enums). An enum without values is
    // invalid input, so it gets neither.
    if (!node.values.empty()) {
        const auto [lo, hi] = std::minmax_element(
            node.values.begin(), node.values.end(),
            [](const EnumValueNode& a, const EnumValueNode& b) { return a.number < b.number; });
        printer.print("rp_known_min = $n$,\n", {{"n", std::to_string(lo->number)}});
        printer.print("rp_known_max = $n$,\n", {{"n", std::to_string(hi->number)}});
    }
    printer.print("rp_non_exhaustive_min = INT32_MIN,\n");
    printer.print("rp_non_exhaustive_max = INT32_MAX,\n");
    printer.outdent();
    printer.print(trailing_blank ? "};\n\n" : "};\n");
}

// Whether `message` or a message nested in it declares an enum. emit_enum_mirror opens a namespace
// only for such a message, and rustgen decides its `common` module tree the same way.
inline bool holds_enum(const MessageNode& message) {
    if (!message.enums.empty()) {
        return true;
    }
    return std::any_of(message.nested_messages.begin(), message.nested_messages.end(),
                       [](const MessageNode& nested) { return holds_enum(nested); });
}

// Mirror `message`'s nesting as namespaces holding its nested enums, the one home both decoders
// alias. Namespaces because a namespace can't be named as a type, so nothing here can be taken for
// the message. The ids are the model's, escapes included (`message Outer { message Outer {} }`
// mirrors to `Outer::Outer_`), so a mirror path is the model path under the common root and needs
// no second dedup.
inline void emit_enum_mirror(Printer& printer, const CppNameTable& names,
                             const MessageNode& message) {
    if (!holds_enum(message)) {
        return;
    }
    printer.print("namespace $id$ {\n", {{"id", names.local.at(&message)}});
    for (const auto& nested_enum : message.enums) {
        emit_enum(printer, names, nested_enum, /*trailing_blank=*/false);
    }
    for (const auto& nested : message.nested_messages) {
        emit_enum_mirror(printer, names, nested);
    }
    printer.print("}  // namespace $id$\n\n", {{"id", names.local.at(&message)}});
}

// One include line per direct import except option-only ones, matching the resolver: a weak
// import's types are still usable, so its header is still needed. Every generated header includes
// its own direct imports, so types reached through a public import are visible too. The common,
// arena, streaming and dump headers all call this with their own `extension`.
inline void emit_import_includes(Printer& printer, const FileNode& file,
                                 std::string_view extension) {
    for (const auto& import : file.imports) {
        if (import.kind != ImportKind::Option) {
            printer.print("#include \"$h$\"\n", {{"h", import_header(import.path, extension)}});
        }
    }
}

// The common header for `file`: `#pragma once`, `<cstdint>`, the common header of each import
// (emit_import_includes), then enum_namespace (`<prefix>::common::<pkg>`) holding one `enum class`
// per top-level enum and the namespace mirror of the message nesting for the nested ones. Both
// decoder headers include it and alias each enum, so a proto enum is one C++ type in both.
inline std::string emit_common_header(const FileNode& file, const CppNameTable& names) {
    Printer printer;
    printer.print("// Generated by rapidprotoc $v$. DO NOT EDIT.\n", {{"v", kVersion}});
    printer.print("// The schema's enums, shared by its arena and streaming decoders.\n");
    printer.print("#pragma once\n\n");
    printer.print("#include <cstdint>\n");
    emit_import_includes(printer, file, ".rp.common.hpp");
    printer.print("\n");
    const std::string ns = enum_namespace(names, file);
    printer.print("namespace $ns$ {\n\n", {{"ns", ns}});
    for (const auto& node : file.enums) {
        emit_enum(printer, names, node, /*trailing_blank=*/true);
    }
    for (const auto& message : file.messages) {
        emit_enum_mirror(printer, names, message);
    }
    printer.print("}  // namespace $ns$\n", {{"ns", ns}});
    return printer.str();
}

// The compile-time handler checks both C++ decoders emit, differing only in the template parameter
// pack `pack`: "rp_Callbacks" in streamgen's decode(), "rp_Fs" in the arena oneof reader (both
// start with `rp_`, so no proto name reaches them). `args` is the trait argument list after the
// pack ("$f$, $f$::Value" for a field, with Key added for a map); `what` names the case in the
// messages. `tag` and `expected` spell the tag type and the value type(s) as a user writes them,
// relative to the namespace ("Person::id", "Person::id::Value"); `expected` is empty for the oneof
// unset case. `catch_all` is the catch-all the partially generic error suggests, in the form the
// manual shows for that decoder (unused for the unset case). The checks: at most one specific
// handler; at most one catch-all; no partially generic handler; and a handler that names this
// case must take its arguments as given, checked per handler so a catch-all can't hide a mistyped
// one.
inline void emit_dispatch_guards(Printer& printer, const std::string& pack, const std::string& args,
                                 const std::string& what, const std::string& tag,
                                 const std::string& expected, std::string_view catch_all) {
    printer.print(
        "static_assert((0U + ... + static_cast<unsigned>("
        "::rapidproto::specifically_handles<$P$, $A$>)) <= 1U,"
        " \"$what$ has more than one handler\");\n",
        {{"P", pack}, {"A", args}, {"what", what}});
    printer.print(
        "static_assert((0U + ... + static_cast<unsigned>("
        "::rapidproto::is_catch_all<$P$, $A$>)) <= 1U,"
        " \"$what$ is matched by more than one catch-all handler\");\n",
        {{"P", pack}, {"A", args}, {"what", what}});
    if (expected.empty()) {
        // The oneof unset case has no value, so neither the partially generic nor the value-type
        // check applies. A handler that names the tag but takes more parameters would never fire,
        // so the same names-it-must-handle-it rule is phrased for the bare tag.
        printer.print(
            "static_assert((true && ... && !(::rapidproto::targets<$P$, $A$>"
            " && !::rapidproto::specifically_handles<$P$, $A$>)),"
            " \"a handler for $what$ must take exactly ($T$)\");\n",
            {{"P", pack}, {"A", args}, {"what", what}, {"T", tag}});
        return;
    }
    printer.print(
        "static_assert((true && ... && !::rapidproto::is_partial_generic<$P$, $A$>),"
        " \"a handler for $what$ is partially generic; take ($T$, $expected$), or write a"
        " catch-all $C$\");\n",
        {{"P", pack},
         {"A", args},
         {"what", what},
         {"T", tag},
         {"expected", expected},
         {"C", catch_all}});
    printer.print(
        "static_assert((true && ... && !(::rapidproto::targets<$P$, $A$>"
        " && !::rapidproto::specifically_handles<$P$, $A$>)),"
        " \"a handler for $what$ has the wrong value type (expected $expected$)\");\n",
        {{"P", pack}, {"A", args}, {"what", what}, {"expected", expected}});
}

// Order sibling messages so every type that must be visible before a sibling's definition is
// emitted first: post-order DFS over the "B must precede A" edges `depends_on(a, b)` answers.
// A cycle means two siblings each need the other defined first, as when each uses a type nested in
// the other. No order compiles then; the active-set guard breaks the cycle so this still returns,
// and rapidprotoc refuses the schema (find_order_violation finds the pair).
//
// Iterative (a frame is {node, next candidate to scan}): a protoc-valid schema can make the
// dependency chain arbitrarily long, and recursing per edge could overflow the stack.
template <class DependsOn>
std::vector<const MessageNode*> topo_order_siblings(const std::vector<MessageNode>& siblings,
                                                    const DependsOn& depends_on) {
    std::vector<const MessageNode*> order;
    std::vector<bool> done(siblings.size(), false);
    std::vector<bool> active(siblings.size(), false);
    struct Frame {
        std::size_t node;
        std::size_t next;
    };
    std::vector<Frame> stack;
    for (std::size_t root = 0; root < siblings.size(); ++root) {
        if (done[root]) {
            continue;
        }
        active[root] = true;
        stack.push_back({root, 0});
        while (!stack.empty()) {
            const std::size_t i = stack.back().node;
            std::size_t child = siblings.size();
            while (stack.back().next < siblings.size()) {
                const std::size_t j = stack.back().next++;
                if (j != i && !done[j] && !active[j] && depends_on(i, j)) {
                    child = j;
                    break;
                }
            }
            if (child != siblings.size()) {
                active[child] = true;
                stack.push_back({child, 0});
            } else {
                active[i] = false;
                done[i] = true;
                order.push_back(&siblings[i]);
                stack.pop_back();
            }
        }
    }
    return order;
}

// The first pair in `order` (topo_order_siblings' result) whose earlier sibling needs the later one
// defined first, or nullopt. topo_order_siblings places a sibling too early only to break a cycle,
// so such a pair exists if and only if the siblings form one, and both of the pair are on it.
template <class DependsOn>
std::optional<std::pair<const MessageNode*, const MessageNode*>> find_order_violation(
    const std::vector<MessageNode>& siblings, const std::vector<const MessageNode*>& order,
    const DependsOn& depends_on) {
    std::vector<std::size_t> index(order.size());
    for (std::size_t p = 0; p < order.size(); ++p) {
        for (std::size_t s = 0; s < siblings.size(); ++s) {
            if (&siblings[s] == order[p]) {
                index[p] = s;
                break;
            }
        }
    }
    for (std::size_t p = 0; p < order.size(); ++p) {
        for (std::size_t q = p + 1; q < order.size(); ++q) {
            if (depends_on(index[p], index[q])) {
                return std::make_pair(order[p], order[q]);
            }
        }
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Field-order threading
// ---------------------------------------------------------------------------

// The decode loop both C++ decoders share. The hub is `switch (*rp_c)` on the first tag byte, with
// a case for each threaded field whose tag fits one byte; the case consumes the byte and jumps to
// the field's label `rp_do_<n>`, so a label starts with its tag consumed. It decodes one value,
// and a repeated field then loops on its own element tag. A repeated packable field also gets a
// hub case for its Len tag and a second label, `rp_do_<n>_p`, for the packed run. Each label ends
// with up to two successor probes: they compare the next tag with those of the following threaded
// fields in field-number order, the order protoc writes, and jump on a match. On a miss,
// `continue` goes back to the hub. A tag the hub doesn't take (2 bytes long, not minimally
// encoded, unknown, or of the wrong wire type) goes to the caller's general
// `switch (field_number)`, where emit_threaded_general_case routes a threaded field to its label.
//
// The caller emits the label bodies (ThreadedLoopHooks) and the general switch; nothing here
// depends on the decoder. Not threaded: groups, repeated fields numbered above 15, fields numbered
// above 2047, maps, and the arena decoder's raw fields. rustgen reuses is_threadable_singular and
// the tag constants, not the loop.

// The largest field number with a 1-byte tag: (15 << 3) | 7 = 127. Only these get hub cases.
inline constexpr std::int32_t kMaxOneByteTagField = 15;
// The largest field number with a 2-byte tag (16..2047, read_tag_or_end's fused 2-byte path).
// Larger numbers are never threaded.
inline constexpr std::int32_t kMaxTwoByteTagField = 2047;

// Varint constants for composing a 2-byte tag's bytes at codegen time (see raw_tag):
// tag = (field_number << kTagFieldShift) | wire.
inline constexpr int kTagFieldShift = 3;      // low 3 bits of a tag are the wire type
inline constexpr int kVarintShift = 7;        // each varint byte carries 7 payload bits
inline constexpr int kVarintPayload = 0x7F;   // low 7 bits of a varint byte
inline constexpr int kVarintContinue = 0x80;  // high bit set == "more bytes follow"

// The numeric value of a WireType enumerator name, for composing a 2-byte tag's bytes. It reads the
// runtime enum, so it can't drift from WireType.
inline int wire_enum_num(const std::string& w) {
    if (w == "I64") {
        return static_cast<int>(::rapidproto::WireType::I64);
    }
    if (w == "Len") {
        return static_cast<int>(::rapidproto::WireType::Len);
    }
    if (w == "I32") {
        return static_cast<int>(::rapidproto::WireType::I32);
    }
    // Varint (and any non-2-byte-threaded wire, unused here)
    return static_cast<int>(::rapidproto::WireType::Varint);
}

// Whether a singular field (oneof members included) can have a tag-consumed rp_do_<n> label: a
// field number with a 1- or 2-byte tag, and not a group (any delimited message). A group's decode
// reads `rp_tag.field_number` to find its end tag, and a label is entered without rp_tag set, so a
// threaded group would look for the wrong end tag. The stream, arena and Rust generators all call
// this, so they agree on what threads.
inline bool is_threadable_singular(const FieldNode& field) {
    assert(!field.is_repeated && "is_threadable_singular: callers gate repeated fields themselves");
    if (field.number < 1 || field.number > kMaxTwoByteTagField) {
        return false;
    }
    return !field.is_message_type || field.message_encoding != MessageEncoding::Delimited;
}

// What the loop needs to route a threaded field. The caller emits its values (ThreadedLoopHooks).
struct ThreadField {
    int number;
    bool repeated;
    bool packable;            // repeated packable => also a rp_do_<n>_p packed label
    std::string thread_wire;  // WireType enumerator: singular field's canonical wire, or repeated
                              // element wire
    // The oneof this field belongs to, or nullptr. A conformant encoder writes at most one member
    // of a oneof, so a member is never followed by a sibling, and the probe walk skips siblings as
    // successors.
    const OneofNode* oneof = nullptr;
    // The schema declares the field packed (proto3's default for numeric and enum types,
    // `[packed = true]`, editions PACKED). For a repeated packable field an encoder then writes one
    // Len run, so a successor probe tests that tag.
    bool packed = false;
};

// The label bodies the caller emits, at the current indent. A body starts with the tag consumed and
// emits only the value's decode; emit_hub_and_labels adds the label, the probes and the `continue`.
struct ThreadedLoopHooks {
    std::function<void(const ThreadField&)>
        emit_body;  // rp_do_<n>: singular value / repeated native element
    std::function<void(const ThreadField&)>
        emit_packed_body;  // rp_do_<n>_p: packed fill (only called if packable)
};

namespace detail {

// One successor probe: compare the next tag's one or two bytes with the successor's and, on a
// match, consume them and jump to its label. A successor declared packed is probed by its Len tag
// and enters its packed label, since its encoder writes one packed run.
inline void emit_one_probe(Printer& p, const ThreadField& s) {
    const std::string n = std::to_string(s.number);
    const bool packed = s.repeated && s.packable && s.packed;
    const std::string wire = packed ? "Len" : s.thread_wire;
    const std::string label = packed ? n + "_p" : n;
    if (s.number <= kMaxOneByteTagField) {
        p.print(
            "if (rp_c < rp_cend && *rp_c == ::rapidproto::raw_tag($n$,"
            " ::rapidproto::WireType::$w$)) { ++rp_c; goto rp_do_$l$; }\n",
            {{"n", n}, {"w", wire}, {"l", label}});
    } else {
        const int v = (s.number << kTagFieldShift) | wire_enum_num(wire);
        p.print(
            "if (rp_cend - rp_c > 1 && rp_c[0] == $b0$ && rp_c[1] == $b1$)"
            " { rp_c += 2; goto rp_do_$l$; }\n",
            {{"l", label},
             {"b0", std::to_string((v & kVarintPayload) | kVarintContinue)},
             {"b1", std::to_string(v >> kVarintShift)}});
    }
}

// The successor probes that end the label of `threaded[pos]`: the next two entries after `pos`,
// `threaded` being sorted by field number. They are alternatives tested against the same next
// tag, so a field that's absent costs one compare, and if both miss `continue` goes to the hub.
// The field's own oneof siblings are skipped (ThreadField::oneof). The members of a following
// oneof are probed like any field, so one oneof can take both probes though at most one member
// can hit. A field that isn't threaded isn't in `threaded`; the probes step over it as over an
// absent field, which lowers the hit rate on input that has it but never decodes wrongly.
inline void emit_thread_probes(Printer& p, const std::vector<ThreadField>& threaded,
                               std::size_t pos) {
    const OneofNode* const own = threaded[pos].oneof;
    int budget = 2;
    for (std::size_t j = pos + 1; j < threaded.size() && budget > 0; ++j) {
        const ThreadField& s = threaded[j];
        if (own != nullptr && s.oneof == own) {
            continue;  // own sibling: cannot follow
        }
        emit_one_probe(p, s);
        --budget;
    }
}

}  // namespace detail

// Emit the hub and the tag-consumed labels for `threaded`, which may come in any order. They are
// sorted by field number here, the order a conformant encoder writes; declaration order can differ
// (fields declared out of order, oneof members interleaved with plain fields). Emits, at the
// current indent:
//   * `if (rp_c >= rp_cend) { <on_end> }`, the caller's end action (arena: "break;");
//   * the hub `switch (*rp_c)`: each 1-byte-tag threaded field -> `case raw_tag(n,W): ++rp_c; goto
//     rp_do_n;` (a repeated packable field also gets a Len case -> rp_do_n_p); `default: break;`;
//   * `goto rp_field_general;`;
//   * one label per threaded field: singular -> body, probes, continue; repeated -> body, element
//     self-loop, probes, continue; packed (rp_do_n_p) -> packed body, probes, continue;
//   * `rp_field_general:;`.
// Emits nothing when `threaded` is empty. A repeated field must have a 1-byte tag, since the hub
// and its self-loop compare one byte.
inline void emit_hub_and_labels(Printer& p, std::vector<ThreadField> threaded,
                                const ThreadedLoopHooks& hooks, const std::string& on_end) {
    if (threaded.empty()) {
        return;
    }
    std::stable_sort(
        threaded.begin(), threaded.end(),
        [](const ThreadField& a, const ThreadField& b) { return a.number < b.number; });
    // No threaded field has a group wire (is_threadable_singular and both generators' repeated
    // filters exclude groups). The hub and probes match raw tag bytes, and group decoding relies
    // on SGROUP and EGROUP tags reaching the general path, whose group arms read rp_tag.
    for ([[maybe_unused]] const ThreadField& tf : threaded) {
        assert(tf.thread_wire != "SGroup" && tf.thread_wire != "EGroup" &&
               "emit_hub_and_labels: group wires must never thread");
    }
    // The hub has cases only for 1-byte tags; a 2-byte tag reaches its label through the general
    // path or a probe. A miss (a longer tag, an unknown field, a wrong wire type, or a non-minimal
    // encoding of a threaded field's tag) goes to the general path.
    p.print("if (rp_c >= rp_cend) { $e$ }\n", {{"e", on_end}});
    p.print("switch (*rp_c) {  // peek the 1-byte tag and jump to its field's label\n");
    p.indent();
    for (const ThreadField& tf : threaded) {
        if (tf.number > kMaxOneByteTagField) {
            continue;  // 2-byte tag: entered via the general path / a 2-byte probe, not the hub
        }
        const std::string n = std::to_string(tf.number);
        p.print(
            "case ::rapidproto::raw_tag($n$, ::rapidproto::WireType::$w$): ++rp_c; goto "
            "rp_do_$n$;\n",
            {{"n", n}, {"w", tf.thread_wire}});
        if (tf.repeated && tf.packable) {
            p.print(
                "case ::rapidproto::raw_tag($n$, ::rapidproto::WireType::Len): ++rp_c; "
                "goto "
                "rp_do_$n$_p;\n",
                {{"n", n}});
        }
    }
    p.print("default: break;\n");
    p.outdent();
    p.print("}\n");
    p.print("goto rp_field_general;\n");
    // One tag-consumed label per threaded field.
    for (std::size_t i = 0; i < threaded.size(); ++i) {
        const ThreadField& tf = threaded[i];
        const std::string n = std::to_string(tf.number);
        if (!tf.repeated) {
            p.print("rp_do_$n$: {\n", {{"n", n}});
            p.indent();
            hooks.emit_body(tf);
            detail::emit_thread_probes(p, threaded, i);
            p.print("continue;\n");
            p.outdent();
            p.print("}\n");
            continue;
        }
        // Repeated: the element label loops on its own element tag (consuming it), then probes the
        // successors. The packed form gets its own tag-consumed label, rp_do_<n>_p.
        p.print("rp_do_$n$: {\n", {{"n", n}});
        p.indent();
        hooks.emit_body(tf);
        p.print(
            "if (rp_c < rp_cend && *rp_c == ::rapidproto::raw_tag($n$, "
            "::rapidproto::WireType::$w$"
            ")) { ++rp_c; goto rp_do_$n$; }  // another element of the same field\n",
            {{"n", n}, {"w", tf.thread_wire}});
        detail::emit_thread_probes(p, threaded, i);
        p.print("continue;\n");
        p.outdent();
        p.print("}\n");
        if (tf.packable) {
            p.print("rp_do_$n$_p: {\n", {{"n", n}});
            p.indent();
            hooks.emit_packed_body(tf);
            detail::emit_thread_probes(p, threaded, i);
            p.print("continue;\n");
            p.outdent();
            p.print("}\n");
        }
    }
    p.print("rp_field_general:;\n");
}

// Emit the general switch's case for one threaded field: a goto into its label when the wire type
// matches, else `break` to the shared skip. read_tag_or_end has already consumed the tag, so the
// label's body serves this path too. The case carries a threaded field's 2-byte tag, which the hub
// never sees, and a non-minimal encoding of a 1-byte tag; a repeated packable field also routes
// its Len tag to rp_do_<n>_p.
inline void emit_threaded_general_case(Printer& p, const ThreadField& tf) {
    const std::string n = std::to_string(tf.number);
    if (tf.repeated && tf.packable) {
        p.print(
            "case $n$: { if (rp_tag.wire_type == ::rapidproto::WireType::$w$)"
            " { goto rp_do_$n$; } if (rp_tag.wire_type == ::rapidproto::WireType::Len)"
            " { goto rp_do_$n$_p; } break; }\n",
            {{"n", n}, {"w", tf.thread_wire}});
    } else {
        p.print(
            "case $n$: { if (rp_tag.wire_type == ::rapidproto::WireType::$w$)"
            " { goto rp_do_$n$; } break; }\n",
            {{"n", n}, {"w", tf.thread_wire}});
    }
}

}  // namespace rapidproto::codegen
