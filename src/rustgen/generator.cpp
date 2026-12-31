// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The Rust generator's emit functions (see rapidproto/rustgen/generator.hpp).
//
// Docs written into generated code link only within the user's crate, because the user's
// `cargo doc --no-deps` can't reach the runtime's pages and rustdoc prints such a link as its raw
// path. They name runtime items, such as `ErrorKind::InputTooLarge`, in code font.

#include "rapidproto/rustgen/generator.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rapidproto/arenagen/layout.hpp"  // LayoutSet / MessageLayout / MemberPlan / FieldKind
#include "rapidproto/arenagen/modes.hpp"   // FieldMode / FieldModes, the resolved decode profile
#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/emit.hpp"  // holds_enum, is_threadable_singular, tag constants
#include "rapidproto/codegen/printer.hpp"
#include "rapidproto/rustgen/names.hpp"

namespace rapidproto::rustgen {
namespace {

using codegen::Printer;

// Split a dotted proto name ("a.b.c") into its components ("" -> none).
std::vector<std::string> dotted_components(std::string_view name) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t dot = name.find('.', start);
        const std::size_t end = dot == std::string_view::npos ? name.size() : dot;
        if (end > start) {
            out.emplace_back(name.substr(start, end - start));
        }
        if (dot == std::string_view::npos) {
            break;
        }
        start = dot + 1;
    }
    return out;
}

// Pointers to a vector's elements, so one module scope can gather members from several files
// (same-package imports) without copying. A nested scope takes them from one message's children.
template <class T>
std::vector<const T*> addrs(const std::vector<T>& items) {
    std::vector<const T*> out;
    out.reserve(items.size());
    for (const T& item : items) {
        out.push_back(&item);
    }
    return out;
}

// The package tree of a whole generation: the import closure merged into one module tree. Each node
// is a package-path prefix; `files` holds the files whose package is this node's path (several when
// same-package files are imported together), `children` the next path components. A node's
// `emitted` module name is set by its parent, escaped and deduped among siblings, so packages whose
// escapes collide (`self`, `self_`) still get distinct `pub mod`s, and the name table and emission
// use the same module path.
struct PkgTrie {
    std::vector<const FileNode*> files;
    std::map<std::string, PkgTrie> children;  // unescaped component -> child, sorted for stability
    std::string emitted;  // this node's deduped Rust module name (empty at root)
    std::string package;  // this node's dotted package path, for its module doc (empty at root)
};

PkgTrie build_pkg_trie(const std::vector<const FileNode*>& files) {
    PkgTrie root;
    for (const FileNode* file : files) {
        PkgTrie* node = &root;
        std::string package;
        for (const std::string& component : dotted_components(file->package)) {
            package += package.empty() ? component : "." + component;
            node = &node->children[component];
            node->package = package;
        }
        node->files.push_back(file);
    }
    return root;
}

// Assign each child node its Rust module name: the escaped component, deduped among its siblings. A
// sub-package module is a path segment, so it keeps its name; a message submodule or struct that
// collides with it is bumped later (see build_scope's reserved set).
void assign_emitted_names(PkgTrie& node) {
    std::unordered_set<std::string> taken;
    for (auto& [component, child] : node.children) {
        child.emitted = dedup_ident(taken, escape_rust_ident(component));
        assign_emitted_names(child);
    }
}

// The module names of a node's direct sub-packages, as identities like every dedup set. They are
// reserved in the node's scope, so no message submodule, struct, visitor trait, enum newtype or
// Class there takes a sub-package's name.
std::unordered_set<std::string> child_module_names(const PkgTrie& node) {
    std::unordered_set<std::string> names;
    for (const auto& [component, child] : node.children) {
        names.emplace(ident_identity(child.emitted));
    }
    return names;
}

// --- Name table ----------------------------------------------------------------------------------
// Where each message and enum sits in its tree, with every Rust identifier deduped. Each
// generate_* entry point and arena_type_paths builds the table over the whole import closure, and
// both emission and cross-references read it: a definition and every path to it agree. Naming
// depends on neither the tree nor the decode profile, so every build gives the same names.
//
// Dedup is per scope, a package level or a message, each one Rust module. Within a scope these
// share Rust's type namespace and must differ from each other and from the scope's sub-package
// modules:
//   - arena tree: each message's struct, its `<Name>Init` struct, the `pub mod <snake>` holding
//     its nested types, and the oneof enums of the message whose submodule the scope is;
//   - common tree: each enum's newtype and its `<Name>Class`, and the `pub mod <snake>` holding the
//     message's nested enums;
//   - stream tree: each message's stream struct (named like the arena struct), its `<Name>Visitor`
//     trait, and the same `pub mod <snake>`s.
// Every set holds identities, and every derived name is built from one (see dedup_ident).
struct MsgNames {
    std::vector<std::string> module;  // enclosing module segments, from the model root
    std::string type_name;            // the arena struct and stream struct identifier
    std::string visitor_name;         // the stream tree's `<Name>Visitor` trait identifier
    std::string init_name;            // the arena tree's `<Name>Init` struct identifier
    std::string submodule;  // the `pub mod` that holds nested types (snake); shared by all trees
};
struct EnumNames {
    std::vector<std::string> module;
    std::string type_name;   // the newtype identifier
    std::string class_name;  // the `<Name>Class` classify-enum identifier
};
struct NameTable {
    std::string root;  // the module the file is included at: `crate` or `crate::<path>`
    std::string tree;  // the model tree being emitted: `arena` or `stream`
    std::unordered_map<std::string, MsgNames> messages;  // message FQN -> names
    std::unordered_map<std::string, EnumNames> enums;    // enum FQN -> names
    // A oneof's enum name (`Payload`), keyed by its OneofNode since oneofs carry no FQN. The enum
    // lives in the owning message's arena submodule, deduped against that submodule's other items
    // (see build_scope). The keys point into the caller's FileNodes, which must stay alive and in
    // place from build_name_table to the last emit.
    std::unordered_map<const OneofNode*, std::string> oneofs;
};

// Assign deduped names for one scope: the messages and enums declared directly at `module`, plus
// `scope_oneofs`, the oneofs of the message whose submodule the scope is (none at a package level).
// `reserved_modules` holds the scope's sub-package module names. Then recurse into each message's
// own scope. `module` is the enclosing module path, pushed and popped across the recursion.
//
// One module path leads to a message's nested messages in arena and to its enums in common, and a
// module renamed in one tree would break the paths into the others. So a submodule name is deduped
// only against its siblings' and the sub-package modules, which keeps it the same in all three
// trees. A leaf (struct, newtype, Class, visitor) that collides with a module is bumped instead: a
// leaf is never a path component.
void build_scope(const std::vector<const MessageNode*>& msgs,
                 const std::vector<const EnumNode*>& enums,
                 const std::vector<const OneofNode*>& scope_oneofs,
                 const std::unordered_set<std::string>& reserved_modules,
                 std::vector<std::string>& module, NameTable& table) {
    // Submodule names first: the sub-package modules, fixed path segments, are claimed up front,
    // then each message's snake name, deduped among siblings. A message claims a name when some
    // tree emits its `pub mod`: arena when it has nested messages or oneofs, common when it holds
    // an enum (stream needs nested messages, which arena covers). Otherwise `submodule` stays
    // empty. Every tree's leaf dedup starts from this one set, so a leaf is bumped off a module
    // even in a tree without that module; the bumped name is stored and used everywhere.
    std::unordered_set<std::string> submods = reserved_modules;
    std::vector<std::string> submodule(msgs.size());
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        if (!msgs[i]->nested_messages.empty() || !msgs[i]->oneofs.empty() ||
            codegen::holds_enum(*msgs[i])) {
            submodule[i] = dedup_ident(submods, escape_rust_ident(to_snake_case(msgs[i]->name)));
        }
    }
    // Arena items: the module names above, then each struct, then this scope's oneof enums, then
    // each `<Name>Init`, all deduped against each other. The stream tree's visitor traits sit
    // beside the same structs and modules but not the oneof enums. The traits and init structs are
    // deduped after every struct, so on a clash one of them is bumped and a struct, which
    // arena-only users see too, never is.
    {
        std::unordered_set<std::string> taken = submods;
        std::vector<MsgNames> names(msgs.size());
        for (std::size_t i = 0; i < msgs.size(); ++i) {
            names[i].module = module;
            names[i].type_name = dedup_ident(taken, type_ident(msgs[i]->name));
            names[i].submodule = submodule[i];
        }
        std::unordered_set<std::string> stream_taken = taken;
        for (std::size_t i = 0; i < msgs.size(); ++i) {
            names[i].visitor_name = dedup_ident(
                stream_taken, std::string(ident_identity(names[i].type_name)) + "Visitor");
        }
        for (const OneofNode* oneof : scope_oneofs) {
            table.oneofs.emplace(oneof, dedup_ident(taken, pascal_ident(oneof->name)));
        }
        for (std::size_t i = 0; i < msgs.size(); ++i) {
            names[i].init_name =
                dedup_ident(taken, std::string(ident_identity(names[i].type_name)) + "Init");
            table.messages.emplace(msgs[i]->fqn, std::move(names[i]));
        }
    }
    // Common enum names: the same reserved set first, so an enum newtype can't take a submodule's
    // or a sub-package's name, then each newtype and its Class.
    {
        std::unordered_set<std::string> taken = submods;
        for (const EnumNode* node : enums) {
            EnumNames names;
            names.module = module;
            names.type_name = dedup_ident(taken, reserve_rp_prefix(type_ident(node->name)));
            names.class_name =
                dedup_ident(taken, std::string(ident_identity(names.type_name)) + "Class");
            table.enums.emplace(node->fqn, std::move(names));
        }
    }
    // Recurse into each message with a scope of its own (nested messages, enums or oneofs), through
    // its submodule name. Nested scopes have no sub-packages, so they reserve nothing.
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        if (submodule[i].empty()) {
            continue;  // no nested messages, enums or oneofs: nothing to record
        }
        module.push_back(submodule[i]);
        build_scope(addrs(msgs[i]->nested_messages), addrs(msgs[i]->enums), addrs(msgs[i]->oneofs),
                    {}, module, table);
        module.pop_back();
    }
}

// Record one package node's own types (the top-level messages and enums of every file in this
// package, gathered so same-package imports share one scope and dedup against each other), then
// recurse into its sub-packages. `module` is the node's emitted package path.
void build_names_for_node(const PkgTrie& node, std::vector<std::string>& module, NameTable& table) {
    std::vector<const MessageNode*> msgs;
    std::vector<const EnumNode*> enums;
    for (const FileNode* file : node.files) {
        for (const MessageNode& msg : file->messages) {
            msgs.push_back(&msg);
        }
        for (const EnumNode& node_enum : file->enums) {
            enums.push_back(&node_enum);
        }
    }
    // A package level declares no oneofs. Its sub-package module names are reserved, so a message
    // here can't collide with a `pub mod <subpackage>`.
    build_scope(msgs, enums, /*scope_oneofs=*/{}, child_module_names(node), module, table);
    for (const auto& [component, child] : node.children) {
        module.push_back(child.emitted);
        build_names_for_node(child, module, table);
        module.pop_back();
    }
}

// Build the name table over the whole generation (the import closure), so a reference across files
// or packages is written like one inside a file. `root` and `tree` stay empty; the caller sets them
// before computing any path.
NameTable build_name_table(const PkgTrie& root) {
    NameTable table;
    std::vector<std::string> module;
    build_names_for_node(root, module, table);
    return table;
}

// The signature line every generated `Debug` impl opens its `fmt` with.
constexpr std::string_view kDebugFmt =
    "fn fmt(&self, rp_f: &mut ::core::fmt::Formatter<'_>) -> ::core::fmt::Result {\n";

// A proto full name as the docs show it, without the leading dot (`.weather.Station` ->
// `weather.Station`).
std::string proto_name(std::string_view fqn) {
    if (!fqn.empty() && fqn.front() == '.') {
        fqn.remove_prefix(1);
    }
    return std::string(fqn);
}

// Emit the newtype and classify enum for one proto enum:
//
//   #[derive(Clone, Copy, PartialEq, Eq, Hash, Default)]
//   #[repr(transparent)]
//   pub struct Color(pub i32);
//   impl Debug for Color { /* prints self.classify() */ }
//   impl Color {
//       pub const RED: Color = Color(1);
//       ...
//       #[inline] #[must_use] pub fn classify(self) -> ColorClass { match self.0 {
//           1 => ColorClass::Red, .., rp_other => ColorClass::Unknown(rp_other) } }
//   }
//   #[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
//   pub enum ColorClass { Red, .., Unknown(i32) }
//
// The newtype stores the raw `i32`, so it holds any value of an open enum; the Class enum is what a
// user matches on. With `serde`, the newtype also serializes. The newtype and Class names come from
// the name table, deduped within the enum's common scope.
void emit_enum(Printer& printer, const NameTable& table, const EnumNode& node, bool serde) {
    const EnumNames& names = table.enums.at(node.fqn);
    const std::vector<std::string> consts = enum_const_names(node);
    const std::vector<std::string> variants = enum_variant_names(node);

    printer.set("T", names.type_name);
    printer.set("K", names.class_name);
    printer.set("proto", proto_name(node.fqn));
    // The first value declared with each number. An alias shares its number with it, so
    // `classify()` returns the first value's variant and has no arm for the alias.
    std::unordered_map<std::int32_t, std::size_t> first_with;
    for (std::size_t i = 0; i < node.values.size(); ++i) {
        first_with.emplace(node.values[i].number, i);
    }

    printer.print(
        "/// The `$proto$` enum.\n"
        "///\n"
        "/// A field can hold a number the schema does not name, so this wraps any `i32`.\n"
        "/// Each named value is a constant, which also works as a `match` pattern. For an\n"
        "/// exhaustive `match`, use [`classify`](Self::classify).\n");
    // `Default` is `$T$(0)`, what an absent implicit-presence enum field reads as.
    printer.print("#[derive(Clone, Copy, PartialEq, Eq, Hash, Default)]\n");
    // The newtype has the layout of its `i32`.
    printer.print("#[repr(transparent)]\n");
    printer.print("pub struct $T$(pub i32);\n\n");

    // `Debug` prints the Class variant (`Red` for `COLOR_RED`), or `Unknown(7)` for a number the
    // schema does not name.
    printer.print("impl ::core::fmt::Debug for $T$ {\n");
    printer.indent();
    printer.print(kDebugFmt);
    printer.indent();
    printer.print("::core::fmt::Debug::fmt(&self.classify(), rp_f)\n");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n\n");

    if (serde) {
        // An open enum serializes as its raw `i32`, so a value the schema does not name survives.
        printer.print("impl ::rapidproto::serde::Serialize for $T$ {\n");
        printer.indent();
        printer.print(
            "fn serialize<RpS>(&self, rp_ser: RpS) -> ::core::result::Result<RpS::Ok, "
            "RpS::Error>\n");
        printer.print("where\n");
        printer.indent();
        printer.print("RpS: ::rapidproto::serde::Serializer,\n");
        printer.outdent();
        printer.print("{\n");
        printer.indent();
        printer.print("rp_ser.serialize_i32(self.0)\n");
        printer.outdent();
        printer.print("}\n");
        printer.outdent();
        printer.print("}\n\n");
    }

    printer.print("impl $T$ {\n");
    printer.indent();
    for (std::size_t i = 0; i < node.values.size(); ++i) {
        printer.print("pub const $name$: $T$ = $T$($n$);\n",
                      {{"name", consts[i]}, {"n", std::to_string(node.values[i].number)}});
    }
    printer.print("\n");
    printer.print(
        "/// Returns the value as an enum you can `match`.\n"
        "///\n"
        "/// A number the schema does not name is `Unknown`.\n");
    printer.print("#[inline]\n");
    printer.print("#[must_use]\n");
    printer.print("pub fn classify(self) -> $K$ {\n");
    printer.indent();
    printer.print("match self.0 {\n");
    printer.indent();
    for (std::size_t i = 0; i < node.values.size(); ++i) {
        if (first_with.at(node.values[i].number) != i) {
            continue;
        }
        printer.print("$n$ => $K$::$v$,\n",
                      {{"n", std::to_string(node.values[i].number)}, {"v", variants[i]}});
    }
    // An `rp_` binding: a plain `other` would be a pattern naming the newtype of an `enum other`.
    printer.print("rp_other => $K$::Unknown(rp_other),\n");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n\n");

    printer.print("/// The values of the `$proto$` enum, for `match`.\n");
    printer.print("#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]\n");
    printer.print("pub enum $K$ {\n");
    printer.indent();
    // An alias's variant says which one `classify()` returns. The link goes through `self::` and
    // the name without `r#`, which rustdoc would read as a fragment; a bare `true::classify` or
    // `fn::classify` doesn't resolve.
    for (std::size_t i = 0; i < node.values.size(); ++i) {
        const std::size_t first = first_with.at(node.values[i].number);
        if (first != i) {
            printer.print(
                "/// Never returned: [`classify`](self::$L$::classify) returns `$f$` for this "
                "number.\n",
                {{"L", std::string(ident_identity(names.type_name))}, {"f", variants[first]}});
        }
        printer.print("$v$,\n", {{"v", variants[i]}});
    }
    printer.print("/// A number the schema does not name.\n");
    printer.print("Unknown(i32),\n");
    printer.outdent();
    printer.print("}\n");
}

// The Rust type for a proto scalar keyword. `string` and `bytes` are `ProtoStr<'a>` and
// `ProtoBytes<'a>`, values (12 bytes on a 64-bit target) that borrow the input for `'a`; both
// decoders hand them out as they are.
std::string rust_scalar_type(std::string_view t) {
    if (t == "int32" || t == "sint32" || t == "sfixed32") {
        return "i32";
    }
    if (t == "int64" || t == "sint64" || t == "sfixed64") {
        return "i64";
    }
    if (t == "uint32" || t == "fixed32") {
        return "u32";
    }
    if (t == "uint64" || t == "fixed64") {
        return "u64";
    }
    if (t == "bool") {
        return "bool";
    }
    if (t == "float") {
        return "f32";
    }
    if (t == "double") {
        return "f64";
    }
    if (t == "string") {
        return "::rapidproto::ProtoStr<'a>";
    }
    if (t == "bytes") {
        return "::rapidproto::ProtoBytes<'a>";
    }
    return "()";  // defensive: not reached for a resolved scalar field
}

// Every reference to a generated type is an absolute path from the module the file is included at,
// so it reads the same from anywhere in the tree, and no schema name in between can capture it.
//
// The three path helpers below look the target up in the name table with `.at`. Every referenced
// type is in the table, so a miss is a generator bug, such as a table not built over the whole
// import closure; the throw fails the generation instead of emitting a wrong path.

// The path to a module of model tree `tree`.
std::string tree_module_path(const NameTable& table, const std::string& tree,
                             const std::vector<std::string>& module) {
    std::string out = table.root + "::" + tree;
    for (const std::string& seg : module) {
        out += "::";
        out += seg;
    }
    return out;
}

// The path to an enum, which lives in the `common` tree. Enum newtypes carry no lifetime.
std::string common_type_path(const NameTable& table, const std::string& fqn) {
    const EnumNames& loc = table.enums.at(fqn);
    return tree_module_path(table, "common", loc.module) + "::" + loc.type_name;
}

// The path to a message in the tree being emitted, without its lifetime.
std::string message_path(const NameTable& table, const std::string& fqn) {
    const MsgNames& loc = table.messages.at(fqn);
    return tree_module_path(table, table.tree, loc.module) + "::" + loc.type_name;
}

// The path to a oneof's enum, which lives in its message's arena submodule, without its lifetime.
std::string oneof_path(const NameTable& table, const MessageNode& msg, const OneofNode& oneof) {
    const MsgNames& loc = table.messages.at(msg.fqn);
    return tree_module_path(table, "arena", loc.module) + "::" + loc.submodule +
           "::" + table.oneofs.at(&oneof);
}

// The Rust type of a field's singular value as a decoded message stores it, without repeated or
// presence wrapping: scalar -> a Rust primitive, enum -> the common-tree path, string ->
// ProtoStr<'a>, bytes -> ProtoBytes<'a>, message -> the arena-tree path with its lifetime
// (`Inner<'a>`).
std::string field_value_type(const NameTable& table, const FieldNode& field) {
    if (field.is_message_type) {
        return message_path(table, field.resolved_type_fqn) + "<'a>";
    }
    if (field.is_enum_type) {
        return common_type_path(table, field.resolved_type_fqn);
    }
    return rust_scalar_type(field.type_name);
}

// Whether `field` is a `string` or `bytes` scalar (not a message or enum, whose `type_name` is the
// referenced type's name).
bool is_string_or_bytes(const FieldNode& field) {
    return !field.is_message_type && !field.is_enum_type &&
           (field.type_name == "string" || field.type_name == "bytes");
}

// The type a oneof variant carries for `field`: a message as a borrow (`&'a T<'a>`), since a
// oneof's message member always lives in the arena; anything else as its value type (ProtoStr<'a>,
// ProtoBytes<'a>, the enum newtype or a primitive). Oneof members are never repeated or maps.
std::string variant_payload_type(const NameTable& table, const FieldNode& field) {
    if (field.is_message_type) {
        return "&'a " + field_value_type(table, field);
    }
    return field_value_type(table, field);
}

// Does any variant of `oneof` borrow the input, so the enum needs a `<'a>`? Message, string and
// bytes variants borrow; scalar and enum (Copy newtype) variants do not.
bool oneof_borrows(const OneofNode& oneof) {
    return std::any_of(oneof.fields.begin(), oneof.fields.end(), [](const FieldNode& field) {
        return field.is_message_type || is_string_or_bytes(field);
    });
}

// Emit `pub enum <Name>['a] { Variant(T), .. }` for one oneof, in the owning message's arena
// submodule. The enum is closed: a oneof has a fixed member set, and a field off the list is an
// unknown field. It has `<'a>` only when a variant borrows, since an enum can't carry an unused
// lifetime without a phantom variant. It doesn't derive `Copy`: the accessor hands out a borrow
// (`Option<&Payload>`), so nothing needs it, and a derive on the public API can't be taken back.
void emit_oneof_enum(Printer& printer, const NameTable& table, const MessageNode& msg,
                     const OneofNode& oneof) {
    const std::vector<std::string> variants = oneof_variant_names(oneof);
    printer.print("/// The `$o$` oneof of `$m$`.\n",
                  {{"o", oneof.name}, {"m", proto_name(msg.fqn)}});
    printer.print("#[derive(Debug)]\n");
    printer.print("pub enum $n$$lt$ {\n",
                  {{"n", table.oneofs.at(&oneof)}, {"lt", oneof_borrows(oneof) ? "<'a>" : ""}});
    printer.indent();
    for (std::size_t i = 0; i < oneof.fields.size(); ++i) {
        printer.print("/// The `$f$` field.\n", {{"f", oneof.fields[i].name}});
        printer.print("$v$($t$),\n",
                      {{"v", variants[i]}, {"t", variant_payload_type(table, oneof.fields[i])}});
    }
    printer.outdent();
    printer.print("}\n");
}

