#include "rapidproto/codegen/naming.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"

namespace rapidproto::codegen {

namespace {

// The keywords, plus `std`: wrong in every role, a namespace included, so this set also governs a
// --namespace-prefix component (member_reserved doesn't).
const std::unordered_set<std::string_view>& cpp_reserved() {
    static const std::unordered_set<std::string_view> kSet = {
        "alignas",
        "alignof",
        "and",
        "and_eq",
        "bitand",
        "bitor",
        "compl",
        "not",
        "not_eq",
        "or",
        "or_eq",
        "xor",
        "xor_eq",
        "asm",
        "auto",
        "bool",
        "break",
        "case",
        "catch",
        "char",
        "char16_t",
        "char32_t",
        "class",
        "const",
        "constexpr",
        "continue",
        "decltype",
        "default",
        "delete",
        "do",
        "double",
        "else",
        "enum",
        "explicit",
        "export",
        "extern",
        "false",
        "float",
        "for",
        "friend",
        "goto",
        "if",
        "inline",
        "int",
        "long",
        "mutable",
        "namespace",
        "new",
        "noexcept",
        "nullptr",
        "operator",
        "private",
        "protected",
        "public",
        "register",
        "return",
        "short",
        "signed",
        "sizeof",
        "static",
        "struct",
        "switch",
        "template",
        "this",
        "throw",
        "true",
        "try",
        "typedef",
        "typeid",
        "typename",
        "union",
        "unsigned",
        "using",
        "virtual",
        "void",
        "volatile",
        "wchar_t",
        "while",
        "thread_local",
        "const_cast",
        "dynamic_cast",
        "reinterpret_cast",
        "static_assert",
        "static_cast",
        // C++20 keywords. The library targets C++17, but a generated header is often compiled as
        // C++20, where a field named `concept` or `requires` is an error.
        "char8_t",
        "concept",
        "consteval",
        "constinit",
        "co_await",
        "co_return",
        "co_yield",
        "requires",
        // `std`: generated code writes `std::int32_t`, `std::string_view` and `std::optional`
        // without a leading `::`, so a proto name that becomes a C++ type or namespace would shadow
        // it: a message or enum at any depth, a streaming field or map tag struct, an arena
        // oneof-member tag struct, or a package component (unescaped, `package std` would open
        // `rp::arena::std` and capture every unrooted `std::` under the root). An arena accessor
        // named `std` would be harmless, since a nested-name-specifier looks only at namespaces,
        // types and class templates, but one reserved set serves every role.
        "std",
    };
    return kSet;
}

// Names that clash only with a generated member, so they're reserved for proto names and nothing
// else; a namespace called `decode` or `Value` compiles.
//
//  - Value, Key, kNumber, kName: a streaming field named `Value` emits
//    `struct Value { using Value = ...; }`, whose member redeclares the injected-class-name.
//  - decode: the generated decode() method (a same-named streaming tag or arena accessor clashes).
//
// These clash by redeclaration. The one name that shadows something the output looks up unrooted
// is `std`, which sits in cpp_reserved() because it's wrong as a namespace too. `rp_dump_detail`
// is out of reach through the `rp_` rule, and the model roots by position, above every package.
// The generators' other names either start with `rp_` (the parameter packs `rp_Callbacks` and
// `rp_Fs`, the aliases `rp_T` and `rp_Tag`) or are deduped per class by arenagen's
// build_synth_names (`<Map>Entry`, the oneof visit-tag struct, `has_unknown_fields()`, `m_`
// storage). Add a name here only when it's public API a user writes and so can't take the prefix.
const std::unordered_set<std::string_view>& member_reserved() {
    static const std::unordered_set<std::string_view> kSet = {
        "Value", "Key", "kNumber", "kName", "decode",
    };
    return kSet;
}

}  // namespace

std::string sanitize(std::string_view name) {
    std::string out(name);
    // A proto name starting with `rp_` gets a `_`, which keeps it apart from the generators' fixed
    // `rp_` names (decode()'s locals, `rp_span`, `rp_bytes()`), none of which ends in `_`. The
    // arena decoder's per-field locals (`rp_acc_<id>`) can match one, which is harmless because it
    // names types `::`-rooted.
    if (name.rfind("rp_", 0) == 0 || cpp_reserved().count(name) != 0 ||
        member_reserved().count(name) != 0 || expands_as_macro(name)) {
        out += '_';
    }
    return out;
}

// Kept apart from the reserved sets above because it also applies to names sanitize() never sees,
// such as arenagen's oneof visit-tag struct (a struct called `EOF` expands to `(-1)`).
bool expands_as_macro(std::string_view name) {
    // The runtime's `RP_` macros (`RP_FLATTEN`, `RP_NOINLINE`) by prefix, so new ones are covered,
    // plus a list of common C and C++ macros. A generated header is included after whatever the
    // user's code included, so the list guards against macros the user may have: `ERROR`, `TRUE`
    // and `FALSE` come from windows.h, `NAN` and `INFINITY` from <cmath>, and nothing rapidproto
    // includes defines them. The list covers names a SCREAMING_SNAKE enum value is likely to hit,
    // not every macro.
    //
    // Two groups break whatever the user includes, so they're listed:
    //  - <cstdint>'s macros (but not glibc's `*_WIDTH` family, such as `SIZE_WIDTH`, which
    //    `_GNU_SOURCE`, on by default for C++ on Linux, turns on), since every generated header
    //    includes <cstdint>. The limit macros (`INT32_MAX`, `SIZE_MAX`, ...) expand anywhere; the
    //    function-like `INT8_C(x)` family expands where the name is followed by `(`, as in an
    //    accessor declaration (`std::int32_t INT8_C() const`) or a generated constructor.
    //  - `linux` and `unix`: gcc and clang predefine them in GNU mode, the default when no `-std`
    //    is given. They're lowercase, so a package or field of that name hits them:
    //    `namespace linux` and `int linux;` become `namespace 1` and `int 1;`.
    // The runtime's own includes define many more that aren't listed: `assert` (<cassert>),
    // `offsetof` (<cstddef>), in the dumper's header <climits>'s limits (`INT_MAX`, `LONG_MAX`,
    // ...) through dump_runtime.hpp, and on glibc, through libstdc++'s <string> and <cstdlib>,
    // <cerrno>'s `E*` codes, `BIG_ENDIAN`, `LITTLE_ENDIAN`, the `LC_*` locale categories,
    // `FD_SETSIZE` and others.
    //
    // enum_prefix_strippable keeps the prefix on an enum whose stripped name would land here, so
    // one `*_ERROR` value keeps its whole enum's full names.
    static const std::unordered_set<std::string_view> kMacros = {
        "EOF",
        "NULL",
        "NAN",
        "INFINITY",
        "ERROR",
        "TRUE",
        "FALSE",
        "BUFSIZ",
        "EXIT_SUCCESS",
        "EXIT_FAILURE",
        "RAND_MAX",
        "SEEK_SET",
        "SEEK_CUR",
        "SEEK_END",
        "errno",
        "stdin",
        "stdout",
        "stderr",
        "linux",
        "unix",
        // <cstdint>, included by every generated header (see above).
        "INT8_MIN",
        "INT16_MIN",
        "INT32_MIN",
        "INT64_MIN",
        "INT8_MAX",
        "INT16_MAX",
        "INT32_MAX",
        "INT64_MAX",
        "UINT8_MAX",
        "UINT16_MAX",
        "UINT32_MAX",
        "UINT64_MAX",
        "INT_LEAST8_MIN",
        "INT_LEAST16_MIN",
        "INT_LEAST32_MIN",
        "INT_LEAST64_MIN",
        "INT_LEAST8_MAX",
        "INT_LEAST16_MAX",
        "INT_LEAST32_MAX",
        "INT_LEAST64_MAX",
        "UINT_LEAST8_MAX",
        "UINT_LEAST16_MAX",
        "UINT_LEAST32_MAX",
        "UINT_LEAST64_MAX",
        "INT_FAST8_MIN",
        "INT_FAST16_MIN",
        "INT_FAST32_MIN",
        "INT_FAST64_MIN",
        "INT_FAST8_MAX",
        "INT_FAST16_MAX",
        "INT_FAST32_MAX",
        "INT_FAST64_MAX",
        "UINT_FAST8_MAX",
        "UINT_FAST16_MAX",
        "UINT_FAST32_MAX",
        "UINT_FAST64_MAX",
        "INTPTR_MIN",
        "INTPTR_MAX",
        "UINTPTR_MAX",
        "INTMAX_MIN",
        "INTMAX_MAX",
        "UINTMAX_MAX",
        "PTRDIFF_MIN",
        "PTRDIFF_MAX",
        "SIZE_MAX",
        "SIG_ATOMIC_MIN",
        "SIG_ATOMIC_MAX",
        "WCHAR_MIN",
        "WCHAR_MAX",
        "WINT_MIN",
        "WINT_MAX",
        "INT8_C",
        "INT16_C",
        "INT32_C",
        "INT64_C",
        "INTMAX_C",
        "UINT8_C",
        "UINT16_C",
        "UINT32_C",
        "UINT64_C",
        "UINTMAX_C",
    };
    return name.rfind("RP_", 0) == 0 || kMacros.count(name) != 0;
}

namespace {

// The name for a resolved type FQN missing from the name table: an undeclared identifier carrying
// the FQN, so the generator bug fails to compile where the type is used (see cpp_type_name).
std::string unresolved_type_name(std::string_view fqn) {
    std::string out = "rp_type_not_in_name_table__";
    for (const char ch : fqn) {
        out += (ch == '.') ? '_' : ch;
    }
    return out;
}
// Ids claimed before the main pass, by node. Only top-level enums and messages are claimed, so only
// index_file reads this; the per-class pass below doesn't take it. It's a map of its own because
// `names.local` holds every scope's ids, and claiming through it would let a claim skip a scope's
// own dedup unnoticed.
using ClaimedIds = std::unordered_map<const void*, std::string>;

// Records a scope member's collision-free C++ id into `names`: sanitize the proto name, then append
// `_` until it is unique among `taken` (this scope's already-used identifiers). Returns the id.
const std::string& assign_id(CppNameTable& names, std::unordered_set<std::string>& taken,
                             const void* node, std::string_view raw) {
    return names.local.emplace(node, dedup_suffix(taken, sanitize(raw))).first->second;
}

// index_file's version of assign_id: a top-level node keeps the id claim_toplevel_ids gave it,
// which is already in its scope's taken set, so deduping it again would add a `_`. Every top-level
// enum and message is claimed, so the lookup can't miss.
const std::string& assign_toplevel_id(CppNameTable& names, const ClaimedIds& claimed,
                                      const void* node) {
    return names.local.emplace(node, claimed.at(node)).first->second;
}

// `abs` is the message's full `::a::b::C` name and `enum_abs` the same path under the common root.
// `msg_ns` is the bare `a::b` namespace the top-level scope is emitted in, which a nested message
// shares as a class member (see CppNameTable::type_ns). A swap shows up in every golden.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void index_message(CppNameTable& names, const MessageNode& message, const std::string& abs,
                   const std::string& enum_abs, const std::string& msg_ns) {
    std::unordered_set<std::string> taken;
    // Seed with the class's own name: C++ forbids a member named like its class ([class.mem]), and
    // protoc accepts `message Outer { message Outer {} }`. The parent keeps its name; the child is
    // deduped.
    taken.insert(names.local.at(&message));
    std::vector<std::pair<const MessageNode*, std::string>> children;
    // A nested enum is defined in the common header's mirror (emit_enum_mirror), so its absolute
    // name is under the common root. It still takes its id from this scope, because each decoder
    // aliases it inside the class (`using E = ...;`), where it must not clash with a member.
    for (const auto& nested_enum : message.enums) {
        names.absolute.emplace(
            nested_enum.fqn,
            enum_abs + "::" + assign_id(names, taken, &nested_enum, nested_enum.name));
    }
    std::vector<std::string> child_enum_abs;
    for (const auto& nested : message.nested_messages) {
        const std::string id = assign_id(names, taken, &nested, nested.name);
        std::string child_abs = abs;
        child_abs.append("::").append(id);
        names.absolute.emplace(nested.fqn, child_abs);
        names.type_ns.emplace(nested.fqn, msg_ns);
        std::string child_enums = enum_abs;
        child_enums.append("::").append(id);
        child_enum_abs.push_back(std::move(child_enums));
        children.emplace_back(&nested, std::move(child_abs));
    }
    for (const auto& field : message.fields) {
        assign_id(names, taken, &field, field.name);
    }
    for (const auto& oneof : message.oneofs) {
        // The oneof gets an id too: arenagen emits a reader method named after it, in the class
        // scope with everything else here, the class's own name included, which
        // `message config { oneof config { ... } }` (protoc-valid) would otherwise collide with.
        assign_id(names, taken, &oneof, oneof.name);
        for (const auto& field : oneof.fields) {
            assign_id(names, taken, &field, field.name);
        }
    }
    for (const auto& map : message.map_fields) {
        assign_id(names, taken, &map, map.name);
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
        index_message(names, *children[i].first, children[i].second, child_enum_abs[i], msg_ns);
    }
}

// Dedup scopes for namespace-scope names, keyed by package namespace and shared by every file of
// the package, since that's the namespace the names land in. With a scope per file, an escape in
// one file could take a name a sibling file uses (`enum decode` -> `decode_` beside a
// `message decode_`), which collides in any translation unit that includes both headers.
using TakenByNamespace = std::unordered_map<std::string, std::unordered_set<std::string>>;

// Group 1 of claim_toplevel_ids: one file's package components, each claimed in its parent
// package's scope.
void claim_package_components(const CppNameTable& names, const FileNode& file,
                              TakenByNamespace& taken_by_ns) {
    std::string parent;  // the dotted package prefix seen so far ("" = global scope)
    std::string component;
    const auto claim_component = [&] {
        if (component.empty()) {
            return;
        }
        taken_by_ns[join_ns(names.ns_prefix, namespace_of(parent))].insert(sanitize(component));
        if (!parent.empty()) {
            parent += '.';
        }
        parent += component;
        component.clear();
    };
    for (const char ch : file.package) {
        if (ch == '.') {
            claim_component();
        } else {
            component += ch;
        }
    }
    claim_component();
}

// Claim every namespace-scope id in the file set up front, in four groups:
//
//   1. Package components, into their parent package's scope. A child package's id comes from
//      sanitize() alone, since every file naming it must agree, so it never yields. A top-level
//      type whose sanitized id lands on it moves instead: `package a.linux` opens
//      `namespace linux_` inside `a`, where a sibling file's `message linux_` (protoc-valid, the
//      proto names differ) would redeclare that namespace as a class under every model root, and
//      its enum mirror would merge into the package's namespace in the common header. protoc
//      rejects a type and a package with the same proto name, so a package blocks a type only
//      through a sanitize() escape.
//   2. Literals, the names sanitize() leaves alone, so a user's spelling wins where it can:
//      `message decode_` keeps `decode_` and `enum decode` moves to `decode__`.
//   3. Literals whose id was taken, escalated with `_` ahead of every escape.
//   4. Escapes, the names sanitize() changed, escalated with `_` until free.
//
// Each group runs in proto FQN order, so the ids don't depend on the order files arrive in. Two
// packages that sanitize to one namespace (`p.decode` and `p.decode_`) share one scope; both
// spellings compile, and a literal that meets an identical one earlier in FQN order joins group 3.
// index_file then finds every top-level node claimed; nested scopes keep their per-class dedup.
void claim_toplevel_ids(const CppNameTable& names, const std::vector<const FileNode*>& files,
                        TakenByNamespace& taken_by_ns, ClaimedIds& claimed) {
    // 1. Package components.
    for (const FileNode* file : files) {
        claim_package_components(names, *file, taken_by_ns);
    }

    // One entry per top-level type, FQN-sorted once for groups 2-4.
    struct Claimant {
        const void* node;
        const std::string* raw;
        const std::string* fqn;
        std::unordered_set<std::string>* taken;
    };
    std::vector<Claimant> literals;
    std::vector<Claimant> escapes;
    // Messages and enums share one scope per package namespace, though they sit under different
    // roots. That keeps ids independent of the model, so the arena and streaming runs agree on the
    // common header, and keeps an enum's id equal to its alias in the decoder header.
    for (const FileNode* file : files) {
        std::unordered_set<std::string>& taken =
            taken_by_ns[join_ns(names.ns_prefix, namespace_of(file->package))];
        const auto collect = [&](const void* node, const std::string& raw, const std::string& fqn) {
            (sanitize(raw) == raw ? literals : escapes).push_back({node, &raw, &fqn, &taken});
        };
        for (const auto& node : file->enums) {
            collect(&node, node.name, node.fqn);
        }
        for (const auto& message : file->messages) {
            collect(&message, message.name, message.fqn);
        }
    }
    const auto by_fqn = [](const Claimant& a, const Claimant& b) { return *a.fqn < *b.fqn; };
    std::sort(literals.begin(), literals.end(), by_fqn);
    std::sort(escapes.begin(), escapes.end(), by_fqn);

    // 2. Literals; one whose id is already taken waits for group 3.
    std::vector<Claimant> blocked;
    for (const Claimant& entry : literals) {
        if (entry.taken->insert(*entry.raw).second) {
            claimed.emplace(entry.node, *entry.raw);
        } else {
            blocked.push_back(entry);
        }
    }
    // 3. Blocked literals, then 4. escapes, escalated with `_` until free. Start at sanitize(raw)
    // itself: an uncontested escape keeps it (`enum decode` alone is `decode_`, as inside a class),
    // and a blocked literal's sanitize(raw) == raw is already taken, so it escalates.
    for (const std::vector<Claimant>* group : {&blocked, &escapes}) {
        for (const Claimant& entry : *group) {
            claimed.emplace(entry.node, dedup_suffix(*entry.taken, sanitize(*entry.raw)));
        }
    }
}

// Index one file's namespace-scope members (top-level enums + messages, recursing into nested
// scopes) into `names`.
void index_file(CppNameTable& names, const FileNode& file, const ClaimedIds& claimed) {
    const std::string msg_ns = message_namespace(names, file);
    const std::string msg_root = "::" + msg_ns;
    const std::string enum_ns = enum_namespace(names, file);
    const std::string enum_root = "::" + enum_ns;
    std::vector<std::pair<const MessageNode*, std::string>> tops;
    for (const auto& node : file.enums) {
        names.absolute.emplace(node.fqn,
                               enum_root + "::" + assign_toplevel_id(names, claimed, &node));
    }
    for (const auto& message : file.messages) {
        std::string abs = msg_root + "::" + assign_toplevel_id(names, claimed, &message);
        names.absolute.emplace(message.fqn, abs);
        names.type_ns.emplace(message.fqn, msg_ns);
        tops.emplace_back(&message, std::move(abs));
    }
    for (const auto& [message, abs] : tops) {
        // The mirror path for a top-level message: same id, common root instead of the model root.
        index_message(names, *message, abs, enum_root + "::" + names.local.at(message), msg_ns);
    }
}

}  // namespace

