//! A branded write-once slot for in-place decode, and the proof that it was written.
//!
//! The in-place helpers ([`Arena::emplace`](crate::Arena::emplace),
//! [`DecodeVec::emplace`](crate::DecodeVec::emplace), [`decode_value`](crate::decode_value)) hand
//! a decode closure a [`Slot`] over uninitialized storage, then treat that storage as a live `T`:
//! they publish it into a slice, return a `&mut T`, or move it out. That is sound for any safe
//! closure only if the closure can't return `Ok` without writing the slot.
//!
//! [`Init`] is the proof: a zero-sized token with a brand lifetime `'id`, which only
//! [`Slot::write`] creates, by writing the slot. The helpers take the closure as
//! `for<'id> FnOnce(Slot<'id, T>) -> Result<Init<'id>, E>`, so each call gets a fresh, invariant
//! brand. A token of another brand doesn't coerce to it, so the closure has no other way to get
//! an `Init` of that brand, and an `Ok(Init)` proves at compile time that the slot was written.
//! This is the branding technique of GhostToken and the `generativity` crate.

use core::marker::PhantomData;
use core::mem::MaybeUninit;
use core::ptr::NonNull;

/// `PhantomData` invariant in `'id`, so no other lifetime, `'static` included, unifies with a
/// fresh brand.
type Brand<'id> = PhantomData<fn(&'id ()) -> &'id ()>;

/// A write-once handle to one uninitialized `T`, branded with `'id`. Only an in-place helper makes
/// one, and only [`write`](Self::write) consumes it, initializing the storage and returning the
/// matching [`Init`].
pub struct Slot<'id, T> {
    ptr: NonNull<T>,
    // Invariant in `'id` (the brand) and in `T` (`*mut T`). The raw pointer also makes `Slot`
    // neither `Send` nor `Sync`.
    _marker: PhantomData<(Brand<'id>, *mut T)>,
}

impl<'id, T> Slot<'id, T> {
    /// Makes a slot over `ptr`. The helpers make slots over a fresh arena allocation, a reserved
    /// `DecodeVec` tail and a stack `MaybeUninit`, and pass each straight to a `for<'id>` closure;
    /// reading the storage after an `Init` relies on that fresh brand.
    ///
    /// # Safety
    /// `ptr` must point at aligned storage for one `T` that is valid to write for the life of this
    /// `Slot` and that only the caller accesses.
    #[inline]
    pub(crate) unsafe fn new(ptr: NonNull<T>) -> Self {
        Slot {
            ptr,
            _marker: PhantomData,
        }
    }

    /// Writes `value` into the slot and returns the [`Init`] proof.
    #[inline]
    pub fn write(self, value: T) -> Init<'id> {
        // SAFETY: `new`'s contract guarantees `ptr` is aligned storage for one `T` this `Slot`
        // uniquely owns; `ptr::write` initializes it without dropping the previous (uninitialized)
        // contents.
        unsafe { self.ptr.as_ptr().write(value) };
        Init {
            _marker: PhantomData,
        }
    }
}

/// Proof that the [`Slot`] with brand `'id` was written. Only [`Slot::write`] creates one, so a
/// helper that gets an `Init<'id>` back from its closure knows the slot is initialized.
///
/// A closure that returns some other `Init` doesn't type-check, because the brand is invariant and
/// fresh per call:
///
/// ```compile_fail
/// use rapidproto::{decode_value, Init, Slot};
/// // Try to satisfy the `Init` proof without writing the slot by smuggling in a token of another
/// // brand. The `for<'id>` bound makes the slot's brand fresh and invariant, so no outside `Init`
/// // unifies with it: this does not compile.
/// fn forge<'other>(stolen: Init<'other>) -> u64 {
///     decode_value::<u64, (), _>(|_slot: Slot<'_, u64>| Ok(stolen)).unwrap()
/// }
/// ```
pub struct Init<'id> {
    _marker: Brand<'id>,
}

/// Decodes a `T` by value: runs `f` on a stack slot and, given the [`Init`] proof, moves the
/// initialized value out. Generated code uses it for map values and sub-messages stored by value,
/// which get the branded-slot form while every `unsafe` stays in the runtime. Sound for any safe
/// `f`; doesn't allocate.
// `#[inline(always)]` for the reason given at `Arena::emplace`.
#[inline(always)]
pub fn decode_value<T, E, F>(f: F) -> Result<T, E>
where
    F: for<'id> FnOnce(Slot<'id, T>) -> Result<Init<'id>, E>,
{
    let mut uninit = MaybeUninit::<T>::uninit();
    // SAFETY: `uninit` is aligned storage for one `T`, owned here, valid for the slot's use below.
    let slot = unsafe { Slot::new(NonNull::from(&mut uninit).cast()) };
    let _init: Init<'_> = f(slot)?;
    // SAFETY: `f` returned an `Init<'id>` with the slot's fresh brand, which only `Slot::write` on
    // that slot can make, so `uninit` is initialized.
    Ok(unsafe { uninit.assume_init() })
}
