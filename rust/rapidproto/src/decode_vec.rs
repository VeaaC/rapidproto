//! A growable array in the arena that a decode fills, finished into a borrowed slice.
//!
//! Generated decoders use it to gather a repeated field in one pass: elements are pushed as they
//! are read, then [`into_slice`](DecodeVec::into_slice) returns the finished `&'a [T]`. While the
//! array is the arena's most recent allocation and its chunk has room, a grow extends it where it
//! lies. Otherwise the grow allocates a larger arena array and copies the elements over, and the
//! old array is abandoned, since the arena never frees.

use core::ptr::{self, NonNull};

use crate::arena::{Arena, ArenaExhausted};

mod sealed {
    pub trait Sealed {}
}

/// A fixed-width scalar whose little-endian in-memory bytes are its protobuf `fixed32` or `fixed64`
/// encoding: `u32`, `i32`, `f32` (4 bytes) and `u64`, `i64`, `f64` (8 bytes).
///
/// Sealed to those six types. The bound lets [`DecodeVec::extend_from_le_bytes`] copy a packed
/// fixed span with one `memcpy`: every bit pattern is a valid value of each, so copying raw bytes
/// into the slots initializes them soundly, which wouldn't hold for `bool`, `char` or an enum with
/// a niche.
pub trait FixedLeScalar: Copy + sealed::Sealed {}

macro_rules! impl_fixed_le_scalar {
    ($($t:ty),* $(,)?) => {
        $(
            impl sealed::Sealed for $t {}
            impl FixedLeScalar for $t {}
        )*
    };
}
impl_fixed_le_scalar!(u32, i32, f32, u64, i64, f64);

/// The capacity a `push` or `emplace` gives an empty array; each later grow by `push` or `emplace`
/// doubles it.
const FIRST_CAP: usize = 4;

/// A growable array of `T` in `arena`, built during one field loop or one `Arena::alloc_slice` or
/// `Arena::try_alloc_from_iter` call, then finished into a slice.
///
/// Elements are never dropped: a grow that can't extend the array moves them with a bitwise copy
/// and abandons the old array, and the arena runs no destructors. A `T` with `Drop` leaks. No
/// decoded type has one (messages, scalars, enums, `ProtoStr`, `ProtoBytes`, `PackedSlice`), and
/// the arena's docs warn users.
pub struct DecodeVec<'a, T> {
    arena: &'a Arena<'a>,
    ptr: NonNull<T>, // dangling while `cap == 0`
    len: usize,
    cap: usize,
}

impl<'a, T> DecodeVec<'a, T> {
    /// An empty array, which allocates nothing until it needs room.
    #[inline]
    #[must_use]
    pub fn new(arena: &'a Arena<'a>) -> Self {
        Self {
            arena,
            ptr: NonNull::dangling(),
            len: 0,
            cap: 0,
        }
    }

    /// Appends one element, growing the array if it is full. Returns `Err(ArenaExhausted)` if the
    /// arena can't grow.
    #[inline]
    pub fn push(&mut self, value: T) -> Result<(), ArenaExhausted> {
        if self.len == self.cap {
            self.grow()?;
        }
        // SAFETY: after `grow` (or when already non-full) `len < cap`, so `ptr + len` is the next
        // uninitialized slot inside the current array; writing initializes it.
        unsafe { self.ptr.as_ptr().add(self.len).write(value) };
        self.len += 1;
        Ok(())
    }

