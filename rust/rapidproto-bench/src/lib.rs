//! Rust decode benchmarks mirroring the C++ benches scenario for scenario, over the bytes those
//! benches dump (see [`payloads`]):
//!
//! - the arena decoder against the Rust ecosystem: the `bench` runner and `examples/perf_bench.rs`
//!   (the C++ `rapidproto_arena_bench`'s scenarios), plus the criterion A/B bench `benches/decode.rs`;
//! - the streaming decoder against a hand-written wire loop: the `stream` runner,
//!   `examples/perf_stream.rs` and `benches/stream.rs` (the C++ `rapidproto_bench`'s); see [`stream`].
//!
//! ARENA ARMS. RapidProto's: `rapidproto`, the arena decoder cold (arm 0, the baseline: a fresh
//! `Arena` per decode); `rapidproto-warm`, one arena reset per decode; and `rapidproto-stream`, the
//! streaming decoder, where the C++ bench runs one. Then each competitor crate (a module under
//! `competitors/` and a line in the `arms!` macro below): prost, rust-protobuf, quick-protobuf,
//! femtopb, and google-upb behind its feature. The real-world datasets ([`external`]) and
//! `records sparse (dropped)` run RapidProto's arms only.
//!
//! CHECKSUM. On the shared shapes (`tests/bench/bench.proto`) every arm walks every field into one
//! wrapping `u64` sum, so a lazy or owning decoder is not flattered by skipping work, and a scenario's
//! arms must agree or the run aborts. Every arm's walk is the C++ arena bench's, value for value
//! (string/bytes -> length, bool -> 0/1, double -> IEEE bits, integers -> value with C++'s casts,
//! and every element of a repeated field or map), so both languages do the same work and the arms
//! must also equal the checksum the C++ dump records beside each shape. The messages are proto3
//! (absent fields read as zero), so walking every accessor equals walking the present fields. The
//! real-world datasets use the C++ walks, ported, too. `records sparse (dropped)` sums the three
//! fields its drop profile keeps, as C++ does; the dump records no checksum for it.

// RapidProto's cold and warm arms for message type `$ty`, `$ck` walking the decoded tree; the warm
// arm owns its arena. Defined ahead of the modules using it.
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
/// runtime borrow check per call. Arms are boxed as `dyn Decode` so arms of different decoders share
/// a type.
pub trait Decode {
    /// Decode `input` and return its checksum.
    fn decode(&mut self, input: &[u8]) -> u64;

    /// Decode every buffer once and return the wrapping sum of the checksums. A timed sample is whole
    /// passes, so a boxed arm costs one dynamic call per pass, not per buffer, as with the C++ benches'
    /// `pool_pass`.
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
    /// The arm cannot decode this scenario's schema (a feature gap, e.g. femtopb has no `map` support
    /// so it cannot decode `dataset`). The string is the reason, shown in the table. An unsupported
    /// arm is still LISTED and flagged in the output, never silently dropped, but it is excluded from
    /// the agreement gate and from timing.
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

// The arms for a scenario: ours first (arm 0, the cold baseline, then the others `ours` runs for that
// message type), then each competitor. To add a competitor: write its module under `competitors/` and
// append one `competitors::<name>::$ty()` call here -- it then joins every scenario of its message type
// AND the agreement test, no other edits. An arm that cannot support a scenario returns
// `Arm::unsupported(..)` for it (e.g. femtopb for `dataset`), so it stays in the list and is flagged in
// the table rather than dropped. The google-upb capstone is appended only under its off-by-default
// feature (it carries a protoc/C-toolchain build dep the other arms avoid).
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
/// The `rv-enum` sweep's arms: [`big_arms`], but quick-protobuf's generated enums are closed -- a value
/// that is not a `Kind` (the sweep's varints are not) decodes as the default -- so it is unsupported.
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
/// `records sparse (dropped)`: RapidProto's arms only. The scenario measures RapidProto's drop
/// profile against C++'s, where protoc's full parse is the baseline arm.
pub fn recordset_sparse_arms() -> Vec<Arm> {
    ours::recordset_sparse()
}

/// Whether `arm`'s decoder for `scenario`'s message is unsound: it reads a packed fixed-width field as
/// an UNALIGNED borrowed slice -- undefined behaviour whenever the input leaves the field's data
/// misaligned.
/// Only quick-protobuf's zero-copy `read_packed_fixed` does this (see [`competitors::quick_protobuf`]),
/// and the schema's only packed fixed-width field is `Big.reals` (`repeated double`), so the unsound
/// decoders are quick-protobuf's for `BigSet` (the `big*` shapes) and `Big` (the varint sweeps). It
/// hands back a `&[f64]` pointing straight into the (align-1) input. Correct on x86 in a release build
/// where the check is compiled out, but a misaligned reference -- it aborts under debug UB-checks /
/// Miri, and would misread on a big-endian host. (Our own arena decoder instead memcpy's packed fixed
/// data into an aligned arena array, so it is sound.) Only `big` and `big_fixed` fill `reals`
/// (tests/bench_arena.cpp), so only their runs execute the misaligned read, but a decoder that is
/// unsound for its message is flagged on every payload of it. The runner uses this to drop the arm
/// from these scenarios in a debug build and to flag the measurement in the release table / ndjson,
/// so the generated benchmark tables can mark it.
pub fn has_unaligned_fixed_slice_ub(scenario: &str, arm: &str) -> bool {
    let decodes_big = matches!(scenario, "big" | "big_varint" | "big_fixed" | "big_osm")
        || scenario.starts_with("rv");
    arm == "quick-protobuf" && decodes_big
}

/// The arena scenarios, in the C++ bench's order: `dataset` (with the arena memory report), the
/// real-world datasets ([`external`]), the other 7 shared shapes (named by their payload file) with
/// `records sparse (dropped)` (the `records` payload under a drop profile) after `records`, then the
/// repeated-varint sweeps -- `rv <dist> <count>` (a single `Big` carrying packed int64 `numbers`,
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
        // `records`' input, but the drop profile keeps three fields, so `records.sum` is not its sum.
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
