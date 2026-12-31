//! Types for streaming decoders.
//!
//! A streaming decoder reads a message's fields in wire order and passes the ones you select to
//! your handlers. It builds no message and does not allocate. `rapidproto-build` generates
//! streaming decoders when you turn on its [`Config::stream`]. The [`example`](crate::example)
//! module shows the generated code.
//!
//! For each message `Msg`, the generator emits a stream struct `Msg<'a>`, a visitor trait
//! `MsgVisitor<'a>`, and a macro `msg_stream!` that builds a visitor from handlers. Decode with
//! `Msg::new(input)?.decode(visitor)`.
//!
//! # Handlers
//!
//! With `msg_stream! { field => |value| .. }`, each handler is a closure that captures its own state.
//! Two closures cannot both change the same variable. To share state, pass it first, as in
//! `msg_stream!(&mut state; { field => |state, value| .. })`.
//!
//! A handler closure returns `()`, a [`Flow`], or a `Result` of either with [`DecodeError`]. An
//! `on_<field>` method returns `Result<Flow, DecodeError>`. An error ends the decode, and `decode`
//! returns it. `Flow::Stop` ends the decode, and `decode` returns `Ok(Flow::Stop)`. A decode that
//! reaches the end of its message returns `Ok(Flow::Continue)`.
//!
//! A handler for a sub-message chooses how far a stop reaches. `|sub| sub.decode(..)` returns the
//! result, so a stop inside the sub-message ends the outer `decode` too.
//! `|sub| { sub.decode(..)?; Ok(()) }` discards the `Flow`, so it ends only the sub-message. Both pass
//! an error on.
//!
//! # What a handler receives
//!
//! | Field | Handler receives |
//! |---|---|
//! | Scalar, `string` or `bytes` | Its value |
//! | Enum | Its generated enum type, which holds any `i32` |
//! | Sub-message or group | Its stream struct, to `decode` or ignore |
//! | `map` | A `(key, value)` pair, where a message value is its stream struct |
//! | Unknown field | An [`UnknownField`], in the `unknown` handler |
//!
//! A `repeated` field calls its handler once per element, packed or not, and a `map` field once per
//! entry. A singular field that appears twice on the wire calls its handler twice. Each member of a
//! `oneof` has its own handler, and a later member does not replace an earlier one.
//!
//! A declared field that arrives with the wrong wire type is skipped, and does not reach `unknown`. A
//! streaming decoder does not check `required` fields.
//!
//! # Untrusted input
//!
//! `decode` does not decode sub-messages itself. It hands them to your handlers. If your handlers
//! follow a recursive schema on untrusted input, limit the depth yourself, because
//! [`MAX_DECODE_DEPTH`](crate::MAX_DECODE_DEPTH) applies only to arena decoders. Groups are the
//! exception. Nesting them deeper than `MAX_DECODE_DEPTH` fails, even when they are skipped.
//!
//! # Writing a visitor by hand
//!
//! The `msg_stream!` macro is the usual way to build a visitor, but you can also implement the
//! generated `MsgVisitor` trait yourself, for example for a reusable visitor type. To select a field,
//! set its `WANT_<field>` to `true` and override its `on_<field>` method. The macro does both, but by
//! hand it is easy to forget `WANT_<field>`, and then `on_<field>` is never called.
//!
//! `decode` takes the visitor by value, so implement the trait for a `&mut` reference to your type to
//! keep its state after the decode. A handler for a sub-message passes the same state on with
//! `station.decode(&mut **self)`. This counts the stations and temperatures in `input`, an encoded
//! `Report` from the [`example`](crate::example) schema:
//!
//! ```
//! # mod example { include!(concat!(env!("CARGO_MANIFEST_DIR"), "/src/example/weather.rs")); }
//! # fn main() -> Result<(), rapidproto::DecodeError> {
//! # let input = b"\x0a\x14\x0a\x06Zurich\x18\x01\x22\x08\x00\x00\x48\x41\x00\x00\x50\x41";
//! use example::stream::weather::{Report, ReportVisitor, Station, StationVisitor};
//! use rapidproto::stream::Flow;
//! use rapidproto::DecodeError;
//!
//! #[derive(Default)]
//! struct Count {
//!     stations: usize,
//!     temperatures: usize,
//! }
//!
//! impl<'a> ReportVisitor<'a> for &mut Count {
//!     const WANT_stations: bool = true;
//!     fn on_stations(&mut self, station: Station<'a>) -> Result<Flow, DecodeError> {
//!         self.stations += 1;
//!         station.decode(&mut **self)
//!     }
//! }
//!
//! impl<'a> StationVisitor<'a> for &mut Count {
//!     const WANT_temperatures: bool = true; // without it, `on_temperatures` is never called
//!     fn on_temperatures(&mut self, _: f32) -> Result<Flow, DecodeError> {
//!         self.temperatures += 1;
//!         Ok(Flow::Continue)
//!     }
//! }
//!
//! let mut count = Count::default();
//! Report::new(input)?.decode(&mut count)?;
//! assert_eq!((count.stations, count.temperatures), (1, 2));
//! # Ok(())
//! # }
//! ```
//!
//! [`Config::stream`]: https://docs.rs/rapidproto-build/latest/rapidproto_build/struct.Config.html#method.stream

