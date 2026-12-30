//! The runtime that RapidProto's generated Protobuf decoders call.
//!
//! [`rapidproto-build`] generates the decoders from your schemas at build time. Decoded messages
//! are read-only; RapidProto has no encoder and no reflection. Depend on `rapidproto`, add
//! `rapidproto-build` as a build dependency, and set up `build.rs` as its docs show. Generated code
//! is meant for the runtime of its own release, so pin both crates to one version with `=` and
//! [upgrade](#versions) them together. For a complete case, the [`example`] module has a schema,
//! its `build.rs` and everything generated from it.
//!
//! # Arena and streaming decoders
//!
//! An arena decoder decodes the whole message into an [`Arena`]. `Msg::decode(input, &arena)`
//! returns a `&Msg` with an [accessor](example#accessors) for each field, or fails with a
//! [`DecodeError`]:
//!
//! ```
//! # mod example { include!(concat!(env!("CARGO_MANIFEST_DIR"), "/src/example/weather.rs")); }
//! # #[cfg(feature = "alloc")]
//! # fn main() -> Result<(), rapidproto::DecodeError> {
//! # let input = b"\x0a\x14\x0a\x06Zurich\x18\x01\x22\x08\x00\x00\x48\x41\x00\x00\x50\x41";
//! use example::arena::weather::Report;
//! use rapidproto::Arena;
//!
//! // `input` holds an encoded `Report` of the example schema.
//! let arena = Arena::new();
//! let report = Report::decode(input, &arena)?;
//! assert_eq!(report.stations()[0].name(), "Zurich");
//! # Ok(())
//! # }
//! # #[cfg(not(feature = "alloc"))]
//! # fn main() {}
//! ```
//!
//! `report` borrows from the input as well as the arena. Its `string` and `bytes` fields point into
//! `input`, and so does any sub-message field that a [decode profile] keeps `raw`. Everything else
//! lives in `arena`. The compiler won't let `report` outlive either of them. If the message has to
//! outlive them, `Report::decode_owned(input)` returns an [`Owned`], which owns the input and the
//! arena and has no lifetime parameter.
//!
//! For tests, a message can come from its [init struct](example#building-messages) instead of an
//! encoded input.
//!
//! The [streaming decoder](stream) hands each selected field to its handler as it reads the input,
//! in wire order, and skips the rest without building a message. Use it when you need a few fields
//! of a large message. The arena decoder would decode all of it. `rapidproto-build` generates arena
//! decoders by default and adds streaming ones when you turn on [`Config::stream`].
//!
//! # Decoding rules
//!
//! An arena decode fails with [`ErrorKind::MissingRequired`] when a `required` field is absent,
//! and with [`ErrorKind::RepeatedSingularMessage`] when a non-repeated message or group field
//! arrives twice, which for a oneof member means twice with no other member of its oneof in between.
//! [`DecodeError::field_number`] gives the field's number within its own message.
//! The streaming decoder checks neither. The [decoding rules] page covers how both decoders treat
//! absent fields, fields sent twice, unknown fields, enums and strings.
//!
//! # Untrusted input
//!
//! Malformed input gets a `DecodeError` back from `decode`, never a panic or
//! [undefined behavior](#soundness). A streaming decode doesn't look inside a sub-message no
//! handler decodes, or inside a packed field or map entry that has no handler, so damage there goes
//! through ([malformed input]). An arena decode fails with [`ErrorKind::DepthLimitExceeded`] when
//! sub-messages or groups nest deeper than [`MAX_DECODE_DEPTH`].
//!
//! A decoded message can take many times its input size in the arena. With `alloc`, the arena grows
//! without bound unless you give it a capacity limit. An empty
//! [`Station`](example::arena::weather::Station) in a `Report` takes two bytes of input and up to
//! four `Station` structs in the arena, counting the copies the array of stations leaves behind as
//! it grows. Decode untrusted input with `decode` into an arena you create and limit with
//! [`Arena::set_capacity_limit`]. You can't limit the arena that `decode_owned` makes for itself.
//!
//! The limit counts the bytes the arena holds, not the input's. Inputs with many small sub-messages
//! or repeated values need the most arena; long strings cost little, since they borrow from the
//! input. A packed field of a varint type, such as `int64` or an enum, gets an array with room for
//! one value per byte of the field, and the arena keeps that memory after the array is trimmed. A
//! negative `int32`, `int64` or enum value takes 10 bytes on the wire, so a large field of them can
//! cost 10 times the arena its values fill.
//!
//! To pick a limit, decode the input you accept that needs the most arena into a new arena and read
//! its [`bytes_reserved`](Arena::bytes_reserved). Set the limit with room to spare above that
//! figure. When smaller inputs come first, an array that doesn't fit at the end of a block leaves
//! that end unused. Past the limit, the decode fails with [`ErrorKind::ArenaExhausted`].
//!
//! The streaming decoder allocates nothing, though your handlers may. It decodes a sub-message only
//! when a handler calls `decode` on it, so a handler that follows a recursive schema has to
//! [limit the depth itself](stream#untrusted-input).
//!
//! # Features
//!
//! - `alloc`, on by default, lets the arena grow on the heap and adds `Arena::new`, `decode_owned`
//!   and `Owned`. Without it, the arena lives in a buffer you pass to [`Arena::with_buffer`], and a
//!   decode that needs more space fails.
//! - `serde` lets the decoded messages implement `serde::Serialize`. See [Serde](#serde).
//!
//! The crate is always `no_std`, and without `serde` it has no dependencies.
//!
//! # Debug output
//!
//! Every decoded message implements `Debug` and prints its fields under their names in the schema.
//! The first station in the example's `report` prints as:
//!
//! ```text
//! Station { name: "Zurich", unit: Celsius, temperatures: [12.5, 13.0] }
//! ```
//!
//! Which fields it prints, and which a [`Serialize`](#serde) impl writes, depends on their kind:
//!
//! | Field | Printed and serialized |
//! |---|---|
//! | With presence, such as `optional`, a message or a group | When set, even to its default |
//! | Without presence, such as a plain proto3 scalar | When it differs from the default (`-0.0` counts as different) |
//! | `required` | Always |
//! | `repeated` or `map` | When not empty |
//! | `oneof` | Its set member, under the member's name |
//! | Dropped by a decode profile | Never |
//!
//! A message with `has_unknown_fields()` prints `has_unknown_fields: true` first when its input
//! held a field the schema doesn't declare.
//!
//! An enum prints as its `classify()` variant, such as `Celsius`, or as `Unknown(7)` for a number
//! the schema doesn't name. `bytes` and `raw` fields print as byte strings like `b"\xff"`, and a
//! `string` that isn't valid UTF-8 as `ProtoStr(b"\xff")`. A [stream struct](stream) prints only
//! the length of its encoded message, as in `Station { len: 20 }`.
//!
//! # Serde
//!
//! With [`Config::serde`] in your build script and this crate's `serde` feature on, the arena
//! messages and the schema's enums implement `serde::Serialize`. Stream structs don't, and nothing
//! implements `Deserialize`. Your crate needs only the format crate, such as `serde_json`; the
//! generated impls reach `serde` through this crate.
//!
//! A message serializes as a map from field name to value, holding the fields the
//! [table above](#debug-output) lists. An enum serializes as its `i32`. `bytes` and `raw` fields,
//! and any `string` that isn't valid UTF-8, go through `serialize_bytes`, which `serde_json` writes
//! as an array of numbers. A `map` key that appears twice on the wire appears twice in the output.
//! A message doesn't tell `serialize_map` its length up front, so a format that needs the length
//! can't serialize it.
//!
//! With `serde_json`, a `float` or `double` that is NaN or infinite becomes `null`, and a `map`
//! whose `string` key isn't valid UTF-8 fails to serialize.
//!
//! # Soundness
//!
//! No input may lead to undefined behavior in a decoder or in the code that reads a decoded
//! message. No safe item of this crate may let safe code cause it either, including the items
//! hidden from these docs. Generated code has no `unsafe`. In this crate it appears only in
//! [`Arena`] and [`Owned`], in the packed varint decoder, and in the hidden helpers that generated
//! code uses to decode values in place and to store slices of them. On every pull request, CI runs
//! this crate's tests under [Miri] with `-Zmiri-strict-provenance`, with and without `alloc`. Miri
//! also runs the tests of the decoders generated from RapidProto's test schemas, with `alloc`. CI
//! fuzzes six of those decoders with AddressSanitizer and formats each message they decode with
//! `Debug`.
//!
//! # Versions
//!
//! `rapidproto` and `rapidproto-build` are released together, under one version number. Before 1.0,
//! a minor release such as 0.2 may break your code, and a patch release such as 0.1.1 won't. The
//! rule covers this crate's API, the API of the code the generator writes, [`Config`] and the rest
//! of `rapidproto-build`'s API, the flags of the `rapidproto-rust` command, the decode profile
//! format, and what the generated [`Serialize`](#serde) impls write. A minor release may also raise
//! the oldest Rust version the crates build with. Items hidden from the docs aren't for your code
//! and may change in any release, and so may [`Debug`](#debug-output) output, error messages,
//! warnings and other diagnostics. To upgrade, change both `=` pins together, and regenerate any
//! generated code you commit.
//!
//! [`rapidproto-build`]: https://docs.rs/rapidproto-build/latest/rapidproto_build/
//! [`Config`]: https://docs.rs/rapidproto-build/latest/rapidproto_build/struct.Config.html
//! [Miri]: https://github.com/rust-lang/miri
//! [decode profile]: https://docs.rs/rapidproto-build/latest/rapidproto_build/struct.Config.html#method.field_modes_file
//! [`Config::stream`]: https://docs.rs/rapidproto-build/latest/rapidproto_build/struct.Config.html#method.stream
//! [`Config::serde`]: https://docs.rs/rapidproto-build/latest/rapidproto_build/struct.Config.html#method.serde
//! [decoding rules]: https://github.com/VeaaC/rapidproto/blob/main/docs/semantics.md
//! [malformed input]: https://github.com/VeaaC/rapidproto/blob/main/docs/semantics.md#malformed-input
// Without `alloc` there is no `Owned`, so its links go to the feature list, which says why.
#![cfg_attr(not(feature = "alloc"), doc = "[`Owned`]: #features")]
// The test harness needs `std`, which also lets the no-allocator path be unit-tested with
// `--no-default-features`.
#![cfg_attr(not(test), no_std)]
#![cfg_attr(docsrs, feature(doc_cfg))]
// `ProtoBytes` shows `[u8]`'s methods, and a few would carry a standard library label.
#![cfg_attr(docsrs, doc(auto_cfg(hide(no_global_oom_handling))))]
#![forbid(unsafe_op_in_unsafe_fn)]
#![deny(clippy::undocumented_unsafe_blocks)]
#![warn(missing_docs)]

