//! Competitor decoders, one module per crate. Each module exposes an arm builder per message type
//! (`dataset`, `bigset`, `big`, `wideset`, `recordset`, `particleset`) returning an
//! [`Arm`](crate::Arm) that decodes and walks every field with the shared checksum. Register a new
//! competitor in the `arms!` macro in `lib.rs` (one line per competitor).

pub mod femtopb;
// The google-upb arm, behind the off-by-default `google-upb` feature; its decoders live in
// rapidproto-bench-upb, whose Cargo.toml says why.
#[cfg(feature = "google-upb")]
pub mod google_upb;
pub mod prost;
pub mod quick_protobuf;
pub mod rust_protobuf;