use core::fmt;

use crate::error::DecodeError;
pub use crate::wire::WireType;

/// Whether a streaming decode continues or stops.
///
/// A handler returns it to choose, and `decode` returns it to say which happened.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Flow {
    /// Keeps decoding when a handler returns it, as returning `()` does.
    ///
    /// `decode` returns it when it read the message to its end.
    Continue,
    /// Ends this message's `decode` when a handler returns it, and `decode` then returns it too.
    Stop,
}

/// What a handler closure may return. Its four impls are the returns the module docs allow, and a
/// handler that returns another type gets the error below.
#[doc(hidden)]
#[diagnostic::on_unimplemented(
    message = "a handler cannot return `{Self}`",
    label = "in this visitor"
)]
pub trait HandlerRet {
    fn into_outcome(self) -> Result<Flow, DecodeError>;
}

impl HandlerRet for () {
    #[inline(always)]
    fn into_outcome(self) -> Result<Flow, DecodeError> {
        Ok(Flow::Continue)
    }
}

impl HandlerRet for Flow {
    #[inline(always)]
    fn into_outcome(self) -> Result<Flow, DecodeError> {
        Ok(self)
    }
}

impl HandlerRet for Result<(), DecodeError> {
    #[inline(always)]
    fn into_outcome(self) -> Result<Flow, DecodeError> {
        self.map(|()| Flow::Continue)
    }
}

impl HandlerRet for Result<Flow, DecodeError> {
    #[inline(always)]
    fn into_outcome(self) -> Result<Flow, DecodeError> {
        self
    }
}

/// A field's handler, called once per occurrence: any `FnMut(V)` returning a [`HandlerRet`],
/// through the blanket impl. `stream_visitor!` bounds each plain-form closure by it.
#[doc(hidden)]
pub trait Handler<V> {
    fn call(&mut self, value: V) -> Result<Flow, DecodeError>;
}

impl<V, R: HandlerRet, F: FnMut(V) -> R> Handler<V> for F {
    #[inline(always)]
    fn call(&mut self, value: V) -> Result<Flow, DecodeError> {
        (self)(value).into_outcome()
    }
}

/// Fixes a handler's parameter type to `V`, so `|s| s.0` needs no annotation. Only
/// `stream_visitor!` calls it.
#[doc(hidden)]
#[inline(always)]
pub fn typed<V, R, F: FnMut(V) -> R>(f: F) -> F {
    f
}

/// The shared-state form of [`Handler`]: the closure takes the lent `&mut S`, then the value. The
/// state stays a parameter because two closures capturing one `&mut` would not compile.
#[doc(hidden)]
pub trait Handler2<S: ?Sized, V> {
    fn call(&mut self, state: &mut S, value: V) -> Result<Flow, DecodeError>;
}