// Accessor names for a message's regular fields, map fields and oneofs, in that order; each also
// names the member's storage field. A proto name is escaped and `rp_`-reserved (reserve_rp_prefix),
// then deduped with a trailing `_` against the others and the reserved names below. So a field
// named `decode` becomes `decode_`, and fields `self` and `self_` become `self_` and `self__`,
// where duplicate items wouldn't compile. Every other name in the type's method and field
// namespaces (`rp_decode_into`, `rp_default`, `rp_copy`, `rp_presence`, `rp_unknown`) starts with
// `rp_`. The
// reservation alone keeps an accessor off them.
struct AccessorNames {
    std::vector<std::string> fields;
    std::vector<std::string> maps;
    std::vector<std::string> oneofs;
};
AccessorNames message_accessor_names(const MessageNode& msg) {
    std::unordered_set<std::string> taken = {
        "decode",              // the generated decode() method
        "decode_owned",        // the owned-message constructor (impl_decode_owned!, with `alloc`)
        "new",                 // the constructor from the message's `<Name>Init`
        "to_init",             // its inverse
        "has_unknown_fields",  // the unknown-field tracking accessor
        "_marker",             // the PhantomData storage field of a message with no `'a` field
    };
    AccessorNames names;
    const auto assign = [&taken](const std::string& raw) {
        return dedup_ident(taken, reserve_rp_prefix(escape_rust_ident(raw)));
    };
    names.fields.reserve(msg.fields.size());
    for (const FieldNode& field : msg.fields) {
        names.fields.push_back(assign(field.name));
    }
    names.maps.reserve(msg.map_fields.size());
    for (const MapFieldNode& map : msg.map_fields) {
        names.maps.push_back(assign(map.name));
    }
    names.oneofs.reserve(msg.oneofs.size());
    for (const OneofNode& oneof : msg.oneofs) {
        names.oneofs.push_back(assign(oneof.name));
    }
    return names;
}

// A field's or map's mode in the decode profile: `Materialize` when the profile doesn't name it.
arenagen::FieldMode field_mode(const FieldModes& modes, const FieldNode& field) {
    const auto it = modes.fields.find(&field);
    return it == modes.fields.end() ? arenagen::FieldMode::Materialize : it->second;
}
arenagen::FieldMode map_mode(const FieldModes& modes, const MapFieldNode& map) {
    const auto it = modes.maps.find(&map);
    return it == modes.maps.end() ? arenagen::FieldMode::Materialize : it->second;
}

// Whether the message's struct uses `'a` through a field: a string or bytes field borrows the
// input, a message field is a borrowed pointer or an inline `T<'a>`, a repeated field a borrowed
// slice, a `MapView<'a, ..>` always carries it, and a oneof does when a variant borrows. A struct
// without one (only singular numeric, enum and bool fields) gets a `PhantomData<&'a ()>` marker.
bool message_uses_lifetime(const MessageNode& msg, const FieldModes& modes) {
    if (std::any_of(msg.map_fields.begin(), msg.map_fields.end(), [&](const MapFieldNode& map) {
            return map_mode(modes, map) != arenagen::FieldMode::Drop;  // a MapView<'a, ..>
        })) {
        return true;
    }
    if (std::any_of(msg.fields.begin(), msg.fields.end(), [&](const FieldNode& field) {
            // A dropped field has no storage; a raw message field borrows its payload.
            return field_mode(modes, field) != arenagen::FieldMode::Drop &&
                   (field.is_repeated || field.is_message_type || is_string_or_bytes(field));
        })) {
        return true;
    }
    return std::any_of(msg.oneofs.begin(), msg.oneofs.end(), oneof_borrows);
}

// --- Layout plan ---------------------------------------------------------------------------------
// generator.hpp's LayoutSet says which planner decisions the generator reads, and that `layouts`
// must plan every message of `files` under the same decode profile: the emitters read the layout
// of every message and the MemberPlan of every kept field. Besides the MemberPlans read below,
// `noinline_decode` picks the decode function's inline attribute (see emit_decode), and a message
// that some layout stores inline gets an `rp_default` (see stored_inline).

// The planner's layout for `msg`; `.at` throws if `layouts` didn't plan it.
const arenagen::MessageLayout& layout_of(const LayoutSet& layouts, const MessageNode& msg) {
    return layouts.layouts.at(layouts.by_fqn.at(msg.fqn));
}

// The planner's MemberPlan for `field` in `layout`, matched by FieldNode identity, or null for a
// dropped field, which has none.
const arenagen::MemberPlan* member_for(const arenagen::MessageLayout& layout,
                                       const FieldNode& field) {
    for (const arenagen::MemberPlan& m : layout.members) {
        if (m.field == &field) {
            return &m;
        }
    }
    return nullptr;
}

// How a kept field is stored in the Rust struct, derived from its MemberPlan.
enum class RustStore : std::uint8_t {
    Bare,         // no presence bit: Implicit/Required scalar/enum/string/bytes, repeated, raw
    MaskedValue,  // bare value + a mask presence bit (Explicit scalar/enum/string/bytes)
    MaskedBool,   // no struct field; a mask value bit (+ a presence bit iff Explicit)
    InlineMsg,    // bare `T<'a>`, `T::rp_default()` until decoded; a presence bit unless Required
    PointerMsg,   // `Option<&'a T<'a>>`, no bit (null = absent)
};

// Classify a kept field by its MemberPlan. A repeated or raw field comes out Bare, which
// emit_field_accessor reads as plain storage. A map entry's key and value have no plan, so
// field_default_expr passes them with a null `member`, and they come out Bare; a message value
// never gets here.
RustStore rust_store(const arenagen::MemberPlan* member) {
    if (member == nullptr) {
        return RustStore::Bare;
    }
    switch (member->kind) {
        case arenagen::FieldKind::InlineFixedSubMsg:
            return RustStore::InlineMsg;
        case arenagen::FieldKind::PointerSubMsg:
            return RustStore::PointerMsg;
        case arenagen::FieldKind::InlineScalar:
            if (member->is_bool) {
                return RustStore::MaskedBool;
            }
            return member->presence_bit >= 0 ? RustStore::MaskedValue : RustStore::Bare;
        case arenagen::FieldKind::InlineEnum:
        case arenagen::FieldKind::BorrowString:
            return member->presence_bit >= 0 ? RustStore::MaskedValue : RustStore::Bare;
        case arenagen::FieldKind::Repeated:
        case arenagen::FieldKind::Map:
        case arenagen::FieldKind::Raw:
            break;  // Bare: stored on their own paths
    }
    return RustStore::Bare;
}

// Bits the Rust mask word carries: the planner's presence and value bits, without its unknown bit,
// since Rust keeps `rp_unknown: bool` as a field of its own. The planner assigns the unknown bit
// last, so the others occupy [0, unknown_bit) when it exists, else [0, mask_bits). 0 means no mask.
int rust_mask_bits(const arenagen::MessageLayout& layout) {
    return layout.unknown_bit >= 0 ? layout.unknown_bit : layout.mask_bits;
}

// Past this many bits the mask is a `[u64; N]` array; up to it, a single uint word.
constexpr int kMaskWordBits = 64;

// The Rust mask word type for `bits` (> 0): the smallest uint covering them, or a `[u64; N]` array.
std::string mask_word_type(int bits) {
    constexpr int kU8 = 8;
    constexpr int kU16 = 16;
    constexpr int kU32 = 32;
    if (bits <= kU8) {
        return "u8";
    }
    if (bits <= kU16) {
        return "u16";
    }
    if (bits <= kU32) {
        return "u32";
    }
    if (bits <= kMaskWordBits) {
        return "u64";
    }
    return "[u64; " + std::to_string((bits + kMaskWordBits - 1) / kMaskWordBits) + "]";
}

// The all-clear value of a `mask_word_type(bits)`: `0`, or `[0; N]` for an array.
std::string mask_zero(int bits) {
    return bits > kMaskWordBits
               ? "[0; " + std::to_string((bits + kMaskWordBits - 1) / kMaskWordBits) + "]"
               : std::string("0");
}

// The lvalue holding `bit` for a mask of `total` bits: the word itself, or `word[bit/64]` when the
// mask is a `[u64; N]` array (> 64 bits).
std::string mask_word_at(const std::string& base, int bit, int total) {
    return total > kMaskWordBits ? base + "[" + std::to_string(bit / kMaskWordBits) + "]" : base;
}
int mask_bit_pos(int bit, int total) {
    return total > kMaskWordBits ? bit % kMaskWordBits : bit;
}

// The statement that sets `bit` of `rp_presence`, a mask of `total` bits.
std::string mask_set(int bit, int total) {
    return mask_word_at("rp_presence", bit, total) + " |= 1 << " +
           std::to_string(mask_bit_pos(bit, total)) + ";\n";
}

// A bit test over the mask word, `(<base>[word] & (1 << pos)) != 0`, or `== 0` with `set = false`.
std::string mask_test(const std::string& base, int bit, int total, bool set = true) {
    return "(" + mask_word_at(base, bit, total) + " & (1 << " +
           std::to_string(mask_bit_pos(bit, total)) + (set ? ")) != 0" : ")) == 0");
}

// Whether a singular field's decode local holds the plain `&'a [u8]` it read: a `string` or `bytes`
// field. The struct packs it into a `ProtoStr` or `ProtoBytes` only at construction. A decode
// keeps many such locals live at once, and the pointer/length pair stays in registers where a
// packed value is copied through memory.
bool slice_local(const FieldNode& field) {
    return !field.is_repeated && is_string_or_bytes(field);
}

// The struct storage type for a field. A repeated field is a `PackedSlice` of its elements; a
// message behind a pointer is `Option<&'a T<'a>>`; anything else is the bare value type, with
// explicit presence kept in the mask. A `raw` message field keeps its undecoded payload (for a
// group, the group's body) as bytes: `Option<ProtoBytes<'a>>` singular, as small as `ProtoBytes`
// with `None` as the null pointer, and a `PackedSlice` of them repeated. A `[default = ...]` isn't
// applied (docs/semantics.md), so a defaulted field is stored like any other field of its presence.
std::string field_storage_type(const NameTable& table, const FieldNode& field,
                               const FieldModes& modes, const arenagen::MemberPlan* member) {
    const bool raw = field_mode(modes, field) == arenagen::FieldMode::Raw;
    std::string value = raw ? rust_scalar_type("bytes") : field_value_type(table, field);
    if (field.is_repeated) {
        return "::rapidproto::PackedSlice<'a, " + value + ">";
    }
    if (raw) {
        return "::core::option::Option<" + value + ">";
    }
    if (rust_store(member) == RustStore::PointerMsg) {
        return "::core::option::Option<&'a " + value + ">";
    }
    // Everything else is stored bare: Bare, MaskedValue and InlineMsg, the last two with any
    // presence in the mask. A MaskedBool has no struct field, so this is never emitted for it.
    return value;
}

// The accessor's return type, which wraps explicit presence in `Option` where the storage type
// keeps it in the mask: masked scalar, enum or string -> `Option<T>`; inline or pointer message ->
// `Option<&T>`; bool -> `bool` or `Option<bool>`; bare -> the plain value; repeated -> the slice
// its `PackedSlice` holds; raw -> `Option<ProtoBytes<'a>>` singular, a slice of them repeated.
std::string field_accessor_type(const NameTable& table, const FieldNode& field,
                                const FieldModes& modes, const arenagen::MemberPlan* member) {
    if (field_mode(modes, field) == arenagen::FieldMode::Raw) {
        const std::string bytes = rust_scalar_type("bytes");
        return field.is_repeated ? "&'a [" + bytes + "]" : "::core::option::Option<" + bytes + ">";
    }
    if (field.is_repeated) {
        return "&'a [" + field_value_type(table, field) + "]";
    }
    std::string value = field_value_type(table, field);
    switch (rust_store(member)) {
        case RustStore::PointerMsg:
            // A Copy arena borrow, outlives `&self`.
            return "::core::option::Option<&'a " + value + ">";
        case RustStore::InlineMsg:
            // Borrows `&self` (the value lives in the struct).
            return "::core::option::Option<&" + value + ">";
        case RustStore::MaskedValue:
            return "::core::option::Option<" + value + ">";
        case RustStore::MaskedBool:
            return field.presence == FieldPresence::Explicit ? "::core::option::Option<bool>"
                                                             : "bool";
        case RustStore::Bare:
            return value;
    }
    return value;
}

// The initial value of a singular field's decode local, of a map entry's key or non-message value
// local, and of a field in `rp_default()`: `None` for a pointer message, `rp_default()` for an
// inline one, else the zero value, masked fields included, since their presence bit records
// absence. A `[default = ...]` isn't applied. A string, bytes or raw field's decode local is a
// slice or an optional slice instead (see `emit_decode_locals`), a MaskedBool has no local or
// struct field, and a repeated field uses a `DecodeVec`.
std::string field_default_expr(const NameTable& table, const FieldNode& field,
                               const arenagen::MemberPlan* member) {
    switch (rust_store(member)) {
        case RustStore::PointerMsg:
            return "::core::option::Option::None";
        case RustStore::InlineMsg:
            return "<" + field_value_type(table, field) + ">::rp_default()";
        case RustStore::MaskedBool:  // no local emitted; defensive
        case RustStore::Bare:
        case RustStore::MaskedValue:
            break;
    }
    if (field.is_enum_type) {
        return field_value_type(table, field) + "(0)";
    }
    const std::string& t = field.type_name;
    if (t == "string" || t == "bytes") {
        return "::core::default::Default::default()";
    }
    if (t == "bool") {
        return "false";
    }
    if (t == "float" || t == "double") {
        return "0.0";
    }
    return "0";
}

// The `wire::WireType` variant a scalar field's tag must carry.
std::string scalar_wire_variant(const FieldNode& field) {
    const std::string& t = field.type_name;
    if (t == "fixed32" || t == "sfixed32" || t == "float") {
        return "I32";
    }
    if (t == "fixed64" || t == "sfixed64" || t == "double") {
        return "I64";
    }
    if (t == "string" || t == "bytes") {
        return "Len";
    }
    return "Varint";  // int*/uint*/sint*/bool/enum
}

// Whether a field can also arrive packed, as one length-delimited run: a repeated numeric (not a
// message, string or bytes).
bool is_packable_repeated(const FieldNode& field) {
    return field.is_repeated && !field.is_message_type && scalar_wire_variant(field) != "Len";
}

// The low-3-bit wire code of each wire type (its on-wire value, matching `wire::WireType as u8`).
enum WireCode : std::uint8_t {
    kWireVarint = 0,
    kWireI64 = 1,
    kWireLen = 2,
    kWireSGroup = 3,  // start group: every delimited message field, decoded or raw, keys on it
    kWireI32 = 5,
};

// The raw tag key `field << 3 | wire_code` a decode arm matches on, the value the hub dispatches
// on: the tag byte itself for a one-byte tag, else `(field << 3) | wire` rebuilt after a full read.
// `wire` is a `scalar_wire_variant` result, "Len" or "SGroup"; any other string reads as I32. A
// valid field number (up to 2^29 - 1) keeps the key within u32, the loop's dispatch type. The
// schema reader leaves the range to protoc, so a number out of range arrives too, possibly
// negative; the shift is unsigned to stay defined. A negative key or one past u32 fails to
// compile; 0 gives a key that compiles.
std::int64_t raw_tag_value(std::int64_t number, const std::string& wire) {
    std::int64_t code = kWireI32;
    if (wire == "Varint") {
        code = kWireVarint;
    } else if (wire == "I64") {
        code = kWireI64;
    } else if (wire == "Len") {
        code = kWireLen;
    } else if (wire == "SGroup") {
        code = kWireSGroup;
    }
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(number) << 3U) |
                                     static_cast<std::uint64_t>(code));
}

std::string raw_tag_key(std::int64_t number, const std::string& wire) {
    return std::to_string(raw_tag_value(number, wire)) + "u32";
}

// The expression converting the just-read raw wire value (`rp_v`: u64 for Varint, u32 for I32, u64
// for I64; `rp_p`: &[u8] for Len) into the field's Rust value type. A string or `bytes` value skips
// the length check of `new`: both decoders reject an input over `u32::MAX` bytes, so `rp_p` fits.
std::string scalar_convert_expr(const NameTable& table, const FieldNode& field) {
    if (field.is_enum_type) {
        return field_value_type(table, field) + "(rp_v as i32)";
    }
    const std::string& t = field.type_name;
    if (t == "int32" || t == "sfixed32") {
        return "rp_v as i32";
    }
    if (t == "int64" || t == "sfixed64") {
        return "rp_v as i64";
    }
    if (t == "uint32") {
        return "rp_v as u32";
    }
    if (t == "uint64" || t == "fixed32" || t == "fixed64") {
        return "rp_v";
    }
    if (t == "sint32") {
        return "::rapidproto::wire::zigzag32(rp_v as u32)";
    }
    if (t == "sint64") {
        return "::rapidproto::wire::zigzag64(rp_v)";
    }
    if (t == "bool") {
        return "rp_v != 0";
    }
    if (t == "float") {
        return "f32::from_bits(rp_v)";
    }
    if (t == "double") {
        return "f64::from_bits(rp_v)";
    }
    if (t == "string") {
        return "::rapidproto::ProtoStr::new_truncating(rp_p)";
    }
    if (t == "bytes") {
        return "::rapidproto::ProtoBytes::new_truncating(rp_p)";
    }
    return "rp_v";  // defensive
}

// The doc comment of a field's accessor, which says what it returns for an absent field. `ret` is
// the accessor's return type.
std::string field_accessor_doc(const FieldNode& field, bool raw, const std::string& ret) {
    const std::string name = "`" + field.name + "`";
    const bool required = field.presence == FieldPresence::Required;
    if (raw) {
        if (field.is_repeated) {
            return "/// Returns the encoded " + name + " messages, in input order.\n";
        }
        return required
                   ? "/// Returns the encoded " + name +
                         " message, which is required, so the result is `Some` for every decoded "
                         "message.\n"
                   : "/// Returns the encoded " + name + " message, or `None` when it is absent.\n";
    }
    if (field.is_repeated) {
        return "/// Returns the elements of " + name + ", in input order.\n";
    }
    if (field.is_message_type) {
        return required ? "/// Returns the " + name +
                              " message, which is required, so the result is `Some` for every "
                              "decoded message.\n"
                        : "/// Returns the " + name + " message, or `None` when it is absent.\n";
    }
    if (ret.rfind("::core::option::Option<", 0) == 0) {
        return "/// Returns the " + name + " field, or `None` when it is absent.\n";
    }
    if (required) {
        return "/// Returns the " + name +
               " field, which is required, so every decoded message has it.\n";
    }
    std::string absent = "0";
    if (field.type_name == "bool") {
        absent = "`false`";
    } else if (field.type_name == "string" || field.type_name == "bytes") {
        absent = "empty";
    }
    return "/// Returns the " + name + " field, which is " + absent + " when it is absent.\n";
}

// Emit a `pub fn <field>(&self) -> ...` accessor returning field_accessor_type. The body reads the
// bare storage and, for a field with mask bits, tests `rp_presence` at the bits the planner
// assigned, the ones the decode sets. `mask_bits` is the message's Rust mask width.
void emit_field_accessor(Printer& printer, const NameTable& table, const FieldNode& field,
                         const std::string& accessor, const FieldModes& modes,
                         const arenagen::MemberPlan* member, int mask_bits) {
    const std::string ret = field_accessor_type(table, field, modes, member);
    printer.print(
        field_accessor_doc(field, field_mode(modes, field) == arenagen::FieldMode::Raw, ret));
    printer.print("pub fn $a$(&self) -> $t$ {\n", {{"a", accessor}, {"t", ret}});
    printer.indent();
    const RustStore store = rust_store(member);
    const int presence_bit = member->presence_bit;
    const int value_bit = member->value_bit;
    // Only a singular, non-raw Explicit field carries a presence bit (the planner's
    // `needs_presence`), so the bit alone says whether to test it. An Implicit bool (value bit
    // only) or a Required inline message has `presence_bit == -1`, where the test would emit
    // `1 << -1`. Its `pbit` stays empty, and the branches without the bit never read it.
    //
    // An accessor whose value is present iff a bit is set is `(<bit test>).then_some(<value>)`, or
    // the `Some`-then-`None` form below for a string or bytes. The value is a field read or a bit
    // test. Evaluating it eagerly costs nothing.
    const std::string pbit =
        presence_bit >= 0 ? mask_test("self.rp_presence", presence_bit, mask_bits) : "";
    // The stored value as the accessor returns it: a `PackedSlice` hands back its plain slice, for
    // the full `'a`.
    std::string value = "self." + accessor;
    if (field.is_repeated) {
        value += ".as_slice()";
    }
    switch (store) {
        case RustStore::MaskedBool: {
            const std::string vtest = mask_test("self.rp_presence", value_bit, mask_bits);
            if (field.presence == FieldPresence::Explicit) {
                printer.print("($p$).then_some($v$)\n", {{"p", pbit}, {"v", vtest}});
            } else {
                printer.print("$v$\n", {{"v", vtest}});
            }
            break;
        }
        case RustStore::MaskedValue:
            if (is_string_or_bytes(field)) {
                // Rebuilt from its fields, not copied whole. Rust copies the packed cell as raw
                // memory, and the copy loses LLVM's knowledge that the pointer is non-null. `None`
                // is the null pointer, so testing the returned `Option` would load and test it.
                const std::string cell =
                    field.type_name == "string"
                        ? "::rapidproto::ProtoStr::new_truncating(" + value + ".as_bytes())"
                        : "::rapidproto::ProtoBytes::new_truncating(" + value + ".as_slice())";
                // `Some`, then overwritten with `None`, so both paths write the length. An `Option`
                // of a packed cell is an aggregate in a stack slot that a caller's loop reuses on
                // every pass; with `then_some`, `None` would leave the previous pass's length
                // there, and LLVM would keep the length load behind a second test of the bit.
                printer.print(
                    "let mut rp_v = ::core::option::Option::Some($v$);\n"
                    "if $c$ {\n  rp_v = ::core::option::Option::None;\n}\nrp_v\n",
                    {{"v", cell},
                     {"c", mask_test("self.rp_presence", presence_bit, mask_bits, false)}});
            } else {
                printer.print("($p$).then_some($v$)\n", {{"p", pbit}, {"v", value}});
            }
            break;
        case RustStore::InlineMsg:
            if (presence_bit >= 0) {
                printer.print("($p$).then_some(&self.$a$)\n", {{"p", pbit}, {"a", accessor}});
            } else {
                // A Required inlined message has no resting presence bit (validated via
                // MissingRequired), so on a successful decode it is always present.
                printer.print("::core::option::Option::Some(&self.$a$)\n", {{"a", accessor}});
            }
            break;
        case RustStore::PointerMsg:
        case RustStore::Bare:
            printer.print("$v$\n", {{"v", value}});
            break;
    }
    printer.outdent();
    printer.print("}\n");
}