    /// Decodes one element in place into the next slot. Grows if full, hands the uninitialized slot
    /// to `f`, and publishes it (`len += 1`) only if `f` succeeds. On `Err`, `len` is unchanged, so
    /// [`into_slice`](Self::into_slice) never reads the abandoned slot.
    // `#[inline(always)]` for the reason given at `Arena::emplace`.
    #[inline(always)]
    pub fn emplace<E, F>(&mut self, f: F) -> Result<(), E>
    where
        E: From<ArenaExhausted>,
        F: for<'id> FnOnce(
            crate::decode_slot::Slot<'id, T>,
        ) -> Result<crate::decode_slot::Init<'id>, E>,
    {
        if self.len == self.cap {
            self.grow()?;
        }
        // SAFETY: after `grow`, or if there was room, `len < cap`, so `ptr + len` is the next slot
        // in bounds: aligned storage for one `T`, valid to write, owned by this `DecodeVec`.
        let slot = unsafe { crate::decode_slot::Slot::new(self.ptr.add(self.len)) };
        // An `Ok` carries this slot's `Init`, so the slot is written before `len` publishes it.
        let _init = f(slot)?;
        self.len += 1;
        Ok(())
    }

    /// Grows the array, if needed, to hold at least `additional` more elements, in one arena
    /// allocation instead of the doublings `push` would make. Packed decodes call it once before
    /// the fill loop with the element count or an upper bound on it, so the pushes never regrow.
    #[inline]
    pub fn reserve(&mut self, additional: usize) -> Result<(), ArenaExhausted> {
        let needed = self.len.checked_add(additional).ok_or(ArenaExhausted)?;
        if needed > self.cap {
            self.grow_to(needed)?;
        }
        Ok(())
    }

    /// Trims the array to its length and returns the unused tail to the arena.
    ///
    /// Packed decodes reserve an upper bound, fill, then call this, and
    /// `Arena::try_alloc_from_iter` calls it after its loop. The arena reclaims the tail only while
    /// this array is its most recent allocation. That holds right after a packed fill, which
    /// allocates nothing, but not after an iterator that allocated once the array last grew; then
    /// only the capacity is reset. Afterwards `cap == len`, so a later `push` regrows.
    #[inline]
    pub fn shrink_to_fit(&mut self) {
        if self.cap > self.len {
            let size = core::mem::size_of::<T>();
            if size != 0 {
                // SAFETY: `ptr` starts this array, one arena allocation of `cap * size` bytes
                // (`grow_to`). The slots past `len` hold no published element, and with
                // `cap = len` below, this `DecodeVec` never touches them again.
                unsafe {
                    self.arena
                        .shrink_last(self.ptr.cast::<u8>(), self.cap * size, self.len * size);
                }
            }
            self.cap = self.len;
        }
    }

    /// Returns a pointer to the uninitialized spare capacity at `ptr + len`. A decode kernel writes
    /// elements straight there after a [`reserve`](Self::reserve), then calls
    /// [`advance_len`](Self::advance_len) to publish them.
    #[inline]
    pub(crate) fn spare_capacity_ptr(&mut self) -> *mut T {
        // SAFETY: `len <= cap`, so `ptr + len` is within the allocation (one-past-end when full).
        // When `cap == 0` the pointer is dangling, but callers only use it after a `reserve` that
        // made room, i.e. `cap > len`.
        unsafe { self.ptr.as_ptr().add(self.len) }
    }

    /// Publishes `additional` elements that were written into the spare capacity.
    ///
    /// # Safety
    /// The caller must have initialized `additional` contiguous elements starting at
    /// [`spare_capacity_ptr`](Self::spare_capacity_ptr), with `len + additional <= cap`.
    #[inline]
    pub(crate) unsafe fn advance_len(&mut self, additional: usize) {
        debug_assert!(self.len + additional <= self.cap);
        self.len += additional;
    }

    #[cold]
    fn grow(&mut self) -> Result<(), ArenaExhausted> {
        let new_cap = if self.cap == 0 {
            FIRST_CAP
        } else {
            self.cap.checked_mul(2).ok_or(ArenaExhausted)?
        };
        self.grow_to(new_cap)
    }

    /// Gives the array room for `new_cap` elements (`new_cap > cap`): in place if
    /// [`extend_in_place`](Self::extend_in_place) can, else by moving the elements, with a bitwise
    /// copy, into a fresh arena array and abandoning the old one, which the arena never frees.
    fn grow_to(&mut self, new_cap: usize) -> Result<(), ArenaExhausted> {
        debug_assert!(new_cap > self.cap);
        if self.cap > 0 && self.extend_in_place(new_cap) {
            return Ok(());
        }
        let new = self.arena.alloc_array::<T>(new_cap)?;
        if self.len > 0 {
            // SAFETY: the old array holds `len` initialized `T`s, the new one has room for at least
            // `len`, and they are distinct arena allocations, so they don't overlap. The copy moves
            // the elements; the old copies are never read or dropped again.
            unsafe { ptr::copy_nonoverlapping(self.ptr.as_ptr(), new.as_ptr(), self.len) };
        }
        self.ptr = new;
        self.cap = new_cap;
        Ok(())
    }

    /// Grows the array to `new_cap` elements where it lies, if it is the arena's most recent
    /// allocation and the chunk has room, and returns whether it did.
    // Out of line, so that `grow_to` stays small enough to inline into the packed fills, whose
    // `reserve` gets here only when an earlier occurrence of the field allocated the array.
    #[inline(never)]
    fn extend_in_place(&mut self, new_cap: usize) -> bool {
        let size = core::mem::size_of::<T>();
        if size == 0 {
            return false;
        }
        let Some(new_bytes) = new_cap.checked_mul(size) else {
            return false;
        };
        // SAFETY: `ptr` starts this array, one arena allocation made since the last reset (the
        // arena can't be reset while this `DecodeVec` borrows it), of at least `cap * size` bytes:
        // exactly that, unless a `shrink_to_fit` took nothing back and left `cap` below it.
        let extended = unsafe {
            self.arena
                .extend_last(self.ptr.cast::<u8>(), self.cap * size, new_bytes)
        };
        if extended {
            self.cap = new_cap;
        }
        extended
    }

    /// Returns the elements as a slice borrowed from the arena, or an empty slice, with nothing
    /// allocated, if there are none.
    #[inline]
    #[must_use]
    pub fn into_slice(self) -> &'a [T] {
        self.into_mut_slice()
    }

    /// [`into_slice`](Self::into_slice), but mutable.
    #[inline]
    pub(crate) fn into_mut_slice(self) -> &'a mut [T] {
        if self.len == 0 {
            return Default::default();
        }
        // SAFETY: `ptr` points at `len` contiguous, initialized `T`s in one fresh arena
        // allocation. This call consumes `self`, the only handle to them, so nothing else aliases
        // the `&mut`. The arena outlives `'a`.
        unsafe { core::slice::from_raw_parts_mut(self.ptr.as_ptr(), self.len) }
    }
}

