#include "rapidproto/streamgen/generator.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/emit.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/codegen/printer.hpp"
#include "rapidproto/codegen/wire.hpp"
#include "rapidproto/version.hpp"

namespace rapidproto::streamgen {

using codegen::build_cpp_names;
using codegen::cpp_type_name;
using codegen::CppNameTable;
using codegen::Printer;

namespace {

// The catch-all the partially-generic error suggests, as docs/streaming.md writes it: the pack
// takes a map field's key and value too, and `-> void` keeps the body from being instantiated
// against a lone UnknownField.
constexpr std::string_view kCatchAll = "(auto, const auto&...) -> void";

// How one field maps to generated code: the C++ Value delivered to the callback, the wire type its
// arm matches, and the expression turning the raw value-threaded read (a fresh local) into the
// Value (decode_pre + read-local + decode_post).
struct FieldGen {
    std::string value_type;
    std::string_view wire_type;  // WireType enumerator
    std::string decode_pre;      // wraps the raw read value -> Value
    std::string decode_post;
};

std::optional<FieldGen> scalar_gen(std::string_view type) {
    // The wire type, read and conversion are the shared facts (codegen/wire.hpp). The Value type is
    // streamgen's: the shared numeric mapping, or for string and bytes a std::string_view that
    // borrows from the input. nullopt for a non-scalar.
    const codegen::ScalarWire* w = codegen::find_scalar_wire(type);
    if (w == nullptr) {
        return std::nullopt;
    }
    const bool is_str = type == "string" || type == "bytes";
    std::string value_type =
        is_str ? "std::string_view" : std::string(codegen::cpp_numeric_type(type));
    return FieldGen{std::move(value_type), w->wire, std::string(w->pre), std::string(w->post)};
}

// How to decode one scalar / enum / message / group field (the Value the callback receives).
FieldGen field_gen(const CppNameTable& symbols, const FieldNode& field) {
    if (std::optional<FieldGen> scalar = scalar_gen(field.type_name)) {
        return *scalar;
    }
    const std::string cpp = cpp_type_name(symbols, field.resolved_type_fqn);
    if (field.is_enum_type) {
        return {cpp, "Varint", "static_cast<" + cpp + ">(::rapidproto::varint_to_int32(", "))"};
    }
    if (field.message_encoding == MessageEncoding::Delimited) {
        // Delimited encoding (a proto2 `group` or an editions DELIMITED message field): the Value
        // is the sub-message's decoder over the body between SGROUP and EGROUP. `is_group` only
        // marks the synthesized nested message; `message_encoding` decides the wire form.
        return {cpp, "SGroup", cpp + "{", "}"};
    }
    // Message-typed: the Value is the sub-message's decoder, constructed over the Len payload.
    return {cpp, "Len", cpp + "{", "}"};
}

// How to decode a map field's value (scalar, enum or message); analyze() rejects non-scalar keys.
FieldGen map_value_gen(const CppNameTable& symbols, const MapFieldNode& map) {
    if (std::optional<FieldGen> scalar = scalar_gen(map.value_type)) {
        return *scalar;
    }
    const std::string cpp = cpp_type_name(symbols, map.resolved_value_type_fqn);
    if (map.value_is_enum) {
        return {cpp, "Varint", "static_cast<" + cpp + ">(::rapidproto::varint_to_int32(", "))"};
    }
    return {cpp, "Len", cpp + "{", "}"};  // message value
}

// A scalar / enum / message / group field (singular or repeated). Maps live in map_fields and are
// handled separately. [[maybe_unused]] because its only caller is an assert(), which compiles out
// under NDEBUG (where it would otherwise be an unused-function error).
[[maybe_unused]] bool is_generatable(const FieldNode& field) {
    return scalar_gen(field.type_name).has_value() || field.is_enum_type || field.is_message_type;
}

// The generatable fields of a message, in wire-dispatch order: declared fields then oneof members
// (oneof members are plain fields). Map fields are handled separately.
std::vector<std::pair<const FieldNode*, FieldGen>> collect_fields(const CppNameTable& symbols,
                                                                  const MessageNode& message) {
    std::vector<std::pair<const FieldNode*, FieldGen>> fields;
    const auto collect = [&](const FieldNode& field) {
        // After analyze() every field is a scalar, enum or message. A field that is none would get
        // a message's code with an undeclared type name; the assert flags a new field kind here.
        assert(is_generatable(field) && "streamgen: a resolved field must be scalar/enum/message");
        fields.emplace_back(&field, field_gen(symbols, field));
    };
    for (const auto& field : message.fields) {
        collect(field);
    }
    for (const auto& oneof : message.oneofs) {
        for (const auto& field : oneof.fields) {
            collect(field);
        }
    }
    return fields;
}

// Value-threaded read emitters, defined below with the field arms; the map arm uses them. Each
// passes the cursor by value through the rapidproto::wire:: free functions (runtime.hpp), which
// keeps it in registers across the decode loop.
std::string emit_vt_read(Printer& printer, const FieldGen& gen, const std::string& cur,
                         const std::string& end, const std::string& beg);
void emit_vt_read_into(Printer& printer, const FieldGen& gen, const std::string& target,
                       const std::string& cur, const std::string& end, const std::string& beg);
void emit_vt_len_read(Printer& printer, const std::string& view);

void emit_map_tag(Printer& printer, const CppNameTable& symbols, const MapFieldNode& map) {
    const std::optional<FieldGen> key_gen = scalar_gen(map.key_type);
    if (!key_gen) {
        return;  // unreachable: analyze() rejects a non-scalar map key before codegen. Guard rather
                 // than deref a disengaged optional, so a logic error degrades to a no-op, not UB.
    }
    const FieldGen& key = *key_gen;
    const FieldGen value = map_value_gen(symbols, map);
    printer.print(
        "struct $f$ { using Key = $kt$; using Value = $vt$; static constexpr std::uint32_t"
        " kNumber = $n$; static constexpr std::string_view kName = \"$real$\"; };\n",
        {{"f", symbols.local.at(&map)},
         {"kt", key.value_type},
         {"vt", value.value_type},
         {"n", std::to_string(map.number)},
         {"real", map.name}});
}

// A map field decodes as repeated `{ key=1, value=2 }` Len entries; the callback fires once per
// entry as (Tag, Key, Value). An absent key or value takes its zero value.
void emit_map_arm(Printer& printer, const CppNameTable& symbols, const MapFieldNode& map,
                  const std::string& owner) {
    const std::string fname = symbols.local.at(&map);
    const std::optional<FieldGen> key_gen = scalar_gen(map.key_type);
    if (!key_gen) {
        return;  // unreachable, as in emit_map_tag
    }
    const FieldGen& key = *key_gen;
    const FieldGen value = map_value_gen(symbols, map);
    // A message-typed map value is a decoder constructed over a ByteView; default it to an empty
    // one, so an entry without a value field yields a valid, empty sub-message.
    const std::string value_default = map.value_is_message ? "::rapidproto::ByteView{}" : "";

    printer.print("case $f$::kNumber:\n", {{"f", fname}});
    printer.indent();
    const std::string tag = owner + "::" + fname;
    codegen::emit_dispatch_guards(
        printer, "rp_Callbacks", fname + ", " + fname + "::Key, " + fname + "::Value",
        "map field '" + tag + "'", tag, tag + "::Key, " + tag + "::Value", kCatchAll);
    printer.print(
        "if constexpr ((false || ... ||"
        " ::rapidproto::handles_one<rp_Callbacks, $f$, $f$::Key, $f$::Value>)) {\n",
        {{"f", fname}});
    printer.indent();
    printer.print("if (rp_tag.wire_type == ::rapidproto::WireType::Len) {\n");
    printer.indent();
    emit_vt_len_read(printer, "rp_entry");  // the entry payload, read from the main cursor rp_c
    printer.print("$f$::Key rp_key{};\n", {{"f", fname}});
    printer.print("$f$::Value rp_value{$d$};\n", {{"f", fname}, {"d", value_default}});
    // Value-threaded entry loop: a byte cursor over the entry payload, kept in registers. Offsets
    // are relative to the entry payload; rp_we is decode()'s shared wire-error slot. The offset
    // base is byte_ptr(rp_entry), rp_ec's initial value, recomputed on the cold fail paths rather
    // than kept live across the loop (it's a free reinterpret_cast of rp_entry).
    printer.print("const std::uint8_t* rp_ec = ::rapidproto::wire::byte_ptr(rp_entry);\n");
    printer.print("const std::uint8_t* const rp_ee = rp_ec + rp_entry.size();\n");
    const std::string ebeg = "::rapidproto::wire::byte_ptr(rp_entry)";
    printer.print("::rapidproto::Tag rp_et{};\n");
    printer.print("for (;;) {\n");
    printer.indent();
    printer.print("::rapidproto::wire::TagState rp_es = ::rapidproto::wire::TagState::End;\n");
    printer.print(
        "const std::uint8_t* const rp_etp ="  // entry-loop tag ptr (distinct from the outer rp_tp)
        " ::rapidproto::wire::read_tag_or_end(rp_ec, rp_ee, &rp_et, &rp_we, &rp_es);\n");
    printer.print("if (rp_es == ::rapidproto::wire::TagState::End) { break; }\n");
    printer.print(
        "if (rp_es == ::rapidproto::wire::TagState::Error) { return "
        "::rapidproto::DecodeStatus{rp_we,"
        " false, static_cast<std::size_t>(rp_ec - " +
        ebeg + ")}; }\n");
    printer.print("rp_ec = rp_etp;\n");
    printer.print(
        "if (rp_et.field_number == 1 && rp_et.wire_type == ::rapidproto::WireType::$kw$) {\n",
        {{"kw", key.wire_type}});
    printer.indent();
    emit_vt_read_into(printer, key, "rp_key", "rp_ec", "rp_ee", ebeg);
    printer.outdent();
    printer.print(
        "} else if (rp_et.field_number == 2 &&"
        " rp_et.wire_type == ::rapidproto::WireType::$vw$) {\n",
        {{"vw", value.wire_type}});
    printer.indent();
    emit_vt_read_into(printer, value, "rp_value", "rp_ec", "rp_ee", ebeg);
    printer.outdent();
    printer.print("} else {\n");
    printer.indent();
    printer.print("std::size_t rp_efo = 0;\n");
    printer.print(
        "const std::uint8_t* const rp_esp ="
        " ::rapidproto::wire::skip_value(rp_ec, rp_ee, " +
        ebeg + ", rp_et, 0, &rp_we, &rp_efo);\n");
    printer.print(
        "if (rp_esp == nullptr) { return ::rapidproto::DecodeStatus{rp_we, false, rp_efo}; }\n");
    printer.print("rp_ec = rp_esp;\n");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");  // for (;;) map entry
    printer.print(
        "if (const auto rp_status = ::rapidproto::invoke_field(rp_dispatch, $f${}, rp_key, "
        "rp_value);"
        " !rp_status.ok()) {\n",
        {{"f", fname}});
    printer.indent();
    printer.print("return rp_status;\n");
    printer.outdent();
    printer.print("}\n");
    printer.print("continue;\n");  // entry consumed -> continue the field loop
    printer.outdent();
    printer.print("}\n");  // if Len
    printer.outdent();
    printer.print("}\n");       // handles
    printer.print("break;\n");  // not consumed -> shared skip after the switch
    printer.outdent();
}

// The message types `message`'s subtree names, by FQN; each appears in a field tag's
// `using Value = <type>`. Enums are named through the common header, so they impose no order. A
// type nested in a sibling can't be forward-declared outside it, so that sibling must be emitted
// first. A sibling itself needs only its forward declaration, so depends_on orders only on strictly
// nested targets.
void collect_referenced_types(const MessageNode& message, std::unordered_set<std::string>& out) {
    for (const auto& field : message.fields) {
        if (field.is_message_type) {
            out.insert(field.resolved_type_fqn);
        }
    }
    for (const auto& oneof : message.oneofs) {
        for (const auto& field : oneof.fields) {
            if (field.is_message_type) {
                out.insert(field.resolved_type_fqn);
            }
        }
    }
    for (const auto& map : message.map_fields) {
        if (map.value_is_message) {
            out.insert(map.resolved_value_type_fqn);
        }
    }
    for (const auto& nested : message.nested_messages) {
        collect_referenced_types(nested, out);
    }
}

// Sibling messages in emission order: a sibling enclosing a type another one names comes first
// (topo_order_siblings). References to a sibling itself, cycles included, need only its forward
// declaration. When `cycle` is non-null it receives the pair no order can satisfy, two siblings
// that each use a type nested in the other, or nullopt (find_order_violation).
std::vector<const MessageNode*> ordered_siblings(
    const std::vector<MessageNode>& siblings,
    std::optional<std::pair<const MessageNode*, const MessageNode*>>* cycle = nullptr) {
    std::vector<std::unordered_set<std::string>> refs(siblings.size());
    for (std::size_t i = 0; i < siblings.size(); ++i) {
        collect_referenced_types(siblings[i], refs[i]);
    }
    const auto depends_on = [&](std::size_t a, std::size_t b) {  // must B precede A?
        const std::string& root =
            siblings[b].fqn;  // true iff A names a type strictly nested under B
        return std::any_of(refs[a].begin(), refs[a].end(), [&](const std::string& t) {
            return t.size() > root.size() && t.compare(0, root.size(), root) == 0 &&
                   t[root.size()] == '.';
        });
    };
    std::vector<const MessageNode*> order = codegen::topo_order_siblings(siblings, depends_on);
    if (cycle != nullptr) {
        *cycle = codegen::find_order_violation(siblings, order, depends_on);
    }
    return order;
}

// The first pair of sibling messages, at any depth, that each need the other defined first.
std::optional<std::pair<const MessageNode*, const MessageNode*>> sibling_order_cycle(
    const std::vector<MessageNode>& siblings) {
    std::optional<std::pair<const MessageNode*, const MessageNode*>> cycle;
    ordered_siblings(siblings, &cycle);
    for (const MessageNode& message : siblings) {
        if (cycle.has_value()) {
            break;
        }
        cycle = sibling_order_cycle(message.nested_messages);
    }
    return cycle;
}

// Emit the struct shell: constructor, nested enums and messages, field tags, the decode()
// declaration and the byte-view member. decode() is defined out of line (emit_decode_def), so the
// message types its fields name are complete where its body compiles.
void emit_message(Printer& printer, const CppNameTable& symbols, const MessageNode& message) {
    const std::string& type = symbols.local.at(&message);
    printer.print("struct $T$ {\n", {{"T", type}});
    printer.indent();
    printer.print("explicit $T$(::rapidproto::ByteView bytes) noexcept : rp_span(bytes) {}\n",
                  {{"T", type}});
    // The undecoded span this decoder walks. For a sub-message's decoder handed to a callback that
    // is the sub-message's fields (a Len payload, or a group or DELIMITED body without its
    // framing), which the arena decoder's decode() takes as is: stream the outer message, decode
    // chosen sub-messages into an arena, and this header still doesn't depend on the arena
    // runtime. rp_bytes() and rp_span start with `rp_`, which sanitize() escapes in proto names,
    // so no field tag can take their names.
    printer.print("::rapidproto::ByteView rp_bytes() const noexcept { return rp_span; }\n\n");

    // Defined once in the common header's mirror; alias it so both models name one type.
    for (const auto& nested_enum : message.enums) {
        printer.print("using $E$ = $A$;\n\n", {{"E", symbols.local.at(&nested_enum)},
                                               {"A", cpp_type_name(symbols, nested_enum.fqn)}});
    }
    // Forward-declare nested messages first: a field tag's `using Value` and any sibling
    // cross-reference (including a cycle) must name a nested type that may be defined later. Nested
    // types can only be forward-declared here, inside the enclosing struct (top-level messages get
    // file-scope ones).
    for (const auto& nested : message.nested_messages) {
        printer.print("struct $T$;\n", {{"T", symbols.local.at(&nested)}});
    }
    for (const MessageNode* nested : ordered_siblings(message.nested_messages)) {
        emit_message(printer, symbols, *nested);
    }

    const auto fields = collect_fields(symbols, message);
    for (const auto& [field, gen] : fields) {
        printer.print(
            "struct $f$ { using Value = $vt$; static constexpr std::uint32_t kNumber = $n$;"
            " static constexpr std::string_view kName = \"$real$\"; };\n",
            {{"f", symbols.local.at(field)},
             {"vt", gen.value_type},
             {"n", std::to_string(field->number)},
             {"real", field->name}});
    }
    for (const auto& map : message.map_fields) {
        emit_map_tag(printer, symbols, map);
    }
    if (!fields.empty() || !message.map_fields.empty()) {
        printer.print("\n");
    }

    printer.print("template <class... rp_Callbacks>\n");
    printer.print(
        "[[nodiscard]] ::rapidproto::DecodeStatus decode(rp_Callbacks&&... rp_callbacks) const;\n");

    printer.outdent();
    printer.print(" private:\n");
    printer.indent();
    printer.print("::rapidproto::ByteView rp_span;\n");
    printer.outdent();
    printer.print("};\n\n");
}

// Value-threaded read of one field value from the byte cursor `cur` (bounds `end`, offset base
// `beg`), advancing `cur`. Emits the read into a fresh local and returns the expression naming the
// decoded value (decode_pre/post applied); the caller passes it to a callback
// (emit_decode_and_invoke) or assigns it (emit_vt_read_into). On a malformed read the emitted code
// returns the wire-error DecodeStatus: offset cur - beg for a leaf read, which fails at its entry
// cursor, or the deep fail offset for a group. The rp_raw/rp_val/rp_np locals occupy the current
// block, so emit at most one read per scope (each call site is its own switch arm or loop body).
// NOLINTBEGIN(bugprone-easily-swappable-parameters): cur/end/beg, the cursor triple, always passed
// in this order.
std::string emit_vt_read(Printer& printer, const FieldGen& gen, const std::string& cur,
                         const std::string& end, const std::string& beg) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    const std::string fail =
        "if (rp_np == nullptr) { return ::rapidproto::DecodeStatus{rp_we, false,"
        " static_cast<std::size_t>(" +
        cur + " - " + beg + ")}; }\n";
    if (gen.wire_type == "Len") {
        printer.print("::rapidproto::ByteView rp_val;\n");
        printer.print(
            "const std::uint8_t* const rp_np ="
            " ::rapidproto::wire::read_length_delimited($c$, $e$, &rp_val, &rp_we);\n",
            {{"c", cur}, {"e", end}});
        printer.print(fail);
        printer.print("$c$ = rp_np;\n", {{"c", cur}});
        return gen.decode_pre + "rp_val" + gen.decode_post;
    }
    if (gen.wire_type == "SGroup") {
        // Group body up to the matching EGROUP; wire::read_group writes the deep fail offset.
        printer.print("::rapidproto::ByteView rp_val;\n");
        printer.print("std::size_t rp_gfo = 0;\n");
        printer.print(
            "const std::uint8_t* const rp_np = ::rapidproto::wire::read_group($c$, $e$, $b$,"
            " rp_tag.field_number, &rp_val, &rp_we, &rp_gfo);\n",
            {{"c", cur}, {"e", end}, {"b", beg}});
        printer.print(
            "if (rp_np == nullptr) { return ::rapidproto::DecodeStatus{rp_we, false, rp_gfo}; }\n");
        printer.print("$c$ = rp_np;\n", {{"c", cur}});
        return gen.decode_pre + "rp_val" + gen.decode_post;
    }
    // Varint / I32 / I64: a numeric-or-enum read into a raw integer.
    const codegen::WireRead rd = codegen::wire_read(gen.wire_type);
    printer.print("$R$ rp_raw = 0;\n", {{"R", std::string(rd.raw_type)}});
    printer.print(
        "const std::uint8_t* const rp_np = ::rapidproto::wire::$vt$($c$, $e$, &rp_raw, &rp_we);\n",
        {{"vt", std::string(rd.reader)}, {"c", cur}, {"e", end}});
    printer.print(fail);
    printer.print("$c$ = rp_np;\n", {{"c", cur}});
    return gen.decode_pre + "rp_raw" + gen.decode_post;
}

// Value-threaded Len read from the main cursor rp_c into a fresh ByteView `view`, advancing rp_c.
// Used for map entry payloads and packed spans.
void emit_vt_len_read(Printer& printer, const std::string& view) {
    printer.print(
        "::rapidproto::ByteView $v$;\n"
        "{ const std::uint8_t* const rp_np ="
        " ::rapidproto::wire::read_length_delimited(rp_c, rp_cend, &$v$, &rp_we);"
        " if (rp_np == nullptr) { return ::rapidproto::DecodeStatus{rp_we, false,"
        " static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(rp_span))}; } rp_c = rp_np; "
        "}\n",
        {{"v", view}});
}

// Read one value (per gen) into the lvalue `target`, threading the cursor cur/end (offset base
// beg). Used by the map key and value arms; the read's locals live in the caller's arm scope.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): target, then the cursor triple
void emit_vt_read_into(Printer& printer, const FieldGen& gen, const std::string& target,
                       const std::string& cur, const std::string& end, const std::string& beg) {
    const std::string expr = emit_vt_read(printer, gen, cur, end, beg);
    printer.print("$t$ = $x$;\n", {{"t", target}, {"x", expr}});
}

// Emit "decode one value from the cursor cur/end (offset base beg) and invoke the callback,
// propagating errors". The cursor is the main loop's rp_c/rp_cend or a packed sub-span's cursor.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fname + cursor triple, distinct roles
void emit_decode_and_invoke(Printer& printer, const std::string& fname, const FieldGen& gen,
                            const std::string& cur, const std::string& end,
                            const std::string& beg) {
    const std::string expr = emit_vt_read(printer, gen, cur, end, beg);
    printer.print(
        "if (const auto rp_status = ::rapidproto::invoke_field(rp_dispatch, $f${}, $x$);"
        " !rp_status.ok()) {\n",
        {{"f", fname}, {"x", expr}});
    printer.indent();
    printer.print("return rp_status;\n");
    printer.outdent();
    printer.print("}\n");
}

// Emit the body of a packed (Len) arm of a repeated packable field: read the payload into
// `rp_packed`, then decode it element by element, inline, with offsets relative to the span
// (rp_pbeg). The arena decoder's packed-varint kernels aren't used: with a callback per element
// there's no array store to speed up, so a kernel would help only wide values and is slower on
// 1-byte elements such as small enums, the common case.
void emit_packed_body(Printer& printer, const std::string& fname, const FieldGen& gen) {
    emit_vt_len_read(printer, "rp_packed");
    printer.print("const std::uint8_t* rp_pc = ::rapidproto::wire::byte_ptr(rp_packed);\n");
    printer.print("const std::uint8_t* const rp_pbeg = rp_pc;\n");
    printer.print("const std::uint8_t* const rp_pe = rp_pc + rp_packed.size();\n");
    printer.print("while (rp_pc < rp_pe) {\n");
    printer.indent();
    emit_decode_and_invoke(printer, fname, gen, "rp_pc", "rp_pe", "rp_pbeg");
    printer.outdent();
    printer.print("}\n");
}

void emit_arm(Printer& printer, const std::string& fname, const FieldGen& gen, bool repeated,
              const std::string& owner) {
    // Packable element types (numeric scalars and enums) may also arrive packed in one Len payload.
    const bool packable = codegen::is_packable_wire(gen.wire_type);

    printer.print("case $f$::kNumber:\n", {{"f", fname}});
    printer.indent();
    const std::string tag = owner + "::" + fname;
    codegen::emit_dispatch_guards(printer, "rp_Callbacks", fname + ", " + fname + "::Value",
                                  "field '" + tag + "'", tag, tag + "::Value", kCatchAll);
    printer.print(
        "if constexpr ((false || ... ||"
        " ::rapidproto::handles_one<rp_Callbacks, $f$, $f$::Value>)) {\n",
        {{"f", fname}});
    printer.indent();

    // Native wire form: a singular field, or one element of an expanded repeated field. On a match
    // the value is consumed and we `continue` the field loop; otherwise we `break` out of the
    // switch and fall through to the single shared skip after it (see emit_decode_def).
    printer.print("if (rp_tag.wire_type == ::rapidproto::WireType::$wt$) {\n",
                  {{"wt", gen.wire_type}});
    printer.indent();
    emit_decode_and_invoke(printer, fname, gen, "rp_c", "rp_cend",
                           "::rapidproto::wire::byte_ptr(rp_span)");
    printer.print("continue;\n");
    printer.outdent();
    printer.print("}\n");

    if (repeated && packable) {  // packed form: a Len payload of back-to-back elements.
        printer.print("if (rp_tag.wire_type == ::rapidproto::WireType::Len) {\n");
        printer.indent();
        emit_packed_body(printer, fname, gen);
        printer.print("continue;\n");
        printer.outdent();
        printer.print("}\n");
    }

    printer.outdent();
    printer.print("}\n");
    printer.print("break;\n");  // not consumed -> shared skip after the switch
    printer.outdent();
}

// Emit a skip of one value of the wire type `wire`, known at codegen time (a threaded field's
// thread_wire, or Len for a packed payload), from the main cursor rp_c. The shared skip_value site
// dispatches on the runtime tag's wire type; this needs no Tag and emits the one matching reader
// inline, so skipping fields without a callback costs no per-value wire switch. On a malformed
// read the emitted code returns the wire-error DecodeStatus at offset rp_c - begin, the reader's
// own fail cursor. `wire` is Varint, Len, I32 or I64 here, since a threaded field is never a group.
void emit_vt_skip(Printer& printer, std::string_view wire) {
    const std::string fail =
        "if (rp_sp == nullptr) { return ::rapidproto::DecodeStatus{rp_we, false,"
        " static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(rp_span))}; }\n";
    if (wire == "Len") {
        printer.print("::rapidproto::ByteView rp_skipview;\n");
        printer.print(
            "const std::uint8_t* const rp_sp ="
            " ::rapidproto::wire::read_length_delimited(rp_c, rp_cend, &rp_skipview, &rp_we);\n");
    } else {  // Varint / I32 / I64: the shared scalar-reader mapping
        const codegen::WireRead rd = codegen::wire_read(wire);
        printer.print("$R$ rp_skip = 0;\n", {{"R", std::string(rd.raw_type)}});
        printer.print(
            "const std::uint8_t* const rp_sp ="
            " ::rapidproto::wire::$vt$(rp_c, rp_cend, &rp_skip, &rp_we);\n",
            {{"vt", std::string(rd.reader)}});
    }
    printer.print(fail);
    printer.print("rp_c = rp_sp;\n");
}

// Whether a field is threaded, with a tag-consumed rp_do_<n> label. A singular field (oneof
// members included) follows codegen::is_threadable_singular, which the arena and Rust generators
// use too. A repeated field needs a 1-byte tag (number 1..kMaxOneByteTagField), since the hub and
// its self-loop compare one byte, and can't be a group; the others keep their general arm. The
// general switch still routes every threaded field (emit_threaded_general_case), so a
// non-minimally encoded tag decodes.
bool is_threaded_field(const FieldNode& field, const FieldGen& gen) {
    if (!field.is_repeated) {
        return codegen::is_threadable_singular(field);
    }
    return gen.wire_type != "SGroup" && field.number >= 1 &&
           field.number <= codegen::kMaxOneByteTagField;
}

// Out-of-line decode() definition for `message` (whose C++ name, qualified within the namespace, is
// `qualifier`), plus its nested messages. Emitted after all struct shells so every field type is a
// complete type here (handles forward and cyclic message references).
void emit_decode_def(Printer& printer, const CppNameTable& symbols, const MessageNode& message,
                     const std::string& qualifier) {
    const auto fields = collect_fields(symbols, message);
    printer.print("template <class... rp_Callbacks>\n");
    // RP_FLATTEN: force the calls in this function inline. GCC's flatten goes on to any depth (the
    // wire primitives, dispatch, sub-decodes); Clang's takes only the calls written here. Without
    // it, neither compiler inlines enough in a large TU, and decoding is slower.
    printer.print(
        "RP_FLATTEN ::rapidproto::DecodeStatus $Q$::decode(rp_Callbacks&&... rp_callbacks) const "
        "{\n",
        {{"Q", qualifier}});
    printer.indent();
    // Per-callback stray guard: every callback must name one of this message's tags, or be a
    // catch-all or unknown-field handler. It catches a callback pasted from another message's
    // decode(), which no per-field guard sees.
    std::string tags;
    for (const auto& [field, gen] : fields) {
        tags += ", " + symbols.local.at(field);
    }
    for (const auto& map : message.map_fields) {
        tags += ", " + symbols.local.at(&map);
    }
    printer.print(
        "static_assert((true && ... && !::rapidproto::is_stray_callback<rp_Callbacks$tags$>),"
        " \"a handler matches no field of '$Q$'\");\n",
        {{"tags", tags}, {"Q", qualifier}});
    printer.print(
        "[[maybe_unused]] auto rp_dispatch = "
        "::rapidproto::combine(static_cast<rp_Callbacks&&>(rp_callbacks)...);\n");
    // The cursor rp_c goes by value through the rapidproto::wire:: free functions, so it stays in
    // registers. Fail offsets count from byte_ptr(rp_span); every arm shares the error slot rp_we.
    printer.print("const std::uint8_t* rp_c = ::rapidproto::wire::byte_ptr(rp_span);\n");
    printer.print("const std::uint8_t* const rp_cend = rp_c + rp_span.size();\n");
    printer.print("::rapidproto::Tag rp_tag{};\n");
    printer.print("::rapidproto::WireError rp_we = ::rapidproto::WireError::None;\n");
    printer.print("for (;;) {\n");
    printer.indent();
    // Field-order threading, as codegen/emit.hpp describes it. Here a label's body is gated on
    // whether this instantiation has a callback for the field (handles_one): it decodes and
    // invokes, or skips the value. A label is entered without rp_tag set, so it skips an unhandled
    // value itself, by its wire type known at codegen time. `threaded` lists the threaded fields
    // in any order, oneof members with their oneof (ThreadField::oneof); `threaded_gen` maps a
    // number back to the field and its FieldGen for the body hooks.
    std::unordered_map<const FieldNode*, const OneofNode*> oneof_of;  // member -> its oneof
    for (const OneofNode& o : message.oneofs) {
        for (const FieldNode& member : o.fields) {
            oneof_of.emplace(&member, &o);
        }
    }
    std::vector<codegen::ThreadField> threaded;
    std::unordered_map<int, std::pair<const FieldNode*, FieldGen>> threaded_gen;
    for (const auto& [field, gen] : fields) {
        if (!is_threaded_field(*field, gen)) {
            continue;
        }
        const bool packable = field->is_repeated && codegen::is_packable_wire(gen.wire_type);
        const auto oo = oneof_of.find(field);
        threaded.push_back({field->number, field->is_repeated, packable, std::string(gen.wire_type),
                            oo != oneof_of.end() ? oo->second : nullptr,
                            field->repeated_encoding == RepeatedEncoding::Packed});
        threaded_gen.emplace(field->number, std::make_pair(field, gen));
    }
    // Number -> the ThreadField its label is emitted from. The general switch's wire-guarded gotos
    // reuse it, so a case's guard can't disagree with its label's wire.
    std::unordered_map<int, codegen::ThreadField> threaded_by_number;
    for (const codegen::ThreadField& tf : threaded) {
        threaded_by_number.emplace(tf.number, tf);
    }
    // The label bodies; codegen::emit_hub_and_labels writes the rest of the loop.
    codegen::ThreadedLoopHooks hooks;
    hooks.emit_body = [&](const codegen::ThreadField& tf) {
        const auto& [field, gen] = threaded_gen.at(tf.number);
        const std::string fname = symbols.local.at(field);
        // The field's dispatch guards: a threaded field has no general-switch arm, so they're
        // emitted here, once.
        const std::string tag = qualifier + "::" + fname;
        codegen::emit_dispatch_guards(printer, "rp_Callbacks", fname + ", " + fname + "::Value",
                                      "field '" + tag + "'", tag, tag + "::Value", kCatchAll);
        printer.print(
            "if constexpr ((false || ... ||"
            " ::rapidproto::handles_one<rp_Callbacks, $f$, $f$::Value>)) {\n",
            {{"f", fname}});
        printer.indent();
        emit_decode_and_invoke(printer, fname, gen, "rp_c", "rp_cend",
                               "::rapidproto::wire::byte_ptr(rp_span)");
        printer.outdent();
        printer.print("} else {  // no handler for this field, so skip its value\n");
        printer.indent();
        emit_vt_skip(printer, tf.thread_wire);
        printer.outdent();
        printer.print("}\n");
    };
    hooks.emit_packed_body = [&](const codegen::ThreadField& tf) {
        const auto& [field, gen] = threaded_gen.at(tf.number);
        const std::string fname = symbols.local.at(field);
        printer.print(
            "if constexpr ((false || ... ||"
            " ::rapidproto::handles_one<rp_Callbacks, $f$, $f$::Value>)) {\n",
            {{"f", fname}});
        printer.indent();
        emit_packed_body(printer, fname, gen);
        printer.outdent();
        printer.print("} else {  // no handler, so skip the packed payload\n");
        printer.indent();
        emit_vt_skip(printer, "Len");
        printer.outdent();
        printer.print("}\n");
    };
    codegen::emit_hub_and_labels(printer, std::move(threaded), hooks,
                                 "return ::rapidproto::DecodeStatus::success();");
    // General path: tags the hub misses, unknown fields, wrong wire types, groups and maps.
    // One bounds check covers the end test and the tag read (::rapidproto::wire::read_tag_or_end).
    printer.print("::rapidproto::wire::TagState rp_state = ::rapidproto::wire::TagState::End;\n");
    printer.print(
        "const std::uint8_t* const rp_tp ="
        " ::rapidproto::wire::read_tag_or_end(rp_c, rp_cend, &rp_tag, &rp_we, &rp_state);\n");
    printer.print(
        "if (rp_state == ::rapidproto::wire::TagState::End) {"
        " return ::rapidproto::DecodeStatus::success(); }\n");
    printer.print(
        "if (rp_state == ::rapidproto::wire::TagState::Error) { return "
        "::rapidproto::DecodeStatus{rp_we,"
        " false, static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(rp_span))}; }\n");
    printer.print("rp_c = rp_tp;\n");
    printer.print("switch (rp_tag.field_number) {\n");
    printer.indent();
    for (const auto& [field, gen] : fields) {
        // Threaded fields route to their labels (emit_threaded_general_case); others get an arm.
        const auto tt = threaded_by_number.find(field->number);
        if (tt != threaded_by_number.end()) {
            codegen::emit_threaded_general_case(printer, tt->second);
        } else {
            emit_arm(printer, symbols.local.at(field), gen, field->is_repeated, qualifier);
        }
    }
    for (const auto& map : message.map_fields) {
        emit_map_arm(printer, symbols, map, qualifier);
    }
    // `default` = a field number not in the schema. If the caller passed a callback that
    // specifically handles UnknownField, deliver the raw field to it; otherwise (including when
    // only a generic field catch-all is present) fall through to the shared skip below.
    printer.print("default:\n");
    printer.indent();
    printer.print(
        "if constexpr ((false || ... ||"
        " ::rapidproto::specifically_handles_unknown<rp_Callbacks>)) {\n");
    printer.indent();
    printer.print(
        "const std::size_t rp_value_start ="
        " static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(rp_span));\n");
    printer.print("std::size_t rp_ufo = 0;\n");
    printer.print(
        "const std::uint8_t* const rp_usp = ::rapidproto::wire::skip_value(rp_c, rp_cend,"
        " ::rapidproto::wire::byte_ptr(rp_span), rp_tag, 0, &rp_we, &rp_ufo);\n");
    printer.print(
        "if (rp_usp == nullptr) { return ::rapidproto::DecodeStatus{rp_we, false, rp_ufo}; }\n");
    printer.print("rp_c = rp_usp;\n");
    printer.print(
        "if (const auto rp_status = ::rapidproto::invoke_unknown(rp_dispatch,"
        " ::rapidproto::UnknownField{rp_tag.field_number, rp_tag.wire_type,"
        " rp_span.substr(rp_value_start,"
        " static_cast<std::size_t>(rp_c - ::rapidproto::wire::byte_ptr(rp_span)) - "
        "rp_value_start)});"
        " !rp_status.ok()) {\n");
    printer.indent();
    printer.print("return rp_status;\n");
    printer.outdent();
    printer.print("}\n");
    printer.print("continue;\n");
    printer.outdent();
    printer.print("}\n");  // if constexpr handles_unknown
    printer.print("break;\n");
    printer.outdent();
    printer.outdent();
    printer.print("}\n");  // switch
    // A field no case consumed (a known field with no callback or a non-matching wire type, or an
    // unknown field with no unknown-handler) is skipped here, at the one shared skip site.
    printer.print("std::size_t rp_fo = 0;\n");
    printer.print(
        "const std::uint8_t* const rp_sp = ::rapidproto::wire::skip_value(rp_c, rp_cend,"
        " ::rapidproto::wire::byte_ptr(rp_span), rp_tag, 0, &rp_we, &rp_fo);\n");
    printer.print(
        "if (rp_sp == nullptr) { return ::rapidproto::DecodeStatus{rp_we, false, rp_fo}; }\n");
    printer.print("rp_c = rp_sp;\n");
    printer.outdent();
    printer.print("}\n");  // for (;;), left only by a return (End, Error or a field's abort)
    printer.outdent();
    printer.print("}\n\n");

    for (const auto& nested : message.nested_messages) {
        emit_decode_def(printer, symbols, nested, qualifier + "::" + symbols.local.at(&nested));
    }
}

}  // namespace