namespace {

// Split `dotted` on '.', run each component through `escape`, join with "::".
template <typename Escape>
std::string dotted_to_ns(std::string_view dotted, Escape escape) {
    std::string out;
    std::string component;
    const auto flush = [&] {
        if (!component.empty()) {
            if (!out.empty()) {
                out += "::";
            }
            out += escape(component);
            component.clear();
        }
    };
    for (const char ch : dotted) {
        if (ch == '.') {
            flush();
        } else {
            component += ch;
        }
    }
    flush();
    return out;
}

// The escape for a --namespace-prefix component. Whatever ns_prefix_component_problem accepts
// passes unchanged, so it's emitted as typed. For library callers, who skip that check, it's a
// partial safety net: keywords, `std`, macro names and `rp_` names get a `_`, but reserved
// identifiers (`__x`, `_X`) and `rapidproto` pass as typed, so a library caller owns the validity
// of what it passes.
std::string sanitize_prefix_component(const std::string& name) {
    std::string out(name);
    if (name.rfind("rp_", 0) == 0 || cpp_reserved().count(name) != 0 || expands_as_macro(name)) {
        out += '_';
    }
    return out;
}

}  // namespace

std::string namespace_of(std::string_view package) {
    // No `rapidproto` special case: a package of that name lands at `<prefix>::arena::rapidproto`,
    // below the roots, and can't merge with the runtime's `::rapidproto`. Only a prefix component
    // could, and ns_prefix_component_problem refuses that.
    return dotted_to_ns(package, [](const std::string& component) { return sanitize(component); });
}

