//! The owned message: [`decode_owned`] returns an [`Owned`], which holds the decoded message with
//! its input bytes and its [`Arena`], so it needs no outside lifetime. Needs `alloc`, since it owns
//! the input on the heap and the arena grows.
//!
//! The message borrows from the input and the arena it sits beside, a self-referential value that
//! safe Rust can't express. All the `unsafe` for it is in this file, which avoids a `yoke` or
//! `self_cell` dependency. It is sound for any safe [`ArenaDecode`] impl: `Owned` keeps the input,
//! the arena and its chunks in place, and [`get`](Owned::get) hands the message out only through
//! the impl's [`shorten`](ArenaDecode::shorten), which can't return a dangling reference.

use core::fmt;
use core::ptr::NonNull;

use alloc::boxed::Box;

use crate::{Arena, DecodeError};

/// A message type that [`Owned`] can hold.
///
/// Generated arena messages implement it, so you do not need to.
pub trait ArenaDecode {
    // No links in the item docs below: every implementor's page repeats them, and in the docs of
    // another crate built with `cargo doc --no-deps` a link would point nowhere.
    /// The message type, borrowing the input and the arena for `'a`.
    type Message<'a>: 'a;

    /// Decodes `input` into `arena` and returns the message.
    fn decode_borrowed<'a>(
        input: &'a [u8],
        arena: &'a Arena<'a>,
    ) -> Result<&'a Self::Message<'a>, DecodeError>;

    /// Returns `message` with its lifetime shortened. Implement it as `message`, which compiles
    /// only if `Message` is covariant in `'a`. `Owned::get` returns its result.
    fn shorten<'long: 'short, 'short>(
        message: &'short Self::Message<'long>,
    ) -> &'short Self::Message<'short>;
}

/// A decoded message together with its input and its [`Arena`].
///
/// The generated `Msg::decode_owned` returns an `Owned<Msg<'static>>`. The `'static` only names
/// the message type. [`get`](Owned::get) returns the message borrowed from the `Owned`. An `Owned`
/// has no lifetime, so you can store it or return it from a function.
///
/// It is `Send` when the message is `Send` and `Sync`, and `Sync` when the message is `Sync`.
/// Every generated message is both, so an `Owned` can move to another thread or be shared through
/// an `Arc`.
pub struct Owned<D: ArenaDecode> {
    // The decoded message, its borrow erased to `'static` (see `decode_owned`); `get` passes it
    // through `D::shorten`. `D` is used only through this projection, which still constrains it,
    // so no `PhantomData` is needed.
    root: NonNull<D::Message<'static>>,
    // The arena, owned through a raw pointer from `Box::leak` like `input`, so the `Arena` value
    // stays in place too and the message may point at it as well as into its chunks. Freed once,
    // in `Drop`.
    arena: NonNull<Arena<'static>>,
    // The input bytes, owned through a raw pointer from `Box::leak`. A `Box` asserts unique access,
    // so moving this struct would retag the block and, under Stacked Borrows, invalidate the
    // message's borrows into it. The arena owns its chunks the same way. Freed once, in `Drop`.
    input: NonNull<[u8]>,
}

// Both impls below key on `Message<'static>`. Given an input and an arena leaked for `'static`,
// `decode_borrowed` would build this same message, so whatever holds for that type, `unsafe impl`s
// included, holds here.

// SAFETY: an `Owned` owns its input bytes and its arena, and reaches the message only through
// `get`. The message lives in the input or the arena, or is `'static` data that other code may
// also reach (see the erasure in `decode_owned`), so moving an `Owned` to another thread moves
// either the message or only a shared reference to it. That is sound when the message is `Send`
// and `Sync`. The bytes are plain data and the arena is `Send`.
unsafe impl<D: ArenaDecode> Send for Owned<D> where D::Message<'static>: Send + Sync {}