// A map entry's key and value types, `K, V`. Keys are scalar; a message value is stored by value
// (`Inner<'a>`), like a repeated-message element.
std::string map_entry_types(const NameTable& table, const MapFieldNode& map) {
    std::string value;
    if (map.value_is_message) {
        value = message_path(table, map.resolved_value_type_fqn) + "<'a>";
    } else if (map.value_is_enum) {
        value = common_type_path(table, map.resolved_value_type_fqn);
    } else {
        value = rust_scalar_type(map.value_type);
    }
    return rust_scalar_type(map.key_type) + ", " + value;
}

// The struct storage type for one map field, also the accessor's return type: a borrowed
// `MapView<'a, K, V>`.
std::string map_view_type(const NameTable& table, const MapFieldNode& map) {
    return "::rapidproto::MapView<'a, " + map_entry_types(table, map) + ">";
}

// The struct storage type for one oneof: `Option<<Enum>['a]>`, `None` when unset; the accessor
// returns `Option<&..>` instead. The `<'a>` is there only when a variant borrows, as on the enum.
std::string oneof_storage_type(const NameTable& table, const MessageNode& msg,
                               const OneofNode& oneof) {
    return "::core::option::Option<" + oneof_path(table, msg, oneof) +
           (oneof_borrows(oneof) ? "<'a>" : "") + ">";
}

// Emit a `pub fn <map>(&self) -> MapView<'a, K, V>` accessor reading the stored view. `accessor` is
// the pre-deduped name.
void emit_map_accessor(Printer& printer, const NameTable& table, const MapFieldNode& map,
                       const std::string& accessor) {
    printer.print("/// Returns the entries of the `$m$` map.\n", {{"m", map.name}});
    printer.print("pub fn $a$(&self) -> $t$ {\n",
                  {{"a", accessor}, {"t", map_view_type(table, map)}});
    printer.indent();
    printer.print("self.$a$\n", {{"a", accessor}});
    printer.outdent();
    printer.print("}\n");
}

// Emit a `pub fn <oneof>(&self) -> Option<&Payload['a]>` accessor (`None` when unset), borrowing
// the stored enum (`as_ref`), so a match binds the variant payloads by reference. `accessor` is the
// pre-deduped method name.
void emit_oneof_accessor(Printer& printer, const NameTable& table, const MessageNode& msg,
                         const OneofNode& oneof, const std::string& accessor) {
    const std::string ret = "::core::option::Option<&" + oneof_path(table, msg, oneof) +
                            (oneof_borrows(oneof) ? "<'a>" : "") + ">";
    printer.print(
        "/// Returns the member of the `$o$` oneof that the input set last, or `None` if the\n"
        "/// input set none of them.\n",
        {{"o", oneof.name}});
    printer.print("pub fn $a$(&self) -> $t$ {\n", {{"a", accessor}, {"t", ret}});
    printer.indent();
    printer.print("self.$a$.as_ref()\n", {{"a", accessor}});
    printer.outdent();
    printer.print("}\n");
}

// The read helpers below take `src`, the slice variable they read from and advance: `rp_rest` in
// the message loop, `rp_ent` in a map entry's loop, or `rp_p` for an element of a packed run.

// Close a `<slice> = match <wire read> {` the caller opened: the advanced slice on success, else an
// early return of the error.
void emit_read_arms(Printer& printer) {
    printer.indent();
    printer.print("::core::result::Result::Ok(r) => r,\n");
    printer.print(
        "::core::result::Result::Err(k) => return "
        "::core::result::Result::Err(::rapidproto::DecodeError::new(k)),\n");
    printer.outdent();
    printer.print("};\n");
}

// How a varint value is read: `Split` (`read_varint`) inlines only the one-byte case and calls out
// of line for the rest, which keeps a decoder that reads every field compact (the arena's);
// `Inline` (`read_varint_inline`) inlines the multibyte decode too, for the streaming decoders,
// where only the selected fields' reads remain.
enum class VarintRead : std::uint8_t { Split, Inline };

// Emit a scalar (Varint/I32/I64) value read from `src` into `rp_v`. After it, `scalar_convert_expr`
// yields the typed value.
void emit_scalar_value_read(Printer& printer, const FieldNode& field, const std::string& src,
                            VarintRead varint = VarintRead::Split) {
    const std::string wire = scalar_wire_variant(field);
    if (wire == "I32") {
        printer.print("let mut rp_v = 0u32;\n");
        printer.print("$s$ = match ::rapidproto::wire::read_fixed32($s$, &mut rp_v) {\n",
                      {{"s", src}});
    } else if (wire == "I64") {
        printer.print("let mut rp_v = 0u64;\n");
        printer.print("$s$ = match ::rapidproto::wire::read_fixed64($s$, &mut rp_v) {\n",
                      {{"s", src}});
    } else {
        printer.print("let mut rp_v = 0u64;\n");
        printer.print("$s$ = match ::rapidproto::wire::$r$($s$, &mut rp_v) {\n",
                      {{"s", src},
                       {"r", varint == VarintRead::Inline ? "read_varint_inline" : "read_varint"}});
    }
    emit_read_arms(printer);
}

// Emit a length-delimited payload read from `src` into `rp_p`.
void emit_len_read(Printer& printer, const std::string& src) {
    printer.print("let mut rp_p: &[u8] = &[];\n");
    printer.print("$s$ = match ::rapidproto::wire::read_length_delimited($s$, &mut rp_p) {\n",
                  {{"s", src}});
    emit_read_arms(printer);
}

// The wire form a message field arrives in: a delimited field (a proto2 group, or editions
// `message_encoding = DELIMITED`) is `SGroup`, its start-group tag scanned to the matching end;
// every other message field is `Len`. It sets both the dispatch key and the payload reader.
std::string message_field_wire(const FieldNode& field) {
    return field.message_encoding == MessageEncoding::Delimited ? "SGroup" : "Len";
}

// Read a message field's payload from `src` into `rp_p`: a length-delimited body, or for a
// delimited field the group body via `read_group` (start tag already consumed, scanned to the
// matching end-group). Either way `rp_p` is the message body to decode.
void emit_msg_payload_read(Printer& printer, const FieldNode& field, const std::string& src) {
    if (field.message_encoding != MessageEncoding::Delimited) {
        emit_len_read(printer, src);
        return;
    }
    printer.print("let mut rp_p: &[u8] = &[];\n");
    printer.print("$s$ = match ::rapidproto::wire::read_group($s$, $n$, &mut rp_p) {\n",
                  {{"s", src}, {"n", std::to_string(field.number)}});
    emit_read_arms(printer);
}

// A `DecodeVec::push`, mapping arena exhaustion to a DecodeError.
void emit_push(Printer& printer, const std::string& acc, const std::string& value) {
    printer.print(
        "$acc$.push($v$).map_err(|_| "
        "::rapidproto::DecodeError::new(::rapidproto::ErrorKind::ArenaExhausted))?;\n",
        {{"acc", acc}, {"v", value}});
}

// A `DecodeVec::reserve`, mapping arena exhaustion to a DecodeError. The fixed-width packed
// fallback calls it once before its read loop to size the array.
void emit_reserve(Printer& printer, const std::string& acc, const std::string& count) {
    printer.print(
        "$acc$.reserve($c$).map_err(|_| "
        "::rapidproto::DecodeError::new(::rapidproto::ErrorKind::ArenaExhausted))?;\n",
        {{"acc", acc}, {"c", count}});
}

// Advance `src` past the current field with `skip_field`, given its raw tag key `key`. The loop's
// `_` catch-all passes `rp_tagkey`: the hub dispatches on the raw key, so an unknown or wrong-wire
// field arrives with only the key, and `skip_field` rebuilds the wire type. It rejects a malformed
// one-byte tag (field 0, or wire type 6 or 7) as InvalidTag, as a full tag read would. A probe that
// skips (a streaming decoder's unselected field, an arena decoder's dropped field) passes its
// field's constant key, and `skip_field` folds to that wire type's skip.
void emit_skip_field_body(Printer& printer, const std::string& src,
                          const std::string& key = "rp_tagkey") {
    printer.print("$s$ = match ::rapidproto::wire::skip_field($s$, $k$) {\n",
                  {{"s", src}, {"k", key}});
    emit_read_arms(printer);
}

// Emit the peek that feeds the hub: read the next tag's raw key into `rp_tagkey` (u32), or `break`
// at the end of `src`. A one-byte tag (high bit clear) is consumed and is the key as is, with no
// Tag built and no validation; a malformed one reaches the `_` arm's `skip_field`, which rejects
// it. A multi-byte tag goes through `read_tag` and is rebuilt as `(field << 3) | wire`. The caller
// then matches `rp_tagkey` against each field's raw key (see `raw_tag_key`). `tag` is the scratch
// Tag local (`rp_tag` or `rp_etag`).
void emit_peek_hub(Printer& printer, const std::string& src, const std::string& tag) {
    printer.print("let rp_b = match $s$.first() {\n", {{"s", src}});
    printer.indent();
    printer.print("::core::option::Option::Some(&rp_b) => rp_b,\n");
    printer.print("::core::option::Option::None => break,\n");
    printer.outdent();
    printer.print("};\n");
    printer.print("let rp_tagkey: u32 = if rp_b < 0x80 {\n");
    printer.indent();
    printer.print("$s$ = &$s$[1..];\n", {{"s", src}});
    printer.print("rp_b as u32\n");  // a lossless widening; `u32::from` needs the prelude's `From`
    printer.outdent();
    printer.print("} else {\n");
    printer.indent();
    printer.print(
        "let mut $t$ = ::rapidproto::wire::Tag { field: 0, wire: "
        "::rapidproto::wire::WireType::Varint };\n",
        {{"t", tag}});
    printer.print("$s$ = match ::rapidproto::wire::read_tag($s$, &mut $t$) {\n",
                  {{"s", src}, {"t", tag}});
    emit_read_arms(printer);
    printer.print("($t$.field << 3) | $t$.wire as u32\n", {{"t", tag}});
    printer.outdent();
    printer.print("};\n");
}

// The conversion a packed varint field passes to `fill_packed_varints`. A field of a scalar type
// passes the runtime's `wire::varint_<type>`, which must agree with `scalar_convert_expr`;
// rust/rapidproto/src/wire.rs says why it's a named function. The runtime can't name an enum's
// type, so an enum field passes the `rp_conv_<number>` that emit_packed_enum_convs declares.
std::string packed_varint_conv(const FieldNode& field) {
    if (field.is_enum_type) {
        return "rp_conv_" + std::to_string(field.number);
    }
    return "::rapidproto::wire::varint_" + field.type_name;
}

// Declare in `rp_decode_into` each repeated enum field's conversion for `fill_packed_varints`,
// except a dropped field's, which has no packed arm. The field's packed arm and, if the field is
// threaded, the prologue's packed probe pass the same function, so they can share one copy of
// `fill_packed_varints`. The element loops call it per value, hence `#[inline(always)]`.
void emit_packed_enum_convs(Printer& printer, const NameTable& table, const MessageNode& msg,
                            const FieldModes& modes) {
    for (const FieldNode& field : msg.fields) {
        if (field.is_enum_type && is_packable_repeated(field) &&
            field_mode(modes, field) != arenagen::FieldMode::Drop) {
            printer.print(
                "#[inline(always)]\nfn rp_conv_$n$(rp_v: u64) -> $t$ {\n",
                {{"n", std::to_string(field.number)}, {"t", field_value_type(table, field)}});
            printer.indent();
            printer.print("$c$\n", {{"c", scalar_convert_expr(table, field)}});
            printer.outdent();
            printer.print("}\n");
        }
    }
}

// Emit the decode of a packed run of a repeated numeric field, without the arm around it; the hub's
// packed arm and the threaded prologue's packed probe share it. Each path sizes the array from the
// span before it fills it.
void emit_packed_body(Printer& printer, const NameTable& table, const FieldNode& field) {
    const std::string acc = "rp_acc_" + std::to_string(field.number);
    const std::string wire = scalar_wire_variant(field);
    emit_len_read(printer, "rp_rest");
    if (wire == "Varint") {
        // `fill_packed_varints` reserves one element per span byte (a varint takes at least one),
        // fills them with the kernels in rust/rapidproto/src/packed_varint.rs, then trims the rest.
        printer.print("$acc$.fill_packed_varints(rp_p, $conv$)?;\n",
                      {{"acc", acc}, {"conv", packed_varint_conv(field)}});
    } else {
        // On a little-endian host a span of whole elements is their native image, copied in one
        // go. Otherwise reserve `span / width` elements and read them one by one, so a truncated
        // last element fails.
        const std::string width = wire == "I32" ? "4" : "8";
        printer.print("if ::core::cfg!(target_endian = \"little\") && rp_p.len() % $w$ == 0 {\n",
                      {{"w", width}});
        printer.indent();
        printer.print(
            "$acc$.extend_from_le_bytes(rp_p).map_err(|_| "
            "::rapidproto::DecodeError::new(::rapidproto::ErrorKind::ArenaExhausted))?;\n",
            {{"acc", acc}});
        printer.outdent();
        printer.print("} else {\n");
        printer.indent();
        emit_reserve(printer, acc, "rp_p.len() / " + width);
        printer.print("while !rp_p.is_empty() {\n");
        printer.indent();
        emit_scalar_value_read(printer, field, "rp_p");
        emit_push(printer, acc, scalar_convert_expr(table, field));
        printer.outdent();
        printer.print("}\n");
        printer.outdent();
        printer.print("}\n");
    }
}

// Emit the packed arm for a repeated numeric field (see emit_packed_body).
void emit_packed_arm(Printer& printer, const NameTable& table, const FieldNode& field) {
    printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, "Len")}});
    printer.indent();
    emit_packed_body(printer, table, field);
    printer.outdent();
    printer.print("}\n");
}

// Decode one element of a repeated field, without the arm around it, and push it onto the
// accumulator: a numeric value, a string or bytes payload, or a sub-message decoded in place into
// the array's next slot. The hub arm and the threaded prologue's self-loop share it, both reading
// `rp_rest`.
void emit_repeated_native_body(Printer& printer, const NameTable& table, const FieldNode& field) {
    const std::string acc = "rp_acc_" + std::to_string(field.number);
    if (field.is_message_type) {
        const std::string path = message_path(table, field.resolved_type_fqn);
        emit_msg_payload_read(printer, field, "rp_rest");
        printer.print(
            "$acc$.emplace(|rp_out| $p$::rp_decode_into(rp_out, rp_p, rp_arena, rp_depth + 1))?;\n",
            {{"acc", acc}, {"p", path}});
        return;
    }
    const std::string wire = scalar_wire_variant(field);
    const std::string conv = scalar_convert_expr(table, field);
    if (wire == "Len") {
        emit_len_read(printer, "rp_rest");
    } else {
        emit_scalar_value_read(printer, field, "rp_rest");
    }
    emit_push(printer, acc, conv);
}

// The decode-body local holding a singular field's value until the construct stores it under the
// field's accessor name. Like every decode-body name but the read arms' `r` and `k`, which no
// schema name can shadow, it starts with `rp_`. No field name can clash with one: not
// `Some`, which as a binding would be the prelude variant's pattern, nor a decode parameter's name.
std::string field_local(const FieldNode& field) {
    return "rp_field_" + std::to_string(field.number);
}

// The decode-body accumulator of a map field's entries.
std::string map_local(const MapFieldNode& map) {
    return "rp_map_" + std::to_string(map.number);
}

// Decode a singular message field, without the arm around it: reject a second occurrence, read the
// payload, decode it in place, and record presence and the required flag. A message the planner
// inlined decodes by value into its local (`decode_value`, no allocation), with presence in a mask
// bit if Explicit; any other goes into an arena slot behind a pointer (`emplace`), present when the
// `Option` is `Some`. The hub arm and the threaded prologue share it, both reading `rp_rest`.
void emit_singular_message_body(Printer& printer, const NameTable& table, const FieldNode& field,
                                bool required, const arenagen::MemberPlan* member, int mask_bits) {
    const std::string local = field_local(field);
    const std::string nstr = std::to_string(field.number);
    const std::string path = message_path(table, field.resolved_type_fqn);
    const bool inlined = rust_store(member) == RustStore::InlineMsg;
    const bool inlined_masked =
        inlined && member->presence_bit >= 0;  // Explicit: mask-bit presence
    // "Already seen", for the duplicate check: an Explicit inline message tests its presence bit, a
    // Required inline one its transient `rp_req_<n>` flag (it has no resting bit), and a pointer
    // message whether its `Option` is `Some`.
    std::string seen;
    if (inlined_masked) {
        seen = mask_test("rp_presence", member->presence_bit, mask_bits);
    } else if (inlined) {
        seen = "rp_req_" + nstr;
    } else {
        seen = local + ".is_some()";
    }
    printer.print("if $s$ {\n", {{"s", seen}});
    printer.indent();
    printer.print(
        "return ::core::result::Result::Err(::rapidproto::DecodeError::new("
        "::rapidproto::ErrorKind::RepeatedSingularMessage).with_field($n$));\n",
        {{"n", nstr}});
    printer.outdent();
    printer.print("}\n");
    emit_msg_payload_read(printer, field, "rp_rest");
    if (inlined) {
        // By value: `decode_value` decodes into a stack slot and moves the message into the local,
        // with no arena allocation.
        printer.print(
            "$l$ = ::rapidproto::decode_value(|rp_out| $p$::rp_decode_into(rp_out, rp_p, rp_arena, "
            "rp_depth + 1))?;\n",
            {{"l", local}, {"p", path}});
        if (inlined_masked) {
            // Explicit: record presence in the mask. Required has no resting bit; `rp_req_<n>`
            // below both rejects a duplicate and drives the MissingRequired check after the loop.
            printer.print(mask_set(member->presence_bit, mask_bits));
        }
    } else {
        // Decode directly into its arena slot (no by-value copy).
        printer.print(
            "$l$ = ::core::option::Option::Some(rp_arena.emplace(|rp_out| "
            "$p$::rp_decode_into(rp_out, rp_p, rp_arena, rp_depth + 1))?);\n",
            {{"l", local}, {"p", path}});
    }
    if (required) {
        printer.print("rp_req_$n$ = true;\n", {{"n", nstr}});
    }
}

// Emit the arm for a singular decoded message field (see emit_singular_message_body).
void emit_singular_message_arm(Printer& printer, const NameTable& table, const FieldNode& field,
                               bool required, const arenagen::MemberPlan* member, int mask_bits) {
    printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, message_field_wire(field))}});
    printer.indent();
    emit_singular_message_body(printer, table, field, required, member, mask_bits);
    printer.outdent();
    printer.print("}\n");
}

// Read a singular scalar, enum, string, bytes or bool value from `src` and store it as the field's
// layout says: a bare value, a value plus presence bit, or a bool held in a value bit (and, if
// Explicit, a presence bit). Then set the `required` seen-flag. `member` and `mask_bits` locate the
// bits. The hub arm and the threaded prologue share it, so they store alike.
void emit_singular_scalar_store(Printer& printer, const NameTable& table, const FieldNode& field,
                                bool required, const arenagen::MemberPlan* member, int mask_bits,
                                const std::string& src) {
    const std::string local = field_local(field);
    // A string/bytes local holds the slice it read (see `slice_local`).
    const std::string conv = slice_local(field) ? "rp_p" : scalar_convert_expr(table, field);
    const auto set_bit = [&](int bit) { return mask_set(bit, mask_bits); };
    const auto clear_bit = [&](int bit) {
        return mask_word_at("rp_presence", bit, mask_bits) + " &= !(1 << " +
               std::to_string(mask_bit_pos(bit, mask_bits)) + ");\n";
    };
    if (scalar_wire_variant(field) == "Len") {
        emit_len_read(printer, src);
    } else {
        emit_scalar_value_read(printer, field, src);
    }
    switch (rust_store(member)) {
        case RustStore::MaskedBool:
            // The bool is a mask bit, not a byte field: set it from the varint, and clear it on
            // false so a later `false` overrides an earlier `true`. Explicit also sets presence.
            printer.print("if rp_v != 0 {\n");
            printer.indent();
            printer.print(set_bit(member->value_bit));
            printer.outdent();
            printer.print("} else {\n");
            printer.indent();
            printer.print(clear_bit(member->value_bit));
            printer.outdent();
            printer.print("}\n");
            if (member->presence_bit >= 0) {
                printer.print(set_bit(member->presence_bit));
            }
            break;
        case RustStore::MaskedValue:
            printer.print("$l$ = $c$;\n", {{"l", local}, {"c", conv}});
            printer.print(set_bit(member->presence_bit));
            break;
        case RustStore::Bare:
        case RustStore::InlineMsg:
        case RustStore::PointerMsg:
            printer.print("$l$ = $c$;\n", {{"l", local}, {"c", conv}});
            break;
    }
    if (required) {
        printer.print("rp_req_$n$ = true;\n", {{"n", std::to_string(field.number)}});
    }
}

// Emit the `match rp_tagkey` arm(s) for one field, keyed by its raw tag `field << 3 | wire`: one
// for a singular value, two for a repeated numeric (unpacked and packed). An arm reads with the
// value-threaded wire functions and stores into the field's local (field_local) or pushes onto its
// accumulator (`rp_acc_<n>`). A singular message decodes in place and fails if seen twice (see
// emit_singular_message_body); a repeated message's element decodes into the array's next slot.
void emit_field_arms(Printer& printer, const NameTable& table, const FieldNode& field,
                     bool required, const FieldModes& modes, const arenagen::MemberPlan* member,
                     int mask_bits) {
    const std::string nstr = std::to_string(field.number);
    const std::string acc = "rp_acc_" + nstr;

    const arenagen::FieldMode mode = field_mode(modes, field);
    if (mode == arenagen::FieldMode::Drop) {
        // A dropped field gets no arm; the loop's `_` catch-all skips it. Its number is in the
        // catch-all's known set, so in an unknown-tracked message it never counts as unknown.
        return;
    }
    if (mode == arenagen::FieldMode::Raw) {
        // A raw message field keeps its payload bytes and doesn't recurse: the length-delimited
        // payload, or a delimited field's group body via `read_group`, dispatched on the SGroup
        // key. Singular rejects a second occurrence like a decoded singular message; repeated
        // pushes each payload.
        printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, message_field_wire(field))}});
        printer.indent();
        if (field.is_repeated) {
            emit_msg_payload_read(printer, field, "rp_rest");
            emit_push(printer, acc, "::rapidproto::ProtoBytes::new_truncating(rp_p)");
        } else {
            const std::string local = field_local(field);
            printer.print("if $l$.is_some() {\n", {{"l", local}});
            printer.indent();
            printer.print(
                "return ::core::result::Result::Err(::rapidproto::DecodeError::new("
                "::rapidproto::ErrorKind::RepeatedSingularMessage).with_field($n$));\n",
                {{"n", nstr}});
            printer.outdent();
            printer.print("}\n");
            emit_msg_payload_read(printer, field, "rp_rest");
            printer.print("$l$ = ::core::option::Option::Some(rp_p);\n", {{"l", local}});
            if (required) {
                printer.print("rp_req_$n$ = true;\n", {{"n", nstr}});
            }
        }
        printer.outdent();
        printer.print("}\n");
        return;
    }

    if (field.is_message_type && !field.is_repeated) {
        emit_singular_message_arm(printer, table, field, required, member, mask_bits);
        return;
    }
    if (field.is_message_type && field.is_repeated) {
        printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, message_field_wire(field))}});
        printer.indent();
        emit_repeated_native_body(printer, table, field);  // one element -> array slot
        printer.outdent();
        printer.print("}\n");
        return;
    }

    const std::string wire = scalar_wire_variant(field);
    if (is_packable_repeated(field)) {
        // Repeated numeric: an unpacked arm (one value per occurrence) and a packed arm (a
        // length-delimited run of values). The input may mix both forms.
        printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, wire)}});
        printer.indent();
        emit_repeated_native_body(printer, table, field);
        printer.outdent();
        printer.print("}\n");
        emit_packed_arm(printer, table, field);
        return;
    }
    if (field.is_repeated) {  // repeated string/bytes (wire == Len, not packable)
        printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, "Len")}});
        printer.indent();
        emit_repeated_native_body(printer, table, field);
        printer.outdent();
        printer.print("}\n");
        return;
    }
    // Singular scalar / enum / string / bytes.
    printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, wire)}});
    printer.indent();
    emit_singular_scalar_store(printer, table, field, required, member, mask_bits, "rp_rest");
    printer.outdent();
    printer.print("}\n");
}

