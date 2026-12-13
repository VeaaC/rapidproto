// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#include "rapidproto/arenagen/layout.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "rapidproto/arena_runtime.hpp"
#include "rapidproto/arenagen/modes.hpp"
#include "rapidproto/ast.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/runtime.hpp"  // kMaxFieldNumber (the static_assert pin below)

namespace rapidproto::arenagen {
namespace {

// In-memory sizes of the runtime storage types the layout assumes. The ArenaString and view sizes
// are asserted against arena_runtime.hpp below. kPtrSize is 8 whatever the target; for a 32-bit
// target only the plan's sizes and offsets are off, since the compiler lays out the members.
constexpr std::size_t kPtrSize = 8;
constexpr std::size_t kPtrAlign = 8;
constexpr std::size_t kStringSize = 12;  // ArenaString (borrowed view: char[8] ptr + uint32 len)
constexpr std::size_t kStringAlign = 4;
constexpr std::size_t kViewSize = 12;  // ArrayView<T> / MapView<E> = {char[8] ptr, uint32 size}
constexpr std::size_t kViewAlign = 4;
constexpr std::size_t kEnumSize = 4;  // enums stored as their int32 underlying value
constexpr std::size_t kEnumAlign = 4;
constexpr std::size_t kDiscSize = 1;  // oneof discriminant: a uint8 member index (0 = none)
constexpr std::size_t kDiscAlign = 1;
constexpr int kBitsPerByte = 8;  // mask-word sizing: bits per byte and per uint64 word
constexpr int kBitsPerWord = 64;
constexpr std::size_t kBytesPerWord = 8;
// Caps the planner's recursion along chains of message references (`M2 { M1 f; } M3 { M2 f; }`
// ...), whose length a protoc-valid schema doesn't bound, unlike nesting (kMaxParseDepth). Past
// the cap a sub-message is stored behind a pointer, as at a cycle's back edge: the layout stays
// correct, only less compact. Only a chain declared wrapper first recurses deeply; one declared
// bottom-up is served from the memo at depth 2 at most. Real schemas stay far below the cap.
constexpr std::size_t kMaxChainDepth = 200;
static_assert(sizeof(ArenaString) == kStringSize && alignof(ArenaString) == kStringAlign);
static_assert(sizeof(ArrayView<int>) == kViewSize && alignof(ArrayView<int>) == kViewAlign);
static_assert(sizeof(MapView<ArenaString>) == kViewSize &&
              alignof(MapView<ArenaString>) == kViewAlign);
// ast.hpp keeps its own copy of the largest field number so it needn't include the wire layer.
// This file sees both, so it pins that they agree.
static_assert(kMaxMessageFieldNumber == static_cast<std::int32_t>(kMaxFieldNumber));

std::size_t align_up(std::size_t n, std::size_t align) {
    return (n + align - 1) & ~(align - 1);  // align is always a power of two here
}

// Scalar keyword -> {in-memory size, align, is bool}, for the numeric types and bool; string and
// bytes become an ArenaString instead. Returns null for any other keyword. Resolution guarantees
// that the planner passes only scalar keywords here, so callers dereference after a debug assert.
// The layout dump labels a scalar member with its keyword, this table's key, so the two can't
// drift.
struct ScalarInfo {
    std::size_t size;
    std::size_t align;
    bool is_bool;
};
const ScalarInfo* scalar_info(std::string_view type) {
    static const std::map<std::string_view, ScalarInfo> kTable = {
        {"int32", {4, 4, false}},   {"sint32", {4, 4, false}},   {"sfixed32", {4, 4, false}},
        {"uint32", {4, 4, false}},  {"fixed32", {4, 4, false}},  {"int64", {8, 8, false}},
        {"sint64", {8, 8, false}},  {"sfixed64", {8, 8, false}}, {"uint64", {8, 8, false}},
        {"fixed64", {8, 8, false}}, {"float", {4, 4, false}},    {"double", {8, 8, false}},
        {"bool", {1, 1, true}},
    };
    const auto it = kTable.find(type);
    return it != kTable.end() ? &it->second : nullptr;
}

bool is_string_field(const FieldNode& field) {
    return !field.is_message_type && !field.is_enum_type &&
           (field.type_name == "string" || field.type_name == "bytes");
}

// The element storage label for a repeated field (the array holds these by value).
std::string elem_repr(const FieldNode& field) {
    if (field.is_message_type || field.is_enum_type) {
        return field.resolved_type_fqn;
    }
    if (is_string_field(field)) {
        return "ArenaString";
    }
    return {field.type_name.begin(), field.type_name.end()};  // scalar keywords label themselves
}

// The padding-minimizing slot order: alignment, then size, both descending, then the tiebreak (a
// field or map number, a oneof's first member number, kMaskTiebreak for the mask) and a per-slot
// sequence. The only padding is at the end of the struct, because every member's size is a
// multiple of its alignment (classify_oneof rounds a union up to its alignment) and alignments
// are powers of two in descending order: once the cursor is aligned for one class, it stays
// aligned through it and into the next.
struct Slot {
    std::size_t size;
    std::size_t align;
    long long tiebreak;  // field number, or a sentinel
    int seq;             // final disambiguator for a total order
    std::size_t* out;    // where to write the assigned offset
};

// The overall size + alignment of a laid-out struct (order_slots' result).
struct StructExtent {
    std::size_t size;
    std::size_t align;
};

// Sorts `slots` into the padding-minimizing order, writes each slot's offset through its `out`
// pointer, and returns the struct's overall {size, align}.
StructExtent order_slots(std::vector<Slot>& slots) {
    std::sort(slots.begin(), slots.end(), [](const Slot& a, const Slot& b) {
        if (a.align != b.align) {
            return a.align > b.align;
        }
        if (a.size != b.size) {
            return a.size > b.size;
        }
        if (a.tiebreak != b.tiebreak) {
            return a.tiebreak < b.tiebreak;
        }
        return a.seq < b.seq;
    });
    std::size_t cursor = 0;
    std::size_t max_align = 1;
    for (const Slot& slot : slots) {
        const std::size_t off = align_up(cursor, slot.align);
        *slot.out = off;
        cursor = off + slot.size;
        max_align = std::max(max_align, slot.align);
    }
    return {cursor == 0 ? 1 : align_up(cursor, max_align),
            max_align};  // empty struct is 1 byte in C++
}

// Slot tiebreak (sorts within an alignment/size class): a field/map number, else 0.
constexpr long long kMaskTiebreak = 0x7fffffffLL;  // sorts the mask word last within its class
long long member_tiebreak(const MemberPlan& m) {
    if (m.field != nullptr) {
        return m.field->number;
    }
    if (m.map_field != nullptr) {
        return m.map_field->number;
    }
    return 0;
}

class Planner {
public:
    Planner(const SymbolTable& index, const LayoutOptions& options)
        : m_index(index), m_opts(options) {}

