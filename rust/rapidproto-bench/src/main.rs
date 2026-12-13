//! The arena runner: the C++ arena bench's (`rapidproto_arena_bench`) scenarios over its dumped
//! payloads, with RapidProto's arms and each competitor's (see the crate docs). The loop, options
//! and output are the shared runner's (`runner.rs`).
//!
//! The real-world datasets (`src/external/`) need more than the payload directory:
//! `google_message1`/`2` need the corpus when this crate is built (build.rs), and
//! `compute Instance` the `compute` feature.
//!
//! The numbers are plain `--release` (no LTO), like the RapidProto-vs-C++ comparison.
//!
//! rust/README.md shows how to write the payloads and run the bench.
//!
//! The `google-upb` feature, off by default, adds the google-upb arm, Google's upb-backed
//! `protobuf` crate (see `competitors/google_upb.rs`). It is the one arm that needs `protoc`:
//! Google's codegen drives an external one whose version must match the crate's (currently 36.2).
//! Build a matching protoc from source (portable; the prebuilt release binary also works) and point
//! the bench at it:
//! ```text
//! git clone --depth 1 --recurse-submodules --shallow-submodules -b v36.2 \
//!     https://github.com/protocolbuffers/protobuf
//! cmake -S protobuf -B protobuf/_b -DCMAKE_BUILD_TYPE=Release -Dprotobuf_BUILD_TESTS=OFF
//! cmake --build protobuf/_b --target protoc -j   # -> protobuf/_b/protoc-36.2.0
//! export RAPIDPROTO_UPB_PROTOC="$PWD/protobuf/_b/protoc-36.2.0"
//! ```

use rapidproto_bench::runner::{self, Report};
use rapidproto_bench::{has_unaligned_fixed_slice_ub, scenario_specs};

fn main() {
    let report = Report {
        decoder: "rust-ecosystem",
        ub: has_unaligned_fixed_slice_ub,
        legend: "‡ = the arm's decoder for this message has undefined behaviour: it reads the packed \
                 `repeated double`\n  field `Big.reals` as an unaligned borrowed slice on any payload \
                 that carries it, which only `big`\n  and `big_fixed` do. It happens to work on x86, \
                 but the decoder is unsound. Flag it in any table\n  built from these numbers \
                 (`ub_unaligned_fixed_slice` in the NDJSON).",
        // RapidProto's arms are the C++ bench's under Rust names; google-upb runs the upb kernel
        // the C++ `upb` arm does. The other competitors are Rust-only.
        cpp_arm: |arm| match arm {
            "rapidproto" => Some("arena-cold"),
            "rapidproto-warm" => Some("arena-warm"),
            "rapidproto-stream" => Some("streamgen"),
            "google-upb" => Some("upb"),
            _ => None,
        },
    };
    std::process::exit(runner::run(scenario_specs(), &report));
}