impl<'a, T: FixedLeScalar> DecodeVec<'a, T> {
    /// Appends the packed fixed-width elements whose little-endian encoding is `bytes`, with one
    /// bulk copy. The generated decoder calls it only for a packed `fixed32`/`fixed64` field on a
    /// little-endian host, after checking that `bytes.len()` is a multiple of `size_of::<T>()`.
    /// Only whole elements are copied, so a trailing partial element would be ignored, never read
    /// out of bounds.
    ///
    /// It reserves the element count and copies the span into the array's tail with one `memcpy`:
    /// on a little-endian host the encoding is the array's native byte image. It never regrows, and
    /// the reserve is exact, so no trim is needed. Returns `Err(ArenaExhausted)` if the arena can't
    /// grow.
    #[inline]
    pub fn extend_from_le_bytes(&mut self, bytes: &[u8]) -> Result<(), ArenaExhausted> {
        let size = core::mem::size_of::<T>();
        debug_assert!(size != 0 && bytes.len().is_multiple_of(size));
        let count = bytes.len() / size;
        if count == 0 {
            return Ok(());
        }
        self.reserve(count)?;
        // SAFETY: `reserve(count)` made room for `count` more `T`s at `ptr + len`, and the arena
        // array is aligned for `T`. Every bit pattern is a valid `T: FixedLeScalar`, so the copied
        // bytes initialize those slots; the little-endian host only makes the values right. The
        // input span and the arena array are distinct allocations, so they don't overlap.
        unsafe {
            ptr::copy_nonoverlapping(
                bytes.as_ptr(),
                self.ptr.as_ptr().add(self.len).cast::<u8>(),
                count * size,
            );
        }
        self.len += count;
        Ok(())
    }
}

// The tests use `Arena::new`, which needs `alloc`.
#[cfg(all(test, feature = "alloc"))]
mod tests {
    use super::*;

