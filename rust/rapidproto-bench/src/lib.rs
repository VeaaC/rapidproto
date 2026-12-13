//! Rust decode benchmarks over the bytes the C++ benches dump (see [`payloads`]):
//!
//! - the arena decoder against the Rust ecosystem: the `bench` runner and `examples/perf_bench.rs`
//!   (the C++ `rapidproto_arena_bench`'s scenarios), plus the criterion A/B bench
//!   `benches/decode.rs`;
//! - the streaming decoder against a hand-written wire loop: the `stream` runner,
//!   `examples/perf_stream.rs` and `benches/stream.rs` (the C++ `rapidproto_bench`'s); see
//!   [`stream`].
//!
//! The few scenarios that differ from the C++ benches' say so where they are defined.
//!
//! RapidProto's arena-bench arms are `rapidproto`, the arena decoder cold (arm 0, the baseline: a
//! fresh `Arena` per decode); `rapidproto-warm`, one arena reset per decode; and
//! `rapidproto-stream`, the streaming decoder, where the C++ bench runs one. Each competitor crate
//! adds an arm (a module under `competitors/` and a line in the `arms!` macro below): prost,
//! rust-protobuf, quick-protobuf, femtopb, and google-upb behind its feature. The real-world
//! datasets ([`external`]) and `records sparse (dropped)` run RapidProto's arms only.
//!
//! On the shared shapes (`tests/bench/bench.proto`) every arm walks every field into one wrapping
//! `u64` checksum, so a lazy or owning decoder can't skip work and the optimizer can't drop the
//! decode. A scenario's arms must agree or the run aborts. Every arm's walk is the C++ arena
//! bench's, value for value (string/bytes -> length, bool -> 0/1, double -> IEEE bits,
//! integers -> value with C++'s casts, and every element of a repeated field or map), so both
//! languages do the same work, and the arms must also equal the checksum the C++ dump records
//! beside each shape. The messages are proto3 (absent fields read as zero), so walking every
//! accessor equals walking the present fields. The real-world datasets use the C++ walks too,
//! ported. `records sparse (dropped)` sums the three fields its drop profile keeps, as C++ does;
//! the dump records no checksum for it.

// RapidProto's cold and warm arms for message type `$ty`, `$ck` walking the decoded message; the
// warm arm owns its arena. Defined ahead of the modules using it.
macro_rules! arena_arms {
    ($ty:ty, $ck:path) => {{
        let mut warm = ::rapidproto::Arena::new();
        vec![
            $crate::Arm::new("rapidproto", |b| {
                let arena = ::rapidproto::Arena::new();
                $ck(<$ty>::decode(b, &arena).expect("the arena decoder accepts the payload"))
            }),
            $crate::Arm::new("rapidproto-warm", move |b| {
                warm.reset();
                $ck(<$ty>::decode(b, &warm).expect("the arena decoder accepts the payload"))
            }),
        ]
    }};
}

pub mod checksum;
pub mod competitors;
pub mod external;
mod ours;
pub mod payloads;
pub mod runner;
pub mod stream;

use payloads::Source;
use runner::Scenario;

/// One decoder's whole job: decode an input and return the fairness checksum. Any
/// `FnMut(&[u8]) -> u64` is one, so an arm owns its reused state (a warm arena, a buffer) with no
/// runtime borrow check per call. Arms are boxed as `dyn Decode` so arms of different decoders
/// share a type.
pub trait Decode {
    /// Decode `input` and return its checksum.
    fn decode(&mut self, input: &[u8]) -> u64;

    /// Decode every buffer once and return the wrapping sum of the checksums. A timed sample is
    /// whole passes, so a boxed arm costs one dynamic call per pass, not per buffer.
    fn pass(&mut self, buffers: &[Vec<u8>]) -> u64 {
        buffers
            .iter()
            .fold(0u64, |sum, b| sum.wrapping_add(self.decode(b)))
    }
}

impl<F: FnMut(&[u8]) -> u64> Decode for F {
    fn decode(&mut self, input: &[u8]) -> u64 {
        self(input)
    }
}