// A map entry is a sub-message with field 1 = key, field 2 = value, and keys are always scalar.
// These synthesize its two `FieldNode`s, so the read, convert and storage-type helpers apply.
FieldNode map_key_field(const MapFieldNode& map) {
    FieldNode f;
    f.name = "key";
    f.type_name = map.key_type;
    f.number = 1;
    f.presence = FieldPresence::Implicit;
    return f;
}
FieldNode map_value_field(const MapFieldNode& map) {
    FieldNode f;
    f.name = "value";
    f.type_name = map.value_type;
    f.number = 2;
    f.presence = FieldPresence::Implicit;
    f.resolved_type_fqn = map.resolved_value_type_fqn;
    f.is_message_type = map.value_is_message;
    f.is_enum_type = map.value_is_enum;
    return f;
}

// Decode one oneof member, without the arm around it; the hub arm and the threaded prologue share
// it, both reading `rp_rest`.
void emit_oneof_body(Printer& printer, const NameTable& table, const FieldNode& field,
                     const std::string& oneof_local, const std::string& enum_path,
                     const std::string& variant) {
    const std::string nstr = std::to_string(field.number);
    if (field.is_message_type) {
        const std::string path = message_path(table, field.resolved_type_fqn);
        printer.print("if ::core::matches!($l$, ::core::option::Option::Some($e$::$v$(_))) {\n",
                      {{"l", oneof_local}, {"e", enum_path}, {"v", variant}});
        printer.indent();
        printer.print(
            "return ::core::result::Result::Err(::rapidproto::DecodeError::new("
            "::rapidproto::ErrorKind::RepeatedSingularMessage).with_field($n$));\n",
            {{"n", nstr}});
        printer.outdent();
        printer.print("}\n");
        emit_msg_payload_read(printer, field, "rp_rest");
        // Decode the oneof's message member directly into its arena slot (no by-value copy).
        printer.print(
            "let rp_ptr = rp_arena.emplace(|rp_out| $p$::rp_decode_into(rp_out, rp_p, rp_arena, "
            "rp_depth "
            "+ 1))?;\n",
            {{"p", path}});
        printer.print("$l$ = ::core::option::Option::Some($e$::$v$(rp_ptr));\n",
                      {{"l", oneof_local}, {"e", enum_path}, {"v", variant}});
        return;
    }
    const std::string wire = scalar_wire_variant(field);
    const std::string conv = scalar_convert_expr(table, field);
    if (wire == "Len") {
        emit_len_read(printer, "rp_rest");
    } else {
        emit_scalar_value_read(printer, field, "rp_rest");
    }
    printer.print("$l$ = ::core::option::Option::Some($e$::$v$($c$));\n",
                  {{"l", oneof_local}, {"e", enum_path}, {"v", variant}, {"c", conv}});
}

// Emit the match arm for one oneof member: read its value and set the oneof's local to
// `Some(<Enum>::<Variant>(value))`. The last member on the wire wins, except that a message member
// seen while the oneof already holds that same member fails with `RepeatedSingularMessage`, since
// protobuf would merge the two (docs/semantics.md). A different member in between replaces it, so a
// later occurrence starts fresh. `enum_path` is the path to the oneof's enum; a message variant
// carries a `&'a T` into the arena.
void emit_oneof_arm(Printer& printer, const NameTable& table, const FieldNode& field,
                    const std::string& oneof_local, const std::string& enum_path,
                    const std::string& variant) {
    const std::string wire =
        field.is_message_type ? message_field_wire(field) : scalar_wire_variant(field);
    printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, wire)}});
    printer.indent();
    emit_oneof_body(printer, table, field, oneof_local, enum_path, variant);
    printer.outdent();
    printer.print("}\n");
}

// Emit the key (field 1) or value (field 2) arm inside a map entry's loop, reading from `rp_ent`
// into `local` (`rp_key` or `rp_val`). A message value decodes by value and fails with
// `RepeatedSingularMessage`, keyed to the map field `map_number`, if it appears twice in one entry;
// a scalar key or value keeps the last occurrence.
void emit_map_component(Printer& printer, const NameTable& table, const FieldNode& field,
                        const std::string& local, std::int32_t map_number) {
    if (field.is_message_type) {  // the value field; held in an `Option` (None = not yet seen)
        const std::string path = message_path(table, field.resolved_type_fqn);
        printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, "Len")}});
        printer.indent();
        printer.print("if $l$.is_some() {\n", {{"l", local}});
        printer.indent();
        printer.print(
            "return ::core::result::Result::Err(::rapidproto::DecodeError::new("
            "::rapidproto::ErrorKind::RepeatedSingularMessage).with_field($m$));\n",
            {{"m", std::to_string(map_number)}});
        printer.outdent();
        printer.print("}\n");
        emit_len_read(printer, "rp_ent");
        // The value message is stored by value in the entry's `Option`; `decode_value` runs the
        // in-place decode and moves the result out, keeping its `unsafe` in the runtime.
        printer.print(
            "$l$ = ::core::option::Option::Some(::rapidproto::decode_value(|rp_out| "
            "$p$::rp_decode_into(rp_out, rp_p, rp_arena, rp_depth + 1))?);\n",
            {{"l", local}, {"p", path}});
        printer.outdent();
        printer.print("}\n");
        return;
    }
    const std::string wire = scalar_wire_variant(field);
    const std::string conv = scalar_convert_expr(table, field);
    printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, wire)}});
    printer.indent();
    if (wire == "Len") {
        emit_len_read(printer, "rp_ent");
    } else {
        emit_scalar_value_read(printer, field, "rp_ent");
    }
    printer.print("$l$ = $c$;\n", {{"l", local}, {"c", conv}});
    printer.outdent();
    printer.print("}\n");
}

// Decode one map entry, without the arm around it: read the length-delimited entry, decode its key
// and value in an inner loop (skipping unknown entry fields), and push `(key, value)` onto the
// map's `DecodeVec`. The hub arm and the threaded prologue's self-loop share it; a call reads one
// entry.
void emit_map_body(Printer& printer, const NameTable& table, const MapFieldNode& map) {
    const FieldNode key = map_key_field(map);
    const FieldNode val = map_value_field(map);
    emit_len_read(printer, "rp_rest");  // the entry payload -> rp_p
    printer.print("let mut rp_key: $t$ = $d$;\n", {{"t", field_value_type(table, key)},
                                                   {"d", field_default_expr(table, key, nullptr)}});
    // A message value is stored without an `Option`, so here it waits in one (`None` until seen)
    // and becomes the empty message if the entry omits field 2.
    if (val.is_message_type) {
        printer.print(
            "let mut rp_val: ::core::option::Option<$t$> = ::core::option::Option::None;\n",
            {{"t", field_value_type(table, val)}});
    } else {
        printer.print(
            "let mut rp_val: $t$ = $d$;\n",
            {{"t", field_value_type(table, val)}, {"d", field_default_expr(table, val, nullptr)}});
    }
    printer.print("let mut rp_ent: &'a [u8] = rp_p;\n");
    printer.print("loop {\n");
    printer.indent();
    emit_peek_hub(printer, "rp_ent", "rp_etag");
    printer.print("match rp_tagkey {\n");
    printer.indent();
    emit_map_component(printer, table, key, "rp_key", map.number);
    emit_map_component(printer, table, val, "rp_val", map.number);
    printer.print("_ => {\n");
    printer.indent();
    emit_skip_field_body(printer, "rp_ent");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");  // match
    printer.outdent();
    printer.print("}\n");  // loop
    if (val.is_message_type) {
        // An entry without field 2 gets the empty message. If the value type has `required` fields,
        // that empty decode fails with MissingRequired; protobuf's encoders always write field 2,
        // so their output never gets here.
        const std::string path = message_path(table, val.resolved_type_fqn);
        printer.print("let rp_val = match rp_val {\n");
        printer.indent();
        printer.print("::core::option::Option::Some(rp_sub) => rp_sub,\n");
        printer.print(
            "::core::option::Option::None => ::rapidproto::decode_value(|rp_out| "
            "$p$::rp_decode_into(rp_out, &[], rp_arena, rp_depth + 1))?,\n",
            {{"p", path}});
        printer.outdent();
        printer.print("};\n");
    }
    emit_push(printer, map_local(map), "(rp_key, rp_val)");
}

// Emit the match arm for one map field (body shared with the threaded prologue's map self-loop).
void emit_map_arm(Printer& printer, const NameTable& table, const MapFieldNode& map) {
    printer.print("$k$ => {\n", {{"k", raw_tag_key(map.number, "Len")}});
    printer.indent();
    emit_map_body(printer, table, map);
    printer.outdent();
    printer.print("}\n");
}

// The decode locals: the presence/bool mask `rp_presence`; a `DecodeVec` per repeated field and
// map; per oneof its enum, `None` until a member is seen; per `required` field a seen-flag;
// `rp_unknown` for unknown-field tracking; and per other singular field a local starting at
// field_default_expr's value, a slice for a string or bytes field, or an `Option<&'a [u8]>` for
// a raw field. A dropped field or map has no local; the decode skips it.
void emit_decode_locals(Printer& printer, const NameTable& table, const MessageNode& msg,
                        const FieldModes& modes, const arenagen::MessageLayout& layout) {
    const int mask_bits = rust_mask_bits(layout);
    if (mask_bits > 0) {
        // The presence/bool mask, built up as fields decode and stored in the construct.
        printer.print("let mut rp_presence: $t$ = $z$;\n",
                      {{"t", mask_word_type(mask_bits)}, {"z", mask_zero(mask_bits)}});
    }
    for (const FieldNode& field : msg.fields) {
        if (field_mode(modes, field) == arenagen::FieldMode::Drop) {
            continue;
        }
        const arenagen::MemberPlan* member = member_for(layout, field);
        if (field.is_repeated) {
            printer.print("let mut rp_acc_$n$ = ::rapidproto::DecodeVec::new(rp_arena);\n",
                          {{"n", std::to_string(field.number)}});
        } else if (rust_store(member) != RustStore::MaskedBool) {
            // A MaskedBool has no local; its value and presence live in the mask. A string or bytes
            // local holds the plain slice (see `slice_local`), and a raw field's local its payload
            // slice, `None` while absent; the construct packs either into its cell.
            std::string type;
            std::string init;
            if (slice_local(field)) {
                type = "&'a [u8]";
                init = "&[]";
            } else if (field_mode(modes, field) == arenagen::FieldMode::Raw) {
                type = "::core::option::Option<&'a [u8]>";
                init = "::core::option::Option::None";
            } else {
                type = field_storage_type(table, field, modes, member);
                init = field_default_expr(table, field, member);
            }
            printer.print("let mut $l$: $t$ = $d$;\n",
                          {{"l", field_local(field)}, {"t", type}, {"d", init}});
        }
        if (field.presence == FieldPresence::Required) {
            printer.print("let mut rp_req_$n$ = false;\n", {{"n", std::to_string(field.number)}});
        }
    }
    if (modes.wants_unknown(&msg)) {
        printer.print("let mut rp_unknown = false;\n");  // set by the unknown-field catch-all
    }
    for (const MapFieldNode& map : msg.map_fields) {
        if (map_mode(modes, map) != arenagen::FieldMode::Drop) {
            printer.print("let mut $l$ = ::rapidproto::DecodeVec::new(rp_arena);\n",
                          {{"l", map_local(map)}});
        }
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        printer.print(
            "let mut rp_oneof_$i$: $t$ = ::core::option::Option::None;\n",
            {{"i", std::to_string(i)}, {"t", oneof_storage_type(table, msg, msg.oneofs[i])}});
    }
}

// The `match rp_tagkey` arms for every regular, map and oneof-member field, keyed by raw tag, then
// a `_` catch-all that skips anything else with `skip_field` (the hub handed it only the raw key).
// A dropped field or map has no arm, so the catch-all skips it like an unknown field. In an
// unknown-tracked message the catch-all first checks the field number (`rp_tagkey >> 3`): a
// declared number, kept or dropped, that arrives with a wrong wire type is skipped and doesn't
// count, and only an undeclared number sets `rp_unknown`.
void emit_decode_arms(Printer& printer, const NameTable& table, const MessageNode& msg,
                      const FieldModes& modes, const arenagen::MessageLayout& layout) {
    const bool wants_unknown = modes.wants_unknown(&msg);
    const int mask_bits = rust_mask_bits(layout);
    // Every declared field number, kept or dropped, map and oneof-member numbers included, as an
    // or-pattern for the catch-all. Collected for every message, used only when tracking unknowns.
    std::string known_numbers;
    const auto note_known = [&](std::int64_t number) {
        if (!known_numbers.empty()) {
            known_numbers += " | ";
        }
        known_numbers += std::to_string(number) + "u32";
    };
    for (const FieldNode& field : msg.fields) {
        emit_field_arms(printer, table, field, field.presence == FieldPresence::Required, modes,
                        member_for(layout, field), mask_bits);
        note_known(field.number);
    }
    for (const MapFieldNode& map : msg.map_fields) {
        if (map_mode(modes, map) != arenagen::FieldMode::Drop) {
            emit_map_arm(printer, table, map);
        }
        note_known(map.number);
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        const OneofNode& oneof = msg.oneofs[i];
        const std::string enum_path = oneof_path(table, msg, oneof);
        const std::vector<std::string> variants = oneof_variant_names(oneof);
        const std::string local = "rp_oneof_" + std::to_string(i);
        for (std::size_t j = 0; j < oneof.fields.size(); ++j) {
            emit_oneof_arm(printer, table, oneof.fields[j], local, enum_path, variants[j]);
            note_known(oneof.fields[j].number);
        }
    }
    printer.print("_ => {\n");
    printer.indent();
    if (wants_unknown) {
        // The `_` arm can't pattern out the field bits of one key, so the cold catch-all routes on
        // `rp_tagkey >> 3`. A message without fields knows no numbers, so every field is unknown;
        // set the flag outright there, since an empty `matches!(.., )` pattern doesn't parse.
        if (known_numbers.empty()) {
            printer.print("rp_unknown = true;\n");
        } else {
            printer.print("if !::core::matches!(rp_tagkey >> 3, $k$) {\n", {{"k", known_numbers}});
            printer.indent();
            printer.print("rp_unknown = true;\n");  // an undeclared field number
            printer.outdent();
            printer.print("}\n");
        }
    }
    emit_skip_field_body(printer, "rp_rest");
    printer.outdent();
    printer.print("}\n");
}

// The `Ok(rp_out.write(Msg { .. }))` that ends a decode, built from the locals. A dropped field or
// map has no storage; unknown-field tracking adds `rp_unknown`, and a message with no field using
// `'a` the `PhantomData` marker. The field list must match emit_message_struct's,
// emit_message_default's, emit_message_copy's and emit_init_new's.
void emit_decode_construct(Printer& printer, const MessageNode& msg, const FieldModes& modes,
                           const AccessorNames& accessors, const arenagen::MessageLayout& layout) {
    // Build the message straight into the caller's slot, so LLVM constructs it in place, and return
    // the `Init` proof `Slot::write` gives (see emit_decode).
    printer.print("::core::result::Result::Ok(rp_out.write($M$ {\n");
    printer.indent();
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        const FieldNode& field = msg.fields[i];
        if (field_mode(modes, field) == arenagen::FieldMode::Drop) {
            continue;
        }
        if (field.is_repeated) {
            printer.print("$a$: ::rapidproto::PackedSlice::new(rp_acc_$n$.into_slice()),\n",
                          {{"a", accessors.fields[i]}, {"n", std::to_string(field.number)}});
        } else if (rust_store(member_for(layout, field)) != RustStore::MaskedBool) {
            // A MaskedBool has no struct field. A string, bytes or raw local is packed into its
            // cell here (see `slice_local`).
            const char* fmt = "$a$: $l$,\n";
            if (slice_local(field)) {
                fmt = field.type_name == "string"
                          ? "$a$: ::rapidproto::ProtoStr::new_truncating($l$),\n"
                          : "$a$: ::rapidproto::ProtoBytes::new_truncating($l$),\n";
            } else if (field_mode(modes, field) == arenagen::FieldMode::Raw) {
                fmt = "$a$: $l$.map(::rapidproto::ProtoBytes::new_truncating),\n";
            }
            printer.print(fmt, {{"a", accessors.fields[i]}, {"l", field_local(field)}});
        }
    }
    if (rust_mask_bits(layout) > 0) {
        printer.print("rp_presence,\n");  // the packed presence/bool mask
    }
    for (std::size_t i = 0; i < msg.map_fields.size(); ++i) {
        if (map_mode(modes, msg.map_fields[i]) != arenagen::FieldMode::Drop) {
            printer.print("$a$: ::rapidproto::MapView::new($l$.into_slice()),\n",
                          {{"a", accessors.maps[i]}, {"l", map_local(msg.map_fields[i])}});
        }
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        printer.print("$l$: rp_oneof_$i$,\n",
                      {{"l", accessors.oneofs[i]}, {"i", std::to_string(i)}});
    }
    if (modes.wants_unknown(&msg)) {
        printer.print("rp_unknown,\n");  // the has_unknown_fields() storage
    }
    if (!message_uses_lifetime(msg, modes)) {
        printer.print("_marker: ::core::marker::PhantomData,\n");
    }
    printer.outdent();
    printer.print("}))\n");
}

// A field the threaded prologue probes, with everything its body emitter needs. The items come from
// a message's regular fields, maps and oneof members (collect_threaded_items), and the prologue
// sorts them by field number. A `Skip` item is a dropped field or map; its probe skips the value.
enum class ThreadKind : std::uint8_t { Scalar, Message, Oneof, Repeated, Map, Skip };
struct ThreadItem {
    int number;
    ThreadKind kind;
    bool packable;     // repeated numeric: also probe its packed run
    std::string wire;  // the native/singular tag's wire variant (what the probe matches)
    const FieldNode* field;
    bool required;
    const arenagen::MemberPlan* member;
    std::string oneof_local, enum_path, variant;  // oneof members only
    const MapFieldNode* map = nullptr;  // non-null for a map, kept (Map) or dropped (Skip)
};

// Whether the Rust prologues (arena and stream) can thread a repeated field, which self-loops on
// its element tag: a one- or two-byte tag (see `emit_threaded_prologue` for why the C++ decoders
// thread less), and not a delimited message. A group element dispatches on the SGroup arm and is
// read by `read_group`, so it can't self-loop as a length-delimited field and goes to the hub.
bool is_threadable_repeated(const FieldNode& field) {
    const bool group =
        field.is_message_type && field.message_encoding == MessageEncoding::Delimited;
    return field.number >= 1 && field.number <= codegen::kMaxTwoByteTagField && !group;
}

// Whether the Rust prologues can thread a map: a series of length-delimited entries, so it
// self-loops like a repeated field, up to a two-byte tag (<= 2047).
bool is_threadable_map(const MapFieldNode& map) {
    return map.number >= 1 && map.number <= codegen::kMaxTwoByteTagField;
}

// Append the threadable maps of `msg` to `items`; a dropped map's probe skips its entries.
void append_map_threaded_items(const MessageNode& msg, const FieldModes& modes,
                               std::vector<ThreadItem>& items) {
    for (const MapFieldNode& map : msg.map_fields) {
        if (!is_threadable_map(map)) {
            continue;
        }
        const ThreadKind kind =
            map_mode(modes, map) == arenagen::FieldMode::Drop ? ThreadKind::Skip : ThreadKind::Map;
        items.push_back(
            {map.number, kind, false, "Len", nullptr, false, nullptr, "", "", "", &map});
    }
}

// Append the threadable oneof members of `msg` to `items` (each oneof member shares the
// field-number space, so they interleave with regular fields once the caller sorts).
void append_oneof_threaded_items(const NameTable& table, const MessageNode& msg,
                                 std::vector<ThreadItem>& items) {
    for (std::size_t oi = 0; oi < msg.oneofs.size(); ++oi) {
        const OneofNode& oneof = msg.oneofs[oi];
        const std::string enum_path = oneof_path(table, msg, oneof);
        const std::vector<std::string> variants = oneof_variant_names(oneof);
        const std::string local = "rp_oneof_" + std::to_string(oi);
        for (std::size_t j = 0; j < oneof.fields.size(); ++j) {
            const FieldNode& mf = oneof.fields[j];
            if (!codegen::is_threadable_singular(mf)) {
                continue;
            }
            const std::string wire = mf.is_message_type ? "Len" : scalar_wire_variant(mf);
            items.push_back({mf.number, ThreadKind::Oneof, false, wire, &mf, false, nullptr, local,
                             enum_path, variants[j]});
        }
    }
}