    #[test]
    fn grows_and_preserves_order_across_reallocations() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u32>::new(&arena);
        assert_eq!(v.len, 0);
        // Push well past the initial capacity to force several grows (4, 8, 16 and so on).
        for i in 0..100u32 {
            v.push(i * 3).unwrap();
        }
        assert_eq!(v.len, 100);
        let s = v.into_slice();
        assert_eq!(s.len(), 100);
        for (i, &x) in s.iter().enumerate() {
            assert_eq!(x, i as u32 * 3);
        }
    }

    #[test]
    fn empty_is_an_empty_slice_and_allocates_nothing() {
        let arena = Arena::new();
        let v = DecodeVec::<u64>::new(&arena);
        assert_eq!(v.into_slice(), &[] as &[u64]);
        assert_eq!(arena.bytes_used(), 0);
    }

    #[test]
    fn works_for_a_non_copy_relocatable_value() {
        // A move-only (non-Copy) value with no Drop, like a generated message struct: relocation on
        // grow must preserve it.
        #[derive(PartialEq, Debug)]
        struct Pair(u32, u64);
        let arena = Arena::new();
        let mut v = DecodeVec::<Pair>::new(&arena);
        for i in 0..20u32 {
            v.push(Pair(i, u64::from(i) << 40)).unwrap();
        }
        let s = v.into_slice();
        for (i, p) in s.iter().enumerate() {
            assert_eq!(*p, Pair(i as u32, (i as u64) << 40));
        }
    }

    #[test]
    fn reserve_pre_sizes_in_one_allocation_so_pushes_do_not_regrow() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        v.reserve(100).unwrap();
        // One arena allocation of 100 elements; nothing abandoned yet.
        assert_eq!(arena.bytes_used(), 100 * 8);
        for i in 0..100u64 {
            v.push(i).unwrap();
        }
        // Filling the reserved capacity triggered no geometric regrow (no further allocation).
        assert_eq!(arena.bytes_used(), 100 * 8);
        let s = v.into_slice();
        assert_eq!(s.len(), 100);
        for (i, &x) in s.iter().enumerate() {
            assert_eq!(x, i as u64);
        }
    }

    #[test]
    fn shrink_to_fit_reclaims_the_unused_tail_and_keeps_contents() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        // Pre-size to an upper bound, fill fewer (the packed-varint over-estimate case).
        v.reserve(100).unwrap();
        for i in 0..10u64 {
            v.push(i * 7).unwrap();
        }
        assert_eq!(arena.bytes_used(), 100 * 8);
        v.shrink_to_fit();
        // The 90-element tail was returned to the arena; it is still the last allocation.
        assert_eq!(arena.bytes_used(), 10 * 8);
        // A subsequent push regrows (cap was reset to len) and preserves order.
        v.push(999).unwrap();
        let s = v.into_slice();
        assert_eq!(s.len(), 11);
        for (i, &x) in s.iter().take(10).enumerate() {
            assert_eq!(x, i as u64 * 7);
        }
        assert_eq!(s[10], 999);
    }

    #[test]
    fn shrink_to_fit_is_a_noop_when_not_the_last_allocation() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        v.reserve(100).unwrap();
        for i in 0..10u64 {
            v.push(i).unwrap();
        }
        // Something else becomes the arena's last allocation, so the tail can't be reclaimed.
        let _other = arena.alloc_array::<u64>(4).unwrap();
        let before = arena.bytes_used();
        v.shrink_to_fit();
        // No reclaim (not the last allocation), but the contents stay correct.
        assert_eq!(arena.bytes_used(), before);
        let s = v.into_slice();
        assert_eq!(s.len(), 10);
        for (i, &x) in s.iter().enumerate() {
            assert_eq!(x, i as u64);
        }
    }

    #[test]
    fn grows_in_place_while_it_is_the_last_allocation() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u32>::new(&arena);
        for i in 0..100u32 {
            v.push(i).unwrap();
        }
        // Capacity 4 doubled to 128 in place; moving would have left 4 + 8 + ... + 64 behind.
        assert_eq!(arena.bytes_used(), 128 * 4);
        // A reserve past the capacity extends the array too, as a packed field's second occurrence
        // does.
        v.reserve(200).unwrap();
        assert_eq!(arena.bytes_used(), 300 * 4);
        let s = v.into_slice();
        assert_eq!(s.len(), 100);
        assert!(s.iter().copied().eq(0..100u32));
    }

    #[test]
    fn a_grow_whose_size_overflows_fails() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u32>::new(&arena);
        for i in 0..4u32 {
            v.push(i).unwrap();
        }
        // Its size, 4 * (usize::MAX / 4 + 9) bytes, wraps to 32, which `extend_last` would accept.
        assert!(v.reserve(usize::MAX / 4 + 9 - 4).is_err());
        assert_eq!(arena.bytes_used(), 16);
    }

    #[test]
    fn moves_and_keeps_the_next_allocation_intact_when_not_the_last() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u32>::new(&arena);
        for i in 0..4u32 {
            v.push(i).unwrap(); // fills the first capacity of 4
        }
        let other = arena.alloc_array::<u32>(8).unwrap();
        // SAFETY: `other` is a fresh allocation of 8 `u32`s that nothing else uses.
        let other = unsafe { core::slice::from_raw_parts_mut(other.as_ptr(), 8) };
        other.fill(0xAAAA_AAAA);
        for i in 4..40u32 {
            v.push(i).unwrap();
        }
        assert!(other.iter().all(|&x| x == 0xAAAA_AAAA));
        assert!(v.into_slice().iter().copied().eq(0..40u32));
    }

    #[test]
    fn push_reports_arena_exhaustion_without_panicking() {
        // A heap arena with a small capacity limit, so a grow eventually fails.
        let arena = Arena::new();
        arena.set_capacity_limit(256);
        let mut v = DecodeVec::<u64>::new(&arena);
        let mut pushed = 0usize;
        while v.push(pushed as u64).is_ok() {
            pushed += 1;
            assert!(pushed <= 10_000, "expected the capped arena to exhaust");
        }
        // Whatever fit is intact and in order.
        let got = pushed;
        let s = v.into_slice();
        assert_eq!(s.len(), got);
        for (i, &x) in s.iter().enumerate() {
            assert_eq!(x, i as u64);
        }
    }

    #[test]
    fn extend_from_le_bytes_bulk_copies_fixed_elements_in_one_allocation() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        // The little-endian wire image of 50 u64 values.
        let vals: [u64; 50] = core::array::from_fn(|i| (i as u64) << 40 | i as u64);
        let mut bytes = alloc::vec::Vec::new();
        for x in vals {
            bytes.extend_from_slice(&x.to_le_bytes());
        }
        v.extend_from_le_bytes(&bytes).unwrap();
        // One arena allocation of the element count: no over-estimate, no regrow.
        assert_eq!(arena.bytes_used(), 50 * 8);
        let s = v.into_slice();
        assert_eq!(s, &vals[..]);
    }

    #[test]
    fn extend_from_le_bytes_decodes_float_bits_and_appends_after_existing() {
        let arena = Arena::new();
        let mut v = DecodeVec::<f64>::new(&arena);
        // A prior (e.g. unpacked) element already present, then a packed fixed run appended.
        v.push(2.5f64).unwrap();
        let vals = [1.0f64, -0.0, f64::INFINITY, 12345.6789];
        let mut bytes = alloc::vec::Vec::new();
        for x in vals {
            bytes.extend_from_slice(&x.to_le_bytes());
        }
        v.extend_from_le_bytes(&bytes).unwrap();
        let s = v.into_slice();
        assert_eq!(s.len(), 5);
        assert_eq!(s[0], 2.5);
        assert_eq!(s[1], 1.0);
        assert_eq!(s[2], -0.0);
        assert_eq!(s[3], f64::INFINITY);
        assert_eq!(s[4], 12345.6789);
    }

    #[test]
    fn extend_from_le_bytes_empty_is_a_noop() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u32>::new(&arena);
        v.extend_from_le_bytes(&[]).unwrap();
        assert_eq!(v.len, 0);
        assert_eq!(arena.bytes_used(), 0);
        assert_eq!(v.into_slice(), &[] as &[u32]);
    }

    #[test]
    fn emplace_publishes_on_ok_and_abandons_the_slot_on_err() {
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        // Ok: the slot is written in place and published.
        v.emplace::<ArenaExhausted, _>(|slot| Ok(slot.write(42)))
            .unwrap();
        assert_eq!(v.len, 1);
        // Err after writing the slot: `len` must not advance, so the written but unpublished slot
        // never reaches `into_slice`, and a decode that fails midway publishes no element. CI runs
        // this under Miri.
        let r = v.emplace::<ArenaExhausted, _>(|slot| {
            slot.write(999);
            Err(ArenaExhausted)
        });
        assert!(r.is_err());
        assert_eq!(v.len, 1);
        assert_eq!(v.into_slice(), &[42]); // the 999 slot was abandoned, not published
    }
}