// SAFETY: a shared `Owned` reaches only the message (`get` and `Debug`) and what the message
// reaches, so it is `Sync` when the message is. A message that points at the arena isn't `Sync`,
// since the arena isn't.
unsafe impl<D: ArenaDecode> Sync for Owned<D> where D::Message<'static>: Sync {}

impl<D: ArenaDecode> Drop for Owned<D> {
    fn drop(&mut self) {
        // SAFETY: `arena` and `input` came from `Box::leak` in `decode_owned` and are reclaimed
        // once, here; `root` is never used after drop begins. Their order doesn't matter, since
        // neither points at the other.
        unsafe {
            drop(Box::from_raw(self.arena.as_ptr()));
            drop(Box::from_raw(self.input.as_ptr()));
        }
    }
}

impl<D: ArenaDecode> Owned<D> {
    /// Returns the message, borrowed from the `Owned`.
    #[must_use]
    pub fn get(&self) -> &D::Message<'_> {
        // SAFETY: the message `root` points to stays valid while `self` lives (see the erasure in
        // `decode_owned`), so it is live for all of `&self`. Its `'static` is not real, but only
        // `shorten` sees it, and `shorten` is generic over the long lifetime, so it can't rely on
        // it; what it returns borrows `self`.
        D::shorten(unsafe { self.root.as_ref() })
    }
}

/// Prints the message that [`get`](Owned::get) returns.
impl<D: ArenaDecode> fmt::Debug for Owned<D>
where
    for<'a> D::Message<'a>: fmt::Debug,
{
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        fmt::Debug::fmt(self.get(), f)
    }
}

/// Decodes `input` into an [`Owned`] that holds the bytes and the arena.
///
/// `input` is taken by value: a `Vec<u8>`, a `Box<[u8]>`, or a `&[u8]` that is copied. The
/// generated `Msg::decode_owned` calls this; it is the form with a type parameter.
///
/// Converting `input` allocates unless it is already a `Box<[u8]>` or a `Vec` with no spare
/// capacity, and `decode_owned` allocates a small block for the arena. Both abort if the host is
/// out of memory, as `Box` does.
///
/// # Errors
/// Returns the decoder's [`DecodeError`] for malformed or too deeply nested input, and
/// `ErrorKind::ArenaExhausted` if the host allocator fails during the decode; the bytes and the
/// arena are dropped. A generated decoder doesn't panic. If one unwound, the input bytes and the
/// arena would leak, which is not UB.
pub fn decode_owned<D>(input: impl Into<Box<[u8]>>) -> Result<Owned<D>, DecodeError>
where
    D: ArenaDecode,
{
    // Leak the input into a raw pointer before decoding, so the decode's borrow derives from the
    // raw pointer and not from a `Box` whose later move would invalidate it.
    let input: NonNull<[u8]> = NonNull::from(Box::leak(input.into()));
    let arena: NonNull<Arena<'static>> = NonNull::from(Box::leak(Box::new(Arena::new())));
    // SAFETY: `input` and `arena` are the heap values just leaked, and the borrows are shared. The
    // message may keep references into them past this call; both stay alive and in place until
    // `Owned`'s `Drop` or the error path below frees them, and nothing reads the message after
    // that.
    let (input_ref, arena_ref) = unsafe { (input.as_ref(), arena.as_ref()) };
    let decoded = D::decode_borrowed(input_ref, arena_ref);
    let message = match decoded {
        Ok(message) => message,
        Err(e) => {
            // Decode failed: reclaim the arena and the input and surface the error.
            // SAFETY: both came from `Box::leak` above and nothing borrows them any more.
            unsafe {
                drop(Box::from_raw(arena.as_ptr()));
                drop(Box::from_raw(input.as_ptr()));
            }
            return Err(e);
        }
    };
    // Erase the borrow to `'static`, which only reinterprets the address: a message's layout
    // doesn't depend on its lifetime. `decode_borrowed` is generic over `'a` and receives only `'a`
    // borrows of `input` and the arena, so the message borrows only from them, the arena's chunks
    // or `'static` data. It stays valid while the `Owned` below keeps them alive and in place and
    // never borrows them mutably. `get` shows the `'static` type only to `shorten`.
    let root: NonNull<D::Message<'static>> = NonNull::from(message).cast();
    Ok(Owned { root, arena, input })
}

