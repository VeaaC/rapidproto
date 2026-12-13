// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The arena layout planner. It decides how each message is stored, without writing code:
//   - a FieldKind per field: inline scalar or enum, borrowed string, sub-message by value or
//     behind a pointer, repeated or map view, or raw payload;
//   - the member order that minimizes padding: alignment, then size, both descending, then field
//     number;
//   - one mask that holds the presence bits and the bool values;
//   - which sub-messages are fixed-size and small enough to store by value, by a recursive
//     analysis that sends a cycle through a pointer;
//   - which decoders the flatten budget keeps out of line.
// The arena generator, the debug dumper and the Rust generator all read the plan, so a planner
// change moves their output too. A text dump of the plan is golden-tested on its own, so every
// decision can be reviewed before any code is generated.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "rapidproto/arenagen/modes.hpp"
#include "rapidproto/ast.hpp"

namespace rapidproto {
struct ResolvedFileSet;  // rapidproto/resolver.hpp
struct SymbolTable;      // rapidproto/resolve.hpp (carries the FQN -> node type index)
}  // namespace rapidproto

namespace rapidproto::arenagen {

// How a field is stored in its parent message's struct.
enum class FieldKind : std::uint8_t {
    InlineScalar,  // numeric scalar stored inline; a `bool` instead occupies a value bit
    InlineEnum,    // enum stored inline as its int32 underlying value
    BorrowString,  // string/bytes stored as an ArenaString (a borrowed {ptr,len} view, no copy)
    InlineFixedSubMsg,  // fixed-size sub-message inlined by value
    PointerSubMsg,      // sub-message referenced by an arena pointer (null = absent)
    Repeated,           // repeated field -> ArrayView<elem>
    Map,                // map field -> MapView<entry>
    Raw,  // a `raw` message field: its payload(s) as ArenaString, borrowed from the input
};

const char* kind_name(FieldKind kind);

// Planning options: the inline cutoff and the flatten budget, both tuned (architecture.md, Tuned
// constants), and the decode profile.
struct LayoutOptions {
    // A fixed-size sub-message is stored by value when its size is at most this, else behind an
    // arena pointer. Storing a sub-message of size S by value in a repeated parent costs about 2S
    // of array memory (the element plus its copy when the array grows), a pointer about 16 + S, so
    // storing by value pays up to S = 16. tests/bench_arena.cpp has the sweep.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)
    std::size_t inline_submsg_cutoff = 16;
    // The resolved decode profile (modes.hpp), or null. Null or inactive means every field is
    // decoded and no message gets the unknown-fields bit; the profile says which messages do, and
    // `--unknown-present` selects them all. Caller-owned; must outlive planning.
    const FieldModes* modes = nullptr;