    const MessageLayout& layout_for(const std::string& fqn) {
        if (const auto it = m_memo.find(fqn); it != m_memo.end()) {
            return it->second;
        }
        const auto node = m_index.messages.find(fqn);
        // Precondition: `fqn` is a known message; every caller checks membership first or passes
        // an FQN the symbol table registered. If that breaks, a debug build asserts and a release
        // build returns an empty layout rather than dereference end().
        assert(node != m_index.messages.end() && "layout_for: fqn must be a registered message");
        if (node == m_index.messages.end()) {
            static const MessageLayout kEmpty{};
            return kEmpty;
        }
        return compute(*node->second);
    }

private:
    // Refs to long-lived inputs; the Planner is a short-lived, non-copied compute helper.
    // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
    const SymbolTable& m_index;
    const LayoutOptions& m_opts;
    // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
    std::map<std::string, MessageLayout> m_memo;
    std::set<std::string> m_visiting;

    // The storage decision for a message-typed field: inlined by value when fixed-size and small,
    // else behind an arena pointer.
    struct Store {
        FieldKind kind;
        std::size_t size;
        std::size_t align;
    };
    Store classify_message(const std::string& target_fqn) {
        // A target still being computed is a cycle back-edge -> pointer (and never fixed-size).
        // A reference chain at kMaxChainDepth (m_visiting holds the in-flight chain) -> pointer
        // too, bounding the recursion; the target's own layout is computed later, memoized.
        if (m_visiting.size() < kMaxChainDepth && m_visiting.find(target_fqn) == m_visiting.end() &&
            m_index.messages.find(target_fqn) != m_index.messages.end()) {
            const MessageLayout& target = layout_for(target_fqn);
            if (target.fixed_size && target.size <= m_opts.inline_submsg_cutoff) {
                return {FieldKind::InlineFixedSubMsg, target.size, target.align};
            }
        }
        return {FieldKind::PointerSubMsg, kPtrSize, kPtrAlign};
    }