// Collect the fields, maps and oneof members this message threads (see `emit_threaded_prologue` for
// the scope), unsorted; the caller sorts them by field number.
std::vector<ThreadItem> collect_threaded_items(const NameTable& table, const MessageNode& msg,
                                               const FieldModes& modes,
                                               const arenagen::MessageLayout& layout) {
    std::vector<ThreadItem> items;
    for (const FieldNode& f : msg.fields) {
        const arenagen::FieldMode mode = field_mode(modes, f);
        if (mode == arenagen::FieldMode::Raw) {
            continue;  // a raw field is never threaded (handled by its hub arm)
        }
        // Number out of 1..2047, or a delimited (group) message: not threadable.
        if (f.is_repeated ? !is_threadable_repeated(f) : !codegen::is_threadable_singular(f)) {
            continue;
        }
        const std::string wire = f.is_message_type ? "Len" : scalar_wire_variant(f);
        const bool packable = is_packable_repeated(f);
        if (mode == arenagen::FieldMode::Drop) {
            items.push_back(
                {f.number, ThreadKind::Skip, packable, wire, &f, false, nullptr, "", "", ""});
        } else if (f.is_repeated) {
            items.push_back(
                {f.number, ThreadKind::Repeated, packable, wire, &f, false, nullptr, "", "", ""});
        } else {
            const bool required = f.presence == FieldPresence::Required;
            const ThreadKind kind = f.is_message_type ? ThreadKind::Message : ThreadKind::Scalar;
            items.push_back(
                {f.number, kind, false, wire, &f, required, member_for(layout, f), "", "", ""});
        }
    }
    append_map_threaded_items(msg, modes, items);
    append_oneof_threaded_items(table, msg, items);
    return items;
}

// Open a probe: an `if` or `while` that compares the field's whole constant tag with the next input
// byte or two and, on a match, consumes that tag. `number` must be 1..2047: one tag byte up to 15,
// two for 16..2047 (`b0` = low 7 bits plus continuation, `b1` = the next 7). `wire` is the tag's
// wire variant. The caller emits the body, then `emit_probe_close`.
void emit_probe_open(Printer& printer, int number, const std::string& wire, bool self_loop) {
    const std::int64_t v = raw_tag_value(number, wire);
    const char* kw = self_loop ? "while" : "if";
    if (number <= codegen::kMaxOneByteTagField) {
        printer.print("$kw$ rp_rest.first() == ::core::option::Option::Some(&$t$u8) {\n",
                      {{"kw", kw}, {"t", std::to_string(v)}});
        printer.indent();
        printer.print("rp_rest = &rp_rest[1..];\n");
    } else {
        const std::int64_t b0 = (v & codegen::kVarintPayload) | codegen::kVarintContinue;
        const std::int64_t b1 = v >> codegen::kVarintShift;
        printer.print(
            "$kw$ rp_rest.first_chunk::<2>() == ::core::option::Option::Some(&[$b0$u8, $b1$u8]) "
            "{\n",
            {{"kw", kw}, {"b0", std::to_string(b0)}, {"b1", std::to_string(b1)}});
        printer.indent();
        printer.print("rp_rest = &rp_rest[2..];\n");
    }
}

void emit_probe_close(Printer& printer) {
    printer.outdent();
    printer.print("}\n");
}

// Field-order threading. Before the hub loop, a probe per threadable field, in field-number order,
// compares the next bytes with the field's constant tag. On a match it consumes the tag, decodes
// and stores the value with the body emitter its hub arm uses, and falls through to the next probe.
// Encoders write fields in ascending order, so the common case needs no tag read and no `match`.
// The hub loop decodes whatever the prologue didn't consume, through the same reads and stores, so
// the result doesn't depend on which one decodes a field. Rust has no goto and doesn't guarantee
// the tail calls that could share a body; the prologue is straight-line code that repeats each
// threaded field's body.
//
// It probes the singular fields and oneof members is_threadable_singular admits, and the repeated
// non-group fields and maps numbered up to 2047, which self-loop on their tag (a repeated numeric
// also probes its packed run). A dropped field or map gets a probe that skips the value. That is
// more than the C++ decoders thread, as their hub can jump back into the threaded code. Because
// this prologue can't be re-entered, a field left to the hub would end threading for every later
// field. Groups and raw fields never thread.
void emit_threaded_prologue(Printer& printer, const NameTable& table, const MessageNode& msg,
                            const FieldModes& modes, const arenagen::MessageLayout& layout) {
    const int mask_bits = rust_mask_bits(layout);
    std::vector<ThreadItem> items = collect_threaded_items(table, msg, modes, layout);
    // Probe in ascending field-number order to match the typical ascending wire order.
    std::sort(items.begin(), items.end(),
              [](const ThreadItem& a, const ThreadItem& b) { return a.number < b.number; });
    for (const ThreadItem& it : items) {
        // Repeated fields and maps are a series of same-tag entries, so they self-loop (`while`);
        // singular fields and oneof members occur once (`if`).
        const bool self_loop = it.map != nullptr || it.field->is_repeated;
        emit_probe_open(printer, it.number, it.wire, self_loop);
        switch (it.kind) {
            case ThreadKind::Scalar:
                emit_singular_scalar_store(printer, table, *it.field, it.required, it.member,
                                           mask_bits, "rp_rest");
                break;
            case ThreadKind::Message:
                emit_singular_message_body(printer, table, *it.field, it.required, it.member,
                                           mask_bits);
                break;
            case ThreadKind::Oneof:
                emit_oneof_body(printer, table, *it.field, it.oneof_local, it.enum_path,
                                it.variant);
                break;
            case ThreadKind::Repeated:
                emit_repeated_native_body(printer, table, *it.field);
                break;
            case ThreadKind::Map:
                emit_map_body(printer, table, *it.map);
                break;
            case ThreadKind::Skip:
                emit_skip_field_body(printer, "rp_rest", raw_tag_key(it.number, it.wire));
                break;
        }
        emit_probe_close(printer);
        if (it.packable) {
            // A packed run of the field, probed once; a second run falls to the hub loop.
            emit_probe_open(printer, it.number, "Len", /*self_loop=*/false);
            if (it.kind == ThreadKind::Skip) {
                emit_skip_field_body(printer, "rp_rest", raw_tag_key(it.number, "Len"));
            } else {
                emit_packed_body(printer, table, *it.field);
            }
            emit_probe_close(printer);
        }
    }
}

// Reject an `input` over `u32::MAX` bytes, the most a `ProtoStr`, `ProtoBytes` or `PackedSlice`
// holds. It runs once per root, in the arena `decode` and the stream `new`. Every sub-message and
// value is a part of that input, so they need no check of their own and are built unchecked.
void emit_input_size_check(Printer& printer, const std::string& input) {
    printer.print("if $i$.len() > u32::MAX as usize {\n", {{"i", input}});
    printer.indent();
    printer.print(
        "return ::core::result::Result::Err(::rapidproto::DecodeError::new("
        "::rapidproto::ErrorKind::InputTooLarge));\n");
    printer.outdent();
    printer.print("}\n");
}

// Emit `decode()` and the `rp_decode_into()` worker behind it. `decode` rejects an oversized input
// and decodes the root into an arena slot. `rp_decode_into` checks the depth limit, runs the
// threaded prologue, then the hub loop, which matches each tag's raw key against the field arms; a
// known field with the wrong wire type is skipped like an unknown one. After the loop it checks the
// `required` fields and builds the message in place.
void emit_decode(Printer& printer, const NameTable& table, const MessageNode& msg,
                 const AccessorNames& accessors, const FieldModes& modes,
                 const arenagen::MessageLayout& layout) {
    printer.print(
        "/// Decodes `input` into `arena` and returns the message.\n"
        "///\n"
        "/// Fails if the input is malformed, breaks a decoding rule such as a missing\n"
        "/// `required` field, or needs more memory than `arena` can give. Fails with\n"
        "/// `ErrorKind::InputTooLarge` if `input` is longer than `u32::MAX` bytes.\n");
    printer.print(
        "pub fn decode(input: &'a [u8], arena: &'a ::rapidproto::Arena<'a>) "
        "-> ::core::result::Result<&'a $M$<'a>, ::rapidproto::DecodeError> {\n");
    printer.indent();
    emit_input_size_check(printer, "input");
    // Decode the root straight into its arena slot, as a sub-message behind a pointer decodes, with
    // no by-value copy.
    printer.print(
        "let rp_root = arena.emplace(|rp_out| Self::rp_decode_into(rp_out, input, arena, 0))?;\n");
    printer.print("::core::result::Result::Ok(&*rp_root)\n");
    printer.outdent();
    printer.print("}\n\n");

    // The flatten-budget mark that adds RP_NOINLINE in the C++ decoder (`noinline_decode`, set by
    // plan_layouts) picks the attribute, so both generators keep the same decoders out of line. An
    // unmarked message is `#[inline(always)]`: a parent's decode absorbs it and the unmarked ones
    // below it, collapsing the closure into one function as RP_FLATTEN does. A marked message is
    // `#[inline(never)]`, which bounds code size and compile time on a large or recursive schema.
    printer.print(layout.noinline_decode ? "#[inline(never)]\n" : "#[inline(always)]\n");
    printer.print("#[doc(hidden)]\n");
    // Takes a branded write-once `Slot` and returns the `Init<'id>` proof that the safe
    // `Slot::write` gives, which can't be forged. The in-place helpers (`Arena::emplace`,
    // `DecodeVec::emplace`, `decode_value`) publish a slot only against that proof, so they stay
    // sound for any safe caller and the decode needs no `unsafe`. Visible to the whole arena
    // tree, which decodes sub-messages through it, and to nothing else.
    printer.print(
        "pub(in $root$::arena) fn rp_decode_into<'id>(rp_out: ::rapidproto::Slot<'id, $M$<'a>>, "
        "mut rp_rest: &'a [u8], rp_arena: &'a ::rapidproto::Arena<'a>, rp_depth: u32) -> "
        "::core::result::Result<::rapidproto::Init<'id>, ::rapidproto::DecodeError> {\n",
        {{"root", table.root}});
    printer.indent();
    printer.print("if rp_depth > ::rapidproto::MAX_DECODE_DEPTH {\n");
    printer.indent();
    printer.print(
        "return ::core::result::Result::Err(::rapidproto::DecodeError::new("
        "::rapidproto::ErrorKind::DepthLimitExceeded));\n");
    printer.outdent();
    printer.print("}\n");
    emit_packed_enum_convs(printer, table, msg, modes);
    emit_decode_locals(printer, table, msg, modes, layout);
    emit_threaded_prologue(printer, table, msg, modes, layout);
    printer.print("loop {\n");
    printer.indent();
    emit_peek_hub(printer, "rp_rest", "rp_tag");
    printer.print("match rp_tagkey {\n");
    printer.indent();
    emit_decode_arms(printer, table, msg, modes, layout);
    printer.outdent();
    printer.print("}\n");  // match
    printer.outdent();
    printer.print("}\n");  // loop
    // Fail if a `required` field never appeared.
    for (const FieldNode& field : msg.fields) {
        if (field.presence == FieldPresence::Required) {
            const std::string nstr = std::to_string(field.number);
            printer.print("if !rp_req_$n$ {\n", {{"n", nstr}});
            printer.indent();
            printer.print(
                "return ::core::result::Result::Err(::rapidproto::DecodeError::new("
                "::rapidproto::ErrorKind::MissingRequired).with_field($n$));\n",
                {{"n", nstr}});
            printer.outdent();
            printer.print("}\n");
        }
    }
    emit_decode_construct(printer, msg, modes, accessors, layout);
    printer.outdent();
    printer.print("}\n");
}

// Emit `pub struct Msg<'a> { .. }` with the storage fields (field_storage_type). A dropped field or
// map has no storage, a `raw` message field stores its payload bytes, and unknown-field tracking
// adds `rp_unknown: bool`.
void emit_message_struct(Printer& printer, const NameTable& table, const MessageNode& msg,
                         const FieldModes& modes, const AccessorNames& accessors,
                         const arenagen::MessageLayout& layout) {
    printer.print("/// A `$p$` message, decoded into an arena by [`decode`](Self::decode).\n",
                  {{"p", proto_name(msg.fqn)}});
    printer.print("pub struct $M$<'a> {\n");
    printer.indent();
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        const FieldNode& field = msg.fields[i];
        if (field_mode(modes, field) == arenagen::FieldMode::Drop) {
            continue;
        }
        const arenagen::MemberPlan* member = member_for(layout, field);
        if (!field.is_repeated && rust_store(member) == RustStore::MaskedBool) {
            continue;  // a MaskedBool has no struct field (it lives in `rp_presence`)
        }
        printer.print("$l$: $t$,\n", {{"l", accessors.fields[i]},
                                      {"t", field_storage_type(table, field, modes, member)}});
    }
    if (rust_mask_bits(layout) > 0) {
        printer.print("rp_presence: $t$,\n", {{"t", mask_word_type(rust_mask_bits(layout))}});
    }
    for (std::size_t i = 0; i < msg.map_fields.size(); ++i) {
        if (map_mode(modes, msg.map_fields[i]) != arenagen::FieldMode::Drop) {
            printer.print("$l$: $t$,\n", {{"l", accessors.maps[i]},
                                          {"t", map_view_type(table, msg.map_fields[i])}});
        }
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        printer.print("$l$: $t$,\n", {{"l", accessors.oneofs[i]},
                                      {"t", oneof_storage_type(table, msg, msg.oneofs[i])}});
    }
    if (modes.wants_unknown(&msg)) {
        printer.print("rp_unknown: bool,\n");  // has_unknown_fields() storage
    }
    if (!message_uses_lifetime(msg, modes)) {
        printer.print("_marker: ::core::marker::PhantomData<&'a ()>,\n");
    }
    printer.outdent();
    printer.print("}\n\n");
}

// Whether a message has any accessor, the condition for `emit_message_accessors`'s `impl` block.
bool message_has_accessors(const MessageNode& msg, const FieldModes& modes) {
    if (modes.wants_unknown(&msg) || !msg.oneofs.empty()) {
        return true;
    }
    if (std::any_of(msg.fields.begin(), msg.fields.end(), [&](const FieldNode& field) {
            return field_mode(modes, field) != arenagen::FieldMode::Drop;
        })) {
        return true;
    }
    return std::any_of(msg.map_fields.begin(), msg.map_fields.end(), [&](const MapFieldNode& map) {
        return map_mode(modes, map) != arenagen::FieldMode::Drop;
    });
}

// Emit `impl<'a> Msg<'a> { <accessors> }`, or nothing when there is no accessor. A dropped field or
// map has no accessor; unknown-field tracking adds `has_unknown_fields()`. The decode impl comes
// later.
void emit_message_accessors(Printer& printer, const NameTable& table, const MessageNode& msg,
                            const FieldModes& modes, const AccessorNames& accessors,
                            const arenagen::MessageLayout& layout) {
    if (!message_has_accessors(msg, modes)) {
        return;
    }
    const int mask_bits = rust_mask_bits(layout);
    printer.print("impl<'a> $M$<'a> {\n");
    printer.indent();
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        if (field_mode(modes, msg.fields[i]) != arenagen::FieldMode::Drop) {
            emit_field_accessor(printer, table, msg.fields[i], accessors.fields[i], modes,
                                member_for(layout, msg.fields[i]), mask_bits);
        }
    }
    for (std::size_t i = 0; i < msg.map_fields.size(); ++i) {
        if (map_mode(modes, msg.map_fields[i]) != arenagen::FieldMode::Drop) {
            emit_map_accessor(printer, table, msg.map_fields[i], accessors.maps[i]);
        }
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        emit_oneof_accessor(printer, table, msg, msg.oneofs[i], accessors.oneofs[i]);
    }
    if (modes.wants_unknown(&msg)) {
        printer.print(
            "/// Returns `true` if the encoded message had a field the schema does not declare.\n"
            "///\n"
            "/// Unknown fields inside a sub-message do not count.\n");
        printer.print("pub fn has_unknown_fields(&self) -> bool {\n");
        printer.indent();
        printer.print("self.rp_unknown\n");
        printer.outdent();
        printer.print("}\n");
    }
    printer.outdent();
    printer.print("}\n\n");
}

// --- Init structs --------------------------------------------------------------------------------
// `<Name>Init` holds the fields `new` builds a message from, without an arena, and `to_init` reads
// back. They take what the accessors of their names return, except that a map takes its entry
// slice, a oneof its enum by value, and an inline sub-message an `&'a` borrow like a pointer one,
// whatever the planner chose; `new` copies it with `rp_copy`. The mask and unknown flag have none.

// The init field type of a kept regular field (see the section comment).
std::string field_init_type(const NameTable& table, const FieldNode& field, const FieldModes& modes,
                            const arenagen::MemberPlan* member) {
    if (!field.is_repeated && field_mode(modes, field) != arenagen::FieldMode::Raw &&
        rust_store(member) == RustStore::InlineMsg) {
        return "::core::option::Option<&'a " + field_value_type(table, field) + ">";
    }
    return field_accessor_type(table, field, modes, member);
}

// Whether `new` can panic: a kept repeated field or map whose slice is longer than a
// `PackedSlice` holds.
bool init_can_panic(const MessageNode& msg, const FieldModes& modes) {
    return std::any_of(msg.fields.begin(), msg.fields.end(),
                       [&](const FieldNode& field) {
                           return field.is_repeated &&
                                  field_mode(modes, field) != arenagen::FieldMode::Drop;
                       }) ||
           std::any_of(msg.map_fields.begin(), msg.map_fields.end(), [&](const MapFieldNode& map) {
               return map_mode(modes, map) != arenagen::FieldMode::Drop;
           });
}

// Emit `pub struct <Name>Init['a] { pub <field>: <type>, .. }`, with `'a` when the message uses it,
// since every init field that borrows corresponds to a struct field that does. `$I$` is set.
void emit_init_struct(Printer& printer, const NameTable& table, const MessageNode& msg,
                      const FieldModes& modes, const AccessorNames& accessors,
                      const arenagen::MessageLayout& layout) {
    // No link to the message: rustdoc can't tell a message named `Default` (one golden has one)
    // from the prelude's, or resolve a path through a raw identifier such as `r#pub`.
    printer.print(
        "/// A `$p$` message's fields, as `$M$::new` takes them and `$M$::to_init`\n"
        "/// returns them.\n"
        "///\n"
        "/// Each field takes what the accessor of its name returns",
        {{"p", proto_name(msg.fqn)}});
    // Only the exceptions the message has.
    const bool maps = std::any_of(
        msg.map_fields.begin(), msg.map_fields.end(),
        [&](const MapFieldNode& map) { return map_mode(modes, map) != arenagen::FieldMode::Drop; });
    if (maps && !msg.oneofs.empty()) {
        printer.print(
            ", except that a map takes\n/// its entries as a slice and a oneof its enum by value");
    } else if (maps) {
        printer.print(", except that a map takes\n/// its entries as a slice");
    } else if (!msg.oneofs.empty()) {
        printer.print(", except that a oneof\n/// takes its enum by value");
    }
    printer.print(".\n/// `Default` leaves every field absent.\n");
    if (std::any_of(msg.fields.begin(), msg.fields.end(), [&](const FieldNode& field) {
            return field.presence == FieldPresence::Required && !field.is_message_type &&
                   field_mode(modes, field) != arenagen::FieldMode::Drop;
        })) {
        printer.print(
            "/// A required scalar, enum, string or bytes field left out holds its zero "
            "value.\n");
    }
    printer.print("#[derive(Default)]\n");
    printer.print("pub struct $I$$lt$ {\n",
                  {{"lt", message_uses_lifetime(msg, modes) ? "<'a>" : ""}});
    printer.indent();
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        const FieldNode& field = msg.fields[i];
        if (field_mode(modes, field) == arenagen::FieldMode::Drop) {
            continue;
        }
        const arenagen::MemberPlan* member = member_for(layout, field);
        printer.print("/// The `$f$` field.", {{"f", field.name}});
        // A required message left out reads back as what its storage holds: the zero value inline,
        // `None` behind a pointer or raw.
        if (field.presence == FieldPresence::Required && field.is_message_type) {
            const bool inline_zero = field_mode(modes, field) != arenagen::FieldMode::Raw &&
                                     rust_store(member) == RustStore::InlineMsg;
            printer.print(inline_zero ? " Left out, it reads back as an empty message."
                                      : " Left out, its accessor returns `None`.");
        }
        printer.print("\npub $a$: $t$,\n", {{"a", accessors.fields[i]},
                                            {"t", field_init_type(table, field, modes, member)}});
    }
    for (std::size_t i = 0; i < msg.map_fields.size(); ++i) {
        const MapFieldNode& map = msg.map_fields[i];
        if (map_mode(modes, map) != arenagen::FieldMode::Drop) {
            printer.print(
                "/// The entries of the `$f$` map.\npub $a$: &'a [($t$)],\n",
                {{"f", map.name}, {"a", accessors.maps[i]}, {"t", map_entry_types(table, map)}});
        }
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        printer.print("/// The member of the `$o$` oneof to set, if any.\npub $a$: $t$,\n",
                      {{"o", msg.oneofs[i].name},
                       {"a", accessors.oneofs[i]},
                       {"t", oneof_storage_type(table, msg, msg.oneofs[i])}});
    }
    printer.outdent();
    printer.print("}\n\n");
}

// Emit the statements of `new` that set `rp_presence`, a mask of `mask_bits` bits, from the init
// fields. They read only `Copy` fields, so the struct literal after them can still take each one.
void emit_init_presence(Printer& printer, const MessageNode& msg, const FieldModes& modes,
                        const AccessorNames& accessors, const arenagen::MessageLayout& layout,
                        int mask_bits) {
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        const FieldNode& field = msg.fields[i];
        if (field_mode(modes, field) == arenagen::FieldMode::Drop || field.is_repeated) {
            continue;
        }
        const arenagen::MemberPlan* member = member_for(layout, field);
        const std::string& a = accessors.fields[i];
        const RustStore store = rust_store(member);
        if (store == RustStore::MaskedBool && field.presence == FieldPresence::Explicit) {
            printer.print("if let ::core::option::Option::Some(rp_v) = init.$a$ {\n", {{"a", a}});
            printer.indent();
            printer.print(mask_set(member->presence_bit, mask_bits));
            printer.print("if rp_v {\n");
        } else if (store == RustStore::MaskedBool) {
            printer.print("if init.$a$ {\n", {{"a", a}});
        } else if ((store == RustStore::MaskedValue || store == RustStore::InlineMsg) &&
                   member->presence_bit >= 0) {
            printer.print("if init.$a$.is_some() {\n", {{"a", a}});
        } else {
            continue;  // no bit
        }
        printer.indent();
        printer.print(mask_set(
            store == RustStore::MaskedBool ? member->value_bit : member->presence_bit, mask_bits));
        printer.outdent();
        printer.print("}\n");
        if (store == RustStore::MaskedBool && field.presence == FieldPresence::Explicit) {
            printer.outdent();
            printer.print("}\n");
        }
    }
}

