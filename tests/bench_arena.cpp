// Arena benchmark (rapidproto_arena_bench), a standalone -O3 -DNDEBUG executable with the same
// alignment flags as rapidproto_bench. main() runs, in order:
// - Dataset (2000 records) on the shared harness (bench_harness.hpp), protoc as arm 0: protoc with
//   a new Arena per decode and protoc-warm with a reused block, the arena decoder cold (a fresh
//   arena) and warm (reset and reused), the streaming decoder, protozero and upb. All of them must
//   agree on one checksum before anything is timed.
// - Google's payloads, the OSM scenarios and the compute schema, each in its own file, when this
//   build has them.
// - Peak memory of one Dataset decode, arena decoder against protoc: in use (bytes_used against
//   SpaceUsed) and held (bytes_reserved against SpaceAllocated). protoc's figures add the heap
//   buffers of its long strings, which its Arena doesn't count (bench_protoc.cpp).
// - Repeated and packed shapes, arena-warm against protoc and protoc-warm: packed varint against
//   fixed-width elements, many messages with small arrays against a few with big ones (same element
//   counts), and an OSM-like run of sint64 deltas and enums. Then scalar records, in full and under
//   a drop profile.
// - The packed-varint sweeps over element width and count (bench_varint.hpp).
// - A chunk-cap sweep, arena decoder only, skipped in JSON mode: four shapes (Dataset, WideSet's
//   many small arrays, BigSet's few big ones, ParticleSet's fixed-size sub-messages), each grown
//   from about 0.3 to 36 MB of input. It prints held/used and the cold and warm decode times.
//
// Tuned constants
//
// The chunk cap (kMaxChunk, arena_runtime.hpp) and the inline sub-message cutoff (arenagen
// layout.hpp) are compile-time constants, so each was tuned by rebuilding at several values and
// rerunning this benchmark. The shapes above exist to make each one matter.
// - Chunk cap, 96 KiB. The original sweep tried none, 64, 96 and 128 KiB. At 96 KiB held/used
//   stayed at about 1.0-1.2x for every shape and size, against 1.4-1.9x uncapped, whose last chunk
//   was about half empty (about twice the held memory for the largest inputs). Warm time didn't
//   depend on the cap, and 96 KiB stays under glibc's 128 KiB mmap threshold. The sweep now prints
//   1.0-1.2x for Dataset, WideSet and ParticleSet but 1.30-1.67x for BigSet. BigSet's packed
//   `numbers` arrays hold 20,000 int64 elements, 160,000 bytes, more than the cap. A packed varint
//   array is allocated at one element per input byte and then trimmed to the element count, but the
//   chunk it took keeps the untrimmed size. Sizing the array by input bytes came after the original
//   sweep.
// - Inline sub-message cutoff, 16 bytes. The original sweep tried 16, 24 and 32 on ParticleSet,
//   whose 24-byte Vec3 is boxed at 16 and stored inline from 24. A fixed-size sub-message of size S
//   stored inline in a growable array costs about 2S of array memory (the element and its copy when
//   the array grows), a pointer about 16 + S, so storing by value pays only up to S = 16. Inlining
//   Vec3 raised used memory on the largest ParticleSet row (about 34 MB of input) by 16%, from 57.6
//   to 67.1 MB, and gained no time.
//
// Strings and bytes need no tuning: they borrow from the input (ArenaString is a 12-byte cell), so
// nothing is copied into the arena and there's no inline width to sweep.
//
// docs/running-benchmarks.md says how to run it.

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
#include "bench_arm_messages.hpp"        // google_message1/2 scenarios (declaration only; own file)
#include "bench_arm_osm.hpp"             // OSM PBF scenarios (declaration only; own file)
#include "bench_arm_records_sparse.hpp"  // drop-profile records (declaration only; own file)
#include "bench_baselines.hpp"  // third-party baselines, in their own files (see that header)
#include "bench_harness.hpp"    // rpbench: the measurement harness (shared with rapidproto_bench)
#include "bench_payloads.hpp"   // the shared payload directory (RAPIDPROTO_BENCH_DIR / _DUMP_DIR)
#include "bench_records.hpp"    // the hand-built RecordSet wire, asserted against protoc below
#include "bench_upb.hpp"     // upb baseline arm (whole header no-ops without RAPIDPROTO_HAVE_UPB)
#include "bench_varint.hpp"  // repeated-varint sweep builders (shared with the streaming bench)
#include "rapidproto/arena_runtime.hpp"
#include "rapidproto/runtime.hpp"

