//! The owned message: [`decode_owned`] returns an [`Owned`], which holds the decoded message with
//! its input bytes and its [`Arena`], so it needs no outside lifetime. Needs `alloc`, since it owns
//! the input on the heap and the arena grows.
//!
//! The message borrows from the input and the arena it sits beside, a self-referential value that
//! safe Rust can't express. All the `unsafe` for it is in this file, which avoids a `yoke` or
//! `self_cell` dependency. Generated code implements [`ArenaDecode`] through
//! `impl_decode_owned!(unsafe Msg)`, whose `unsafe` vouches for the trait's contract.

use core::fmt;
use core::ptr::NonNull;

use alloc::boxed::Box;

use crate::{Arena, DecodeError};

/// A message type that [`Owned`] can hold.
///
/// Generated arena messages implement it, so you do not need to.
///
/// # Safety
/// [`Owned`] stores the message with its lifetime changed to `'static`, and [`get`](Owned::get)
/// shortens it again. That is sound only if `Self::Message`:
/// - is covariant in `'a`, so `Message<'static>` can be read as a `Message` with a shorter lifetime,
/// - has the same layout at every lifetime,
/// - has no interior mutability over the `'a` borrow, such as a `Cell<&'a _>` or a reachable
///   `&'a mut _`, so a short-lived `&self` cannot store a short reference where a `'static` one is
///   expected, and
/// - never points at the `Arena` value itself. The reference `decode_borrowed` returns, and everything
///   reachable from it, point only into `input`, memory `arena` allocated, or `'static` data. `Owned`
///   moves the arena after the decode, and its memory stays in place, but the `Arena` value does not.
///
/// Every generated message meets these conditions.
pub unsafe trait ArenaDecode {
    /// The message type, borrowing the input and the arena for `'a`.
    type Message<'a>: 'a;

    /// Decodes `input` into `arena` and returns the message.
    fn decode_borrowed<'a>(
        input: &'a [u8],
        arena: &'a Arena<'a>,
    ) -> Result<&'a Self::Message<'a>, DecodeError>;
}

/// A decoded message together with its input and its [`Arena`].
///
/// The generated `Msg::decode_owned` returns an `Owned<Msg<'static>>`. The `'static` only names the
/// message type. [`get`](Owned::get) returns the message borrowed from the `Owned`. An `Owned` has no
/// lifetime, so you can store it or return it from a function.
///
/// It is `Send` when the message is `Send`, and `Sync` when it is `Sync`. Every generated message is
/// both, so an `Owned` can move to another thread or be shared through an `Arc`.
pub struct Owned<D: ArenaDecode> {
    // The decoded message, its borrow erased to `'static`. It points into `arena`'s chunks and
    // `input`'s bytes, which stay alive, in place and unchanged until this `Owned` drops; `get`
    // reborrows it for the shorter `&self` lifetime, which covariance allows. `D` is used only
    // through this projection, which still constrains it, so no `PhantomData` is needed. Drop
    // order doesn't matter: `root` owns nothing and isn't read at drop, and `arena` and `input`
    // don't point at each other.
    root: NonNull<D::Message<'static>>,
    // Owns the heap chunks the message lives in. They keep their address when the `Arena` value
    // moves into this struct, and the message points into them, never at the `Arena` value. Read
    // only through `root`, so `dead_code`, which ignores `Drop`, would flag it.
    #[allow(dead_code)]
    arena: Arena<'static>,
    // The input bytes, owned through a raw pointer from `Box::leak`. A `Box` asserts unique access,
    // so moving this struct would retag the block and, under Stacked Borrows, invalidate the
    // message's borrows into it. The arena owns its chunks the same way. Freed once, in `Drop`.
    input: NonNull<[u8]>,
}

// SAFETY: an `Owned` is its input bytes, its arena and the message in them, all owned and reached
// only through `get`. Moving it to another thread moves all three, as a `Box` of them would, so it
// is `Send` when the message is. The bytes are plain data and the arena is `Send`.
unsafe impl<D: ArenaDecode> Send for Owned<D> where D::Message<'static>: Send {}

// SAFETY: a shared `Owned` reaches only the message (`get` and `Debug`), never the arena, so
// sharing it shares only the message, and it is `Sync` when the message is. The arena is not
// `Sync`, but nothing can allocate through a shared `Owned`.
unsafe impl<D: ArenaDecode> Sync for Owned<D> where D::Message<'static>: Sync {}

impl<D: ArenaDecode> Drop for Owned<D> {
    fn drop(&mut self) {
        // SAFETY: `input` came from `Box::leak` in `decode_owned` and is reclaimed once, here;
        // `root`, which points into it, is never used after drop begins.
        drop(unsafe { Box::from_raw(self.input.as_ptr()) });
    }
}

impl<D: ArenaDecode> Owned<D> {
    /// Returns the message, borrowed from the `Owned`.
    #[must_use]
    pub fn get(&self) -> &D::Message<'_> {
        // SAFETY: `root` points into the arena's chunks and the input block, which `self` owns and
        // which have stayed in place and unchanged since construction, so the pointee is live for
        // all of `&self`. The returned reference borrows `&self`, so it can't outlive the owner.
        // Reading the `'static` message at the shorter lifetime is sound because `ArenaDecode`'s
        // contract makes `Message` covariant, the same layout at every lifetime, and free of
        // interior mutability over the borrow.
        unsafe { self.root.cast::<D::Message<'_>>().as_ref() }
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
/// capacity, and that allocation aborts if the host is out of memory, as `Box` does.
///
/// # Errors
/// Returns the decoder's [`DecodeError`] for malformed or too deeply nested input, and
/// `ErrorKind::ArenaExhausted` if the host allocator fails during the decode; the bytes and the
/// arena are dropped. A generated decoder doesn't panic. If one unwound, the input bytes would
/// leak, which is not UB.
pub fn decode_owned<D>(input: impl Into<Box<[u8]>>) -> Result<Owned<D>, DecodeError>
where
    D: ArenaDecode,
{
    // Leak the input into a raw pointer before decoding, so the decode's borrow derives from the
    // raw pointer and not from a `Box` whose later move would invalidate it.
    let input: NonNull<[u8]> = NonNull::from(Box::leak(input.into()));
    let arena = Arena::new();
    // SAFETY: `input` is the heap slice just leaked, and the borrow is shared. The message keeps
    // references into it past this call; the slice stays alive and in place until `Owned`'s
    // `Drop` or the error path below frees it, and nothing reads the message after that.
    let decoded = D::decode_borrowed(unsafe { input.as_ref() }, &arena);
    let message = match decoded {
        Ok(message) => message,
        Err(e) => {
            // Decode failed: reclaim the input (the arena drops itself) and surface the error.
            // SAFETY: `input` came from `Box::leak` above and nothing borrows it any more.
            drop(unsafe { Box::from_raw(input.as_ptr()) });
            return Err(e);
        }
    };
    // Erase the borrow to `'static`, which only reinterprets the address: a message's layout
    // doesn't depend on its lifetime. Storing it is sound because the `Owned` below keeps the
    // pointees alive and in place, and `get` only reborrows it for a shorter lifetime.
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

    // SAFETY: `Mock<'a>` holds only shared `&'a` references, into the input and into arena memory,
    // so it is covariant, has the same layout at every lifetime, has no interior mutability over
    // `'a`, and holds no `&Arena`.
    unsafe impl ArenaDecode for MockDecoder {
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