// The struct literal's entry for a kept regular field, read from `init.<a>`.
void emit_init_field(Printer& printer, const NameTable& table, const FieldNode& field,
                     const std::string& a, const FieldModes& modes,
                     const arenagen::MemberPlan* member) {
    if (field.is_repeated) {
        printer.print("$a$: ::rapidproto::PackedSlice::new_checked(init.$a$),\n", {{"a", a}});
        return;
    }
    if (field_mode(modes, field) == arenagen::FieldMode::Raw) {
        printer.print("$a$: init.$a$,\n", {{"a", a}});
        return;
    }
    switch (rust_store(member)) {
        case RustStore::MaskedBool:
            break;  // in the mask
        case RustStore::MaskedValue:
            printer.print("$a$: init.$a$.unwrap_or_default(),\n", {{"a", a}});
            break;
        case RustStore::InlineMsg: {
            const std::string type = "<" + field_value_type(table, field) + ">";
            printer.print("$a$: match init.$a$ {\n", {{"a", a}});
            printer.indent();
            printer.print(
                "::core::option::Option::Some(rp_v) => rp_v.rp_copy(),\n"
                "::core::option::Option::None => $t$::rp_default(),\n",
                {{"t", type}});
            printer.outdent();
            printer.print("},\n");
            break;
        }
        case RustStore::PointerMsg:
        case RustStore::Bare:
            printer.print("$a$: init.$a$,\n", {{"a", a}});
            break;
    }
}

// Emit `new`, which builds the struct from `init` with the field list of emit_message_struct:
// presence bits from each `Option`, an inline sub-message copied whole with `rp_copy`, and each
// slice checked against the `u32` length a `PackedSlice` keeps.
void emit_init_new(Printer& printer, const NameTable& table, const MessageNode& msg,
                   const FieldModes& modes, const AccessorNames& accessors,
                   const arenagen::MessageLayout& layout) {
    printer.print("/// Builds a `$p$` message from its fields, a [`$I$`].\n",
                  {{"p", proto_name(msg.fqn)}});
    if (modes.wants_unknown(&msg)) {
        printer.print(
            "///\n/// The message's [`has_unknown_fields`](Self::has_unknown_fields) returns "
            "`false`.\n");
    }
    if (init_can_panic(msg, modes)) {
        printer.print(
            "///\n/// # Panics\n///\n"
            "/// If a repeated or map field has more than `u32::MAX` elements.\n#[track_caller]\n");
    }
    printer.print("pub fn new(init: $I$$lt$) -> Self {\n",
                  {{"lt", message_uses_lifetime(msg, modes) ? "<'a>" : ""}});
    printer.indent();
    const int mask_bits = rust_mask_bits(layout);
    if (mask_bits > 0) {
        printer.print("let mut rp_presence: $t$ = $z$;\n",
                      {{"t", mask_word_type(mask_bits)}, {"z", mask_zero(mask_bits)}});
        emit_init_presence(printer, msg, modes, accessors, layout, mask_bits);
    }
    printer.print("$M$ {\n");
    printer.indent();
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        if (field_mode(modes, msg.fields[i]) != arenagen::FieldMode::Drop) {
            emit_init_field(printer, table, msg.fields[i], accessors.fields[i], modes,
                            member_for(layout, msg.fields[i]));
        }
    }
    if (mask_bits > 0) {
        printer.print("rp_presence,\n");
    }
    for (std::size_t i = 0; i < msg.map_fields.size(); ++i) {
        if (map_mode(modes, msg.map_fields[i]) != arenagen::FieldMode::Drop) {
            printer.print("$a$: ::rapidproto::MapView::new_checked(init.$a$),\n",
                          {{"a", accessors.maps[i]}});
        }
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        printer.print("$a$: init.$a$,\n", {{"a", accessors.oneofs[i]}});
    }
    if (modes.wants_unknown(&msg)) {
        printer.print("rp_unknown: false,\n");
    }
    if (!message_uses_lifetime(msg, modes)) {
        printer.print("_marker: ::core::marker::PhantomData,\n");
    }
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");
}

// Emit `to_init`, which reads every kept field through its accessor, a map's entries and a copy of
// the oneof's member, whose payloads are all `Copy`. It borrows `self` for `'a`, the lifetime an
// inline sub-message's init field needs.
void emit_init_to_init(Printer& printer, const NameTable& table, const MessageNode& msg,
                       const FieldModes& modes, const AccessorNames& accessors) {
    const bool lifetime = message_uses_lifetime(msg, modes);
    printer.print(
        "/// Returns the message's fields. [`new`](Self::new) builds a message with the same\n"
        "/// fields from them, or a changed copy once you replace some.\n");
    printer.print("pub fn to_init(&$s$self) -> $I$$lt$ {\n",
                  {{"s", lifetime ? "'a " : ""}, {"lt", lifetime ? "<'a>" : ""}});
    printer.indent();
    printer.print("$I$ {\n");
    printer.indent();
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        if (field_mode(modes, msg.fields[i]) != arenagen::FieldMode::Drop) {
            printer.print("$a$: self.$a$(),\n", {{"a", accessors.fields[i]}});
        }
    }
    for (std::size_t i = 0; i < msg.map_fields.size(); ++i) {
        if (map_mode(modes, msg.map_fields[i]) != arenagen::FieldMode::Drop) {
            printer.print("$a$: self.$a$().entries(),\n", {{"a", accessors.maps[i]}});
        }
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        const OneofNode& oneof = msg.oneofs[i];
        const std::string path = oneof_path(table, msg, oneof);
        const std::vector<std::string> variants = oneof_variant_names(oneof);
        printer.print("$a$: match self.$a$() {\n", {{"a", accessors.oneofs[i]}});
        printer.indent();
        for (const std::string& variant : variants) {
            printer.print(
                "::core::option::Option::Some($e$::$v$(rp_v)) => "
                "::core::option::Option::Some($e$::$v$(*rp_v)),\n",
                {{"e", path}, {"v", variant}});
        }
        printer.print("::core::option::Option::None => ::core::option::Option::None,\n");
        printer.outdent();
        printer.print("},\n");
    }
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");
}

// Emit the init struct and `impl<'a> Msg<'a> { new, to_init }`. `$M$` is set.
void emit_message_init(Printer& printer, const NameTable& table, const MessageNode& msg,
                       const FieldModes& modes, const AccessorNames& accessors,
                       const arenagen::MessageLayout& layout) {
    printer.set("I", table.messages.at(msg.fqn).init_name);
    emit_init_struct(printer, table, msg, modes, accessors, layout);
    printer.print("impl<'a> $M$<'a> {\n");
    printer.indent();
    emit_init_new(printer, table, msg, modes, accessors, layout);
    emit_init_to_init(printer, table, msg, modes, accessors);
    printer.outdent();
    printer.print("}\n\n");
}

// --- Debug and serde Serialize -------------------------------------------------------------------
// Both walk a message as the debug dumper prints it (docs/dumper.md): its fields under their proto
// names, in its order, by its presence rules. The differential test relies on the names and
// presence rules, comparing the Serialize output with protobuf through the canonicalizer it uses
// for the C++ dump. Debug also opens with the dumper's `has_unknown_fields` entry, which Serialize
// leaves out. Each value goes through its own impl, `bytes` as one value. The walk reads the public
// accessors, so a wrong decoded value shows up here too.

// How the walk records one field: `entry` for a value bound as `rp_v`, `member` for the oneof match
// arm `$e$::$v$` (enum path, variant), whose value is bound by reference. `$n$` is the proto name.
struct FieldWalk {
    const char* entry;
    const char* member;
};

// `Debug`: a field of the `debug_struct` `rp_s`.
constexpr FieldWalk kDebugWalk = {
    "rp_s.field($n$, &rp_v);\n",
    "$e$::$v$(rp_v) => {\n  rp_s.field($n$, rp_v);\n}\n",
};

// `Serialize` (the `serde` option): an entry of the map `rp_map`.
constexpr FieldWalk kSerializeWalk = {
    "rp_map.serialize_entry($n$, &rp_v)?;\n",
    "$e$::$v$(rp_v) => rp_map.serialize_entry($n$, rp_v)?,\n",
};

// A Rust string literal for a proto field name (names are `[A-Za-z0-9_]`, so no escaping needed).
std::string rust_str_lit(std::string_view name) {
    return "\"" + std::string(name) + "\"";
}

// The name a message's `Debug` impl prints, for the arena message and the stream struct, as a
// string literal: the identifier as `derive(Debug)` prints it, so `r#type` prints as `type`.
std::string debug_name(const NameTable& table, const MessageNode& msg) {
    return rust_str_lit(ident_identity(table.messages.at(msg.fqn).type_name));
}

void emit_field_walk(Printer& printer, const FieldNode& field, const std::string& accessor,
                     const FieldWalk& walk) {
    const std::string key = rust_str_lit(field.name);
    printer.print("{\n");
    printer.indent();
    if (field.is_repeated) {
        printer.print("let rp_v = self.$a$();\n", {{"a", accessor}});
        printer.print("if !rp_v.is_empty() {\n");
        printer.indent();
        printer.print(walk.entry, {{"n", key}});
        printer.outdent();
        printer.print("}\n");
    } else if (field.is_message_type || field.presence == FieldPresence::Explicit) {
        // The accessor returns an `Option`: a singular message for every presence (required =>
        // Some), a raw one as its payload's `ProtoBytes`, and any explicit-presence field.
        printer.print("if let ::core::option::Option::Some(rp_v) = self.$a$() {\n",
                      {{"a", accessor}});
        printer.indent();
        printer.print(walk.entry, {{"n", key}});
        printer.outdent();
        printer.print("}\n");
    } else if (field.presence == FieldPresence::Required) {
        printer.print("let rp_v = self.$a$();\n", {{"a", accessor}});
        printer.print(walk.entry, {{"n", key}});
    } else {  // Implicit presence: emit only a non-default value, as protobuf JSON does.
        std::string cond;
        if (field.is_enum_type) {
            cond = "rp_v.0 != 0";
        } else if (field.type_name == "bool") {
            cond = "rp_v";
        } else if (field.type_name == "float" || field.type_name == "double") {
            // Only +0.0 is the default to omit; -0.0 and NaN are present, as in the dumper
            // (is_positive_zero) and protobuf. `!= 0.0` would drop -0.0.
            cond = "rp_v.to_bits() != 0";
        } else if (field.type_name == "string" || field.type_name == "bytes") {
            cond = "!rp_v.is_empty()";
        } else {
            cond = "rp_v != 0";
        }
        printer.print("let rp_v = self.$a$();\n", {{"a", accessor}});
        printer.print("if $c$ {\n", {{"c", cond}});
        printer.indent();
        printer.print(walk.entry, {{"n", key}});
        printer.outdent();
        printer.print("}\n");
    }
    printer.outdent();
    printer.print("}\n");
}

void emit_oneof_walk(Printer& printer, const NameTable& table, const MessageNode& msg,
                     const OneofNode& oneof, const std::string& accessor, const FieldWalk& walk) {
    const std::vector<std::string> variants = oneof_variant_names(oneof);
    const std::string enum_path = oneof_path(table, msg, oneof);
    printer.print("if let ::core::option::Option::Some(rp_o) = self.$a$() {\n", {{"a", accessor}});
    printer.indent();
    printer.print("match rp_o {\n");
    printer.indent();
    for (std::size_t i = 0; i < oneof.fields.size(); ++i) {
        printer.print(
            walk.member,
            {{"e", enum_path}, {"v", variants[i]}, {"n", rust_str_lit(oneof.fields[i].name)}});
    }
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");
}

void emit_map_walk(Printer& printer, const MapFieldNode& map, const std::string& accessor,
                   const FieldWalk& walk) {
    printer.print("{\n");
    printer.indent();
    printer.print("let rp_v = self.$a$();\n", {{"a", accessor}});
    printer.print("if !rp_v.is_empty() {\n");
    printer.indent();
    printer.print(walk.entry, {{"n", rust_str_lit(map.name)}});
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");
}

void emit_message_walk(Printer& printer, const NameTable& table, const MessageNode& msg,
                       const FieldModes& modes, const AccessorNames& accessors,
                       const FieldWalk& walk) {
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        if (field_mode(modes, msg.fields[i]) != arenagen::FieldMode::Drop) {
            emit_field_walk(printer, msg.fields[i], accessors.fields[i], walk);
        }
    }
    for (std::size_t i = 0; i < msg.map_fields.size(); ++i) {
        if (map_mode(modes, msg.map_fields[i]) != arenagen::FieldMode::Drop) {
            emit_map_walk(printer, msg.map_fields[i], accessors.maps[i], walk);
        }
    }
    for (std::size_t i = 0; i < msg.oneofs.size(); ++i) {
        emit_oneof_walk(printer, table, msg, msg.oneofs[i], accessors.oneofs[i], walk);
    }
}

// `Name { field: value, .. }`, like `derive(Debug)`, with the walk's fields after an optional
// `has_unknown_fields` entry.
void emit_message_debug(Printer& printer, const NameTable& table, const MessageNode& msg,
                        const FieldModes& modes, const AccessorNames& accessors) {
    printer.print("impl<'a> ::core::fmt::Debug for $M$<'a> {\n");
    printer.indent();
    printer.print(kDebugFmt);
    printer.indent();
    printer.print("let mut rp_s = rp_f.debug_struct($n$);\n", {{"n", debug_name(table, msg)}});
    if (modes.wants_unknown(&msg)) {
        // First, as the C++ dumper prints it. The label gets `_` appended until no field, map or
        // oneof member has that name, so the entry never shares a key with one.
        std::string label = "has_unknown_fields";
        const auto taken = [&msg](const std::string& name) {
            const auto named = [&name](const FieldNode& f) { return f.name == name; };
            return std::any_of(msg.fields.begin(), msg.fields.end(), named) ||
                   std::any_of(msg.map_fields.begin(), msg.map_fields.end(),
                               [&name](const MapFieldNode& m) { return m.name == name; }) ||
                   std::any_of(msg.oneofs.begin(), msg.oneofs.end(), [&](const OneofNode& o) {
                       return std::any_of(o.fields.begin(), o.fields.end(), named);
                   });
        };
        while (taken(label)) {
            label += '_';
        }
        printer.print("if self.has_unknown_fields() {\n  rp_s.field($l$, &true);\n}\n",
                      {{"l", rust_str_lit(label)}});
    }
    emit_message_walk(printer, table, msg, modes, accessors, kDebugWalk);
    printer.print("rp_s.finish()\n");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n\n");
}

void emit_message_serialize(Printer& printer, const NameTable& table, const MessageNode& msg,
                            const FieldModes& modes, const AccessorNames& accessors) {
    printer.print("impl<'a> ::rapidproto::serde::Serialize for $M$<'a> {\n");
    printer.indent();
    printer.print(
        "fn serialize<RpS>(&self, rp_ser: RpS) -> ::core::result::Result<RpS::Ok, RpS::Error>\n");
    printer.print("where\n");
    printer.indent();
    printer.print("RpS: ::rapidproto::serde::Serializer,\n");
    printer.outdent();
    printer.print("{\n");
    printer.indent();
    printer.print("use ::rapidproto::serde::ser::SerializeMap as _;\n");
    printer.print("let mut rp_map = rp_ser.serialize_map(::core::option::Option::None)?;\n");
    emit_message_walk(printer, table, msg, modes, accessors, kSerializeWalk);
    printer.print("rp_map.end()\n");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n\n");
}

// The owned-message API: `impl_decode_owned!` expands to the `ArenaDecode` impl for `$M$<'static>`
// and `$M$::decode_owned` over `::rapidproto::decode_owned`, or to nothing without the runtime's
// `alloc` feature, which generated code can't see. Ends with one newline; the caller adds blank
// lines. `$M$` is set by the caller.
void emit_message_owned(Printer& printer) {
    printer.print("::rapidproto::impl_decode_owned!($M$);\n");
}

void emit_message(Printer& printer, const NameTable& table, const MessageNode& msg,
                  const FieldModes& modes, const LayoutSet& layouts, bool serde) {
    printer.set("M", table.messages.at(msg.fqn).type_name);
    const arenagen::MessageLayout& layout = layout_of(layouts, msg);
    const AccessorNames accessors = message_accessor_names(msg);
    emit_message_struct(printer, table, msg, modes, accessors, layout);
    // The decode impl comes after the module's other items (see emit_message_decode).
    emit_message_accessors(printer, table, msg, modes, accessors, layout);
    emit_message_init(printer, table, msg, modes, accessors, layout);
    emit_message_debug(printer, table, msg, modes, accessors);
    if (serde) {
        emit_message_serialize(printer, table, msg, modes, accessors);
    }
    emit_message_owned(printer);
}

// The FQNs of the messages some message stores inline, the ones that need an rp_default.
std::unordered_set<std::string> stored_inline(const LayoutSet& layouts) {
    std::unordered_set<std::string> out;
    for (const arenagen::MessageLayout& layout : layouts.layouts) {
        for (const arenagen::MemberPlan& m : layout.members) {
            if (m.kind == arenagen::FieldKind::InlineFixedSubMsg) {
                out.insert(m.target_fqn);
            }
        }
    }
    return out;
}

// Emit `rp_default`, every field at its zero value, for a message some message stores inline: the
// value the parent's decode starts from, and what its `new` stores for the field left out. Visible
// only in the arena tree.
void emit_message_default(Printer& printer, const NameTable& table, const MessageNode& msg,
                          const FieldModes& modes, const AccessorNames& accessors,
                          const arenagen::MessageLayout& layout) {
    printer.print("\n#[inline(always)]\n");
    printer.print("pub(in $root$::arena) fn rp_default() -> Self {\n", {{"root", table.root}});
    printer.indent();
    printer.print("$M$ {\n");
    printer.indent();
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        const FieldNode& field = msg.fields[i];
        const arenagen::MemberPlan* member = member_for(layout, field);
        if (field_mode(modes, field) != arenagen::FieldMode::Drop &&
            rust_store(member) != RustStore::MaskedBool) {
            printer.print("$a$: $d$,\n", {{"a", accessors.fields[i]},
                                          {"d", field_default_expr(table, field, member)}});
        }
    }
    if (rust_mask_bits(layout) > 0) {
        printer.print("rp_presence: $z$,\n", {{"z", mask_zero(rust_mask_bits(layout))}});
    }
    if (modes.wants_unknown(&msg)) {
        printer.print("rp_unknown: false,\n");
    }
    if (!message_uses_lifetime(msg, modes)) {
        printer.print("_marker: ::core::marker::PhantomData,\n");
    }
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");
}

// Emit `rp_copy`, the field-for-field copy a parent's `new` stores for an inline sub-message, its
// unknown flag included. A message stored inline holds only scalars, enums, the mask, the flag and
// inline messages, which it copies in turn.
void emit_message_copy(Printer& printer, const NameTable& table, const MessageNode& msg,
                       const FieldModes& modes, const AccessorNames& accessors,
                       const arenagen::MessageLayout& layout) {
    printer.print("\n#[inline(always)]\n");
    printer.print("pub(in $root$::arena) fn rp_copy(&self) -> Self {\n", {{"root", table.root}});
    printer.indent();
    printer.print("$M$ {\n");
    printer.indent();
    for (std::size_t i = 0; i < msg.fields.size(); ++i) {
        const FieldNode& field = msg.fields[i];
        const RustStore store = rust_store(member_for(layout, field));
        if (field_mode(modes, field) == arenagen::FieldMode::Drop ||
            store == RustStore::MaskedBool) {
            continue;
        }
        printer.print(
            store == RustStore::InlineMsg ? "$a$: self.$a$.rp_copy(),\n" : "$a$: self.$a$,\n",
            {{"a", accessors.fields[i]}});
    }
    if (rust_mask_bits(layout) > 0) {
        printer.print("rp_presence: self.rp_presence,\n");
    }
    if (modes.wants_unknown(&msg)) {
        printer.print("rp_unknown: self.rp_unknown,\n");
    }
    if (!message_uses_lifetime(msg, modes)) {
        printer.print("_marker: ::core::marker::PhantomData,\n");
    }
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");
}

// Emit the `decode` and `rp_decode_into` impl for one message, plus its `rp_default` and
// `rp_copy` if some message stores it inline. It goes last in the module that defines the struct,
// so a reader meets the accessors first. It can't move out of that module, since `rp_decode_into`
// builds the struct from its private fields. `$M$` is set again because the nested messages
// emitted since changed it.
void emit_message_decode(Printer& printer, const NameTable& table, const MessageNode& msg,
                         const FieldModes& modes, const LayoutSet& layouts,
                         const std::unordered_set<std::string>& inline_targets) {
    printer.set("M", table.messages.at(msg.fqn).type_name);
    printer.print("impl<'a> $M$<'a> {\n");
    printer.indent();
    const AccessorNames accessors = message_accessor_names(msg);
    const arenagen::MessageLayout& layout = layout_of(layouts, msg);
    emit_decode(printer, table, msg, accessors, modes, layout);
    if (inline_targets.count(msg.fqn) != 0) {
        emit_message_default(printer, table, msg, modes, accessors, layout);
        emit_message_copy(printer, table, msg, modes, accessors, layout);
    }
    printer.outdent();
    printer.print("}\n");
}

// Open `pub mod <name> {` for the types declared in `msg`, with its doc, and indent. Each tree
// opens one for a message whose nested types it emits.
void emit_nested_module_open(Printer& printer, const std::string& name, const MessageNode& msg) {
    printer.print("/// Types declared in `$m$`.\n", {{"m", proto_name(msg.fqn)}});
    printer.print("pub mod $n$ {\n", {{"n", name}});
    printer.indent();
}

// Open `pub mod <name> {` for a package, with its doc, and indent. A node with no files of its own
// is only a prefix of the packages below it.
void emit_package_module_open(Printer& printer, const PkgTrie& node) {
    printer.print(node.files.empty() ? "/// Packages under `$p$`.\n" : "/// The `$p$` package.\n",
                  {{"p", node.package}});
    printer.print("pub mod $n$ {\n", {{"n", node.emitted}});
    printer.indent();
}

// Recursively emit arena messages: each message's struct and impls, then, one level down in
// `pub mod <snake>`, its oneof enums and nested messages. The submodule is emitted when the message
// has nested messages or oneofs, under the name table's name, so it matches every path into it.
void emit_arena_messages(Printer& printer, const NameTable& table,
                         const std::vector<const MessageNode*>& msgs, const FieldModes& modes,
                         const LayoutSet& layouts,
                         const std::unordered_set<std::string>& inline_targets, bool serde) {
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        if (i != 0) {
            printer.print("\n");
        }
        emit_message(printer, table, *msgs[i], modes, layouts, serde);
        const bool has_submodule = !msgs[i]->nested_messages.empty() || !msgs[i]->oneofs.empty();
        if (has_submodule) {
            const std::string& sub = table.messages.at(msgs[i]->fqn).submodule;
            printer.print("\n");
            emit_nested_module_open(printer, sub, *msgs[i]);
            for (std::size_t k = 0; k < msgs[i]->oneofs.size(); ++k) {
                if (k != 0) {
                    printer.print("\n");
                }
                emit_oneof_enum(printer, table, *msgs[i], msgs[i]->oneofs[k]);
            }
            if (!msgs[i]->oneofs.empty() && !msgs[i]->nested_messages.empty()) {
                printer.print("\n");  // separate the oneof enums from the nested messages
            }
            emit_arena_messages(printer, table, addrs(msgs[i]->nested_messages), modes, layouts,
                                inline_targets, serde);
            printer.outdent();
            printer.print("}\n");
        }
    }
    // The decode impls last (see emit_message_decode).
    for (const MessageNode* msg : msgs) {
        printer.print("\n");
        emit_message_decode(printer, table, *msg, modes, layouts, inline_targets);
    }
}