#ifdef RAPIDPROTO_BENCH_COMPUTE
#include "bench_arm_compute.hpp"
#endif

namespace {

constexpr int kPeople = 2000;  // Dataset's record count in the timed scenario and the dump

std::uint64_t bits(double d) {
    std::uint64_t b = 0;
    std::memcpy(&b, &d, sizeof b);
    return b;
}

// Payload builders

// A builder's wire bytes. Deterministic serialization writes map entries in a fixed order, so a
// payload's bytes are the same on every run. A failed serialize ends the program, since every arm
// would decode a wrong payload.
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

// The mixed shape: records with scalars, strings, a nested message, repeated scalars, strings and
// sub-messages, and a map. `people` scales the payload size.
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

// Many small arrays: six short repeated fields per record, which a decode turns into many tiny
// allocations.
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

// Few big arrays: a handful of records, each dominated by two large scalar arrays. The doubles
// array alone is `per` * 8 bytes; at the chunk-cap sweep's `per` of 20,000 that exceeds the chunk
// cap, so the array takes a chunk of its own.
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

// Packed-scalar shapes for the varint-against-fixed comparison: same element count and structure,
// one all int64 (varint) and one all double (fixed width). Together the two runs isolate the packed
// decode cost per element kind.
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
// The shape of OSM DenseNodes or a vector tile: repeated sub-messages, each with a packed sint64
// run of deltas (small signed values whose zigzag encoding takes 1-2 bytes, the narrow mixed widths
// the Struct and Bulk kernels target) and a packed run of small enums. It adds what the
// single-field, single-width `rv` sweep lacks: many messages, framing between the packed spans,
// and deltas mixed with enums. A deterministic xorshift makes the bytes reproducible.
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
            // 1 in 16 a larger jump (up to 3 bytes zigzagged), else a small delta (1-2 bytes).
            const std::int64_t delta = ((next() % 16U) == 0U)
                                           ? static_cast<std::int64_t>(next() % 200000U) - 100000
                                           : static_cast<std::int64_t>(next() % 256U) - 128;
            b->add_zz(delta);
            b->add_kinds((next() & 1U) != 0U ? bench::KIND_ONE : bench::KIND_UNSPECIFIED);
        }
    }
    return serialized(bs);
}

// Fixed-size sub-messages, always present: each record carries two 24-byte Vec3s, boxed behind a
// pointer at the default cutoff of 16 (see the tuned constants at the top of this file).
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

// A RecordSet of scalar-heavy records (no strings, packed fields or maps) with small values, so
// per-field cost is dominated by tag dispatch. Every field is set, and protoc writes them in field
// order, but proto3 leaves the zero values off the wire.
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

// Shared scenario payloads
//
// Every benched shape, keyed by the file stem this bench and the Rust decode bench both use under
// RAPIDPROTO_BENCH_DIR. The make_* parameters here are the source: the dump
// (RAPIDPROTO_BENCH_DUMP_DIR) writes make_scenario() for each name, and load_scenario() reads that
// file back, so both benches decode the same protoc-serialized bytes. The Rust side is decode-only
// and can't build them. `particles` is dumped for the Rust bench; this one times it only in the
// chunk-cap sweep.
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

// The payload for `name`: the shared file under RAPIDPROTO_BENCH_DIR when set (both benches then
// decode the same bytes), else built in-process for a standalone C++ run.
std::string load_scenario(std::string_view name) {
    if (const char* const dir = rpbench::payload_dir()) {
        return rpbench::read_payload(std::string(dir) + "/" + std::string(name) + ".bin");
    }
    return make_scenario(name);
}