std::string join_ns(std::string_view a, std::string_view b) {
    if (a.empty()) {
        return std::string(b);
    }
    if (b.empty()) {
        return std::string(a);
    }
    return std::string(a) + "::" + std::string(b);
}

std::string message_namespace(const CppNameTable& names, const FileNode& file) {
    return join_ns(join_ns(names.ns_prefix, names.model_namespace), namespace_of(file.package));
}

std::string ns_prefix_component_problem(std::string_view component, bool first) {
    // Not `sanitize(component) != component`: sanitize() also escapes the member-reserved names,
    // which work as namespaces (see the header).
    if (component == "std") {
        return "is the standard library's name";
    }
    if (cpp_reserved().count(component) != 0) {
        return "is a C++ keyword";
    }
    // The generator's own prefixes: `rp_` names its internals (rp_dump_detail and others) and `RP_`
    // the runtime's macros, so a prefix starting with either can collide with a name the output
    // adds. Checked before the macro rule, which matches every `RP_` name and would give a macro
    // reason instead.
    if (component.rfind("rp_", 0) == 0 || component.rfind("RP_", 0) == 0) {
        return "uses RapidProto's own '" + std::string(component.substr(0, 3)) + "' prefix";
    }
    if (expands_as_macro(component)) {
        return "is a macro name";
    }
    // Reserved to the implementation in every scope: a leading `__`, or `_` and a capital. The
    // predefined macros are among them (`--namespace-prefix=__LINE__` would emit
    // `namespace __LINE__::common::pkg`, which can't compile), and no list keeps up with every
    // toolchain's. Only the leading form is checked, though [lex.name] reserves `__` anywhere.
    // sanitize() doesn't escape proto names of this shape.
    if (component.rfind("__", 0) == 0 ||
        (component.size() >= 2 && component[0] == '_' &&
         std::isupper(static_cast<unsigned char>(component[1])) != 0)) {
        return "is reserved to the C++ implementation";
    }
    // The first component is a global name, where [lex.name] reserves every identifier starting
    // with `_`; later ones need only the rule above (`my._x` is fine).
    if (first && !component.empty() && component[0] == '_') {
        return "starts with '_', which only a later component may";
    }
    if (component == "rapidproto") {
        // A package of this name is harmless under the roots, but a prefix component would put
        // generated code in a namespace named like the runtime's, where an unqualified
        // `rapidproto::` in hand-written code near it resolves to the wrong one.
        return "names the RapidProto runtime";
    }
    return {};
}