std::string generate_header(const FileNode& file, const CppNameTable& symbols) {
    Printer printer;
    printer.print("// Generated by rapidprotoc $v$. DO NOT EDIT.\n", {{"v", kVersion}});
    printer.print("// Streaming decoders. Depends on rapidproto/runtime.hpp (Apache-2.0).\n");
    printer.print("#pragma once\n\n");
    printer.print("#include <cstdint>\n");
    printer.print("#include <string_view>\n\n");
    printer.print("#include \"rapidproto/runtime.hpp\"\n");
    // The schema's enums, nested ones included, are in the common header, one C++ type shared with
    // the arena decoder. The IWYU export lets a translation unit that includes only this decoder
    // use them.
    printer.print("#include \"$c$\"  // IWYU pragma: export\n",
                  {{"c", codegen::common_sibling_include(file.filename)}});
    codegen::emit_import_includes(printer, file, ".rp.stream.hpp");
    printer.print("\n");

    const std::string ns = codegen::message_namespace(symbols, file);
    printer.print("namespace $ns$ {\n\n", {{"ns", ns}});

    // Alias each top-level enum into this namespace so `<prefix>::stream::<pkg>::Enum` resolves.
    // A nested enum gets its alias inside its message's struct.
    for (const auto& node : file.enums) {
        printer.print("using $e$;\n", {{"e", cpp_type_name(symbols, node.fqn)}});
    }
    if (!file.enums.empty()) {
        printer.print("\n");
    }
    for (const auto& message : file.messages) {  // forward declarations (cross-references)
        printer.print("struct $T$;\n", {{"T", symbols.local.at(&message)}});
    }
    if (!file.messages.empty()) {
        printer.print("\n");
    }
    for (const MessageNode* message :
         ordered_siblings(file.messages)) {  // shells, in nested-type-reference order
        emit_message(printer, symbols, *message);
    }
    for (const auto& message :
         file.messages) {  // out-of-line decode() definitions (types complete)
        emit_decode_def(printer, symbols, message, symbols.local.at(&message));
    }

    printer.print("}  // namespace $ns$\n", {{"ns", ns}});
    return printer.str();
}

std::string generate_header(const FileNode& file, const std::vector<FileNode>& all_files,
                            const std::string& namespace_prefix) {
    return generate_header(
        file, build_cpp_names(file, all_files, codegen::effective_ns_prefix(namespace_prefix),
                              std::string(codegen::kStreamRoot)));
}

std::string generate_header(const FileNode& file) {
    return generate_header(
        file, build_cpp_names(file, {}, codegen::effective_ns_prefix({}),
                              std::string(codegen::kStreamRoot)));  // single-file table
}

std::optional<std::pair<const MessageNode*, const MessageNode*>> find_order_cycle(
    const FileNode& file) {
    return sibling_order_cycle(file.messages);
}

}  // namespace rapidproto::streamgen
