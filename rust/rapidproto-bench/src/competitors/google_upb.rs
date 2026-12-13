//! google-upb arm: Google's upb-backed `protobuf` crate (v4), the one competitor that decodes into
//! an arena. A decoded message is a handle onto a upb C arena, and every field read returns a
//! borrowed `*View<'_>` over it, as RapidProto's accessors borrow from theirs. The decode and field
//! walk live in the sibling `rapidproto-bench-upb` crate (its `Cargo.toml` says why); this module
//! wraps each scenario's walk in an [`Arm`]. The walks follow the shared checksum convention, so
//! this arm joins the agreement gate like any other.
//!
//! Behind the off-by-default `google-upb` feature: building it compiles Google's v4 crate (the upb
//! C kernel, through `cc`) and needs `protoc` 36.2 at build time, so the default build and CI never
//! touch it. It supports `map` (so it covers `dataset`, unlike femtopb), keeps unknown enum values,
//! and copies packed doubles into the upb arena, so it carries no `‡`.

use crate::Arm;

pub fn dataset() -> Arm {
    Arm::new("google-upb", rapidproto_bench_upb::dataset)
}

pub fn bigset() -> Arm {
    Arm::new("google-upb", rapidproto_bench_upb::bigset)
}

pub fn big() -> Arm {
    Arm::new("google-upb", rapidproto_bench_upb::big)
}

pub fn wideset() -> Arm {
    Arm::new("google-upb", rapidproto_bench_upb::wideset)
}

pub fn recordset() -> Arm {
    Arm::new("google-upb", rapidproto_bench_upb::recordset)
}

pub fn particleset() -> Arm {
    Arm::new("google-upb", rapidproto_bench_upb::particleset)
}
