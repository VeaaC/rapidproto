// Arena benchmark: a standalone -O3 -DNDEBUG executable (layout-stable, like rapidproto_bench).
// Two parts:
//   1. A realistic bench::Dataset (2000 records) decoded four ways and compared apples-to-apples:
//        arena:     the arena decoder materializing a read-only tree in a bump Arena (under test)
//        protoc:    protoc-generated C++ + google::protobuf::Arena (a materializing baseline)
//        stream:    our streaming callback decoder (zero-materialization)
//        protozero: mapbox pbf_reader (zero-materialization yardstick; absent -> that row is skipped)
//      Reports parse TIME on the shared harness (bench_harness.hpp: drift-invariant ratios vs the
//      protoc baseline + cycles/byte; arena measured "cold" = fresh arena and "warm" = reset+reuse)
//      and peak MEMORY for the two MATERIALIZERS like-with-like: in use (arena bytes_used vs protoc
//      SpaceUsed) and held (arena bytes_reserved vs protoc SpaceAllocated), protoc's each plus the
//      heap buffers of its long strings, which its Arena doesn't count (bench_protoc.cpp). All four
//      decoders must agree on a checksum.
//   2. Repeated / packed-array shapes (arena-warm vs protoc): packed varint vs fixed-width elements
//      (same element count) and many-messages-few-elements vs few-messages-many (same element count),
//      isolating the arena's repeated-field decode cost across the axes that stress it.
//   3. A chunk-cap sweep (arena only): three payload shapes (a mixed Dataset, a many-small-arrays
//      WideSet, and a few-big-arrays BigSet), each grown from ~0.4 to ~32 MB. For each it reports
//      the held/used ratio (the arena's growth + chunk-tail waste) and cold/warm parse time, so the
//      Arena's chunk-growth policy can be tuned against varied sizes and allocation patterns.
//
// Reading the Dataset numbers (interpretation lives here, not in the program's output):
//   - The time advantage is partly a feature gap: protoc validates UTF-8 on every proto3 string
//     (~20% of its parse); the arena does not. Discount that and the time win is ~2x, not ~2.5x.
//   - The multiple varies with payload shape: more strings favor the arena, more packed scalars
//     favor protoc. This payload is a realistic mix, so do not read one ratio as universal.
//   - The held-memory gap (total malloc'd) is the single-pass-growable repeated-array realloc waste
//     plus the arena's chunk-tail waste; the sweep's held/used column isolates the latter by size.
//
// Knob tuning. The two tuned knobs are compile-time constants, so each was validated by
// recompiling at several values and re-running this benchmark (one binary cannot sweep them); the
// shapes below exist to make each knob matter. The chosen values and the evidence:
//   - Arena chunk cap (arena_runtime.hpp kMaxChunk = 96 KiB): swept none / 64 / 96 / 128 KiB. 96 KiB
//     holds held/used to ~1.0-1.2x across every shape and size here, vs ~1.4-1.9x uncapped (the
//     uncapped final chunk is ~half empty, ~2x more held memory at 32 MB). Warm time is cap-
//     independent; it stays under glibc's 128 KiB mmap threshold.
//   - Inline-submsg cutoff (arenagen layout.hpp = 16 bytes): swept 16 / 24 / 32 on the Particle shape
//     (24-byte Vec3, boxed at 16 and inlined at >=24). 16 wins: inlining a fixed-size sub-message of
//     size S into a growable-array parent costs ~2S of array memory (the struct plus its single-pass
//     realloc copy) vs ~16+S for a pointer, so inlining only pays up to S = 16; inlining the 24-byte
//     Vec3 raised used-memory ~16% (57.6 -> 67.1 MB at 32 MB) with no time benefit.
//
// Strings and bytes are not a tuned knob: they borrow a {ptr,len} view into the input (arena_runtime.hpp
// ArenaString is a fixed 12-byte cell), so nothing is copied into the arena and there is no inline width
// to sweep -- the win is unconditional (no per-string memcpy, no string bytes in the arena).
//
// RUN PINNED to one performance core (hybrid-core scheduling adds 30%+ noise); never run two pinned
// copies on the same core at once:
//   taskset -c 0 ./build/gcc/rapidproto_arena_bench

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

#include "bench.pb.h"                    // protoc: bench::Dataset / WideSet / BigSet
#include "bench.rp.hpp"                  // arenagen: rp::arena::bench::Dataset / WideSet / BigSet
#include "bench.rp.stream.hpp"           // streamgen: rp::stream::bench::Dataset
#include "bench_arm_messages.hpp"        // google_message1/2 scenarios (declaration only; own TU)
#include "bench_arm_osm.hpp"             // OSM PBF scenarios (declaration only; own TU)
#include "bench_arm_records_sparse.hpp"  // records under a drop profile (declaration only; own TU)
#include "bench_baselines.hpp"  // third-party baselines, in their own TUs (see that header)
#include "bench_harness.hpp"  // rpbench: the shared measurement harness (also used by rapidproto_bench)
#include "bench_payloads.hpp"  // the shared payload directory (RAPIDPROTO_BENCH_DIR / _DUMP_DIR)
#include "bench_records.hpp"   // the hand-built RecordSet wire, asserted against protoc below
#include "bench_upb.hpp"       // upb baseline arm (whole header no-ops without RAPIDPROTO_HAVE_UPB)
#include "bench_varint.hpp"    // repeated-varint sweep builders (shared with the streaming bench)
#include "rapidproto/arena_runtime.hpp"
#include "rapidproto/runtime.hpp"

#ifdef RAPIDPROTO_BENCH_COMPUTE
#include "bench_arm_compute.hpp"
#endif