impl<S: ?Sized, V, R: HandlerRet, F: FnMut(&mut S, V) -> R> Handler2<S, V> for F {
    #[inline(always)]
    fn call(&mut self, state: &mut S, value: V) -> Result<Flow, DecodeError> {
        (self)(state, value).into_outcome()
    }
}

/// [`typed`] for [`Handler2`]. `_state_hint` is borrowed only to infer `S`.
#[doc(hidden)]
#[inline(always)]
pub fn typed2<S: ?Sized, V, R, F: FnMut(&mut S, V) -> R>(_state_hint: &S, f: F) -> F {
    f
}

/// Builds the visitor a generated `<msg>_stream!` expands to, implementing its visitor trait `$Tr`
/// at `'rp_a`. The generated macro passes the keys, the form (`[]`, or `[state]` for the
/// shared-state one) and, per key, its handler and four calls of its own `@r <mode> <lifetime>
/// <key>` arm. Each key names a field of the visitor and its type parameter. The `@r` arm calls the
/// `@<mode>` arm here with the key, its trait const, method and value type: `bound` gives the value
/// type for the impl's bound, `ctor` and `ctor2` the [`typed`] or [`typed2`] function that fixes
/// the handler's parameter types, `item` and `item2` the impl's const and method, and `check` just
/// `()`. A key the generated macro doesn't take reaches `@no` instead. The calls sit side by side
/// rather than one inside the next, so the expansion depth doesn't grow with the number of keys.
///
/// It expands at the call site, where names resolve as in the caller's code, so it names every
/// outside item by an absolute path.
#[macro_export]
#[doc(hidden)]
macro_rules! stream_visitor {
    // The keys come ahead of the per-key calls as types, since a keyword can't name a field. Most
    // keywords can't begin a type, so rustc skips the two arms that build the visitor, and the
    // third reports the keys the generated macro doesn't take. Of those that can, `self`, `super`,
    // `crate`, `fn`, `impl` and `dyn` reach a building arm, whose `ctor` call reports them beside
    // rustc's own errors, and `Self`, `for`, `unsafe`, `extern`, `typeof` and, from a 2024-edition
    // caller, `gen` get only rustc's.
    ($Tr:path, [$($p:ty),*], [],
        $($f:ident [$B:ty] [$C:expr] [$($I:tt)*] [$K:expr] => $c:expr,)*) => {{
        #[allow(nonstandard_style, clippy::builtin_type_shadow)]
        struct RpVis<$($f),*> { $($f: $f),* }
        #[allow(nonstandard_style, clippy::builtin_type_shadow)]
        impl<'rp_a, $($f: $crate::stream::Handler<$B>),*> $Tr for RpVis<$($f),*> {
            $($($I)*)*
        }
        RpVis { $($f: ($C)($c)),* }
    }};
    ($Tr:path, [$($p:ty),*], [$state:expr],
        $($f:ident [$B:ty] [$C:expr] [$($I:tt)*] [$K:expr] => $c:expr,)*) => {{
        // `dead_code`: a zero-field selection leaves `rp_state` read by no handler.
        #[allow(nonstandard_style, clippy::builtin_type_shadow, dead_code)]
        struct RpVis<'rp_s, RpS: ?::core::marker::Sized, $($f),*> {
            $($f: $f,)*
            rp_state: &'rp_s mut RpS,
        }
        #[allow(nonstandard_style, clippy::builtin_type_shadow)]
        impl<'rp_a, 'rp_s, RpS: ?::core::marker::Sized, $($f: $crate::stream::Handler2<RpS, $B>),*>
            $Tr for RpVis<'rp_s, RpS, $($f),*>
        {
            $($($I)*)*
        }
        // Evaluated once, before the handlers: their `&*rp_state` hints pin the state type, and the
        // `&mut` moves into the struct last.
        let rp_state = $state;
        RpVis { $($f: ($C)(&*rp_state, $c),)* rp_state }
    }};
    // A tuple of `()` and the errors. Its type holds an error, so rustc accepts it as any visitor
    // and reports nothing more.
    ($Tr:path, $p:tt, $st:tt, $($f:ident [$B:ty] [$C:expr] [$($I:tt)*] [$K:expr] => $c:expr,)*) => {
        ($($K,)*)
    };
    (@bound $f:ident $W:ident $on:ident: $V:ty) => { $V };
    (@ctor $f:ident $W:ident $on:ident: $V:ty) => { $crate::stream::typed::<$V, _, _> };
    (@ctor2 $f:ident $W:ident $on:ident: $V:ty) => { $crate::stream::typed2::<_, $V, _, _> };
    (@item $f:ident $W:ident $on:ident: $V:ty) => {
        const $W: ::core::primitive::bool = true;
        #[inline(always)]
        fn $on(&mut self, rp_x: $V)
            -> ::core::result::Result<$crate::stream::Flow, $crate::DecodeError> {
            $crate::stream::Handler::call(&mut self.$f, rp_x)
        }
    };
    (@item2 $f:ident $W:ident $on:ident: $V:ty) => {
        const $W: ::core::primitive::bool = true;
        #[inline(always)]
        fn $on(&mut self, rp_x: $V)
            -> ::core::result::Result<$crate::stream::Flow, $crate::DecodeError> {
            $crate::stream::Handler2::call(&mut self.$f, &mut *self.rp_state, rp_x)
        }
    };
    (@check $($row:tt)*) => { () };
    // `$e` is the error, reported once per key. `ctor` and `ctor2` put it in place of `typed` or
    // `typed2`, so the handler isn't checked against a value type the key doesn't have, and `check`
    // gives it where no visitor is built. `bound` gives `()` to fill the impl's bound.
    (@no ctor $($e:tt)*) => { $($e)* };
    (@no ctor2 $($e:tt)*) => { $($e)* };
    (@no check $($e:tt)*) => { $($e)* };
    (@no bound $($e:tt)*) => { () };
    (@no $mode:ident $($e:tt)*) => {};
}