#[cfg(feature = "alloc")]
extern crate alloc;

mod arena;
// Rustdoc checks these as `compile_fail` doctests.
#[cfg(all(doctest, feature = "alloc"))]
mod compile_fail;
mod decode_slot;
mod decode_vec;
mod error;
mod map;
#[cfg(feature = "alloc")]
mod owned;
mod packed_slice;
mod packed_varint;
mod proto_bytes;
mod proto_str;
#[cfg(feature = "serde")]
mod serde_support;
pub mod stream;
// Generated code and benches read the wire through this. Reading it directly is not a user feature.
#[doc(hidden)]
pub mod wire;

// The generated code in `example` names this crate `::rapidproto`, as it does in a user's crate.
#[cfg(doc)]
extern crate self as rapidproto;
// The arena doc examples call `Arena::new`, so without `alloc` the module stays out of the
// doctests.
#[cfg(doc)]
#[cfg_attr(not(feature = "alloc"), cfg(not(doctest)))]
pub mod example;

// Generated `Serialize` impls name this, so the user's crate needs no serde dependency.
#[cfg(feature = "serde")]
#[doc(hidden)]
pub use serde;

pub use arena::{Arena, ArenaExhausted};
pub use error::{DecodeError, ErrorKind};
pub use map::{MapIter, MapView};
#[cfg(feature = "alloc")]
pub use owned::{ArenaDecode, Owned};
pub use proto_bytes::ProtoBytes;
pub use proto_str::ProtoStr;