// Recursively emit nested enums into the common tree: a message holding enums gets a
// `pub mod <snake>` (the table's submodule name, as in the arena tree) with its own enums and those
// of its nested messages.
void emit_common_message_enums(Printer& printer, const NameTable& table,
                               const std::vector<const MessageNode*>& msgs, bool serde) {
    for (const MessageNode* msg : msgs) {
        if (!codegen::holds_enum(*msg)) {
            continue;
        }
        emit_nested_module_open(printer, table.messages.at(msg->fqn).submodule, *msg);
        for (std::size_t i = 0; i < msg->enums.size(); ++i) {
            if (i != 0) {
                printer.print("\n");
            }
            emit_enum(printer, table, msg->enums[i], serde);
        }
        emit_common_message_enums(printer, table, addrs(msg->nested_messages), serde);
        printer.outdent();
        printer.print("}\n");
    }
}

// The top-level messages / enums of every file at one package node, gathered into one scope.
std::vector<const MessageNode*> node_messages(const PkgTrie& node) {
    std::vector<const MessageNode*> msgs;
    for (const FileNode* file : node.files) {
        for (const MessageNode& msg : file->messages) {
            msgs.push_back(&msg);
        }
    }
    return msgs;
}
std::vector<const EnumNode*> node_enums(const PkgTrie& node) {
    std::vector<const EnumNode*> enums;
    for (const FileNode* file : node.files) {
        for (const EnumNode& node_enum : file->enums) {
            enums.push_back(&node_enum);
        }
    }
    return enums;
}

// Whether a package or one below it declares an enum, at the top level or in a message: what the
// `common` tree emits. A package without one gets no module there.
bool subtree_has_enums(const PkgTrie& node) {
    const bool here = std::any_of(node.files.begin(), node.files.end(), [](const FileNode* file) {
        return !file->enums.empty() ||
               std::any_of(file->messages.begin(), file->messages.end(),
                           [](const MessageNode& msg) { return codegen::holds_enum(msg); });
    });
    return here || std::any_of(node.children.begin(), node.children.end(),
                               [](const auto& child) { return subtree_has_enums(child.second); });
}

// Whether a package or one below it declares a message: what the `arena` and `stream` trees emit. A
// package without one gets no module there.
bool subtree_has_messages(const PkgTrie& node) {
    const bool here = std::any_of(node.files.begin(), node.files.end(),
                                  [](const FileNode* file) { return !file->messages.empty(); });
    return here || std::any_of(node.children.begin(), node.children.end(), [](const auto& child) {
               return subtree_has_messages(child.second);
           });
}

// Emit the `common` subtree for one package node: this package's enums (its files', then the
// submodules holding its messages' nested enums), then a `pub mod <component>` per sub-package that
// has any.
void emit_common_node(Printer& printer, const NameTable& table, const PkgTrie& node, bool serde) {
    const std::vector<const EnumNode*> enums = node_enums(node);
    for (std::size_t i = 0; i < enums.size(); ++i) {
        if (i != 0) {
            printer.print("\n");
        }
        emit_enum(printer, table, *enums[i], serde);
    }
    emit_common_message_enums(printer, table, node_messages(node), serde);
    for (const auto& [component, child] : node.children) {
        if (!subtree_has_enums(child)) {
            continue;
        }
        emit_package_module_open(printer, child);
        emit_common_node(printer, table, child, serde);
        printer.outdent();
        printer.print("}\n");
    }
}

// Emit the `arena` subtree for one package node: this package's message structs, then a
// `pub mod <component>` per sub-package that has any.
void emit_arena_node(Printer& printer, const NameTable& table, const PkgTrie& node,
                     const FieldModes& modes, const LayoutSet& layouts,
                     const std::unordered_set<std::string>& inline_targets, bool serde) {
    emit_arena_messages(printer, table, node_messages(node), modes, layouts, inline_targets, serde);
    for (const auto& [component, child] : node.children) {
        if (!subtree_has_messages(child)) {
            continue;
        }
        printer.print("\n");
        emit_package_module_open(printer, child);
        emit_arena_node(printer, table, child, modes, layouts, inline_targets, serde);
        printer.outdent();
        printer.print("}\n");
    }
}

// --- Streaming decoder ---------------------------------------------------------------------------
// The `stream` tree, whose per-message API generator.hpp describes. It shares the decode loop, the
// hub, the wire reads and the skip with the arena code, and replaces storage and construction with
// a `WANT_` gate and a handler call. The trait, the driver and the macro each grow by one unit per
// field. Decode profiles don't apply, since nothing is stored. Groups go through the message path
// (`message_field_wire`, `emit_msg_payload_read`).

// One selectable field of a message's stream visitor: the escaped proto field name, which names
// `WANT_<name>`, `on_<name>` and the macro key (also the built visitor's field and type
// parameter), plus the field. Exactly one of `field` (a regular or oneof-member field) and `map`
// (a map field, delivered as a `(key, value)` entry) is set.
struct StreamSlot {
    std::string name;
    const FieldNode* field = nullptr;
    const MapFieldNode* map = nullptr;
};

// A proto field name as a plain Rust identifier that can take an `on_` or `WANT_` prefix: `_`
// becomes `_x`, and a keyword or raw-ineligible name gets a trailing `_` rather than `r#`, which
// can't be prefixed. The user writes this name as the macro key. The arena accessor writes a
// keyword as `r#kw` instead (only `self`, `Self`, `super` and `crate` get `_` there too). The arena
// accessor also renames `decode`, the other reserved methods and `rp_` names, which stay as they
// are here. A field's stream names can clash only with another field's, the unknown handler's and
// three of the built visitor's, and collect_stream_slots dedups the keys against all of them.
std::string stream_ident(const std::string& name) {
    if (name == "_") {
        return "_x";
    }
    if (is_raw_ineligible(name) || is_rust_keyword(name)) {
        return name + "_";
    }
    return name;
}

// The visitor slots for a message, in accessor order: one per regular field, per map field
// (delivered as a `(key, value)` entry) and per oneof member, each selectable on its own. Escaped
// with `stream_ident` and deduped against each other and the unknown handler's names, so a field
// named `unknown` or `UNKNOWN` is bumped off `WANT_UNKNOWN`, `on_unknown` and the macro key. The
// keys are also deduped against `RpVis`, `RpS` and `rp_state`, the names `stream_visitor!` gives
// the built visitor's struct, state type parameter and state field.
std::vector<StreamSlot> collect_stream_slots(const MessageNode& msg) {
    std::unordered_set<std::string> taken = {"unknown", "UNKNOWN", "RpVis", "RpS", "rp_state"};
    std::vector<StreamSlot> slots;
    std::size_t slot_count = msg.fields.size() + msg.map_fields.size();
    for (const OneofNode& oneof : msg.oneofs) {
        slot_count += oneof.fields.size();
    }
    slots.reserve(slot_count);
    for (const FieldNode& field : msg.fields) {
        slots.push_back({dedup_ident(taken, stream_ident(field.name)), &field, nullptr});
    }
    for (const MapFieldNode& map : msg.map_fields) {
        slots.push_back({dedup_ident(taken, stream_ident(map.name)), nullptr, &map});
    }
    for (const OneofNode& oneof : msg.oneofs) {
        for (const FieldNode& field : oneof.fields) {
            slots.push_back({dedup_ident(taken, stream_ident(field.name)), &field, nullptr});
        }
    }
    return slots;
}

// Append `seg` as its length then its text. A sequence of identifiers encoded this way is injective
// (an identifier never starts with a digit, so each length ends where the name begins).
void append_length_prefixed(std::string& out, std::string_view seg) {
    out += std::to_string(seg.size());
    out += seg;
}

// A message's identity in the macro names below: its proto FQN, length-prefixed segment by segment
// (`.p3.Msg` -> `2p33Msg`). Unique per message, and stable across schema edits elsewhere.
std::string encoded_fqn(const MessageNode& msg) {
    const std::string_view fqn = msg.fqn;
    std::string out;
    std::size_t pos = 0;
    while (pos <= fqn.size()) {
        const std::size_t dot = std::min(fqn.find('.', pos), fqn.size());
        if (dot > pos) {
            append_length_prefixed(out, fqn.substr(pos, dot - pos));
        }
        pos = dot + 1;
    }
    return out;
}

// The crate-root name of `msg`'s macro: `__rp_<path>_<fqn>`, with the segments of the module path
// after `crate` length-prefixed, raw prefixes dropped. Two generated files in one crate can share a
// message, so the path keeps their names apart. A schema-derived name can't clash with it: the
// file's other macro names are the friendly re-exports inside the `stream` tree.
std::string stream_export_name(std::string_view root, const MessageNode& msg) {
    std::string name = "__rp_";
    std::size_t pos = std::min(root.find("::"), root.size());
    while (pos < root.size()) {
        pos += 2;
        const std::size_t sep = std::min(root.find("::", pos), root.size());
        std::string_view seg = root.substr(pos, sep - pos);
        if (seg.rfind("r#", 0) == 0) {
            seg.remove_prefix(2);
        }
        append_length_prefixed(name, seg);
        pos = sep;
    }
    name += '_';
    name += encoded_fqn(msg);
    return name;
}

// How a macro expansion names the runtime (see generate_stream).
std::string stream_runtime_path(const NameTable& table) {
    return "$" + table.root + "::rp_rt";
}

// The handler value type for a field, with its borrow written as lifetime `lt`: message or group ->
// the sub-message's stream struct `Sub<lt>`; enum -> the newtype (no lifetime); string ->
// `ProtoStr<lt>`; bytes -> `ProtoBytes<lt>`; scalar -> a primitive. `in_macro` is for the macro,
// which expands at the caller's call site: a generated type's path starts at `$crate`, the runtime
// is reached through the `rp_rt` re-export (see generate_stream), since the caller's crate may not
// depend on it directly, and a primitive is `::core::primitive::*`, since the caller's scope can
// hold an item of that name.
std::string stream_value_type(const NameTable& table, const FieldNode& field, const std::string& lt,
                              bool in_macro) {
    const std::string dollar = in_macro ? "$" : "";
    if (field.is_message_type) {
        return dollar + message_path(table, field.resolved_type_fqn) + "<" + lt + ">";
    }
    if (field.is_enum_type) {
        return dollar + common_type_path(table, field.resolved_type_fqn);
    }
    const std::string& t = field.type_name;
    if (t == "string" || t == "bytes") {
        return (in_macro ? stream_runtime_path(table) : "::rapidproto") +
               (t == "string" ? "::ProtoStr<" : "::ProtoBytes<") + lt + ">";
    }
    const std::string prim = in_macro ? "::core::primitive::" : "";
    return prim + rust_scalar_type(t);  // numeric: no lifetime
}

// The handler value type for a whole slot: a regular or oneof field's value type, or for a map slot
// the `(key, value)` tuple of one entry. The key is an integer, bool or string; the value can be of
// any type but a map.
std::string stream_slot_value_type(const NameTable& table, const StreamSlot& slot,
                                   const std::string& lt, bool in_macro) {
    if (slot.map != nullptr) {
        const FieldNode key = map_key_field(*slot.map);
        const FieldNode val = map_value_field(*slot.map);
        return "(" + stream_value_type(table, key, lt, in_macro) + ", " +
               stream_value_type(table, val, lt, in_macro) + ")";
    }
    return stream_value_type(table, *slot.field, lt, in_macro);
}

std::string handler_doc(const StreamSlot& slot) {
    if (slot.map != nullptr) {
        return "/// Handles one entry of the `" + slot.map->name + "` map.\n";
    }
    const FieldNode& field = *slot.field;
    const std::string kind = field.is_message_type ? "sub-message" : "field";
    std::string doc = field.is_repeated ? "/// Handles one element of `" + field.name + "`.\n"
                                        : "/// Handles the `" + field.name + "` " + kind + ".\n";
    if (field.is_message_type) {
        doc += "///\n/// Read its fields with `value.decode`.\n";
    }
    return doc;
}

// Emit `pub trait <Msg>Visitor<'a>`, the handlers a user overrides: per field a
// `const WANT_<f>: bool = false` and an `on_<f>(&mut self, V)` that returns `Ok(Continue)`, and the
// same for unknown fields. A field left alone is unselected: its read compiles away, leaving only
// its skip. The trait always has `<'a>`, which `on_unknown`'s `UnknownField<'a>` uses.
void emit_stream_visitor_trait(Printer& printer, const NameTable& table,
                               const std::vector<StreamSlot>& slots) {
    // The doc names the macro without a link: docs that include private items leave out the macro's
    // re-export, and the link would show as literal brackets there.
    printer.print(
        "/// Receives the selected fields of `$proto$`.\n"
        "///\n"
        "/// Usually you build one with `$mac_hint$!`. To write one by hand, select a field\n"
        "/// by setting its `WANT_<field>` constant to `true` and overriding `on_<field>`. If\n"
        "/// `WANT_<field>` stays `false`, the decoder never calls `on_<field>`. To receive the\n"
        "/// fields the schema does not declare, set `WANT_UNKNOWN` and override `on_unknown`.\n");
    printer.print("pub trait $Vis$<'a> {\n");
    printer.indent();
    for (const StreamSlot& slot : slots) {
        printer.print("/// Whether the decoder calls [`on_$n$`](Self::on_$n$).\n",
                      {{"n", slot.name}});
        printer.print("const WANT_$n$: bool = false;\n", {{"n", slot.name}});
        printer.print(handler_doc(slot));
        printer.print("#[inline(always)]\n");
        printer.print(
            "fn on_$n$(&mut self, value: $t$) -> "
            "::core::result::Result<::rapidproto::stream::Flow, "
            "::rapidproto::DecodeError> { ::core::result::Result::Ok(::rapidproto::stream::Flow::"
            "Continue) }\n",
            {{"n", slot.name}, {"t", stream_slot_value_type(table, slot, "'a", false)}});
    }
    // The unknown-field handler; emit_stream_unknown_arm decides which fields reach it.
    printer.print("/// Whether the decoder calls [`on_unknown`](Self::on_unknown).\n");
    printer.print("const WANT_UNKNOWN: bool = false;\n");
    printer.print("/// Handles a field the schema does not declare.\n");
    printer.print("#[inline(always)]\n");
    printer.print(
        "fn on_unknown(&mut self, value: ::rapidproto::stream::UnknownField<'a>) -> "
        "::core::result::Result<::rapidproto::stream::Flow, ::rapidproto::DecodeError> "
        "{ ::core::result::Result::Ok(::rapidproto::stream::Flow::Continue) }\n");
    printer.outdent();
    printer.print("}\n");
}

// Deliver one occurrence to the handler, passing an `Err` out of `decode` and honoring an early
// stop: `match visitor.on_<name>(<value>)? { Flow::Stop => return Ok(Flow::Stop), .. }`.
void emit_stream_dispatch(Printer& printer, const std::string& name, const std::string& value) {
    printer.print("match visitor.on_$n$($v$)? {\n", {{"n", name}, {"v", value}});
    printer.indent();
    printer.print(
        "::rapidproto::stream::Flow::Stop => "
        "return ::core::result::Result::Ok(::rapidproto::stream::Flow::Stop),\n");
    printer.print("::rapidproto::stream::Flow::Continue => {}\n");
    printer.outdent();
    printer.print("}\n");
}

// Deliver each varint of the packed payload `rp_p` to `on_<name>`, as `conv` of the raw value
// `rp_v`, read with `wire::PackedVarints`.
void emit_packed_varints_loop(Printer& printer, const std::string& name, const std::string& conv) {
    printer.print("let mut rp_pv = ::rapidproto::wire::PackedVarints::new(rp_p);\n");
    printer.print("loop {\n");
    printer.indent();
    printer.print("let rp_v = match rp_pv.read() {\n");
    printer.indent();
    printer.print("::core::result::Result::Ok(::core::option::Option::Some(v)) => v,\n");
    printer.print("::core::result::Result::Ok(::core::option::Option::None) => break,\n");
    printer.print(
        "::core::result::Result::Err(k) => return ::core::result::Result::Err("
        "::rapidproto::DecodeError::new(k)),\n");
    printer.outdent();
    printer.print("};\n");
    emit_stream_dispatch(printer, name, conv);
    printer.outdent();
    printer.print("}\n");
}

// Read one map-entry component (field 1 = key, field 2 = value) from `rp_ent` into `local`: a
// length-delimited key or value (string, bytes) or a scalar or enum, the last one winning. A
// message value isn't read here; the caller's own arm captures its payload bytes.
void emit_stream_map_component(Printer& printer, const NameTable& table, const FieldNode& field,
                               const std::string& local) {
    printer.print("$k$ => {\n", {{"k", raw_tag_key(field.number, scalar_wire_variant(field))}});
    printer.indent();
    if (scalar_wire_variant(field) == "Len") {
        emit_len_read(printer, "rp_ent");
    } else {
        emit_scalar_value_read(printer, field, "rp_ent", VarintRead::Inline);
    }
    printer.print("$l$ = $c$;\n", {{"l", local}, {"c", scalar_convert_expr(table, field)}});
    printer.outdent();
    printer.print("}\n");
}

// Open the `match rp_tagkey` arm for raw key `key`, guarded by the slot's `V::WANT_<name>`. The
// guard is a constant, so an arm the visitor does not select compiles away and its field falls to
// the `_` catch-all, which skips it: one skip site in the loop for every unselected field.
void emit_stream_arm_open(Printer& printer, const std::string& key, const std::string& name) {
    printer.print("$k$ if V::WANT_$n$ => {\n", {{"k", key}, {"n", name}});
    printer.indent();
}

void emit_stream_arm_close(Printer& printer) {
    printer.outdent();
    printer.print("}\n");
}

// Decode one map entry, its tag consumed, and deliver `(key, value)` to the handler; the map's arm
// and probe share it. An inner loop reads the key (1) and value (2): an absent key or value is
// zero, unknown entry fields are skipped, and a repeated key or value keeps the last, a message
// value included (the arena decoder fails there). A message value is delivered as its type's stream
// struct over its payload, possibly empty, any other value by value.
void emit_stream_map_body(Printer& printer, const NameTable& table, const StreamSlot& slot) {
    const MapFieldNode& map = *slot.map;
    const FieldNode key = map_key_field(map);
    const FieldNode val = map_value_field(map);

    emit_len_read(printer, "rp_rest");  // the entry payload -> rp_p
    printer.print("let mut rp_key: $t$ = $d$;\n",
                  {{"t", stream_value_type(table, key, "'a", false)},
                   {"d", field_default_expr(table, key, nullptr)}});
    if (val.is_message_type) {
        printer.print("let mut rp_val: &'a [u8] = &[];\n");
    } else {
        printer.print("let mut rp_val: $t$ = $d$;\n",
                      {{"t", stream_value_type(table, val, "'a", false)},
                       {"d", field_default_expr(table, val, nullptr)}});
    }
    printer.print("let mut rp_ent: &'a [u8] = rp_p;\n");
    printer.print("loop {\n");
    printer.indent();
    emit_peek_hub(printer, "rp_ent", "rp_etag");
    printer.print("match rp_tagkey {\n");
    printer.indent();
    emit_stream_map_component(printer, table, key, "rp_key");
    if (val.is_message_type) {
        printer.print("$k$ => {\n", {{"k", raw_tag_key(val.number, message_field_wire(val))}});
        printer.indent();
        emit_msg_payload_read(printer, val, "rp_ent");  // -> rp_p
        printer.print("rp_val = rp_p;\n");
        printer.outdent();
        printer.print("}\n");
    } else {
        emit_stream_map_component(printer, table, val, "rp_val");
    }
    printer.print("_ => {\n");
    printer.indent();
    emit_skip_field_body(printer, "rp_ent");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");  // match
    printer.outdent();
    printer.print("}\n");  // loop
    const std::string value_expr =
        val.is_message_type ? message_path(table, val.resolved_type_fqn) + "::rp_new(rp_val)"
                            : "rp_val";
    emit_stream_dispatch(printer, slot.name, "(rp_key, " + value_expr + ")");
}

// One occurrence of a non-map field, its tag consumed: read the value and deliver it, a message or
// group as its type's stream struct `<Sub>::rp_new(payload)`. The arm and the probe share it.
void emit_stream_value_body(Printer& printer, const NameTable& table, const StreamSlot& slot) {
    const FieldNode& field = *slot.field;
    if (field.is_message_type) {
        const std::string path = message_path(table, field.resolved_type_fqn);
        emit_msg_payload_read(printer, field, "rp_rest");
        emit_stream_dispatch(printer, slot.name, path + "::rp_new(rp_p)");
        return;
    }
    if (scalar_wire_variant(field) == "Len") {
        emit_len_read(printer, "rp_rest");
    } else {
        emit_scalar_value_read(printer, field, "rp_rest", VarintRead::Inline);
    }
    emit_stream_dispatch(printer, slot.name, scalar_convert_expr(table, field));
}

// A packed run of a repeated numeric field, its tag consumed: deliver each element. The `match` arm
// and the probe share it.
void emit_stream_packed_body(Printer& printer, const NameTable& table, const StreamSlot& slot) {
    const FieldNode& field = *slot.field;
    const std::string conv = scalar_convert_expr(table, field);
    emit_len_read(printer, "rp_rest");
    if (scalar_wire_variant(field) == "Varint") {
        emit_packed_varints_loop(printer, slot.name, conv);
        return;
    }
    printer.print("while !rp_p.is_empty() {\n");
    printer.indent();
    emit_scalar_value_read(printer, field, "rp_p");
    emit_stream_dispatch(printer, slot.name, conv);
    printer.outdent();
    printer.print("}\n");
}

// The wire form one occurrence of a slot's field arrives in: `Len` for a map entry, the message
// wire for a message or group, else the scalar's (for a repeated numeric, its unpacked element's).
std::string stream_slot_wire(const StreamSlot& slot) {
    if (slot.map != nullptr) {
        return "Len";
    }
    return slot.field->is_message_type ? message_field_wire(*slot.field)
                                       : scalar_wire_variant(*slot.field);
}

// Whether the slot is a repeated numeric field, which can also arrive as a packed run.
bool stream_slot_packable(const StreamSlot& slot) {
    return slot.field != nullptr && is_packable_repeated(*slot.field);
}

int stream_slot_number(const StreamSlot& slot) {
    return slot.map != nullptr ? slot.map->number : slot.field->number;
}