/// A field the schema does not declare, passed to the `unknown` handler.
#[derive(Clone, Copy)]
pub struct UnknownField<'a> {
    key: u32,
    bytes: &'a [u8],
}

/// Prints the field number, the wire type and the value bytes as a byte string.
impl fmt::Debug for UnknownField<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("UnknownField")
            .field("field_number", &self.field_number())
            .field("wire_type", &self.wire_type())
            .field("bytes", &format_args!("b\"{}\"", self.bytes.escape_ascii()))
            .finish()
    }
}

impl<'a> UnknownField<'a> {
    /// Builds the value from a tag key (`field << 3 | wire`) and the value's bytes. Generated
    /// decoders, its only callers outside the tests, reject wire types 6 and 7 first; `wire_type`
    /// relies on that.
    #[doc(hidden)]
    #[inline(always)]
    pub fn new(key: u32, bytes: &'a [u8]) -> Self {
        UnknownField { key, bytes }
    }

    /// Returns the field number.
    #[inline(always)]
    pub fn field_number(&self) -> u32 {
        self.key >> 3
    }

    /// Returns the field's wire type.
    #[inline(always)]
    pub fn wire_type(&self) -> WireType {
        // Only a misuse of the hidden `new` can pass a reserved wire type.
        WireType::from_bits(self.key & 0b111).unwrap_or(WireType::Varint)
    }

    /// Returns the field's encoded value, the bytes after its tag.
    ///
    /// A length-delimited value includes its length prefix, and a group includes its end-group tag.
    #[inline(always)]
    pub fn bytes(&self) -> &'a [u8] {
        self.bytes
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn unknown_field_debug() {
        let field = UnknownField::new(5 << 3 | 2, b"\x02hi");
        assert_eq!(
            format!("{field:?}"),
            r#"UnknownField { field_number: 5, wire_type: Len, bytes: b"\x02hi" }"#
        );
    }
}
