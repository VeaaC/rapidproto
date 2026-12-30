//! Code that must not compile.
//!
//! Threads cannot share an arena, since its bump pointer is not atomic:
//!
//! ```compile_fail,E0277
//! fn assert_sync<T: Sync>() {}
//! assert_sync::<rapidproto::Arena<'static>>();
//! ```
//!
//! So a thread cannot use another thread's arena through a reference:
//!
//! ```compile_fail,E0277
//! let arena = rapidproto::Arena::new();
//! std::thread::scope(|s| {
//!     s.spawn(|| arena.bytes_used());
//! });
//! ```
//!
//! An arena cannot move to another thread while something borrows it:
//!
//! ```compile_fail,E0505
//! let arena = rapidproto::Arena::new();
//! let borrowed = &arena;
//! std::thread::spawn(move || drop(arena));
//! borrowed.bytes_used();
//! ```
//!
//! An arena doesn't take a `u8` buffer, because it can leave bytes of its buffer uninitialized,
//! and safe code could read those as `u8` once the arena is gone:
//!
//! ```compile_fail,E0308
//! let mut buf = [0u8; 64];
//! let arena = rapidproto::Arena::with_buffer(&mut buf);
//! ```
//!
//! A value in the arena doesn't outlive the arena:
//!
//! ```compile_fail,E0597
//! let value = {
//!     let arena = rapidproto::Arena::new();
//!     arena.alloc(1u32).unwrap()
//! };
//! assert_eq!(*value, 1);
//! ```
//!
//! Nor does it outlive a `reset`:
//!
//! ```compile_fail,E0502
//! let mut arena = rapidproto::Arena::new();
//! let value = arena.alloc(1u32).unwrap();
//! arena.reset();
//! assert_eq!(*value, 1);
//! ```
//!
//! An `Owned` is `Send` only when its message is `Send`:
//!
//! ```compile_fail,E0277
//! use rapidproto::{Arena, ArenaDecode, DecodeError, Owned};
//!
//! // `Sync` but not `Send`.
//! struct GuardMessage(std::sync::MutexGuard<'static, u8>);
//! struct GuardDecoder;
//! impl ArenaDecode for GuardDecoder {
//!     type Message<'a> = GuardMessage;
//!     fn decode_borrowed<'a>(_: &'a [u8], _: &'a Arena<'a>) -> Result<&'a GuardMessage, DecodeError> {
//!         unimplemented!()
//!     }
//!     fn shorten<'l: 's, 's>(message: &'s GuardMessage) -> &'s GuardMessage {
//!         message
//!     }
//! }
//!
//! fn assert_send<T: Send>() {}
//! assert_send::<Owned<GuardDecoder>>();
//! ```
//!
//! It also needs the message to be `Sync`, since other code may share a `'static` message:
//!
//! ```compile_fail,E0277
//! use rapidproto::{Arena, ArenaDecode, DecodeError, Owned};
//!
//! struct CellMessage(std::cell::Cell<u8>);
//! struct CellDecoder;
//! impl ArenaDecode for CellDecoder {
//!     type Message<'a> = CellMessage;
//!     fn decode_borrowed<'a>(_: &'a [u8], _: &'a Arena<'a>) -> Result<&'a CellMessage, DecodeError> {
//!         unimplemented!()
//!     }
//!     fn shorten<'l: 's, 's>(message: &'s CellMessage) -> &'s CellMessage {
//!         message
//!     }
//! }
//!
//! fn assert_send<T: Send>() {}
//! assert_send::<Owned<CellDecoder>>();
//! ```
//!
//! An `Owned` is `Sync` only when its message is:
//!
//! ```compile_fail,E0277
//! use rapidproto::{Arena, ArenaDecode, DecodeError, Owned};
//!
//! struct CellMessage(std::cell::Cell<u8>);
//! struct CellDecoder;
//! impl ArenaDecode for CellDecoder {
//!     type Message<'a> = CellMessage;
//!     fn decode_borrowed<'a>(_: &'a [u8], _: &'a Arena<'a>) -> Result<&'a CellMessage, DecodeError> {
//!         unimplemented!()
//!     }
//!     fn shorten<'l: 's, 's>(message: &'s CellMessage) -> &'s CellMessage {
//!         message
//!     }
//! }
//!
//! fn assert_sync<T: Sync>() {}
//! assert_sync::<Owned<CellDecoder>>();
//! ```