    // Classifies a oneof member as byte storage (a union packs no bits), filling `member` in place.
    void classify_byte_member(const FieldNode& field, OneofMemberPlan& member) {
        if (field.is_message_type) {
            const Store store = classify_message(field.resolved_type_fqn);
            member.kind = store.kind;
            member.size = store.size;
            member.align = store.align;
            member.repr = field.resolved_type_fqn;
            member.target_fqn = field.resolved_type_fqn;
        } else if (field.is_enum_type) {
            member.kind = FieldKind::InlineEnum;
            member.size = kEnumSize;
            member.align = kEnumAlign;
            member.repr = field.resolved_type_fqn;
            member.target_fqn = field.resolved_type_fqn;
        } else if (is_string_field(field)) {
            member.kind = FieldKind::BorrowString;
            member.size = kStringSize;
            member.align = kStringAlign;
            member.repr = "ArenaString";
        } else {
            const ScalarInfo* info = scalar_info(field.type_name);
            assert(info != nullptr && "resolved non-message/enum field must be a known scalar");
            member.kind = FieldKind::InlineScalar;
            member.size = info->size;
            member.align = info->align;
            member.repr = std::string(field.type_name);
        }
    }

    [[nodiscard]] FieldMode mode_of(const FieldNode& field) const {
        if (m_opts.modes == nullptr) {
            return FieldMode::Materialize;
        }
        const auto it = m_opts.modes->fields.find(&field);
        return it != m_opts.modes->fields.end() ? it->second : FieldMode::Materialize;
    }
    [[nodiscard]] FieldMode mode_of(const MapFieldNode& map) const {
        if (m_opts.modes == nullptr) {
            return FieldMode::Materialize;
        }
        const auto it = m_opts.modes->maps.find(&map);
        return it != m_opts.modes->maps.end() ? it->second : FieldMode::Materialize;
    }

    // A `raw` member's storage: the message field's payload, borrowed from the input, for the field
    // type's own decode(). Singular, it is an ArenaString whose null data means absent, like a null
    // sub-message pointer; a present empty payload still points into the input. So it takes no
    // mask bit. Repeated, it is an ArrayView<ArenaString> with one payload per element. target_fqn
    // names the payload's type for the dump; the planner doesn't look into that type.
    static MemberPlan raw_member(const FieldNode& field) {
        MemberPlan plan;
        plan.field = &field;
        plan.kind = FieldKind::Raw;
        // Singular and repeated raw have the same size and alignment.
        static_assert(kStringSize == kViewSize && kStringAlign == kViewAlign);
        plan.size = kStringSize;
        plan.align = kStringAlign;
        plan.repr = field.is_repeated ? "ArrayView<ArenaString>" : "ArenaString";
        plan.target_fqn = field.resolved_type_fqn;
        return plan;
    }

    MemberPlan classify_field(const FieldNode& field) {
        MemberPlan plan;
        plan.field = &field;
        if (field.is_repeated) {
            plan.kind = FieldKind::Repeated;
            plan.size = kViewSize;
            plan.align = kViewAlign;
            plan.repr = "ArrayView<" + elem_repr(field) + ">";
            if (field.is_message_type || field.is_enum_type) {
                plan.target_fqn = field.resolved_type_fqn;
            }
            return plan;
        }
        if (field.is_message_type) {
            const Store store = classify_message(field.resolved_type_fqn);
            plan.kind = store.kind;
            plan.size = store.size;
            plan.align = store.align;
            plan.repr = field.resolved_type_fqn;
            plan.target_fqn = field.resolved_type_fqn;
        } else if (field.is_enum_type) {
            plan.kind = FieldKind::InlineEnum;
            plan.size = kEnumSize;
            plan.align = kEnumAlign;
            plan.repr = field.resolved_type_fqn;
            plan.target_fqn = field.resolved_type_fqn;
        } else if (is_string_field(field)) {
            plan.kind = FieldKind::BorrowString;
            plan.size = kStringSize;
            plan.align = kStringAlign;
            plan.repr = "ArenaString";
        } else {
            const ScalarInfo* info = scalar_info(field.type_name);
            assert(info != nullptr && "resolved non-message/enum field must be a known scalar");
            plan.kind = FieldKind::InlineScalar;
            plan.repr = std::string(field.type_name);
            if (info->is_bool) {
                plan.is_bool = true;  // a value bit, not a byte
            } else {
                plan.size = info->size;
                plan.align = info->align;
            }
        }
        return plan;
    }