std::string effective_ns_prefix(std::string_view prefix) {
    return dotted_to_ns(prefix.empty() ? kDefaultNsPrefix : prefix, sanitize_prefix_component);
}

std::string enum_namespace(const CppNameTable& names, const FileNode& file) {
    return join_ns(join_ns(names.ns_prefix, kCommonRoot), namespace_of(file.package));
}

CppNameTable build_cpp_names(const FileNode& file, const std::vector<FileNode>& all_files,
                             std::string ns_prefix, std::string model_namespace) {
    CppNameTable names;
    // Substituted here as well as in the convenience overloads: this is a public entry point, and
    // an empty prefix would put the roots `arena`, `stream` and `common` at global scope, a layout
    // the CLI and the CMake helper refuse.
    names.ns_prefix = ns_prefix.empty() ? namespace_of(kDefaultNsPrefix) : std::move(ns_prefix);
    names.model_namespace = std::move(model_namespace);
    // One set of dedup scopes for the whole file set, so files sharing a package see each other's
    // ids. claim_toplevel_ids settles contested top-level names in FQN order, so the ids don't
    // depend on file order and are the same across files and models.
    TakenByNamespace taken_by_ns;
    ClaimedIds claimed;
    std::vector<const FileNode*> file_set;
    if (all_files.empty()) {
        file_set.push_back(&file);
    } else {
        for (const auto& dep : all_files) {  // includes `file`
            file_set.push_back(&dep);
        }
    }
    claim_toplevel_ids(names, file_set, taken_by_ns, claimed);
    for (const FileNode* dep : file_set) {
        index_file(names, *dep, claimed);
    }
    return names;
}

std::string cpp_type_name(const CppNameTable& names, std::string_view fqn) {
    const auto found = names.absolute.find(std::string(fqn));
    // A miss is a bug in this library; see naming.hpp.
    return found != names.absolute.end() ? found->second : unresolved_type_name(fqn);
}

std::string relative_type_name(const CppNameTable& names, std::string_view fqn) {
    std::string absolute = cpp_type_name(names, fqn);
    const auto it = names.type_ns.find(std::string(fqn));
    if (it == names.type_ns.end()) {
        return absolute;  // not a message (or an unresolved reference): nothing to strip.
    }
    const std::string head = "::" + it->second + "::";
    return absolute.rfind(head, 0) == 0 ? absolute.substr(head.size()) : absolute;
}

}  // namespace rapidproto::codegen