// The `match rp_tagkey` arm(s) for one slot in the decode driver, each reading and delivering (the
// catch-all skips an unselected field, see `emit_stream_arm_open`). A repeated numeric field gets
// an unpacked arm and a packed arm.
void emit_stream_arm(Printer& printer, const NameTable& table, const StreamSlot& slot) {
    const int number = stream_slot_number(slot);
    emit_stream_arm_open(printer, raw_tag_key(number, stream_slot_wire(slot)), slot.name);
    if (slot.map != nullptr) {
        emit_stream_map_body(printer, table, slot);
    } else {
        emit_stream_value_body(printer, table, slot);
    }
    emit_stream_arm_close(printer);
    if (stream_slot_packable(slot)) {
        emit_stream_arm_open(printer, raw_tag_key(number, "Len"), slot.name);
        emit_stream_packed_body(printer, table, slot);
        emit_stream_arm_close(printer);
    }
}

// Field-order threading for the streaming decoder: the arena prologue's probe chain over the same
// fields (see `emit_threaded_prologue` for the scope, why it is straight-line and why it threads
// more than the C++ decoders). A probed field the visitor selects is delivered; one it doesn't is
// skipped through `skip_field` with its constant tag, which folds to that wire type's skip. A
// well-ordered message with few selected fields then costs one tag compare per field, with no
// `match` and no wire-type switch at run time. The hub loop after it decodes whatever the chain
// didn't consume.
void emit_stream_prologue(Printer& printer, const NameTable& table,
                          const std::vector<StreamSlot>& slots) {
    std::vector<const StreamSlot*> items;
    for (const StreamSlot& slot : slots) {
        bool threadable = false;
        if (slot.map != nullptr) {
            threadable = is_threadable_map(*slot.map);
        } else if (slot.field->is_repeated) {
            threadable = is_threadable_repeated(*slot.field);
        } else {
            threadable = codegen::is_threadable_singular(*slot.field);
        }
        if (threadable) {
            items.push_back(&slot);
        }
    }
    std::sort(items.begin(), items.end(), [](const StreamSlot* a, const StreamSlot* b) {
        return stream_slot_number(*a) < stream_slot_number(*b);
    });
    const auto probe = [&](const StreamSlot& slot, const std::string& wire, bool self_loop,
                           auto&& body) {
        const int number = stream_slot_number(slot);
        emit_probe_open(printer, number, wire, self_loop);
        printer.print("if V::WANT_$n$ {\n", {{"n", slot.name}});
        printer.indent();
        body();
        printer.outdent();
        printer.print("} else {\n");
        printer.indent();
        emit_skip_field_body(printer, "rp_rest", raw_tag_key(number, wire));
        printer.outdent();
        printer.print("}\n");
        emit_probe_close(printer);
    };
    for (const StreamSlot* slot : items) {
        const bool self_loop = slot->map != nullptr || slot->field->is_repeated;
        probe(*slot, stream_slot_wire(*slot), self_loop, [&] {
            if (slot->map != nullptr) {
                emit_stream_map_body(printer, table, *slot);
            } else {
                emit_stream_value_body(printer, table, *slot);
            }
        });
        if (stream_slot_packable(*slot)) {
            // One packed run (a second falls to the hub loop).
            probe(*slot, "Len", /*self_loop=*/false,
                  [&] { emit_stream_packed_body(printer, table, *slot); });
        }
    }
}

// The `_ =>` catch-all. A field number the schema declares (regular field, oneof member or map) is
// skipped: an unselected field, whose guarded arm compiled away, or one with a wrong wire type. An
// undeclared number goes to the `unknown` handler when it is selected, as an `UnknownField` with
// its value bytes, and is skipped otherwise.
void emit_stream_unknown_arm(Printer& printer, const MessageNode& msg) {
    std::string known;
    const auto note = [&](std::int64_t number) {
        if (!known.empty()) {
            known += " | ";
        }
        known += std::to_string(number);
    };
    for (const FieldNode& field : msg.fields) {
        note(field.number);
    }
    for (const OneofNode& oneof : msg.oneofs) {
        for (const FieldNode& field : oneof.fields) {
            note(field.number);
        }
    }
    for (const MapFieldNode& map : msg.map_fields) {
        note(map.number);
    }
    printer.print("_ => {\n");
    printer.indent();
    // A message without fields declares no numbers, so every field is unknown; gate on the flag
    // alone there, since an empty `matches!(.., )` pattern doesn't parse.
    if (known.empty()) {
        printer.print("if V::WANT_UNKNOWN {\n");
    } else {
        printer.print("if V::WANT_UNKNOWN && !::core::matches!(rp_tagkey >> 3, $k$) {\n",
                      {{"k", known}});
    }
    printer.indent();
    printer.print("let rp_before = rp_rest;\n");
    emit_skip_field_body(printer, "rp_rest");
    printer.print(
        "let rp_u = ::rapidproto::stream::UnknownField::new(rp_tagkey, "
        "&rp_before[..rp_before.len() - rp_rest.len()]);\n");
    emit_stream_dispatch(printer, "unknown", "rp_u");
    printer.outdent();
    printer.print("} else {\n");
    printer.indent();
    emit_skip_field_body(printer, "rp_rest");
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n");
}

// Emit the stream struct `pub struct Msg<'a>` (`Msg::new(bytes)?.decode(visitor)`) with its
// `Debug`, `new`, `rp_new` and `bytes`, and the decode driver: the probes, then the hub loop, each
// arm gated on its field's `WANT_` const.
void emit_stream_decode(Printer& printer, const NameTable& table, const MessageNode& msg,
                        const std::vector<StreamSlot>& slots) {
    printer.print(
        "/// An encoded `$proto$` message, read field by field with [`decode`](Self::decode).\n");
    printer.print("#[derive(Clone, Copy)]\n");
    printer.print("pub struct $M$<'a> {\n");
    printer.indent();
    printer.print("rp_input: &'a [u8],\n");
    printer.outdent();
    printer.print("}\n\n");
    // A stream struct hasn't decoded anything, so `Debug` prints only how many bytes it holds.
    printer.print("impl ::core::fmt::Debug for $M$<'_> {\n");
    printer.indent();
    printer.print(kDebugFmt);
    printer.indent();
    printer.print("rp_f.debug_struct($n$).field(\"len\", &self.rp_input.len()).finish()\n",
                  {{"n", debug_name(table, msg)}});
    printer.outdent();
    printer.print("}\n");
    printer.outdent();
    printer.print("}\n\n");
    printer.print("impl<'a> $M$<'a> {\n");
    printer.indent();
    // The size check sits here, not in `decode`: a handler decodes a sub-message through the same
    // `decode`, so a check there would run at every level.
    printer.print(
        "/// Wraps an encoded message.\n"
        "///\n"
        "/// Fails with `ErrorKind::InputTooLarge` if `input` is longer than `u32::MAX` bytes.\n");
    printer.print("#[inline(always)]\n");
    printer.print(
        "pub fn new(input: &'a [u8]) -> ::core::result::Result<$M$<'a>, "
        "::rapidproto::DecodeError> {\n");
    printer.indent();
    emit_input_size_check(printer, "input");
    printer.print("::core::result::Result::Ok($M$ { rp_input: input })\n");
    printer.outdent();
    printer.print("}\n\n");
    // The stream struct a parent hands its handler for a sub-message, part of an input `new`
    // already checked. Visible to the whole stream tree, so parents in other modules can build it,
    // and to nothing else.
    printer.print("#[inline(always)]\n");
    printer.print(
        "pub(in $root$::stream) fn rp_new(rp_input: &'a [u8]) -> $M$<'a> { $M$ { rp_input } }\n\n",
        {{"root", table.root}});
    // The message body without its length prefix, the bytes the arena `decode` takes.
    // `$bytes_arena$` (see generate_stream) points to the arena decoder when the file has one.
    printer.print("/// Returns the encoded message.\n$bytes_arena$");
    printer.print("#[inline(always)]\n");
    printer.print("pub fn bytes(&self) -> &'a [u8] { self.rp_input }\n\n");
    printer.print(
        "/// Decodes the message and passes each selected field to `visitor`.\n"
        "///\n"
        "/// Returns `Flow::Stop` if a handler stopped the decode. Fails if a handler returns an\n"
        "/// error or the message is malformed. A sub-message is checked only when a handler\n"
        "/// decodes it, and a packed field or map entry only when the field has a handler.\n");
    printer.print(
        "pub fn decode<V: $Vis$<'a>>(self, mut visitor: V) "
        "-> ::core::result::Result<::rapidproto::stream::Flow, ::rapidproto::DecodeError> {\n");
    printer.indent();
    printer.print("let mut rp_rest: &'a [u8] = self.rp_input;\n");
    emit_stream_prologue(printer, table, slots);
    printer.print("loop {\n");
    printer.indent();
    emit_peek_hub(printer, "rp_rest", "rp_tag");
    printer.print("match rp_tagkey {\n");
    printer.indent();
    for (const StreamSlot& slot : slots) {
        emit_stream_arm(printer, table, slot);
    }
    emit_stream_unknown_arm(printer, msg);
    printer.outdent();
    printer.print("}\n");  // match
    printer.outdent();
    printer.print("}\n");  // loop
    printer.print("::core::result::Result::Ok(::rapidproto::stream::Flow::Continue)\n");
    printer.outdent();
    printer.print("}\n");  // decode
    printer.outdent();
    printer.print("}\n");  // impl
}

// The per-message `<name>_stream!` macro, whose contract generator.hpp's generate_stream states.
// Every module on its path from `$crate` must be visible to the caller.
//
// Each public arm, `{ .. }` or `(&mut state; { .. })`, hands the runtime's `stream_visitor!` the
// visitor trait, the keys and, per key, its handler and four calls of the `@r` arms below (one arm
// per field plus `unknown`). The calls name this macro by its full path, since `stream_visitor!`
// can't repeat a path per key and a one-segment alias would resolve in the caller's scope.
// `stream_visitor!` holds the per-field boilerplate once. A fallback `@r` arm turns a mistyped key
// into a `compile_error!` listing the valid keys. A call expands to O(k) for k selected fields, at
// a depth that doesn't depend on k (see `stream_visitor!`); the definition is O(N).
//
// The `#[doc(inline)] pub use` that re-exports the hidden name (stream_export_name) at the module
// path binds only the macro namespace. It doesn't clash with a same-named module (E0255), such as
// `foo_stream` holding the nested types of `message FooStream` beside `message Foo`. The `@r`
// calls go through that path: in `include!`d code, the deny-by-default lint
// `macro_expanded_macro_exports_accessed_by_absolute_paths` rejects `$crate::<hidden>!`.
void emit_stream_macro(Printer& printer, const NameTable& table, const MessageNode& msg,
                       const std::vector<StreamSlot>& slots, const std::string& macro_name) {
    const std::string module =
        "$" + tree_module_path(table, "stream", table.messages.at(msg.fqn).module);
    printer.set("mac", macro_name);
    printer.set("def", stream_export_name(table.root, msg));
    printer.set("self", module + "::" + macro_name);
    printer.set("rt", stream_runtime_path(table));
    printer.set("trait", module + "::" + table.messages.at(msg.fqn).visitor_name);
    std::string valid_keys = slots.empty() ? "use " : "use one of ";  // for the fallback's error
    for (const StreamSlot& slot : slots) {
        valid_keys += '`';
        valid_keys += slot.name;
        valid_keys += "`, ";
    }
    valid_keys += "`unknown`";
    printer.set("valid", valid_keys);

    printer.print(
        "/// Builds an implementation of [`$Vis$`] from handlers, one per selected field.\n"
        "///\n"
        "/// With `$mac$! { field => |value| .. }`, each handler captures its own state.\n"
        "/// With `$mac$!(&mut state; { field => |state, value| .. })`, the handlers share\n"
        "/// `state`. The key `unknown` selects the fields the schema does not declare.\n");

    printer.print("#[doc(hidden)]\n#[macro_export]\n");
    printer.print("macro_rules! $def$ {\n");
    printer.indent();
    printer.print(
        "($$($$f:ident => $$c:expr),* $$(,)?) => { $rt$::stream_visitor!($trait$<'rp_a>, "
        "[$$($$f),*], [], $$($$f [$self$!(@r bound 'rp_a $$f)] [$self$!(@r ctor '_ $$f)] "
        "[$self$!{@r item 'rp_a $$f}] [$self$!(@r check '_ $$f)] => $$c,)*) };\n");
    printer.print(
        "($$s:expr; {$$($$f:ident => $$c:expr),* $$(,)?}) => { $rt$::stream_visitor!("
        "$trait$<'rp_a>, [$$($$f),*], [$$s], $$($$f [$self$!(@r bound 'rp_a $$f)] "
        "[$self$!(@r ctor2 '_ $$f)] [$self$!{@r item2 'rp_a $$f}] [$self$!(@r check '_ $$f)] "
        "=> $$c,)*) };\n");
    // One row per selectable field: an arm with its key, the trait const and method it overrides,
    // and its value type at the lifetime `$l`, which the entry arms set to `'rp_a` for the impl and
    // `'_` for the constructor.
    const auto row = [&](const std::string& key, const std::string& want, const std::string& type) {
        printer.print(
            "(@r $$m:ident $$l:lifetime $k$) => { $rt$::stream_visitor!{@$$m $k$ $w$ on_$k$: $t$} "
            "};\n",
            {{"k", key}, {"w", want}, {"t", type}});
    };
    for (const StreamSlot& slot : slots) {
        row(slot.name, "WANT_" + slot.name, stream_slot_value_type(table, slot, "$l", true));
    }
    row("unknown", "WANT_UNKNOWN", stream_runtime_path(table) + "::stream::UnknownField<$l>");
    // Fallback: a key that matched none of the field arms above is a mistyped field, or a field
    // written as in the schema when its key was escaped (`type` for `type_`). Name it and list the
    // keys in one error, instead of a "no rules expected" error at each `@r` call made for it.
    // Must come after every field arm.
    printer.print(
        "(@r $$m:ident $$l:lifetime $$bad:ident) => { $rt$::stream_visitor!{@no $$m "
        "::core::compile_error!(::core::concat!(\"`$mac$!` takes no field `\", "
        "::core::stringify!($$bad), \"`; $valid$\"))} };\n");
    printer.outdent();
    printer.print("}\n");
    printer.print("#[doc(inline)]\npub use $def$ as $mac$;\n");
}

// Emit one message's streaming decoder: the visitor trait, the stream struct with its decode
// driver, and the builder macro. `macro_name` is pre-deduped against siblings.
void emit_stream_message(Printer& printer, const NameTable& table, const MessageNode& msg,
                         const std::string& macro_name) {
    const std::vector<StreamSlot> slots = collect_stream_slots(msg);
    printer.set("M", table.messages.at(msg.fqn).type_name);
    printer.set("Vis", table.messages.at(msg.fqn).visitor_name);
    printer.set("mac_hint", macro_name);
    printer.set("proto", proto_name(msg.fqn));
    emit_stream_visitor_trait(printer, table, slots);
    printer.print("\n");
    emit_stream_decode(printer, table, msg, slots);
    printer.print("\n");
    emit_stream_macro(printer, table, msg, slots, macro_name);
}

// Recursively emit the streaming decoders for a list of sibling messages: each message, followed,
// when it has nested messages, by a `pub mod <submodule>` (the table's name, as in the arena tree)
// holding the nested decoders. Builder-macro names (`<snake>_stream`) are deduped among siblings,
// since macros share one namespace.
void emit_stream_messages(Printer& printer, const NameTable& table,
                          const std::vector<const MessageNode*>& msgs) {
    std::unordered_set<std::string> macro_names;
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        if (i != 0) {
            printer.print("\n");
        }
        const std::string macro_name = dedup_ident(
            macro_names,
            to_snake_case(ident_identity(table.messages.at(msgs[i]->fqn).type_name)) + "_stream");
        emit_stream_message(printer, table, *msgs[i], macro_name);
        if (!msgs[i]->nested_messages.empty()) {
            printer.print("\n");
            emit_nested_module_open(printer, table.messages.at(msgs[i]->fqn).submodule, *msgs[i]);
            emit_stream_messages(printer, table, addrs(msgs[i]->nested_messages));
            printer.outdent();
            printer.print("}\n");
        }
    }
}

// Emit the `stream` subtree for one package node: this package's message decoders, then a
// `pub mod <component>` per sub-package that has any, as `emit_arena_node` does.
void emit_stream_node(Printer& printer, const NameTable& table, const PkgTrie& node) {
    emit_stream_messages(printer, table, node_messages(node));
    for (const auto& [component, child] : node.children) {
        if (!subtree_has_messages(child)) {
            continue;
        }
        printer.print("\n");
        emit_package_module_open(printer, child);
        emit_stream_node(printer, table, child);
        printer.outdent();
        printer.print("}\n");
    }
}

// Goes on every top-level generated item, so that including a generated file adds no diagnostics to
// the user's crate. `warnings` covers every lint the crate has at warning level. The other names
// cover a crate that raises a lint to `deny`: the lints a private include trips, including clippy's
// restriction lints, two of which (`allow_attributes`, `allow_attributes_without_reason`) this
// attribute itself trips. Naming a lint the crate forbids is a hard error (E0453) even if the lint
// would not fire, so a crate that forbids one of these, such as `unused_variables` or any
// restriction lint, cannot include generated code. Nothing else is named for that reason. A crate
// that denies an unnamed lint, such as `missing_docs` on a public include, can add its own allow
// around the include.
constexpr const char* kModuleLints =
    "#[allow(warnings, dead_code, unused_imports, unused_macros, unused_mut, unused_variables, "
    "nonstandard_style, unreachable_pub, single_use_lifetimes, unused_qualifications, clippy::all, "
    "clippy::pedantic, clippy::nursery, clippy::restriction)]\n";

// The version of the contract between generated code and the runtime. The runtime's `rp_abi!` macro
// accepts only this number, and its comment in rust/rapidproto/src/lib.rs says when to bump both.
constexpr int kGeneratedAbi = 3;

// A module of compile-time checks on the file.
std::string file_checks(const std::string& module_path) {
    Printer printer;
    printer.print(kModuleLints);
    printer.print("#[doc(hidden)]\nmod rp_check {\n");
    printer.indent();
    // Fails unless the runtime accepts this code's version number. A runtime older than the check
    // has no `rp_abi!`, and the comment on the line is then the only hint, so it must fit an
    // 80-column error.
    printer.print("::rapidproto::rp_abi!($abi$); // rapidproto must match rapidproto-build.\n",
                  {{"abi", std::to_string(kGeneratedAbi)}});
    // Fails unless the file is included at `module_path`, by reaching its own private constant
    // through that path. Nothing else checks the path of a file whose types never refer to each
    // other, whose macros would then fail at their first call, possibly in another crate. The
    // comment shares the path's line because rustc shows that line in the error.
    printer.print("const C: () = ();\n");
    printer.print(
        "const _: () = $p$::rp_check::C; // This path must be where this file is included.\n",
        {{"p", module_path}});
    printer.outdent();
    printer.print("}\n");
    return printer.str();
}

}  // namespace

std::string generate_common(const std::vector<const FileNode*>& files, bool serde) {
    const PkgTrie root = [&] {
        PkgTrie trie = build_pkg_trie(files);
        assign_emitted_names(trie);
        return trie;
    }();
    if (!subtree_has_enums(root)) {
        return {};
    }
    const NameTable table = build_name_table(root);
    Printer printer;
    printer.print("/// The schema's enums.\n");
    printer.print(kModuleLints);
    printer.print("pub mod common {\n");
    printer.indent();
    emit_common_node(printer, table, root, serde);
    printer.outdent();
    printer.print("}\n");
    return printer.str();
}

std::vector<std::pair<std::string, std::string>> arena_type_paths(
    const std::vector<const FileNode*>& files, const std::string& module_path) {
    PkgTrie root = build_pkg_trie(files);
    assign_emitted_names(root);
    NameTable table = build_name_table(root);
    table.root = module_path;
    table.tree = "arena";
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(table.messages.size());
    for (const auto& [fqn, names] : table.messages) {
        out.emplace_back(fqn, message_path(table, fqn));
    }
    return out;
}

std::string generate_arena(const std::vector<const FileNode*>& files, const LayoutSet& layouts,
                           const FieldModes& modes, bool serde, const std::string& module_path) {
    PkgTrie root = build_pkg_trie(files);
    if (!subtree_has_messages(root)) {
        return {};
    }
    assign_emitted_names(root);
    NameTable table = build_name_table(root);
    table.root = module_path;
    table.tree = "arena";
    Printer printer;
    printer.print("/// Arena decoders, which decode the whole message into an arena.\n");
    printer.print(kModuleLints);
    printer.print("pub mod arena {\n");
    printer.indent();
    emit_arena_node(printer, table, root, modes, layouts, stored_inline(layouts), serde);
    printer.outdent();
    printer.print("}\n");
    return printer.str();
}

std::string generate_stream(const std::vector<const FileNode*>& files,
                            const std::string& module_path, bool arena) {
    PkgTrie root = build_pkg_trie(files);
    if (!subtree_has_messages(root)) {
        return {};
    }
    assign_emitted_names(root);
    NameTable table = build_name_table(root);
    table.root = module_path;
    table.tree = "stream";
    Printer printer;
    // The rest of a stream struct's `bytes()` doc (emit_stream_decode).
    printer.set(
        "bytes_arena",
        arena ? "///\n/// To decode a sub-message whole, pass these bytes to the arena decoder's "
                "`decode`.\n"
              : "");
    // The runtime's module of this name, for the macros (stream_runtime_path), which can expand in
    // a crate with no direct `rapidproto` dependency. It sits beside the trees, out of reach of any
    // schema name.
    printer.print(kModuleLints);
    printer.print("#[doc(hidden)]\npub use ::rapidproto::rp_rt;\n\n");
    printer.print("/// Streaming decoders, which pass the fields you select to your handlers.\n");
    printer.print(kModuleLints);
    printer.print("pub mod stream {\n");
    printer.indent();
    emit_stream_node(printer, table, root);
    printer.outdent();
    printer.print("}\n");
    return printer.str();
}

std::string generate_file(const std::vector<const FileNode*>& files, const LayoutSet& layouts,
                          const FieldModes& modes, const RustOptions& options) {
    // The banner records the decode profile: its id and normalized drop, raw and unknown lines.
    // Unlike the C++ headers, the file needs no per-profile namespace: two generations included in
    // one module fail to compile on duplicate modules.
    std::string banner = "// @generated by rapidproto-build. DO NOT EDIT.\n";
    if (modes.active()) {
        banner += "// Decode profile " + modes.profile_id + ":\n";
        for (const std::string& line : modes.normalized) {
            banner += "//   " + line + "\n";
        }
    }
    std::string out = banner + "\n" + file_checks(options.module_path);
    const auto append = [&out](const std::string& tree) {
        if (!tree.empty()) {
            out += "\n" + tree;
        }
    };
    append(generate_common(files, options.serde));
    if (options.arena) {
        append(generate_arena(files, layouts, modes, options.serde, options.module_path));
    }
    if (options.stream) {
        append(generate_stream(files, options.module_path, options.arena));
    }
    return out;
}

}  // namespace rapidproto::rustgen