    EntryPlan build_entry(const MapFieldNode& map) {
        EntryPlan entry;
        // Key: an integral/string scalar (string -> ArenaString, else inline numeric; bool is
        // legal and takes the scalar path); never float/message.
        std::size_t key_size = 0;
        std::size_t key_align = 0;
        if (map.key_type == "string" || map.key_type == "bytes") {
            entry.key_kind = FieldKind::BorrowString;
            entry.key_repr = "ArenaString";
            key_size = kStringSize;
            key_align = kStringAlign;
        } else {
            const ScalarInfo* info = scalar_info(map.key_type);
            assert(info != nullptr && "a map key must be a known scalar");
            entry.key_kind = FieldKind::InlineScalar;
            entry.key_repr = std::string(map.key_type);
            key_size = info->size;
            key_align = info->align;
        }
        // Value: a synthetic FieldNode-like classification (scalar/enum/message), byte storage.
        std::size_t val_size = 0;
        std::size_t val_align = 0;
        if (map.value_is_message) {
            const Store store = classify_message(map.resolved_value_type_fqn);
            entry.value_kind = store.kind;
            entry.value_repr = map.resolved_value_type_fqn;
            entry.value_fqn = map.resolved_value_type_fqn;
            val_size = store.size;
            val_align = store.align;
        } else if (map.value_is_enum) {
            entry.value_kind = FieldKind::InlineEnum;
            entry.value_repr = map.resolved_value_type_fqn;
            entry.value_fqn = map.resolved_value_type_fqn;
            val_size = kEnumSize;
            val_align = kEnumAlign;
        } else if (map.value_type == "string" || map.value_type == "bytes") {
            entry.value_kind = FieldKind::BorrowString;
            entry.value_repr = "ArenaString";
            val_size = kStringSize;
            val_align = kStringAlign;
        } else {
            const ScalarInfo* info = scalar_info(map.value_type);
            assert(info != nullptr &&
                   "a resolved non-message/enum map value must be a known scalar");
            entry.value_kind = FieldKind::InlineScalar;
            entry.value_repr = std::string(map.value_type);
            val_size = info->size;
            val_align = info->align;
        }
        // Lay out {key, value} to get the entry's size/align + member offsets.
        std::vector<Slot> slots = {{key_size, key_align, 0, 0, &entry.key_offset},
                                   {val_size, val_align, 1, 1, &entry.value_offset}};
        const StructExtent ext = order_slots(slots);
        entry.size = ext.size;
        entry.align = ext.align;
        return entry;
    }

    OneofPlan classify_oneof(const OneofNode& oneof) {
        OneofPlan plan;
        plan.oneof = &oneof;
        for (const FieldNode& field : oneof.fields) {
            OneofMemberPlan member;
            member.field = &field;
            classify_byte_member(field, member);
            plan.union_size = std::max(plan.union_size, member.size);
            plan.union_align = std::max(plan.union_align, member.align);
            plan.members.push_back(std::move(member));
        }
        if (plan.union_align == 0) {
            plan.union_align = 1;
        }
        // A union's size is a multiple of its alignment, as the compiler lays it out.
        plan.union_size =
            (plan.union_size + plan.union_align - 1) / plan.union_align * plan.union_align;
        return plan;
    }

    static bool needs_presence(const MemberPlan& m) {
        if (m.field == nullptr || m.field->presence != FieldPresence::Explicit) {
            return false;  // Implicit/Required carry no resting presence bit; maps have no field
        }
        switch (m.kind) {
            case FieldKind::InlineScalar:
            case FieldKind::InlineEnum:
            case FieldKind::BorrowString:
            case FieldKind::InlineFixedSubMsg:
                return true;
            case FieldKind::PointerSubMsg:  // null encodes absence
            case FieldKind::Raw:            // null data encodes absence (see raw_member)
            case FieldKind::Repeated:       // empty view encodes absence
            case FieldKind::Map:
                return false;
        }
        return false;
    }
    static bool needs_value(const MemberPlan& m) {
        return m.is_bool;  // an InlineScalar bool occupies a value bit, not a byte
    }