    // The flatten budget, in decode arms: one per field, map field and oneof member. The planner
    // marks a message's decoder RP_NOINLINE when its own arms plus those of every sub-message
    // decoder it still inlines exceed this, so a parent's flatten stops at it (layout.cpp has the
    // pass and why it exists). It isn't a bound on any one function, since the marked decoder
    // still inlines the closure that tripped it.
    //
    // The known gap is a message that inlines nothing itself (a leaf, or one whose targets are all
    // marked). It is never marked, however wide, so GCC's flatten still copies its body into each
    // parent; the budget doesn't bound what a parent absorbs from a single child.
    //
    // 0 disables the pass. Every decoder is then flattened and no cycle is broken, so a recursive
    // message's expansion is bounded only by the compiler's inline-recursion limit.
    //
    // The value comes from the compile-time measurements in architecture.md (Tuned constants);
    // budgets below 4 weren't measured.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)
    std::size_t flatten_budget = 4;
};

// A map entry's {key, value} layout. It has no mask bits; key and value are always decoded.
struct EntryPlan {
    FieldKind key_kind = FieldKind::InlineScalar;
    std::string key_repr;
    std::size_t key_offset = 0;  // byte offsets within the entry struct (for compact emission)
    FieldKind value_kind = FieldKind::InlineScalar;
    std::string value_repr;
    std::string value_fqn;  // message/enum value type, else ""
    std::size_t value_offset = 0;
    std::size_t size = 0;
    std::size_t align = 0;
};

// One field's storage decision. For a bit-only field (a `bool`) size and align are 0 and the data
// lives in `value_bit`; everything else occupies `size` bytes at `offset`.
struct MemberPlan {
    const FieldNode* field = nullptr;         // set for regular/repeated fields
    const MapFieldNode* map_field = nullptr;  // set instead for a Map
    FieldKind kind = FieldKind::InlineScalar;
    bool is_bool = false;    // an InlineScalar `bool`: a value bit, not a byte
    std::size_t size = 0;    // storage bytes (0 for bit-only)
    std::size_t align = 0;   // storage alignment (0 for bit-only)
    std::size_t offset = 0;  // byte offset within the struct (set when size > 0)
    int presence_bit = -1;   // mask bit index, or -1 (Implicit/Required, pointer, repeated/map/raw)
    int value_bit = -1;      // mask bit index for an inline `bool` value, or -1
    std::string repr;        // storage label for the dump (e.g. "int32", "ArenaString", ".p.Sub")
    std::string target_fqn;  // referenced message/enum FQN, else ""
    std::optional<EntryPlan> entry;  // Map only
};

// One member of a oneof's union. Inside a union everything is byte storage (no bit-packing), so a
// `bool` member is a 1-byte bool.
struct OneofMemberPlan {
    const FieldNode* field = nullptr;
    FieldKind kind = FieldKind::InlineScalar;
    std::size_t size = 0;
    std::size_t align = 0;
    std::string repr;
    std::string target_fqn;
};

// A oneof: a uint8 discriminant (0 = none set, else the 1-based member index) plus a union the
// size of its largest member, rounded up to its alignment. The discriminant is the oneof's
// presence, so it takes no mask bit.
struct OneofPlan {
    const OneofNode* oneof = nullptr;
    std::size_t disc_offset = 0;
    std::size_t union_offset = 0;
    std::size_t union_size = 0;
    std::size_t union_align = 0;
    std::vector<OneofMemberPlan> members;
};

// The complete in-memory plan for one message.
struct MessageLayout {
    const MessageNode* message = nullptr;
    std::string fqn;
    std::size_t size = 0;     // total struct size (a multiple of `align`)
    std::size_t align = 1;    // struct alignment
    bool fixed_size = false;  // inline-eligible: no string/repeated/map/pointer/raw/oneof/self-ref

    std::vector<MemberPlan>
        members;                    // byte members in memory (offset) order, then bit-only members
    std::vector<OneofPlan> oneofs;  // in memory order (disc/union offsets assigned)

    // Fields the profile drops: no member or accessor, and the decoder skips them. Listed so the
    // layout dump shows them.
    std::vector<const FieldNode*> dropped;
    std::vector<const MapFieldNode*> dropped_maps;

    int mask_bits = 0;  // total presence + value (+ unknown) bits
    std::size_t mask_offset = 0;
    std::size_t mask_size = 0;  // 0 if no bits; else 1/2/4/8 (or a multiple of 8 for >64 bits)
    std::size_t mask_align = 0;
    int unknown_bit = -1;  // mask bit index of the unknown-present flag, or -1

    // Emit this message's rp_decode_into RP_NOINLINE as well as RP_FLATTEN, so a parent's flatten
    // can't pull its body in. Set by the flatten-budget pass (LayoutOptions::flatten_budget) and
    // shown in the layout dump, so the decision can be reviewed as text.
    bool noinline_decode = false;
    // The cost the budget pass compared with flatten_budget: this message's decode arms plus the
    // cost of every sub-message decoder it still inlines. Kept whether or not the message was
    // marked, so the decision can be checked. A marked message adds nothing to its ancestors' cost,
    // whatever this says. 0 when the pass didn't run (flatten_budget == 0).
    std::size_t flatten_cost = 0;
};

// Every message's layout (top-level and nested, in declaration order), plus FQN lookup.
struct LayoutSet {
    std::vector<MessageLayout> layouts;
    // FQN -> index into `layouts`, so find() needs no scan. Filled as plan_layouts walks.
    std::unordered_map<std::string, std::size_t> by_fqn;
    [[nodiscard]] const MessageLayout* find(const std::string& fqn) const;
};

// Plans every message in an analyzed file set. `symbols` is the table analyze() returned; the
// planner looks sub-messages up in its FQN -> node maps. Precondition: analyze() has run.
LayoutSet plan_layouts(const ResolvedFileSet& set, const SymbolTable& symbols,
                       const LayoutOptions& options = {});

}  // namespace rapidproto::arenagen