/// Builds the arms for a scenario (arm 0 = baseline), so several scenarios can share one builder.
pub type ArmsFn = fn() -> Vec<Arm>;

/// How an arm handles a given scenario.
pub enum ArmRun {
    /// Decodes the payload and returns the fairness checksum.
    Supported(Box<dyn Decode>),
    /// The arm can't decode this scenario's schema (a feature gap, such as femtopb's on `dataset`).
    /// The string is the reason, shown in the table. An unsupported arm is still listed and flagged
    /// in the output, but the agreement gate and the timing leave it out.
    Unsupported(&'static str),
}

/// One decoder under test.
pub struct Arm {
    pub name: &'static str,
    pub run: ArmRun,
}

impl Arm {
    /// A supported arm: `f` decodes the payload and returns its fairness checksum.
    pub fn new(name: &'static str, f: impl FnMut(&[u8]) -> u64 + 'static) -> Self {
        Self {
            name,
            run: ArmRun::Supported(Box::new(f)),
        }
    }

    /// An arm that cannot decode this scenario; `reason` is shown in the table.
    pub fn unsupported(name: &'static str, reason: &'static str) -> Self {
        Self {
            name,
            run: ArmRun::Unsupported(reason),
        }
    }

    /// The decoder, or `None` if this arm is unsupported for its scenario.
    pub fn decoder(&mut self) -> Option<&mut dyn Decode> {
        match &mut self.run {
            ArmRun::Supported(d) => Some(d.as_mut()),
            ArmRun::Unsupported(_) => None,
        }
    }

    pub fn is_supported(&self) -> bool {
        matches!(self.run, ArmRun::Supported(_))
    }

    /// The unsupported reason, or `None` if this arm is supported.
    pub fn unsupported_reason(&self) -> Option<&'static str> {
        match &self.run {
            ArmRun::Unsupported(r) => Some(r),
            ArmRun::Supported(_) => None,
        }
    }
}

// The arms for a scenario: ours first (arm 0, the cold baseline, then the others `ours` runs for
// that message type), then each competitor. A competitor added here, with its module under
// `competitors/`, joins every scenario of its message type and the agreement test. An arm that
// can't decode a scenario returns `Arm::unsupported(..)` for it, so the table flags it instead of
// dropping it. The google-upb arm is appended only under its feature, since its build needs
// `protoc` and a C toolchain.
macro_rules! arms {
    ($ty:ident) => {{
        let mut v = ours::$ty();
        v.extend([
            competitors::prost::$ty(),
            competitors::rust_protobuf::$ty(),
            competitors::quick_protobuf::$ty(),
            competitors::femtopb::$ty(),
        ]);
        #[cfg(feature = "google-upb")]
        v.push(competitors::google_upb::$ty());
        v
    }};
}

pub fn dataset_arms() -> Vec<Arm> {
    arms!(dataset)
}
pub fn bigset_arms() -> Vec<Arm> {
    arms!(bigset)
}
pub fn big_arms() -> Vec<Arm> {
    arms!(big)
}
/// The `rv-enum` sweep's arms: [`big_arms`] with quick-protobuf unsupported. Its generated enums
/// are closed, so a value that isn't a `Kind` (the sweep's varints aren't) decodes as the default.
pub fn big_enum_arms() -> Vec<Arm> {
    big_arms()
        .into_iter()
        .map(|a| match a.name {
            "quick-protobuf" => {
                Arm::unsupported(a.name, "closed enums: unknown values decode as 0")
            }
            _ => a,
        })
        .collect()
}
pub fn wideset_arms() -> Vec<Arm> {
    arms!(wideset)
}
pub fn recordset_arms() -> Vec<Arm> {
    arms!(recordset)
}
pub fn particleset_arms() -> Vec<Arm> {
    arms!(particleset)
}
/// `records sparse (dropped)`: RapidProto's arms only, decoding under the drop profile. The C++
/// bench runs the same scenario against protoc's full parse.
pub fn recordset_sparse_arms() -> Vec<Arm> {
    ours::recordset_sparse()
}