    const MessageLayout& compute(const MessageNode& message) {
        m_visiting.insert(message.fqn);
        MessageLayout layout;
        layout.message = &message;
        layout.fqn = message.fqn;

        for (const FieldNode& field : message.fields) {
            switch (mode_of(field)) {
                case FieldMode::Drop:
                    layout.dropped.push_back(&field);
                    continue;
                case FieldMode::Raw:
                    layout.members.push_back(raw_member(field));
                    continue;
                case FieldMode::Materialize:
                    break;
            }
            layout.members.push_back(classify_field(field));
        }
        for (const MapFieldNode& map : message.map_fields) {
            switch (mode_of(map)) {
                case FieldMode::Drop:
                    layout.dropped_maps.push_back(&map);
                    continue;
                case FieldMode::Raw:
                    assert(false && "raw maps are rejected at mode resolution");
                    break;  // fall through to materialize: never reachable from resolve
                case FieldMode::Materialize:
                    break;
            }
            MemberPlan plan;
            plan.map_field = &map;
            plan.kind = FieldKind::Map;
            plan.size = kViewSize;
            plan.align = kViewAlign;
            plan.repr = "MapView";
            plan.target_fqn =
                map.value_is_message || map.value_is_enum ? map.resolved_value_type_fqn : "";
            plan.entry = build_entry(map);
            layout.members.push_back(std::move(plan));
        }
        for (const OneofNode& oneof : message.oneofs) {
            layout.oneofs.push_back(classify_oneof(oneof));
        }

        allocate_bits(layout);
        order_members(layout);
        layout.fixed_size = compute_fixed_size(layout);

        m_visiting.erase(message.fqn);
        return m_memo.emplace(message.fqn, std::move(layout)).first->second;
    }

    void allocate_bits(MessageLayout& layout) const {
        int next = 0;
        for (MemberPlan& m : layout.members) {  // declaration order: stable bit assignment
            if (needs_presence(m)) {
                m.presence_bit = next++;
            }
            if (needs_value(m)) {
                m.value_bit = next++;
            }
        }
        if (m_opts.modes != nullptr && m_opts.modes->wants_unknown(layout.message)) {
            layout.unknown_bit = next++;
        }
        layout.mask_bits = next;
        if (next == 0) {
            return;
        }
        if (next <= kBitsPerWord) {  // smallest 1/2/4/8-byte word that covers `next` bits
            std::size_t bytes = 1;
            while (bytes * kBitsPerByte < static_cast<std::size_t>(next)) {
                bytes *= 2;
            }
            layout.mask_size = layout.mask_align = bytes;
        } else {  // more than one word: an array of uint64
            const std::size_t words =
                (static_cast<std::size_t>(next) + kBitsPerWord - 1) / kBitsPerWord;
            layout.mask_size = kBytesPerWord * words;
            layout.mask_align = kBytesPerWord;
        }
    }

    static void order_members(MessageLayout& layout) {
        std::vector<Slot> slots;
        int seq = 0;
        for (MemberPlan& m : layout.members) {
            if (m.size > 0) {
                slots.push_back({m.size, m.align, member_tiebreak(m), seq++, &m.offset});
            }
        }
        for (OneofPlan& o : layout.oneofs) {
            const long long tb = o.oneof->fields.empty() ? 0 : o.oneof->fields.front().number;
            slots.push_back({kDiscSize, kDiscAlign, tb, seq++, &o.disc_offset});
            slots.push_back({o.union_size, o.union_align, tb, seq++, &o.union_offset});
        }
        if (layout.mask_size > 0) {
            slots.push_back(
                {layout.mask_size, layout.mask_align, kMaskTiebreak, seq++, &layout.mask_offset});
        }
        const StructExtent ext = order_slots(slots);
        layout.size = ext.size;
        layout.align = ext.align;

        // Dump order: byte members by offset, then bit-only members by field number.
        std::stable_sort(layout.members.begin(), layout.members.end(),
                         [](const MemberPlan& a, const MemberPlan& b) {
                             const bool ab = a.size == 0;
                             const bool bb = b.size == 0;
                             if (ab != bb) {
                                 return !ab;  // byte members first
                             }
                             if (!ab) {
                                 return a.offset < b.offset;
                             }
                             const int an = a.field != nullptr ? a.field->number : 0;
                             const int bn = b.field != nullptr ? b.field->number : 0;
                             return an < bn;
                         });
    }