// Generated code, which expands in the user's crate, and tests outside this crate use these, so
// they stay `pub`; users don't call them.
#[doc(hidden)]
pub use decode_slot::{decode_value, Init, Slot};
#[doc(hidden)]
pub use decode_vec::DecodeVec;
#[cfg(feature = "alloc")]
#[doc(hidden)]
pub use owned::decode_owned;
#[doc(hidden)]
pub use packed_slice::PackedSlice;

/// `impl_decode_owned!` names `$crate::Box`, so the user's crate needs no `alloc` or `std` path.
#[cfg(feature = "alloc")]
#[doc(hidden)]
pub use alloc::boxed::Box;

// This crate's public items under one module. Generated stream code re-exports it, so a stream
// macro can name the runtime from a crate that doesn't depend on it directly. A re-export of the
// crate itself doesn't compile in a crate that writes `extern crate rapidproto;`.
#[doc(hidden)]
pub mod rp_rt {
    pub use crate::*;
}

// The version check of generated code. Each generated file calls this with its generator's
// number, `kGeneratedAbi` in src/rustgen/generator.cpp. Any other input fails the build whatever
// its shape, so a later generator may change the call. rustc reports macro errors before name and
// type errors, so a user who mixes versions of rapidproto and rapidproto-build sees this message
// first instead of dozens of errors about this crate's internals.
//
// Bump both numbers when generated code needs an item that earlier versions lack, or when an item
// it uses changes or goes away, public or hidden. A change in behavior counts too, even if
// everything still compiles. The goldens catch a bump on only one side. Nothing catches a missing
// bump, so each release decides whether one is needed.
#[doc(hidden)]
#[macro_export]
macro_rules! rp_abi {
    (3) => {};
    ($($other:tt)*) => {
        ::core::compile_error!("use the same version of rapidproto and rapidproto-build");
    };
}