namespace {

constexpr int kPeople = 2000;  // base size for the 3-way headline

std::uint64_t bits(double d) {
    std::uint64_t b = 0;
    std::memcpy(&b, &d, sizeof b);
    return b;
}

// ── builders (protoc serializes the bytes every decoder then parses) ──────────────────────────────

// A builder's wire bytes. Deterministic serialization writes map entries in a fixed order, so a
// payload's bytes are the same on every run. A failed serialize would leave every arm decoding a
// wrong payload, so it ends the program.
std::string serialized(const google::protobuf::MessageLite& message) {
    std::string out;
    bool ok = false;
    {
        google::protobuf::io::StringOutputStream stream(&out);
        google::protobuf::io::CodedOutputStream coded(&stream);
        coded.SetSerializationDeterministic(true);
        ok = message.SerializeToCodedStream(&coded) && !coded.HadError();
    }  // the streams flush into `out` when they go out of scope
    if (!ok) {
        std::fprintf(stderr, "bench: protoc failed to serialize a payload\n");
        std::exit(1);
    }
    return out;
}

// The realistic mixed shape: records with scalars, strings, a nested message, repeated scalars/
// strings/sub-messages, and a map. `people` scales the payload size.
std::string make_dataset(int people) {
    bench::Dataset ds;
    ds.set_name("benchmark-dataset");
    ds.set_version(7);
    for (int i = 0; i < people; ++i) {
        bench::Person* p = ds.add_people();
        p->set_id(1000000 + i);
        p->set_name("person-" + std::to_string(i));
        p->set_email("person" + std::to_string(i) + "@example.com");
        p->set_active(i % 2 == 0);
        p->set_score(static_cast<double>(i) * 1.5);
        p->set_created(0x100000000ULL + static_cast<std::uint64_t>(i));
        bench::Address* a = p->mutable_address();
        a->set_street(std::to_string(i) + " Main Street");
        a->set_city("City" + std::to_string(i % 50));
        a->set_zip(static_cast<std::uint32_t>(10000 + i % 90000));
        for (int t = 0; t < 3; ++t) {
            p->add_tags("tag" + std::to_string((i + t) % 20));
        }
        for (int h = 0; h < 5; ++h) {
            p->add_history(i * 10 + h);
        }
        for (int k = 0; k < 2; ++k) {
            bench::Attribute* at = p->add_attributes();
            at->set_key("key" + std::to_string(k));
            at->set_value("val-" + std::to_string(i));
        }
        (*p->mutable_counters())["clicks"] = i;
        (*p->mutable_counters())["views"] = i * 2;
    }
    return serialized(ds);
}

// Many small arrays: each record carries six short repeated fields -> a flood of tiny allocations.
std::string make_wide(int items) {
    bench::WideSet ws;
    for (int i = 0; i < items; ++i) {
        bench::Wide* w = ws.add_items();
        for (int k = 0; k < 3; ++k) {
            w->add_a(i + k);
            w->add_b(i * 2 + k);
            w->add_c(i * 3 + k);
            w->add_d(i * 4 + k);
        }
        for (int k = 0; k < 2; ++k) {
            w->add_s("s" + std::to_string((i + k) % 32));
            w->add_t("t" + std::to_string((i + k) % 32));
        }
    }
    return serialized(ws);
}

// Few big arrays: a handful of records, each dominated by two large scalar arrays (the doubles array
// alone is `per` * 8 bytes, exceeding the chunk cap so it takes its own chunk).
std::string make_big(int items, int per) {
    bench::BigSet bs;
    for (int i = 0; i < items; ++i) {
        bench::Big* b = bs.add_items();
        for (int k = 0; k < per; ++k) {
            b->add_numbers(static_cast<std::int64_t>(i) * per + k);
            b->add_reals(static_cast<double>(k) * 1.5);
        }
    }
    return serialized(bs);
}

// Packed-scalar shapes for the varint-vs-fixed decode comparison: same element count and structure,
// one all-int64 (varint) and one all-double (fixed-width), so the two runs isolate the per-kind
// packed decode cost (a variable-length varint element vs a constant-width one).
std::string make_big_varint(int items, int per) {
    bench::BigSet bs;
    for (int i = 0; i < items; ++i) {
        bench::Big* b = bs.add_items();
        for (int k = 0; k < per; ++k) {
            b->add_numbers(static_cast<std::int64_t>(i) * per + k);
        }
    }
    return serialized(bs);
}
std::string make_big_fixed(int items, int per) {
    bench::BigSet bs;
    for (int i = 0; i < items; ++i) {
        bench::Big* b = bs.add_items();
        for (int k = 0; k < per; ++k) {
            b->add_reals(static_cast<double>(k) * 1.5);
        }
    }
    return serialized(bs);
}
// OSM-DenseNodes / vector-tile shape: repeated sub-messages, each carrying a packed sint64 DELTA run
// (small signed values -> zigzag encodes to 1-2 bytes, the narrow-mixed regime the Struct/Bulk kernels
// target) plus a packed small-enum run. Unlike the synthetic single-field/single-width `rv` sweep, this
// exercises the kernels the way real packed-heavy formats do: many messages, realistic span sizes, a
// delta+enum value MIX, and per-message framing overhead between the packed spans -- an honest witness
// for the packed-varint wins. Deterministic xorshift so the bytes are reproducible.
std::string make_big_osm(int items, int per) {
    bench::BigSet bs;
    std::uint64_t rng = 0x9E3779B97F4A7C15ULL;
    const auto next = [&]() {
        rng ^= rng << 13U;
        rng ^= rng >> 7U;
        rng ^= rng << 17U;
        return rng;
    };
    for (int i = 0; i < items; ++i) {
        bench::Big* b = bs.add_items();
        for (int k = 0; k < per; ++k) {
            // 1-in-16 a larger jump (~3-byte zigzag), else a small delta (~1-2 byte zigzag).
            const std::int64_t delta = ((next() % 16U) == 0U)
                                           ? static_cast<std::int64_t>(next() % 200000U) - 100000
                                           : static_cast<std::int64_t>(next() % 256U) - 128;
            b->add_zz(delta);
            b->add_kinds((next() & 1U) != 0U ? bench::KIND_ONE : bench::KIND_UNSPECIFIED);
        }
    }
    return serialized(bs);
}

// Fixed-size sub-messages, always present: each record carries two 24-byte Vec3s. At the default
// cutoff (16) a 24-byte Vec3 is boxed behind a pointer; recompiling with the cutoff >= 24 inlines it,
// which is how the cutoff was tuned (see the knob-tuning note at the top of this file).
std::string make_particles(int items) {
    bench::ParticleSet ps;
    for (int i = 0; i < items; ++i) {
        bench::Particle* p = ps.add_items();
        p->set_id(i);
        bench::Vec3* pos = p->mutable_position();
        pos->set_x(i * 1.0);
        pos->set_y(i * 2.0);
        pos->set_z(i * 3.0);
        bench::Vec3* vel = p->mutable_velocity();
        vel->set_x(i * 0.1);
        vel->set_y(i * 0.2);
        vel->set_z(i * 0.3);
        p->set_color(static_cast<std::uint32_t>(i));
    }
    return serialized(ps);
}

// A RecordSet of scalar-heavy records (no strings/packed/maps), small values so per-field cost is
// dominated by tag dispatch. Every field is set, in ascending order (protoc serializes so).
std::string make_records(int count) {
    bench::RecordSet rs;
    const auto sample = [](bench::Sample* s, int base) {
        s->set_a(base & 63);
        s->set_b((base + 1) & 63);
        s->set_c((base + 2) & 63);
        s->set_d((base + 3) & 63);
        s->set_e((base & 1) != 0);
        s->set_f(static_cast<std::uint32_t>((base + 4) & 63));
    };
    for (int i = 0; i < count; ++i) {
        bench::Record* r = rs.add_records();
        r->set_f1(i & 63);
        r->set_f2((i + 1) & 63);
        r->set_f3((i + 2) & 63);
        r->set_f4((i + 3) & 63);
        r->set_f5(static_cast<std::uint32_t>((i + 4) & 63));
        r->set_f6((i + 5) & 63);
        r->set_f7((i & 1) != 0);
        r->set_f8(static_cast<std::uint64_t>((i + 6) & 63));
        r->set_f9((i + 7) & 63);
        r->set_f10((i + 8) & 63);
        r->set_f11((i + 9) & 63);
        r->set_f12((i + 10) & 63);
        r->set_f13((i + 11) & 63);
        r->set_f14((i + 12) & 63);
        r->set_f15((i + 13) & 63);
        sample(r->mutable_s1(), i + 20);
        sample(r->mutable_s2(), i + 30);
        r->set_f18((i + 14) & 63);
        r->set_f19((i + 15) & 63);
        r->set_f20((i + 16) & 63);
    }
    return serialized(rs);
}

// ── shared scenario payloads ───────────────────────────────────────────────────────────────────────
// Every benched shape, keyed by the file stem both this bench and the Rust decode bench use under
// RAPIDPROTO_BENCH_DIR. The make_* params here are the single source of truth: the dump
// (RAPIDPROTO_BENCH_DUMP_DIR) writes make_scenario() for each name, and load_scenario() reads that same
// file back, so both benches decode byte-identical, protoc-canonical input. Rust cannot produce these
// bytes itself (it is decode-only), which is why the canonical payload is generated here and shared as
// a file rather than built independently on each side.
constexpr std::string_view kScenarios[] = {"dataset", "big_varint", "big_fixed", "big_osm",
                                           "big",     "wide",       "records",   "particles"};

std::string make_scenario(std::string_view name) {
    if (name == "dataset") {
        return make_dataset(kPeople);
    }
    if (name == "big_varint") {
        return make_big_varint(200, 1000);
    }
    if (name == "big_fixed") {
        return make_big_fixed(200, 1000);
    }
    if (name == "big_osm") {
        return make_big_osm(200, 1000);
    }
    if (name == "big") {
        return make_big(30, 10000);
    }
    if (name == "wide") {
        return make_wide(50000);
    }
    if (name == "records") {
        return make_records(20000);
    }
    if (name == "particles") {
        return make_particles(50000);
    }
    std::fprintf(stderr, "bench: unknown scenario '%.*s'\n", static_cast<int>(name.size()),
                 name.data());
    std::exit(1);
}

// The payload for `name`: the shared file under RAPIDPROTO_BENCH_DIR when set (both benches then decode
// the SAME bytes), else built in-process for a standalone C++ run.
std::string load_scenario(std::string_view name) {
    if (const char* const dir = rpbench::payload_dir()) {
        return rpbench::read_payload(std::string(dir) + "/" + std::string(name) + ".bin");
    }
    return make_scenario(name);
}

// ── checksums (must agree across decoders for Dataset; guard optimize-away for the sweep shapes) ───
// The arena walks are also the Rust bench's reference: the dump records them (shape_checksum).

std::uint64_t checksum_arena_dataset(const rp::arena::bench::Dataset* d) {
    std::uint64_t s = static_cast<std::uint64_t>(d->version()) + d->name().size();
    for (const rp::arena::bench::Person& p : d->people()) {
        s += static_cast<std::uint64_t>(p.id()) + p.name().size() + p.email().size() +
             (p.active() ? 1U : 0U) + bits(p.score()) + p.created();
        if (const rp::arena::bench::Address* a = p.address()) {
            s += a->street().size() + a->city().size() + a->zip();
        }
        for (const std::string_view t : p.tags()) {
            s += t.size();
        }
        for (const std::int32_t h : p.history()) {
            s += static_cast<std::uint32_t>(h);
        }
        for (const rp::arena::bench::Attribute& a : p.attributes()) {
            s += a.key().size() + a.value().size();
        }
        for (const auto& e : p.counters()) {
            s += e.key().size() + static_cast<std::uint32_t>(e.value());
        }
    }
    return s;
}

std::uint64_t checksum_arena_wide(const rp::arena::bench::WideSet* w) {
    std::uint64_t s = 0;
    for (const rp::arena::bench::Wide& it : w->items()) {
        for (const std::int32_t v : it.a()) {
            s += static_cast<std::uint32_t>(v);
        }
        for (const std::int32_t v : it.b()) {
            s += static_cast<std::uint32_t>(v);
        }
        for (const std::int32_t v : it.c()) {
            s += static_cast<std::uint32_t>(v);
        }
        for (const std::int32_t v : it.d()) {
            s += static_cast<std::uint32_t>(v);
        }
        for (const std::string_view x : it.s()) {
            s += x.size();
        }
        for (const std::string_view x : it.t()) {
            s += x.size();
        }
    }
    return s;
}

std::uint64_t checksum_arena_big(const rp::arena::bench::BigSet* b) {
    std::uint64_t s = 0;
    for (const rp::arena::bench::Big& it : b->items()) {
        for (const std::int64_t v : it.numbers()) {
            s += static_cast<std::uint64_t>(v);
        }
        for (const double r : it.reals()) {
            s += bits(r);
        }
        for (const std::int64_t v : it.zz()) {  // sint64 (zigzag) -- the OSM-delta shape
            s += static_cast<std::uint64_t>(v);
        }
        for (const rp::arena::bench::Kind k : it.kinds()) {
            s += static_cast<std::uint64_t>(k);
        }
    }
    return s;
}

std::uint64_t checksum_arena_particle(const rp::arena::bench::ParticleSet* d) {
    std::uint64_t s = 0;
    for (const rp::arena::bench::Particle& it : d->items()) {
        s += static_cast<std::uint64_t>(it.id()) + it.color();
        if (const rp::arena::bench::Vec3* p = it.position()) {
            s += bits(p->x()) + bits(p->y()) + bits(p->z());
        }
        if (const rp::arena::bench::Vec3* v = it.velocity()) {
            s += bits(v->x()) + bits(v->y()) + bits(v->z());
        }
    }
    return s;
}

std::uint64_t checksum_arena_record(const rp::arena::bench::RecordSet* d) {
    if (d == nullptr) {
        return 0;
    }
    std::uint64_t s = 0;
    const auto sample = [&](const rp::arena::bench::Sample* x) {
        if (x != nullptr) {
            s += static_cast<std::uint64_t>(x->a()) + static_cast<std::uint64_t>(x->b()) +
                 static_cast<std::uint64_t>(x->c()) + static_cast<std::uint64_t>(x->d()) +
                 (x->e() ? 1U : 0U) + x->f();
        }
    };
    for (const rp::arena::bench::Record& r : d->records()) {
        s += static_cast<std::uint64_t>(r.f1()) + static_cast<std::uint64_t>(r.f2()) +
             static_cast<std::uint64_t>(r.f3()) + static_cast<std::uint64_t>(r.f4()) + r.f5() +
             static_cast<std::uint64_t>(r.f6()) + (r.f7() ? 1U : 0U) + r.f8() +
             static_cast<std::uint64_t>(r.f9()) + static_cast<std::uint64_t>(r.f10()) +
             static_cast<std::uint64_t>(r.f11()) + static_cast<std::uint64_t>(r.f12()) +
             static_cast<std::uint64_t>(r.f13()) + static_cast<std::uint64_t>(r.f14()) +
             static_cast<std::uint64_t>(r.f15()) + static_cast<std::uint64_t>(r.f18()) +
             static_cast<std::uint64_t>(r.f19()) + static_cast<std::uint64_t>(r.f20());
        sample(r.s1());
        sample(r.s2());
    }
    return s;
}

// The arena walk's checksum over shape `name`'s payload, or nullopt when it does not decode. The dump
// records it beside the payload (<name>.sum), and the Rust runner holds its arms to it.
std::optional<std::uint64_t> shape_checksum(std::string_view name, const std::string& payload) {
    rapidproto::Arena arena;
    const rapidproto::ByteView view(payload);
    const auto walk = [](const auto* msg, auto sum) -> std::optional<std::uint64_t> {
        if (msg == nullptr) {
            return std::nullopt;
        }
        return sum(msg);
    };
    if (name == "dataset") {
        return walk(rp::arena::bench::Dataset::decode(view, arena), checksum_arena_dataset);
    }
    if (name == "wide") {
        return walk(rp::arena::bench::WideSet::decode(view, arena), checksum_arena_wide);
    }
    if (name == "records") {
        return walk(rp::arena::bench::RecordSet::decode(view, arena), checksum_arena_record);
    }
    if (name == "particles") {
        return walk(rp::arena::bench::ParticleSet::decode(view, arena), checksum_arena_particle);
    }
    if (name == "big_varint" || name == "big_fixed" || name == "big_osm" || name == "big") {
        return walk(rp::arena::bench::BigSet::decode(view, arena), checksum_arena_big);
    }
    std::fprintf(stderr, "bench: no checksum walk for scenario '%.*s'\n",
                 static_cast<int>(name.size()), name.data());
    std::exit(1);
}

std::uint64_t checksum_stream(rapidproto::ByteView buf) {
    using namespace rp::stream::bench;
    std::uint64_t s = 0;
    const Dataset d{buf};
    const rapidproto::DecodeStatus st = d.decode(
        [&](Dataset::name, std::string_view v) { s += v.size(); },
        [&](Dataset::version, std::int64_t v) { s += static_cast<std::uint64_t>(v); },
        [&](Dataset::people, Person p) -> rapidproto::DecodeStatus {
            return p.decode(
                [&](Person::id, std::int64_t v) { s += static_cast<std::uint64_t>(v); },
                [&](Person::name, std::string_view v) { s += v.size(); },
                [&](Person::email, std::string_view v) { s += v.size(); },
                [&](Person::active, bool v) { s += v ? 1U : 0U; },
                [&](Person::score, double v) { s += bits(v); },
                [&](Person::created, std::uint64_t v) { s += v; },
                [&](Person::address, Address a) -> rapidproto::DecodeStatus {
                    return a.decode([&](Address::street, std::string_view v) { s += v.size(); },
                                    [&](Address::city, std::string_view v) { s += v.size(); },
                                    [&](Address::zip, std::uint32_t v) { s += v; });
                },
                [&](Person::tags, std::string_view v) { s += v.size(); },
                [&](Person::history, std::int32_t v) { s += static_cast<std::uint32_t>(v); },
                [&](Person::attributes, Attribute a) -> rapidproto::DecodeStatus {
                    return a.decode([&](Attribute::key, std::string_view v) { s += v.size(); },
                                    [&](Attribute::value, std::string_view v) { s += v.size(); });
                },
                [&](Person::counters, std::string_view k, std::int32_t v) {
                    s += k.size() + static_cast<std::uint32_t>(v);
                });
        });
    return st.ok() ? s : 0;
}

// ── timing ────────────────────────────────────────────────────────────────────────────────────────

volatile std::uint64_t g_sink = 0;

template <class F>
double best_ns(F parse_once, int reps, int inner) {
    for (int i = 0; i < 5; ++i) {  // warm up
        g_sink += parse_once();
    }
    double best = 1e18;
    for (int r = 0; r < reps; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        std::uint64_t acc = 0;
        for (int k = 0; k < inner; ++k) {
            acc += parse_once();
        }
        const auto t1 = std::chrono::steady_clock::now();
        g_sink += acc;
        const double ns =
            std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(inner);
        best = std::min(best, ns);
    }
    return best;
}

// Fewer inner iterations as the payload grows, so a 32 MB row still finishes quickly.
int inner_for(std::size_t bytes) {
    const auto n = static_cast<int>(100'000'000ULL / (bytes + 1));
    return std::clamp(n, 1, 80);
}

// One shape's sweep: build at each record count, parse once for memory, time cold + warm.
template <class Build, class ParseSum>
void sweep_shape(const char* name, Build build, ParseSum parse_sum,
                 const std::vector<int>& counts) {
    std::printf("\n%-20s %9s %9s %9s %7s %11s %11s\n", name, "wire(MB)", "used(MB)", "held(MB)",
                "held/use", "cold(us/op)", "warm(us/op)");
    for (const int n : counts) {
        const std::string buf = build(n);
        const rapidproto::ByteView view(buf);
        rapidproto::Arena mem;
        g_sink += parse_sum(view, mem);
        const std::size_t used = mem.bytes_used();
        const std::size_t held = mem.bytes_reserved();
        const int inner = inner_for(buf.size());
        const int reps = 5;
        const double cold = best_ns(
            [&]() {
                rapidproto::Arena a;
                return parse_sum(view, a);
            },
            reps, inner);
        rapidproto::Arena warm;
        const double warm_ns = best_ns(
            [&]() {
                warm.reset();
                return parse_sum(view, warm);
            },
            reps, inner);
        std::printf("%-20s %9.2f %9.2f %9.2f %7.3f %11.1f %11.1f\n", "", buf.size() / 1e6,
                    used / 1e6, held / 1e6, static_cast<double>(held) / static_cast<double>(used),
                    cold / 1000.0, warm_ns / 1000.0);
    }
}

// ── repeated-varint sweep ───────────────────────────────────────────────────────────────────────
// Bare-Big checksums (a message carrying only packed int64 `numbers`, field 1) for the sweep arms.
std::uint64_t checksum_big_arena(const rp::arena::bench::Big* b) {
    std::uint64_t s = 0;
    if (b != nullptr) {
        for (const std::int64_t v : b->numbers()) {
            s += static_cast<std::uint64_t>(v);
        }
    }
    return s;
}

// Same shape for the packed sint64 `zz` (field 3) and enum `kinds` (field 4) type-comparison arms: the
// wire is identical packed varints, so the only difference from `numbers` is the zigzag / enum-cast conv.
std::uint64_t checksum_big_arena_zz(const rp::arena::bench::Big* b) {
    std::uint64_t s = 0;
    if (b != nullptr) {
        for (const std::int64_t v : b->zz()) {
            s += static_cast<std::uint64_t>(v);
        }
    }
    return s;
}
std::uint64_t checksum_big_arena_kinds(const rp::arena::bench::Big* b) {
    std::uint64_t s = 0;
    if (b != nullptr) {
        for (const auto k : b->kinds()) {
            s += static_cast<std::uint64_t>(static_cast<std::int32_t>(k));
        }
    }
    return s;
}

// The packed int64 fill (rp::arena::bench::Big.numbers) across element byte width (fixed 1..10, uniform, 90/10
// skew) x element count (10 .. 1,000,000): arena-warm vs protoc (and protozero as a raw-parse
// yardstick). The streaming bench sweeps the SAME shapes, so the two map the packed-varint decode
// surface for both decoders. Returns the count of arms whose checksum disagreed.
int sweep_repeated_varint() {
    int bad = 0;
    for (const auto& dist : rpbench::varint_dists()) {
        for (const int count : rpbench::varint_lengths()) {
            // Name first, so a scenario filter can skip the POOL BUILD below, not merely the
            // measurement -- the pool is up to 80 MB and dominates a filtered run otherwise.
            const std::string name = rpbench::rv_scenario_name(dist, count);
            if (!rpbench::scenario_selected(name.c_str())) {
                continue;
            }
            // Distinct-seed pool, decoded whole per sample so no arm replays one memorized width
            // sequence (arithmetic + rationale: bench_varint.hpp).
            const rpbench::VarintPool built =
                rpbench::load_varint_pool(rpbench::payload_stem(name), dist, count);
            const std::vector<std::string>& pool = built.buffers;
            std::vector<rapidproto::ByteView> views;
            views.reserve(pool.size());
            for (const auto& b : pool) {
                views.emplace_back(b);  // pool strings are stable (fully built, no realloc)
            }
            rapidproto::Arena warm;
            std::vector<rpbench::Arm> arms = {
                // Lambdas, not function pointers: every arm calls its decode directly.
                {"protoc",
                 rpbench::pool_pass(
                     pool, [](const std::string& b) { return rpbaseline::protoc_big(b); })},
                {"arena-warm", rpbench::pool_pass(views,
                                                  [&](rapidproto::ByteView view) {
                                                      warm.reset();
                                                      return checksum_big_arena(
                                                          rp::arena::bench::Big::decode(view,
                                                                                        warm));
                                                  })},
#ifdef RAPIDPROTO_HAVE_PROTOZERO
                {"protozero",
                 rpbench::pool_pass(
                     views, [](rapidproto::ByteView b) { return rpbaseline::protozero_big(b); })},
#endif
            };
            bad += rpbench::run(name.c_str(), built.total_bytes, arms);
        }
    }
    return bad;
}

// The element count of the per-type sweep below (and of its pools in the dump).
constexpr int kTypeCount = 1'000'000;

// Packed sint64 (`zz`, field 3) and packed enum (`kinds`, field 4) carry the SAME packed-varint wire as
// `numbers`, so they run the SAME classifier + kernels; only the per-element conversion differs (zigzag
// for sint64, an int32 cast for enum, vs ~identity for int64). This focused sweep decodes those two at
// 1M elements so the conv cost is directly comparable to the "rv <dist> 1M" int64 rows. sint64 covers
// every width; enum stays on the int32-safe narrow widths (a >4-byte value would truncate, and protoc
// vs our decoders could then disagree -- and real enums are small anyway). Returns the count of
// arms whose checksum disagreed.
int sweep_repeated_varint_types() {
    const auto run_type = [&](const rpbench::VarintDist& dist, int field_number, const char* tag,
                              auto arena_sum, auto protoc_sum, auto protozero_sum) {
        // Name first, so a scenario filter skips the ~80 MB pool build below, not just the
        // measurement (same reason as sweep_repeated_varint).
        const std::string name = rpbench::rv_type_scenario_name(tag, dist, kTypeCount);
        if (!rpbench::scenario_selected(name.c_str())) {
            return 0;
        }
        const rpbench::VarintPool built =
            rpbench::load_varint_pool(rpbench::payload_stem(name), dist, kTypeCount, field_number);
        const std::vector<std::string>& pool = built.buffers;
        std::vector<rapidproto::ByteView> views;
        views.reserve(pool.size());
        for (const auto& b : pool) {
            views.emplace_back(b);
        }
        rapidproto::Arena warm;
        std::vector<rpbench::Arm> arms = {
            {"protoc",
             rpbench::pool_pass(pool, [&](const std::string& b) { return protoc_sum(b); })},
            {"arena-warm", rpbench::pool_pass(views,
                                              [&](rapidproto::ByteView view) {
                                                  warm.reset();
                                                  return arena_sum(
                                                      rp::arena::bench::Big::decode(view, warm));
                                              })},
#ifdef RAPIDPROTO_HAVE_PROTOZERO
            {"protozero",
             rpbench::pool_pass(views, [&](rapidproto::ByteView b) { return protozero_sum(b); })},
#endif
        };
        return rpbench::run(name.c_str(), built.total_bytes, arms);
    };
#ifdef RAPIDPROTO_HAVE_PROTOZERO
    const auto zz_pz = rpbaseline::protozero_big_zz;
    const auto kinds_pz = rpbaseline::protozero_big_kinds;
#else
    const auto zz_pz = [](rapidproto::ByteView) { return std::uint64_t{0}; };
    const auto kinds_pz = [](rapidproto::ByteView) { return std::uint64_t{0}; };
#endif
    int bad = 0;
    for (const auto& dist : rpbench::varint_dists()) {
        bad += run_type(dist, 3, "zz", checksum_big_arena_zz, rpbaseline::protoc_big_zz, zz_pz);
        if (dist.enum_narrow) {
            bad += run_type(dist, 4, "enum", checksum_big_arena_kinds, rpbaseline::protoc_big_kinds,
                            kinds_pz);
        }
    }
    return bad;
}

// Notes on what this build leaves out: the parts configure skipped, named as the tables name them,
// and the protozero arms, which need protozero's headers.
void note_left_out() {
    std::vector<const char*> parts;
#ifndef RAPIDPROTO_HAVE_UPB
    parts.push_back("the upb arms");
#endif
#ifndef RAPIDPROTO_BENCH_MESSAGES
    parts.insert(parts.end(), {"google_message1", "google_message2"});
#endif
#ifndef RAPIDPROTO_BENCH_OSM
    parts.insert(parts.end(), {"osm_blocks", "osm_file"});
#endif
#ifndef RAPIDPROTO_BENCH_COMPUTE
    parts.push_back("compute Instance");
#endif
    if (!parts.empty()) {
        std::string list;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            list += i == 0 ? "" : i + 1 < parts.size() ? ", " : " and ";
            list += parts[i];
        }
        std::fprintf(stderr, "note: this build leaves out %s; configure again to see why\n",
                     list.c_str());
    }
#ifndef RAPIDPROTO_HAVE_PROTOZERO
    std::fprintf(stderr,
                 "note: no protozero headers found, so there are no protozero arms; "
                 "python3 tests/fetch_corpus.py fetches them, and the next configure adds them\n");
#endif
}

}  // namespace