#[cfg(test)]
mod tests {
    use super::*;

    // A mock message that borrows from both the input (`bytes`) and the arena (`len`), so the tests
    // exercise `Owned`'s ownership of each.
    #[derive(Debug)]
    struct Mock<'a> {
        bytes: &'a [u8],
        len: &'a u32,
    }
    struct MockDecoder;

    impl ArenaDecode for MockDecoder {
        type Message<'a> = Mock<'a>;
        fn decode_borrowed<'a>(
            input: &'a [u8],
            arena: &'a Arena<'a>,
        ) -> Result<&'a Mock<'a>, DecodeError> {
            let len: &u32 =
                arena.emplace(|slot| Ok::<_, DecodeError>(slot.write(input.len() as u32)))?;
            let node = arena
                .emplace(|slot| Ok::<_, DecodeError>(slot.write(Mock { bytes: input, len })))?;
            Ok(node)
        }
        fn shorten<'long: 'short, 'short>(message: &'short Mock<'long>) -> &'short Mock<'short> {
            message
        }
    }

    #[test]
    fn owns_input_and_arena_across_moves() {
        let owned: Owned<MockDecoder> = decode_owned(&b"hello world"[..]).unwrap();
        // Move it (into a Vec, out again) to prove nothing dangles when the handle moves.
        let mut v = alloc::vec::Vec::new();
        v.push(owned);
        let owned = v.pop().unwrap();
        assert_eq!(owned.get().bytes, b"hello world"); // borrows the owned input
        assert_eq!(*owned.get().len, 11); // borrows the owned arena
    }

    // A message that points at the `Arena` value itself, which `Owned` keeps in place.
    struct HoldsArena<'a> {
        arena: &'a Arena<'a>,
    }
    struct HoldsArenaDecoder;

    impl ArenaDecode for HoldsArenaDecoder {
        type Message<'a> = HoldsArena<'a>;
        fn decode_borrowed<'a>(
            _: &'a [u8],
            arena: &'a Arena<'a>,
        ) -> Result<&'a HoldsArena<'a>, DecodeError> {
            Ok(arena.emplace(|slot| Ok::<_, DecodeError>(slot.write(HoldsArena { arena })))?)
        }
        fn shorten<'long: 'short, 'short>(
            message: &'short HoldsArena<'long>,
        ) -> &'short HoldsArena<'short> {
            message
        }
    }

    #[test]
    fn a_message_may_point_at_the_arena() {
        let owned: Owned<HoldsArenaDecoder> = decode_owned(&b"x"[..]).unwrap();
        let mut v = alloc::vec::Vec::new();
        v.push(owned);
        let owned = v.pop().unwrap();
        // Allocate through the message's arena reference after the moves; Miri is the check.
        let n: &mut u64 = owned
            .get()
            .arena
            .emplace(|slot| Ok::<_, DecodeError>(slot.write(7)))
            .unwrap();
        assert_eq!(*n, 7);
    }

    // A `Cell` over the borrow makes a message invariant, so its `shorten` can't return `message`;
    // a safe impl can return something else or panic instead. `get` returns only what `shorten`
    // returns, which is what makes `Owned` sound for such an impl.
    struct Invariant<'a>(core::marker::PhantomData<core::cell::Cell<&'a [u8]>>);
    struct InvariantDecoder;

    impl ArenaDecode for InvariantDecoder {
        type Message<'a> = Invariant<'a>;
        fn decode_borrowed<'a>(
            _: &'a [u8],
            arena: &'a Arena<'a>,
        ) -> Result<&'a Invariant<'a>, DecodeError> {
            let message = Invariant(core::marker::PhantomData);
            Ok(arena.emplace(|slot| Ok::<_, DecodeError>(slot.write(message)))?)
        }
        fn shorten<'long: 'short, 'short>(
            _: &'short Invariant<'long>,
        ) -> &'short Invariant<'short> {
            panic!("not covariant")
        }
    }

    #[test]
    #[should_panic(expected = "not covariant")]
    fn get_returns_only_what_shorten_returns() {
        let owned: Owned<InvariantDecoder> = decode_owned(&b"x"[..]).unwrap();
        let _ = owned.get();
    }

    // A decoder that allocates in the arena and then fails, for the error path.
    struct FailingDecoder;

    impl ArenaDecode for FailingDecoder {
        type Message<'a> = Mock<'a>;
        fn decode_borrowed<'a>(
            input: &'a [u8],
            arena: &'a Arena<'a>,
        ) -> Result<&'a Mock<'a>, DecodeError> {
            MockDecoder::decode_borrowed(input, arena)?;
            Err(DecodeError::new(crate::ErrorKind::InvalidTag, 0))
        }
        fn shorten<'long: 'short, 'short>(message: &'short Mock<'long>) -> &'short Mock<'short> {
            message
        }
    }

    #[test]
    fn a_failed_decode_frees_the_input_and_the_arena() {
        // Miri's leak check is the check for the two frees.
        let err = decode_owned::<FailingDecoder>(&b"x"[..]).unwrap_err();
        assert_eq!(err.kind(), crate::ErrorKind::InvalidTag);
    }

    #[test]
    fn debug_prints_the_message() {
        let owned: Owned<MockDecoder> = decode_owned(&b"hi"[..]).unwrap();
        assert_eq!(
            alloc::format!("{owned:?}"),
            "Mock { bytes: [104, 105], len: 2 }"
        );
    }

    #[test]
    fn moves_to_another_thread() {
        let owned: Owned<MockDecoder> = decode_owned(&b"moved"[..]).unwrap();
        let len = std::thread::spawn(move || *owned.get().len).join().unwrap();
        assert_eq!(len, 5);
    }

    #[test]
    fn threads_share_it_through_an_arc() {
        let owned: Owned<MockDecoder> = decode_owned(&b"shared"[..]).unwrap();
        let shared = std::sync::Arc::new(owned);
        let threads: alloc::vec::Vec<_> = (0..4)
            .map(|_| {
                let shared = std::sync::Arc::clone(&shared);
                std::thread::spawn(move || {
                    assert_eq!(shared.get().bytes, b"shared");
                    *shared.get().len
                })
            })
            .collect();
        for thread in threads {
            assert_eq!(thread.join().unwrap(), 6);
        }
    }

    #[test]
    fn drops_on_the_receiving_thread() {
        let (send, receive) = std::sync::mpsc::channel::<Owned<MockDecoder>>();
        let receiver = std::thread::spawn(move || {
            let owned = receive.recv().unwrap();
            assert_eq!(owned.get().bytes, b"sent");
        });
        send.send(decode_owned(&b"sent"[..]).unwrap()).unwrap();
        receiver.join().unwrap();
    }

    // A task that holds an arena and a message decoded into it across an `.await` is `Send`, so a
    // multi-threaded executor can run it. Checked at compile time, nothing runs.
    #[test]
    fn a_task_holding_an_arena_and_its_message_is_send() {
        fn assert_send<T: Send>(_: T) {}
        async fn later() {}
        assert_send(async {
            let arena = Arena::new();
            let message = MockDecoder::decode_borrowed(b"task", &arena).unwrap();
            later().await;
            assert_eq!(*message.len, 4);
        });
    }

    #[test]
    fn accepts_owned_and_borrowed_input() {
        let from_vec: Owned<MockDecoder> = decode_owned(alloc::vec![1u8, 2, 3]).unwrap();
        assert_eq!(from_vec.get().bytes, &[1, 2, 3]);
        let from_box: Owned<MockDecoder> =
            decode_owned(alloc::vec![4u8, 5].into_boxed_slice()).unwrap();
        assert_eq!(from_box.get().bytes, &[4, 5]);
    }
}