/// Implements the owned-message API for a generated message type: the [`ArenaDecode`] impl on
/// `$msg<'static>` and `$msg::decode_owned` over [`decode_owned`]. Generated code calls it once per
/// message as `impl_decode_owned!(Msg)`; `$msg` resolves at the call site. It is a macro so that
/// the runtime's `alloc` feature decides whether the API exists, which generated code can't see.
///
/// Its `shorten` returns the message as it is, which compiles only for a `$msg` that is covariant
/// in its lifetime, so a `$msg` holding a `Cell<&'a [u8]>` is rejected:
///
/// ```compile_fail
/// # use rapidproto::{Arena, DecodeError};
/// # use core::cell::Cell;
/// pub struct Msg<'a>(Cell<&'a [u8]>);
/// # impl<'a> Msg<'a> {
/// #     pub fn decode(input: &'a [u8], arena: &'a Arena<'a>) -> Result<&'a Msg<'a>, DecodeError> {
/// #         Ok(arena.emplace(|s| Ok::<_, DecodeError>(s.write(Msg(Cell::new(input)))))?)
/// #     }
/// # }
/// rapidproto::impl_decode_owned!(Msg);
/// ```
///
/// The same message without the `Cell` compiles:
///
/// ```
/// # use rapidproto::{Arena, DecodeError};
/// pub struct Msg<'a>(&'a [u8]);
/// # impl<'a> Msg<'a> {
/// #     pub fn decode(input: &'a [u8], arena: &'a Arena<'a>) -> Result<&'a Msg<'a>, DecodeError> {
/// #         Ok(arena.emplace(|s| Ok::<_, DecodeError>(s.write(Msg(input))))?)
/// #     }
/// # }
/// rapidproto::impl_decode_owned!(Msg);
/// ```
#[cfg(feature = "alloc")]
#[macro_export]
#[doc(hidden)]
macro_rules! impl_decode_owned {
    ($msg:ident) => {
        impl $crate::ArenaDecode for $msg<'static> {
            type Message<'a> = $msg<'a>;
            fn decode_borrowed<'a>(
                input: &'a [u8],
                arena: &'a $crate::Arena<'a>,
            ) -> ::core::result::Result<&'a $msg<'a>, $crate::DecodeError> {
                $msg::decode(input, arena)
            }
            fn shorten<'long: 'short, 'short>(
                message: &'short $msg<'long>,
            ) -> &'short $msg<'short> {
                message
            }
        }

        impl<'a> $msg<'a> {
            // No links: this expands in the user's crate, whose `cargo doc --no-deps` cannot reach
            // this crate's pages, and rustdoc then writes a link's raw path as its address.
            /// Decodes `input` into an `Owned`, which holds the input and the arena.
            ///
            /// Pass the input as a `Vec<u8>` or a `Box<[u8]>` to hand it over. A `&[u8]` is copied,
            /// and a `Vec` with spare capacity may be too. Read the message with `Owned::get`.
            /// Needs the `alloc` feature of `rapidproto`.
            pub fn decode_owned(
                input: impl ::core::convert::Into<$crate::Box<[u8]>>,
            ) -> ::core::result::Result<$crate::Owned<$msg<'static>>, $crate::DecodeError> {
                $crate::decode_owned::<$msg<'static>>(input)
            }
        }
    };
}

// Without `alloc` there is no `Owned`, so the macro expands to nothing. Generated code calls it
// whatever the features.
#[cfg(not(feature = "alloc"))]
#[macro_export]
#[doc(hidden)]
macro_rules! impl_decode_owned {
    ($msg:ident) => {};
}

/// How deep sub-messages and groups can nest in an arena decoder.
///
/// Deeper nesting fails with [`ErrorKind::DepthLimitExceeded`], which bounds the stack a decode uses.
/// Each level takes a stack frame, larger for a message with many fields and larger still in an
/// unoptimized build, so a decode this deep can overflow the default 2 MiB stack of a spawned
/// thread. With 300 repeated fields in a recursive message, a release build needed about 1.5 MiB at
/// this depth.
pub const MAX_DECODE_DEPTH: u32 = 100;
