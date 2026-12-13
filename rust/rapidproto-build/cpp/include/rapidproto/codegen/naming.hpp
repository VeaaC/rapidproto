#pragma once

// C++ naming for the generators: the name table (CppNameTable), built in one pass over the
// resolved file set, and the rules behind it (sanitize(), the namespace prefix, the roots). The
// stream and arena generators, the debug dumper (through the arena table) and rapidprotoc's main
// use it. It doesn't use the resolver's SymbolTable, which knows nothing of C++.
//
// This header and naming.cpp are copied into rust/rapidproto-build/cpp/ with emit.hpp (see there).

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "rapidproto/ast.hpp"

namespace rapidproto::codegen {

// Make `name` unique within `taken` by appending `_` until it is, then record and return it. A
// trailing `_` keeps it a lexically valid identifier, though appending one to a name that ends in
// `_` makes `__`, which [lex.name] reserves. Only the C++ generators use it; rustgen has
// dedup_ident, which compares identifiers rather than spellings, so `r#type` meets `type`.
inline std::string dedup_suffix(std::unordered_set<std::string>& taken, std::string name) {
    while (!taken.insert(name).second) {
        name += '_';
    }
    return name;
}

// A C++ identifier for every message, enum and nameable member of a message, colliding with
// nothing, so declarations and references agree. Two hazards:
//   1. A namespace-relative reference can be shadowed by a sibling and bind to the wrong type, so
//      every type is referenced by its `::`-rooted absolute name (`absolute`).
//   2. Distinct proto names can sanitize to one identifier (fields `decode` and `decode_`, or a
//      nested type `int` beside a field `int_`) and redeclare a member, so each scope dedups its
//      members by appending `_` (`local`).
// A message's scope is seeded with the class's own name, then takes, in order: nested enums,
// nested messages, fields (the streaming tag types and the arena accessors), oneofs (the arena
// reader shares the scope) and maps. Nested types go first so they keep their plain sanitized
// names where possible, which keeps absolute references stable.
struct CppNameTable {
    std::unordered_map<std::string, std::string> absolute;  // type fqn -> "::a::b::Local"
    std::unordered_map<const void*, std::string> local;     // member node -> unqualified C++ id
    // Message fqn -> the namespace the message is emitted in, the message_namespace() of its
    // defining file (a nested message is a class member, so it shares its top-level parent's).
    // The FQN can't give it back, since nothing in `a.b.C` marks where the package ends and the
    // nesting starts. The debug dumper qualifies its cross-file calls with it.
    std::unordered_map<std::string, std::string> type_ns;
    std::string ns_prefix;  // C++ namespace prefix prepended to every root (never empty)
    // The model root for this table's messages, "arena" or "stream", between the prefix and the
    // package: `<prefix>::<model>::<pkg>::Msg`. Enums aren't under it; they're shared and live at
    // `<prefix>::common::<pkg>` (kCommonRoot). Must be one valid C++ identifier, since it is used
    // as is rather than passed through namespace_of.
    std::string model_namespace;
};

// Build the name table for the resolved set. `all_files` is the whole set, a file's imports before
// it, so a reference into an imported file gets that file's dedup-stable name. When it's empty,
// only `file` is indexed, which is enough when `file` references no other file's types.
// `ns_prefix` is a `::`-joined C++ namespace (effective_ns_prefix's result); empty means the
// default. `model_namespace` is kArenaRoot or kStreamRoot and has no default, so a caller can't
// leave it out by mistake.
//
// Top-level names are deduplicated per package across the whole set, since that is the scope
// they're emitted into, in the order claim_toplevel_ids (naming.cpp) gives. So an id can be
// escaped because of a name in another file, and adding a file to the set can change a sibling's
// id: generating one package in separate runs can leave headers that disagree. Build the table
// once per set and reuse it for every file's generate_header.
CppNameTable build_cpp_names(const FileNode& file, const std::vector<FileNode>& all_files,
                             std::string ns_prefix, std::string model_namespace);

// The absolute C++ name for a resolved type FQN, as the AST spells it (`.pkg.Name`). analyze()
// resolves every type reference and the table indexes every type in the set, so after analyze() a
// miss is a bug in this library. There's no correct name to guess, since messages and enums sit
// under different roots and an FQN doesn't say which it names. So a miss returns an undeclared
// identifier carrying the FQN, and the bug shows up as a compile error where the type is used.
std::string cpp_type_name(const CppNameTable& names, std::string_view fqn);

// A message's C++ name relative to the namespace it is emitted in ("Outer::Inner"), or the absolute
// name for anything else. The arena oneof readers' handler checks name types this way: they are
// emitted per member, the head `<prefix>::<model>::<package>::` is the same for every message in a
// file, and repeating it on every check makes a large schema's header much larger.
std::string relative_type_name(const CppNameTable& names, std::string_view fqn);

// proto package "a.b.c" -> C++ namespace "a::b::c" (empty package -> ""), each component sanitized.
std::string namespace_of(std::string_view package);

// Why `component` can't be one dot-separated piece of a --namespace-prefix, worded to follow its
// name ("is a C++ keyword"), or "" if it can. `first` marks the leading component, which lands in
// the global namespace, where every identifier starting with `_` is reserved: `_x` is refused there
// and accepted after a dot.
//
// A prefix is an instruction and a package is data. A package goes through sanitize(), because a
// schema's author can't be asked to avoid C++ keywords. A prefix the user typed is emitted as typed
// (effective_ns_prefix) or refused here, never renamed, since a namespace the user didn't ask for
// is as wrong as refusing one that compiles. So it accepts the member-reserved words sanitize()
// escapes (`decode`, `Value`, ...): they clash only with generated class members and work as
// namespace names.
std::string ns_prefix_component_problem(std::string_view component, bool first);

// Join two C++ namespace fragments with "::", dropping empties ("" + "a::b" -> "a::b").
std::string join_ns(std::string_view a, std::string_view b);

// The root segment for what both decoders share, between the prefix and the package; today that is
// the schema's enums. Renaming it changes every generated enum's name. It needs no `rp_`, since it
// sits above every package and no proto name can reach it.
inline constexpr std::string_view kCommonRoot = "common";

// The model root segments, the two legal values of `CppNameTable::model_namespace`.
inline constexpr std::string_view kArenaRoot = "arena";
inline constexpr std::string_view kStreamRoot = "stream";

// The default --namespace-prefix, for the CLI and the library entry points. The CMake helper passes
// the flag only when NAMESPACE_PREFIX is set, so it gets this default too; headers generated under
// different prefixes can't see each other's types.
inline constexpr std::string_view kDefaultNsPrefix = "rp";

// The prefix a generator uses: the dot-separated components joined with `::`, each as typed unless
// it is a keyword, `std`, a macro name or starts with `rp_` (naming.cpp's
// sanitize_prefix_component, a safety net for library callers), or the default for an empty
// prefix. The CLI refuses an empty prefix instead (cli::parse_args); a library caller who leaves
// the argument off gets the default rather than the three roots at global scope.
std::string effective_ns_prefix(std::string_view prefix);

// The namespace a decoder header opens for its messages,
// `<ns_prefix>::<model_namespace>::<package>` (e.g. "rp::stream::pkg"). The name table and the
// generators both use it, so a decoder's `namespace` line always matches the absolute names in
// `names`.
std::string message_namespace(const CppNameTable& names, const FileNode& file);

// The namespace the common header opens for this file's enums, `<ns_prefix>::common::<package>`. It
// doesn't depend on the model, so both decoders alias one enum type.
std::string enum_namespace(const CppNameTable& names, const FileNode& file);

// A proto name as a C++ identifier: `_` is appended to a keyword, `std`, a name starting with `rp_`
// (the generators' own names), a macro name (expands_as_macro, which covers every `RP_` name), or a
// generated member's name (the streaming tag members Value, Key, kNumber and kName, and decode()).
// It doesn't dedup; the ids in `CppNameTable::local` are this plus dedup_suffix. Call it for names
// the table doesn't hold, such as enum values.
std::string sanitize(std::string_view name);

// Whether this identifier would expand as a macro (`EOF` -> `(-1)`, `RP_FLATTEN` -> an attribute).
// Call it on any identifier a generator builds from a proto name: when the name never went through
// sanitize() (arenagen's oneof visit-tag struct), and when a sanitized id is transformed afterwards
// (`capitalize()` turns the unescaped `rP_x` into `RP_x` for the map entry type). It checks less
// than sanitize(), because a tag struct may be called `Value` or `decode`, and escaping those
// would rename working API.
bool expands_as_macro(std::string_view name);

}  // namespace rapidproto::codegen