int main() {
    // Dump mode: write the input of every scenario this bench compares (layout: bench_payloads.hpp)
    // to RAPIDPROTO_BENCH_DUMP_DIR and exit without benching. Shapes are written as protoc serializes
    // them; real-world datasets only when this build has them.
    if (const char* const dir = std::getenv("RAPIDPROTO_BENCH_DUMP_DIR")) {
        for (const std::string_view name : kScenarios) {
            const std::string payload = make_scenario(name);
            const std::optional<std::uint64_t> sum = shape_checksum(name, payload);
            if (!sum) {
                std::fprintf(stderr, "bench: the arena decoder rejects the '%.*s' payload\n",
                             static_cast<int>(name.size()), name.data());
                return 1;
            }
            const std::filesystem::path base = std::filesystem::path(dir) / std::string(name);
            if (!rpbench::write_payload(base.string() + ".bin", payload) ||
                !rpbench::write_sum(base.string() + ".sum", *sum)) {
                return 1;
            }
        }
        // The repeated-varint sweeps' pools (rv/<stem>.pool), the same set the sweeps measure.
        for (const auto& dist : rpbench::varint_dists()) {
            for (const int count : rpbench::varint_lengths()) {
                if (!rpbench::dump_varint_pool(
                        dir, rpbench::payload_stem(rpbench::rv_scenario_name(dist, count)), dist,
                        count)) {
                    return 1;
                }
            }
            if (!rpbench::dump_varint_pool(
                    dir,
                    rpbench::payload_stem(rpbench::rv_type_scenario_name("zz", dist, kTypeCount)),
                    dist, kTypeCount, 3)) {
                return 1;
            }
            if (dist.enum_narrow &&
                !rpbench::dump_varint_pool(
                    dir,
                    rpbench::payload_stem(rpbench::rv_type_scenario_name("enum", dist, kTypeCount)),
                    dist, kTypeCount, 4)) {
                return 1;
            }
        }
        // The real-world datasets' inputs (external/), each when this build has its scenarios.
#ifdef RAPIDPROTO_BENCH_MESSAGES
        if (!rpmessages::dump(dir)) {
            return 1;
        }
#endif
#ifdef RAPIDPROTO_BENCH_OSM
        if (!rposm::dump(dir)) {
            return 1;
        }
#endif
#ifdef RAPIDPROTO_BENCH_COMPUTE
        if (!rpcompute::dump(dir)) {
            return 1;
        }
#endif
        return 0;
    }

    // The baseline's version is half a headline ratio's meaning; report it so a number is never
    // separated from the libprotobuf it was measured against. (The macro encodes MMmmmppp.)
    const std::string buf = load_scenario("dataset");
    const rapidproto::ByteView view(buf);
    if (rpbench::json_mode()) {
        std::printf(
            R"({"rec":"meta","protobuf_version":"%d.%d.%d","dataset_people":%d,"wire_bytes":%zu})"
            "\n",
            GOOGLE_PROTOBUF_VERSION / 1000000, GOOGLE_PROTOBUF_VERSION / 1000 % 1000,
            GOOGLE_PROTOBUF_VERSION % 1000, kPeople, buf.size());
    } else {
        std::printf("baseline: libprotobuf %d.%d.%d\n", GOOGLE_PROTOBUF_VERSION / 1000000,
                    GOOGLE_PROTOBUF_VERSION / 1000 % 1000, GOOGLE_PROTOBUF_VERSION % 1000);
    }
    note_left_out();

    // Cross-check correctness first (Dataset, all three decoders).
    rapidproto::Arena setup_arena;
    const rp::arena::bench::Dataset* adoc = rp::arena::bench::Dataset::decode(view, setup_arena);
    const std::uint64_t c_arena = checksum_arena_dataset(adoc);
    const std::uint64_t c_protoc = rpbaseline::protoc_dataset(buf);
    const std::uint64_t c_stream = checksum_stream(view);
    const std::uint64_t c_protoc_warm = rpbaseline::protoc_dataset_warm(buf);
    bool mismatch = c_arena != c_protoc || c_arena != c_stream || c_arena != c_protoc_warm;
#ifdef RAPIDPROTO_HAVE_PROTOZERO
    const std::uint64_t c_pz = rpbaseline::protozero_dataset(view);
    mismatch = mismatch || c_arena != c_pz;
#endif
#ifdef RAPIDPROTO_HAVE_UPB
    // upb joins the same cross-decoder bar: its REFLECTIVE checksum walk (bench_upb.hpp -- run
    // once here, never timed) must agree with everyone else. A failed init degrades to a
    // missing arm rather than a failed bench: the corpus pin, not this repo, owns upb's code.
    const bool upb_ok = rpupb::init();
    std::uint64_t c_upb = 0;
    if (upb_ok) {
        c_upb = rpupb::checksum_dataset(view);
        // Both upb walks must agree with everyone: the generic REFLECTIVE one (validation
        // only) and the accessor walk the timed arm runs -- so the timed arm's work is pinned
        // equivalent before it is measured.
        mismatch = mismatch || c_arena != c_upb || rpupb::decode_and_sum_dataset(view) != c_upb;
    } else {
        std::fprintf(stderr, "note: upb arm unavailable (init failed above); measuring the rest\n");
    }
#endif
    if (mismatch) {
        std::fprintf(
            stderr,
            "bench: checksums disagree on 'Dataset': arena=%llu protoc=%llu protoc-warm=%llu "
            "stream=%llu",
            static_cast<unsigned long long>(c_arena), static_cast<unsigned long long>(c_protoc),
            static_cast<unsigned long long>(c_protoc_warm),
            static_cast<unsigned long long>(c_stream));
#ifdef RAPIDPROTO_HAVE_PROTOZERO
        std::fprintf(stderr, " protozero=%llu", static_cast<unsigned long long>(c_pz));
#endif
#ifdef RAPIDPROTO_HAVE_UPB
        if (upb_ok) {
            std::fprintf(stderr, " upb=%llu", static_cast<unsigned long long>(c_upb));
        }
#endif
        std::fprintf(stderr, "\n");
        return 1;
    }

    // Headline parse-time comparison on the shared harness (bench_harness.hpp): frequency-invariant
    // cycles/byte + drift-invariant ratios vs the protoc baseline, with a significance verdict.
    // '+X%' = the decoder out-throughputs protoc (so +53% == 1.53x). protoc is arm 0 (the baseline);
    // protoc and the arena are each measured "cold" (fresh arena) and "warm" (reset+reuse).
    rapidproto::Arena warm;
    if (!rpbench::json_mode()) {
        std::printf("bench: Dataset with %d people, wire = %zu bytes\n\n", kPeople, buf.size());
    }
    std::vector<rpbench::Arm> arms = {
        {"protoc", [&]() { return rpbaseline::protoc_dataset(buf); }},
        {"protoc-warm", [&]() { return rpbaseline::protoc_dataset_warm(buf); }},
        {"arena-cold",
         [&]() {
             rapidproto::Arena a;
             return checksum_arena_dataset(rp::arena::bench::Dataset::decode(view, a));
         }},
        {"arena-warm",
         [&]() {
             warm.reset();
             return checksum_arena_dataset(rp::arena::bench::Dataset::decode(view, warm));
         }},
        {"streamgen", [&]() { return checksum_stream(view); }},
    };
#ifdef RAPIDPROTO_HAVE_PROTOZERO
    arms.push_back({"protozero", [&]() { return rpbaseline::protozero_dataset(view); }});
#endif
#ifdef RAPIDPROTO_HAVE_UPB
    if (upb_ok) {
        // Decode + accessor-walk checksum into a fresh upb arena (arena-cold semantics; upb has
        // no reset, and the arm doesn't yet start each decode on a reused block with
        // upb_Arena_Init): the SAME work every other arm does. The walk reads through
        // pre-resolved upb_MiniTableField handles, not reflection, so upb isn't flattered (walk
        // skipped) and avoids per-field name lookups; it pays a little more than generated
        // getters would (see bench_upb.hpp).
        arms.push_back({"upb", [&]() { return rpupb::decode_and_sum_dataset(view); }});
    }
#endif
    // From here on `bad` carries the harness's per-run mismatch counts to the exit code, same
    // shape as bench_streamgen.cpp -- bench.yml's every-scenario-cross-checks claim is only true
    // because these verdicts reach main's return.
    int bad = 0;
    bad += rpbench::run("Dataset", static_cast<double>(buf.size()), arms);

#ifdef RAPIDPROTO_BENCH_MESSAGES
    // google_message1/2 (own TU, same placement rule as the compute arm below): a negative
    // return is a checksum mismatch or dataset-load failure, a positive one the harness's
    // per-arm mismatch count.
    {
        const int messages_bad = rpmessages::run_arm();
        if (messages_bad < 0) {
            return 1;
        }
        bad += messages_bad;
    }
#endif

#ifdef RAPIDPROTO_BENCH_OSM
    // OSM PBF scenarios (own TU, same rules as the messages arm above): decode a real
    // OpenStreetMap extract against protoc and libosmium -- see bench_arm_osm.hpp.
    {
        const int osm_bad = rposm::run_arm();
        if (osm_bad < 0) {
            return 1;
        }
        bad += osm_bad;
    }
#endif

#ifdef RAPIDPROTO_BENCH_COMPUTE
    // The large real-world schema arm lives in its OWN translation unit (bench_arm_compute.cpp):
    // measured variants sharing a translation unit re-time each other whenever the file changes,
    // which produces deltas that look like results but are not (see bench_arm_compute.hpp).
    if (!rpcompute::run_arm()) {
        return 1;
    }
#endif

    rapidproto::Arena mem_arena;
    (void)rp::arena::bench::Dataset::decode(view, mem_arena);
    const rpbaseline::ProtocMemory protoc_mem = rpbaseline::protoc_dataset_memory(buf);
    const std::size_t mem_a_used = mem_arena.bytes_used();
    const std::size_t mem_a_held = mem_arena.bytes_reserved();
    const std::size_t mem_p_used = protoc_mem.used;
    const std::size_t mem_p_held = protoc_mem.held;

    if (rpbench::json_mode()) {
        std::printf(R"({"rec":"mem","shape":"Dataset","arena_used":%zu,"arena_held":%zu,)"
                    R"("protoc_used":%zu,"protoc_held":%zu})"
                    "\n",
                    mem_a_used, mem_a_held, mem_p_used, mem_p_held);
    } else {
        std::printf(
            "\npeak memory of one Dataset decode in bytes, arena decoder and protoc alike:\n");
        std::printf("  in use:  arena %9zu  protoc %9zu  (%.2fx)\n", mem_a_used, mem_p_used,
                    static_cast<double>(mem_a_used) / static_cast<double>(mem_p_used));
        std::printf("  held:    arena %9zu  protoc %9zu  (%.2fx)\n", mem_a_held, mem_p_held,
                    static_cast<double>(mem_a_held) / static_cast<double>(mem_p_held));
        std::printf("checksum %llu (all agree)\n", static_cast<unsigned long long>(c_arena));
    }

    // Repeated / packed-array shapes: the axes that stress the arena's repeated-field path -- packed
    // varint vs fixed-width elements (same element count), and many-messages-few-elements vs
    // few-messages-many-elements (same element count). Arena (warm) against protoc; the arena cyc/B
    // across these runs is the signal for repeated-field decode work.
    if (!rpbench::json_mode()) {
        std::printf("\nrepeated / packed-array shapes (arena-warm vs protoc):\n");
    }
    const auto bench_bigset = [](const char* name, const std::string& b) {
        rapidproto::ByteView v(b);
        rapidproto::Arena w;
        std::vector<rpbench::Arm> a = {
            {"protoc", [&]() { return rpbaseline::protoc_big_set(b); }},
            {"protoc-warm", [&]() { return rpbaseline::protoc_big_set_warm(b); }},
            {"arena-warm",
             [&]() {
                 w.reset();
                 return checksum_arena_big(rp::arena::bench::BigSet::decode(v, w));
             }},
        };
        return rpbench::run(name, static_cast<double>(b.size()), a);
    };
    bad += bench_bigset("packed int64(varint)", load_scenario("big_varint"));  // 200k varint elems
    bad += bench_bigset("packed double(fixed)", load_scenario("big_fixed"));   // 200k fixed elems
    bad += bench_bigset("osm: sint64 deltas + enum", load_scenario("big_osm"));  // packed witness
    bad += bench_bigset("few msgs, big arrays", load_scenario("big"));  // 30 msgs x 20k elements
    {
        const std::string wbuf = load_scenario("wide");  // 50k msgs x tiny arrays -- ~600k elements
        rapidproto::ByteView v(wbuf);
        rapidproto::Arena w;
        std::vector<rpbench::Arm> a = {
            {"protoc", [&]() { return rpbaseline::protoc_wide(wbuf); }},
            {"protoc-warm", [&]() { return rpbaseline::protoc_wide_warm(wbuf); }},
            {"arena-warm",
             [&]() {
                 w.reset();
                 return checksum_arena_wide(rp::arena::bench::WideSet::decode(v, w));
             }},
        };
        bad += rpbench::run("many msgs, tiny arrays", static_cast<double>(wbuf.size()), a);
    }
    {
        // Scalar-heavy records (no strings/packed/maps): decode time is dominated by per-field tag
        // dispatch, so this is the shape that isolates dispatch-shape wins (unlike the string/array-bound
        // shapes above). 20k records x ~34 bytes.
        const std::string rbuf = load_scenario("records");
        // The streaming bench decodes the SAME scenario from bench_records.hpp's hand-built
        // wire. The two are NOT byte-identical -- proto3's serializer omits zero-valued implicit
        // fields the hand-builder writes explicitly (adding this check exposed that the old
        // "identical bytes" comment was false) -- so assert VALUE equality through protoc as the
        // oracle: parsing the hand wire and re-serializing must reproduce protoc's own bytes.
        // That is what makes the two binaries' checksums comparable, checked instead of hoped.
        {
            bench::RecordSet reparsed;
            std::string canon;
            if (!reparsed.ParseFromString(rpbench::make_records_wire(20000)) ||
                !reparsed.SerializeToString(&canon) || canon != rbuf) {
                std::printf(
                    "FAIL: bench_records.hpp's hand-built RecordSet wire decodes to "
                    "different values than protoc's serialization\n");
                return 1;
            }
        }
        rapidproto::ByteView v(rbuf);
        rapidproto::Arena w;
        std::vector<rpbench::Arm> a = {
            {"protoc", [&]() { return rpbaseline::protoc_record(rbuf); }},
            {"protoc-warm", [&]() { return rpbaseline::protoc_record_warm(rbuf); }},
            {"arena-warm",
             [&]() {
                 w.reset();
                 return checksum_arena_record(rp::arena::bench::RecordSet::decode(v, w));
             }},
        };
        bad += rpbench::run("scalar records (dispatch-bound)", static_cast<double>(rbuf.size()), a);
        // The same payload with 17 of each Record's 20 fields dropped (own TU, see the header).
        bad += rprecords_sparse::run_arm(rbuf);
    }

    // Repeated-varint sweep: the packed int64 decode surface across element byte width x count. Part of
    // the machine-readable comparison (runs in JSON mode too), so it precedes the early return below.
    bad += sweep_repeated_varint();
    // Packed sint64 / enum at 1M: same wire+kernels, measuring the zigzag / enum-cast conversion cost.
    bad += sweep_repeated_varint_types();

    // Chunk-cap sweep: held/used (the arena's growth + chunk-tail waste) and parse time across shapes
    // and sizes up to ~32 MB. Arena only; this tunes the Arena's chunk-growth policy. It is deep
    // analysis, not part of the machine-readable comparison, so JSON mode skips it entirely.
    if (rpbench::json_mode()) {
        // A mismatch is also carried per-arm as "ok":false in this run's NDJSON output (bench.py
        // echoes it on failure); keep the exit code too.
        return bad != 0 ? 1 : 0;  // the chunk-cap sweep (which feeds g_sink) is skipped
    }
    std::printf("\n=== arena chunk-cap sweep (held/use = growth + chunk-tail waste) ===\n");
    sweep_shape(
        "mixed (Dataset)", [](int n) { return make_dataset(n); },
        [](rapidproto::ByteView v, rapidproto::Arena& a) {
            const rp::arena::bench::Dataset* d = rp::arena::bench::Dataset::decode(v, a);
            return d != nullptr ? checksum_arena_dataset(d) : 0;
        },
        {2000, 22000, 88000, 176000});
    sweep_shape(
        "many-small (WideSet)", [](int n) { return make_wide(n); },
        [](rapidproto::ByteView v, rapidproto::Arena& a) {
            const rp::arena::bench::WideSet* d = rp::arena::bench::WideSet::decode(v, a);
            return d != nullptr ? checksum_arena_wide(d) : 0;
        },
        {6000, 62000, 250000, 520000});
    sweep_shape(
        "few-big (BigSet)", [](int n) { return make_big(n, 20000); },
        [](rapidproto::ByteView v, rapidproto::Arena& a) {
            const rp::arena::bench::BigSet* d = rp::arena::bench::BigSet::decode(v, a);
            return d != nullptr ? checksum_arena_big(d) : 0;
        },
        {2, 20, 80, 160});
    sweep_shape(
        "fixed-submsg (Particle)", [](int n) { return make_particles(n); },
        [](rapidproto::ByteView v, rapidproto::Arena& a) {
            const rp::arena::bench::ParticleSet* d = rp::arena::bench::ParticleSet::decode(v, a);
            return d != nullptr ? checksum_arena_particle(d) : 0;
        },
        {6000, 60000, 250000, 500000});

    if (bad != 0) {
        std::printf("\nFAIL: %d checksum mismatch(es)\n", bad);
        return 1;
    }
    if (g_sink == 0) {  // the sink is what stops the sweeps being optimized away
        std::puts("\nFAIL: every decode in the chunk-cap sweep returned a zero checksum");
        return 2;
    }
    std::puts("\nall checksums agree.");
    return 0;
}
