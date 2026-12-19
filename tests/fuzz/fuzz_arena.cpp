// libFuzzer harness: arena decode() over arbitrary bytes into a fresh Arena, through the five
// generated decoders that differ most: the rich proto3 message (strings, repeated, maps, oneofs,
// recursion, the depth limit), the wire-exhaustive message (groups, fixed32/64, packed), the
// message with over 64 required fields (the multi-word transient required mask), the
// --unknown-present variant (unknown-field tracking, including its bool-wrapper inlining), and the
// decode profile (raw payloads including a group, skipped dropped fields). On a successful decode a
// few accessors exercise the read side. ASan and UBSan catch out-of-bounds access, overflow and
// other UB, and leaks. Build:
//   clang++-20 -std=c++17 -O1 -g -Iinclude -Itests -fsanitize=fuzzer,address,undefined \
//     -fno-sanitize-recover=all \
//     tests/fuzz/fuzz_arena.cpp -o build/fuzz/fuzz_arena
#include <cstddef>
#include <cstdint>

#include "arenagen_golden/arena_manyreq.rp.hpp"
#include "arenagen_golden/arena_modes.rp.hpp"
#include "arenagen_golden/arena_unknown.rp.hpp"
#include "arenagen_golden/proto3.rp.hpp"
#include "arenagen_golden/wire_all.rp.hpp"

// Short names for the generated packages, which live under the arena decoder's root.
namespace au = rp::arena::au;
namespace fm = rp::arena::fm;
namespace mr = rp::arena::mr;
namespace p3 = rp::arena::p3;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const rapidproto::ByteView input(reinterpret_cast<const char*>(data), size);
    volatile std::size_t sink = 0;
    {
        rapidproto::Arena arena;
        rapidproto::ArenaDecodeError err;
        if (const p3::Msg* msg = p3::Msg::decode(input, arena, &err)) {
            sink += msg->name().size();
            for (const std::int32_t v : msg->nums()) {
                sink += static_cast<std::size_t>(v);
            }
            if (const p3::Msg* self = msg->self()) {
                sink += self->name().size();
            }
        }
    }
    {
        rapidproto::Arena arena;
        if (const rp::arena::wire::AllWire* w = rp::arena::wire::AllWire::decode(input, arena)) {
            sink += static_cast<std::size_t>(w->fx().value_or(0));
            sink += w->packed().size();
            if (const rp::arena::wire::AllWire* nested = w->nested()) {
                sink += static_cast<std::size_t>(nested->zz().value_or(0));
            }
        }
    }
    {
        rapidproto::Arena arena;
        if (const mr::ManyRequired* r = mr::ManyRequired::decode(input, arena)) {
            sink += static_cast<std::size_t>(r->f1());
        }
    }
    {
        rapidproto::Arena arena;
        if (const au::Holder* h = au::Holder::decode(input, arena)) {
            sink += static_cast<std::size_t>(h->has_unknown_fields());
        }
    }
    {
        rapidproto::Arena arena;
        if (const fm::Holder* h = fm::Holder::decode(input, arena)) {
            sink += h->req_blob().size();  // raw required payload
            sink += h->blobs().size();     // raw repeated payload array
            if (const auto grp = h->grp()) {
                sink += grp->size();  // raw group payload (bare body)
            }
            if (h->blob() && !h->blob()->empty()) {
                // The deferred decode itself: raw payloads must feed the field type's decoder
                // without UB on any input.
                rapidproto::Arena scratch;
                if (const fm::Blob* blob = fm::Blob::decode(*h->blob(), scratch)) {
                    sink += blob->payload().has_value() ? 1U : 0U;
                }
            }
        }
    }
    return 0;
}