// Checksums
//
// Every arm of a scenario must arrive at the same checksum, which also keeps its decode from being
// optimized away. The arena walks are the Rust bench's reference too: the dump records them
// (shape_checksum).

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
        for (const std::int64_t v : it.zz()) {  // sint64 (zigzag), the OSM-delta shape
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

// The arena walk's checksum over shape `name`'s payload, or nullopt when it does not decode. The
// dump records it beside the payload (<name>.sum), and the Rust runner holds its arms to it.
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

// Chunk-cap sweep timing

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

// Fewer inner iterations as the payload grows, so a 36 MB row still finishes quickly.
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

// Repeated-varint sweeps
//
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

// The same for packed sint64 `zz` (field 3) and enum `kinds` (field 4), the per-type sweep's arms.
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

// Packed int64 (rp::arena::bench::Big.numbers) across the element widths of
// rpbench::varint_dists() and element counts from 10 to 1,000,000: arena-warm against protoc, with
// protozero as a raw-parse reference. The streaming bench sweeps the same shapes. Returns the
// number of arms whose checksum disagreed.
int sweep_repeated_varint() {
    int bad = 0;
    for (const auto& dist : rpbench::varint_dists()) {
        for (const int count : rpbench::varint_lengths()) {
            // Name first, so a scenario filter skips the pool build below and not only the
            // measurement; a pool is up to 80 MB and would dominate a filtered run.
            const std::string name = rpbench::rv_scenario_name(dist, count);
            if (!rpbench::scenario_selected(name.c_str())) {
                continue;
            }
            // A pool of distinct-seed buffers, decoded whole per sample (bench_varint.hpp says
            // why).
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

// Packed sint64 (`zz`, field 3) and packed enum (`kinds`, field 4) carry the same packed-varint
// wire as `numbers`, so they run the same classifier and kernels; only the per-element conversion
// differs (zigzag for sint64, an int32 cast for enum, next to nothing for int64). This sweep
// decodes the two at 1M elements, so the conversion cost compares directly with the
// `rv <dist> 1M` int64 rows. sint64 runs every width, enum only the widths whose values fit int32
// (enum_narrow): a wider value would be truncated, and protoc and our decoders could then
// disagree. Returns the number of arms whose checksum disagreed.
int sweep_repeated_varint_types() {
    const auto run_type = [&](const rpbench::VarintDist& dist, int field_number, const char* tag,
                              auto arena_sum, auto protoc_sum, auto protozero_sum) {
        // Name first, so a scenario filter skips the pool build (as in sweep_repeated_varint).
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
    // to RAPIDPROTO_BENCH_DUMP_DIR and exit without benching. Shapes are written as protoc
    // serializes them; real-world datasets only when this build has them.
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

    // Print the libprotobuf version, so a number is never separated from the protoc it was measured
    // against. (The macro encodes MMmmmppp.)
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

    // Cross-check every decoder's Dataset checksum before timing anything.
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
    // Both upb walks must agree with every other decoder: the reflective one (validation only,
    // never timed) and the accessor walk the timed arm runs (bench_upb.hpp). A failed init
    // degrades to a missing arm rather than a failed bench, since upb's code comes from the
    // corpus pin.
    const bool upb_ok = rpupb::init();
    std::uint64_t c_upb = 0;
    if (upb_ok) {
        c_upb = rpupb::checksum_dataset(view);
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

    // The Dataset comparison on the shared harness (bench_harness.hpp), protoc as arm 0. '+X%' is
    // an arm's throughput gain over protoc (+53% is 1.53 times). protoc and the arena decoder each
    // run cold (a fresh arena per decode) and warm (one arena, reset and reused).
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
        // Decode and accessor-walk checksum into a fresh upb arena, like arena-cold: upb has no
        // reset, and the arm doesn't yet start each decode on a reused block with
        // upb_Arena_Init. bench_upb.hpp describes the walk and what it costs.
        arms.push_back({"upb", [&]() { return rpupb::decode_and_sum_dataset(view); }});
    }
#endif
    // From here on `bad` carries the harness's per-run mismatch counts to the exit code, as in
    // bench_streamgen.cpp; bench.yml relies on a mismatch in any scenario failing the program.
    int bad = 0;
    bad += rpbench::run("Dataset", static_cast<double>(buf.size()), arms);

#ifdef RAPIDPROTO_BENCH_MESSAGES
    // google_message1/2 (own file, see bench_baselines.hpp): a negative return is a checksum
    // mismatch in the startup check, a positive one the harness's per-arm mismatch count. An
    // unreadable dataset skips the scenarios with a note and returns 0.
    {
        const int messages_bad = rpmessages::run_arm();
        if (messages_bad < 0) {
            return 1;
        }
        bad += messages_bad;
    }
#endif

#ifdef RAPIDPROTO_BENCH_OSM
    // OSM PBF scenarios (own file, same return values as the messages arm above): a real
    // OpenStreetMap extract against protoc and libosmium (bench_arm_osm.hpp).
    {
        const int osm_bad = rposm::run_arm();
        if (osm_bad < 0) {
            return 1;
        }
        bad += osm_bad;
    }
#endif

#ifdef RAPIDPROTO_BENCH_COMPUTE
    // The large real-world schema, in its own file (bench_arm_compute.cpp) for the reason in
    // bench_baselines.hpp.
    if (!rpcompute::run_arm()) {
        return 1;
    }
#endif

    // Peak memory of one Dataset decode. The arena decoder's in-use bytes include what its repeated
    // arrays leave behind as they double (the old copies and the unused capacity), and held adds
    // the unused end of each chunk; the chunk-cap sweep prints held/used by size.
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

    // Repeated and packed shapes, the axes that stress the arena decoder's repeated-field path:
    // packed varint against fixed-width elements, and many messages with few elements against a few
    // with many (same element counts). arena-warm against protoc and protoc-warm; the arena
    // decoder's cyc/B across these runs tracks its repeated-field decode work.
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
    bad += bench_bigset("osm: sint64 deltas + enum", load_scenario("big_osm"));  // see make_big_osm
    bad += bench_bigset("few msgs, big arrays", load_scenario("big"));  // 30 msgs x 20k elements
    {
        const std::string wbuf = load_scenario("wide");  // 50k msgs x tiny arrays, 600k int32s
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
        // Scalar-heavy records (no strings, packed fields or maps): decode time is dominated by
        // per-field tag dispatch, so this shape isolates changes to dispatch, unlike the string-
        // and array-bound shapes above. 20k records of about 67 bytes.
        const std::string rbuf = load_scenario("records");
        // The streaming bench decodes the same records from bench_records.hpp's hand-built wire.
        // The two aren't byte-identical, because proto3's serializer omits the zero-valued
        // implicit fields the hand builder writes, so check that they hold the same values:
        // parsing the hand wire and serializing it again through serialized(), as the payload was,
        // must reproduce protoc's bytes. That keeps the two programs' checksums comparable.
        {
            bench::RecordSet reparsed;
            if (!reparsed.ParseFromString(rpbench::make_records_wire(20000)) ||
                serialized(reparsed) != rbuf) {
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
        // The same payload with 17 of each Record's 20 fields dropped (own file, see the header).
        bad += rprecords_sparse::run_arm(rbuf);
    }

    // Repeated-varint sweep: packed int64 across element width and count. It's part of the
    // machine-readable comparison (it runs in JSON mode too), so it comes before the early return
    // below.
    bad += sweep_repeated_varint();
    // Packed sint64 and enum at 1M elements: the zigzag and enum-cast conversion cost.
    bad += sweep_repeated_varint_types();

    // Chunk-cap sweep: held/used and decode time across shapes and sizes up to about 36 MB, arena
    // decoder only, for tuning the Arena's chunk growth (see the top of this file). It isn't part
    // of the machine-readable comparison, so JSON mode skips it.
    if (rpbench::json_mode()) {
        // A mismatch is also carried per arm as "ok":false in this run's NDJSON output (bench.py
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