/// Whether `arm`'s decoder for `scenario`'s message is unsound: it reads a packed fixed-width field
/// as a borrowed slice, which is undefined behavior whenever the input leaves the field's data
/// misaligned. Only quick-protobuf does this (see [`competitors::quick_protobuf`]), and the
/// schema's only packed fixed-width field is `Big.reals` (`repeated double`), so the unsound
/// decoders are quick-protobuf's for `BigSet` (the `big*` shapes) and `Big` (the varint sweeps).
/// Only `big` and `big_fixed` fill `reals` (tests/bench_arena.cpp), but a decoder unsound for its
/// message is flagged on every payload of it. The runner drops the arm from these scenarios in a
/// debug build and flags the measurement in the release table and ndjson, so the benchmark tables
/// can mark it.
pub fn has_unaligned_fixed_slice_ub(scenario: &str, arm: &str) -> bool {
    let decodes_big = matches!(scenario, "big" | "big_varint" | "big_fixed" | "big_osm")
        || scenario.starts_with("rv");
    arm == "quick-protobuf" && decodes_big
}

/// The arena scenarios, in the C++ bench's order: `dataset` (with the arena memory report), the
/// real-world datasets ([`external`]), the other 7 shared shapes (named by their payload file) with
/// `records sparse (dropped)` (the `records` payload under a drop profile) after `records`, then
/// the repeated-varint sweeps: `rv <dist> <count>` (a single `Big` carrying packed int64 `numbers`,
/// field 1) and, at 1M elements, the same varints as packed sint64 (`rv-zz`, field 3) and enum
/// (`rv-enum`, narrow widths only, field 4).
pub fn scenario_specs() -> Vec<Scenario> {
    // A shape is named by its payload file; its C++ row has a descriptive name (`particles` has no
    // row: the C++ bench decodes it only in its chunk-cap sweep).
    let shape = |name: &'static str, cpp: Option<&str>, arms: ArmsFn| Scenario {
        name: name.to_string(),
        cpp_name: cpp.map(str::to_string),
        source: Source::Arena(name),
        arms,
        mem: None,
        cpp_sum: true,
    };
    let mut out = vec![Scenario {
        mem: Some(ours::dataset_memory),
        ..shape("dataset", Some("Dataset"), dataset_arms)
    }];
    out.extend(external::scenarios());
    out.extend([
        shape("big_varint", Some("packed int64(varint)"), bigset_arms),
        shape("big_fixed", Some("packed double(fixed)"), bigset_arms),
        shape("big_osm", Some("osm: sint64 deltas + enum"), bigset_arms),
        shape("big", Some("few msgs, big arrays"), bigset_arms),
        shape("wide", Some("many msgs, tiny arrays"), wideset_arms),
        shape(
            "records",
            Some("scalar records (dispatch-bound)"),
            recordset_arms,
        ),
        // `records`' input under a drop profile that keeps three fields, so `records.sum` doesn't
        // apply.
        Scenario {
            name: "records sparse (dropped)".to_string(),
            cpp_name: Some("records sparse (dropped)".to_string()),
            cpp_sum: false,
            ..shape("records", None, recordset_sparse_arms)
        },
        shape("particles", None, particleset_arms),
    ]);
    let sweep = |name: String, arms: ArmsFn| Scenario {
        source: payloads::pool(&name),
        cpp_name: Some(name.clone()),
        name,
        arms,
        mem: None,
        cpp_sum: false,
    };
    for dist in payloads::varint_dists() {
        for count in payloads::VARINT_LENGTHS {
            out.push(sweep(payloads::rv_scenario_name(&dist, count), big_arms));
        }
    }
    for dist in payloads::varint_dists() {
        let count = payloads::TYPE_SWEEP_COUNT;
        out.push(sweep(
            payloads::rv_type_scenario_name("zz", &dist, count),
            big_arms,
        ));
        if dist.enum_narrow {
            out.push(sweep(
                payloads::rv_type_scenario_name("enum", &dist, count),
                big_enum_arms,
            ));
        }
    }
    out
}