    static bool compute_fixed_size(const MessageLayout& layout) {
        if (!layout.oneofs.empty()) {
            return false;
        }
        for (const MemberPlan& m : layout.members) {
            switch (m.kind) {
                case FieldKind::InlineScalar:
                case FieldKind::InlineEnum:
                case FieldKind::InlineFixedSubMsg:
                    break;  // all fixed
                case FieldKind::BorrowString:
                case FieldKind::PointerSubMsg:
                case FieldKind::Repeated:
                case FieldKind::Map:
                case FieldKind::Raw:
                    return false;  // indirection or self-reference
            }
        }
        return true;
    }
};

void walk_messages(const MessageNode& message, Planner& planner, LayoutSet& out) {
    out.by_fqn.emplace(message.fqn, out.layouts.size());
    out.layouts.push_back(planner.layout_for(message.fqn));
    for (const MessageNode& nested : message.nested_messages) {
        walk_messages(nested, planner, out);
    }
}

}  // namespace

const char* kind_name(FieldKind kind) {
    switch (kind) {
        case FieldKind::InlineScalar:
            return "inline-scalar";
        case FieldKind::InlineEnum:
            return "inline-enum";
        case FieldKind::BorrowString:
            return "borrow-string";
        case FieldKind::InlineFixedSubMsg:
            return "inline-submsg";
        case FieldKind::PointerSubMsg:
            return "pointer-submsg";
        case FieldKind::Repeated:
            return "repeated";
        case FieldKind::Map:
            return "map";
        case FieldKind::Raw:
            return "raw-payload";
    }
    return "?";
}

const MessageLayout* LayoutSet::find(const std::string& fqn) const {
    const auto it = by_fqn.find(fqn);
    return it != by_fqn.end() ? &layouts[it->second] : nullptr;
}

// ── flatten budget ────────────────────────────────────────────────────────────────────────────
//
// Every rp_decode_into is RP_FLATTEN, which decode speed depends on (docs/optimizations.md), and
// GCC's flatten inlines a decoder's whole sub-message closure, so on a large schema one decoder can
// absorb most of the others and compile time grows with it. This pass bounds that. It visits each
// message after everything the message would inline, adds up the closure's cost, and marks the
// message RP_NOINLINE when the cost is over the budget. A parent's flatten stops at a marked
// decoder, and a marked message adds nothing to its ancestors' cost, so they are bounded too.
//
// Cost is counted in decode arms: fields, including map fields, plus oneof members. That is a
// proxy for the code a decoder emits. The budget is tuned on compile time, so the proxy only has
// to grow with the real cost.
//
// A cycle (a self- or mutually recursive message) is broken by marking the message its back edge
// points at, which stops flatten going round; the rest of the cycle stays flattened. Which message
// that is depends on the traversal order, which is deterministic. An unbroken cycle's expansion
// would be bounded only by the compiler's inline-recursion limit.
namespace {

std::size_t own_arms(const MessageLayout& layout) {
    std::size_t arms = layout.members.size();
    for (const OneofPlan& oneof : layout.oneofs) {
        arms += oneof.members.size();
    }
    return arms;
}

// The sub-message layouts this message's decoder would inline, as indices into `layouts.layouts`:
// every member that decodes through another message's rp_decode_into. Map entries decode their
// value inline, so a message-valued map contributes its value type too. Indices rather than
// pointers so the walk can reach `seen` without hashing the FQN a second time.
std::vector<std::size_t> inlined_targets(const MessageLayout& layout, const LayoutSet& layouts) {
    std::vector<std::size_t> out;
    auto add = [&](const std::string& fqn) {
        if (fqn.empty()) {
            return;
        }
        const auto it = layouts.by_fqn.find(fqn);
        if (it != layouts.by_fqn.end()) {
            out.push_back(it->second);
        }
    };
    for (const MemberPlan& member : layout.members) {
        switch (member.kind) {
            case FieldKind::InlineFixedSubMsg:
            case FieldKind::PointerSubMsg:
            case FieldKind::Repeated:
                add(member.target_fqn);
                break;
            case FieldKind::Map:
                if (member.entry) {
                    add(member.entry->value_fqn);
                }
                break;
            case FieldKind::InlineScalar:
            case FieldKind::InlineEnum:
            case FieldKind::BorrowString:
            case FieldKind::Raw:
                break;  // no sub-message decode; a new kind with one must call add() above, or
                        // it escapes the budget
        }
    }
    for (const OneofPlan& oneof : layout.oneofs) {
        for (const OneofMemberPlan& member : oneof.members) {
            add(member.target_fqn);
        }
    }
    return out;
}

enum class Visit : std::uint8_t { Unvisited, InProgress, Done };

// Saturate rather than wrap: a caller may set any budget, and a shared subgraph makes cost grow
// per edge, so a large budget can otherwise overflow into a smaller number and invert the verdict.
std::size_t add_cost(std::size_t cost, std::size_t more) {
    const std::size_t limit = std::numeric_limits<std::size_t>::max();
    return cost > limit - more ? limit : cost + more;
}

// Settles one message once everything it would inline is settled: its cost is its own arms plus
// the cost of each target it still inlines, and over budget it is marked. A marked target is
// skipped in that sum, since a parent calls it rather than absorbing its body.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): message index vs budget, distinct roles
void settle(LayoutSet& layouts, std::size_t index, std::size_t budget) {
    MessageLayout& layout = layouts.layouts[index];
    std::size_t cost = own_arms(layout);
    bool inlines_any = false;
    for (const std::size_t target : inlined_targets(layout, layouts)) {
        const MessageLayout& settled = layouts.layouts[target];
        if (!settled.noinline_decode) {
            cost = add_cost(cost, settled.flatten_cost);
            inlines_any = true;
        }
    }
    // Recorded whether or not the message is marked; the layout dump shows it.
    layout.flatten_cost = cost;
    // Only a message that still inlines something is marked: marking a leaf, or one whose targets
    // are all marked, bounds nothing below it and costs a call wherever it is used.
    // LayoutOptions::flatten_budget describes the gap this leaves.
    if (cost > budget && inlines_any) {
        layout.noinline_decode = true;
    }
}

// Queues this message's unsettled targets and breaks any cycle found on the way: a target still
// InProgress is an ancestor on the current path, so the two are mutually recursive, and the target
// is marked instead of queued.
void expand(const MessageLayout& layout, LayoutSet& layouts, std::vector<Visit>& seen,
            std::vector<std::pair<std::size_t, bool>>& stack) {
    for (const std::size_t target : inlined_targets(layout, layouts)) {
        if (seen[target] == Visit::InProgress) {
            layouts.layouts[target].noinline_decode = true;
        } else if (seen[target] == Visit::Unvisited) {
            stack.emplace_back(target, false);
        }
    }
}

void apply_flatten_budget(LayoutSet& layouts, std::size_t budget) {
    if (budget == 0) {
        return;  // threshold disabled: flatten everything, whatever the closure size
    }
    std::vector<Visit> seen(layouts.layouts.size(), Visit::Unvisited);
    // Iterative post-order, since reference chains of any length are valid and recursion along
    // one could overflow the stack. One stack, reused across roots.
    std::vector<std::pair<std::size_t, bool>> stack;
    for (std::size_t root = 0; root < layouts.layouts.size(); ++root) {
        if (seen[root] != Visit::Unvisited) {
            continue;  // already settled through an earlier root
        }
        stack.assign(1, {root, false});
        while (!stack.empty()) {
            const auto [index, settled] = stack.back();
            stack.pop_back();
            if (settled) {
                settle(layouts, index, budget);
                seen[index] = Visit::Done;
            } else if (seen[index] == Visit::Unvisited) {
                seen[index] = Visit::InProgress;
                stack.emplace_back(index, true);
                expand(layouts.layouts[index], layouts, seen, stack);
            }
        }
    }
}

}  // namespace

LayoutSet plan_layouts(const ResolvedFileSet& set, const SymbolTable& symbols,
                       const LayoutOptions& options) {
    Planner planner(symbols, options);
    LayoutSet out;
    for (const FileNode& file : set.files) {
        for (const MessageNode& message : file.messages) {
            walk_messages(message, planner, out);
        }
    }
    apply_flatten_budget(out, options.flatten_budget);
    return out;
}

}  // namespace rapidproto::arenagen
