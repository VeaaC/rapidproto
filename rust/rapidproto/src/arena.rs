//! A chunked bump arena with the same allocation API with and without `alloc`.
//!
//! Without an allocator, the buffer given to [`Arena::with_buffer`] is the only chunk, and once it
//! is full an allocation returns `Err(ArenaExhausted)`. With `alloc` the arena also grows on the
//! heap when a chunk fills, doubling the chunk size up to `MAX_CHUNK`. [`Arena::reset`] keeps the
//! memory and merges two or more heap chunks into one of their combined size.
//!
//! [`Arena::alloc_bytes`] never panics, in either configuration: a failed host allocation or the
//! [capacity limit](Arena::set_capacity_limit) becomes an `Err`. The hot path is a pointer bump;
//! only growth touches the chunk list.
//!
//! Padding and bounds arithmetic use `pointer::addr`, and every pointer is derived from a chunk's
//! own pointer (`add`, `wrapping_add`, `sub`) or is `NonNull::dangling`, never cast from an
//! integer, so the arena is sound under Miri's strict-provenance model.

use core::cell::Cell;
use core::fmt;
use core::marker::PhantomData;
use core::ptr::NonNull;

#[cfg(feature = "alloc")]
use alloc::{alloc::Layout, boxed::Box, vec::Vec};
#[cfg(feature = "alloc")]
use core::cell::RefCell;
use core::mem::MaybeUninit;

/// The alignment of each chunk's usable region; `alloc_bytes` pads for a larger `align`. Every
/// generated type's alignment is at most this (protobuf scalars top out at 8). `with_buffer`
/// ignores a buffer of this size or smaller, and its docs say 16 bytes, so a change here must
/// update them.
const MAX_ALIGN: usize = 16;

#[cfg(feature = "alloc")]
const DEFAULT_CHUNK: usize = 4096;
/// Geometric chunk growth stops doubling here, capping the wasted tail of the last chunk. Kept
/// under glibc's 128 KiB mmap threshold so cold-arena chunks stay on the heap.
#[cfg(feature = "alloc")]
const MAX_CHUNK: usize = 96 * 1024;

/// The error an [`Arena`] allocation returns when the arena has no room for the value.
///
/// Its causes are those listed under
/// [`ErrorKind::ArenaExhausted`](crate::ErrorKind::ArenaExhausted), the error a decode returns when
/// the arena runs out of room. A request too large for any arena gets it as well.
// Internally also: an `align` that isn't a power of two, and an `alloc_array` of zero elements.
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub struct ArenaExhausted;

impl fmt::Display for ArenaExhausted {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("arena exhausted")
    }
}

impl core::error::Error for ArenaExhausted {}

/// One chunk's usable byte range. `storage` is the heap block the chunk owns, which `Chunk::free`
/// frees as the `Box<[MaybeUninit<u8>]>` whose layout it was allocated with. It is `None` for the
/// caller's seed buffer, which the arena never frees.
///
/// `storage` is a raw pointer because Stacked Borrows invalidates the pointers derived from a
/// `Box` when the `Box` moves, as it would when the chunk list reallocates.
#[cfg(feature = "alloc")]
struct Chunk {
    storage: Option<NonNull<[MaybeUninit<u8>]>>,
    data: NonNull<u8>,
    limit: NonNull<u8>,
}

#[cfg(feature = "alloc")]
impl Chunk {
    /// A chunk over a new heap block of `layout`, with `data` aligned up. Its usable size is the
    /// rest of the block rounded down to a multiple of `MAX_ALIGN`, or `max_usable` if that is
    /// smaller. `Err` when the host allocator refuses the block, or when `layout` is no larger than
    /// `MAX_ALIGN`.
    fn alloc(layout: Layout, max_usable: usize) -> Result<Chunk, ArenaExhausted> {
        let raw = layout.size();
        if raw <= MAX_ALIGN {
            return Err(ArenaExhausted);
        }
        // The global allocator directly, because `Box::new_uninit_slice` aborts when the host is
        // out of memory; a null here becomes an `Err`.
        // SAFETY: `layout` is non-zero-sized (`raw > MAX_ALIGN`).
        let base = NonNull::new(unsafe { alloc::alloc::alloc(layout) }).ok_or(ArenaExhausted)?;
        // `raw > MAX_ALIGN`, so the region is never empty.
        let (data, end) = aligned_region(base.as_ptr(), raw).ok_or(ArenaExhausted)?;
        let rest = end.as_ptr().addr() - data.as_ptr().addr();
        let usable = (rest & !(MAX_ALIGN - 1)).min(max_usable);
        // SAFETY: `usable <= rest`, so `data + usable` is within the block or one past its end.
        let limit = unsafe { data.add(usable) };
        Ok(Chunk {
            storage: Some(NonNull::slice_from_raw_parts(base.cast(), raw)),
            data,
            limit,
        })
    }

    fn usable(&self) -> usize {
        self.limit.as_ptr().addr() - self.data.as_ptr().addr()
    }

    /// Frees the chunk's heap block; a seed chunk owns none.
    fn free(self) {
        if let Some(storage) = self.storage {
            // SAFETY: `storage` is a block the global allocator returned for the layout of a
            // `[MaybeUninit<u8>]` of its length (`Chunk::alloc`), so it may be freed as that `Box`;
            // this chunk owns it alone, and `free` consumes the chunk.
            drop(unsafe { Box::from_raw(storage.as_ptr()) });
        }
    }
}

/// The chunk list. Chunk 0 is stored inline, so a seeded arena that never grows and a heap arena
/// with one chunk allocate no list.
#[cfg(feature = "alloc")]
struct Grow {
    head: Option<Chunk>, // chunk 0: the seed, or the first grown chunk
    more: Vec<Chunk>,    // chunks 1..
    cursor: usize,       // index of the active chunk (meaningful only when `head` is set)
    next_chunk: usize,   // size of the next chunk to grow
    cap: usize,          // capacity limit on reserved bytes; usize::MAX = unbounded
}

#[cfg(feature = "alloc")]
impl Grow {
    fn chunk(&self, i: usize) -> Option<&Chunk> {
        match i.checked_sub(1) {
            None => self.head.as_ref(),
            Some(j) => self.more.get(j),
        }
    }

    /// Replaces two or more heap chunks with one of their combined usable size, after the seed if
    /// there is one. `reserved` stays the same unless the host refuses the new block; then the
    /// arena keeps only its seed, or nothing, and grows again when it needs to.
    // Not inlined, to keep `reset` small.
    #[inline(never)]
    fn coalesce(&mut self, reserved: &mut usize) {
        let seeded = self.head.as_ref().is_some_and(|c| c.storage.is_none());
        let heap_chunks = self.more.len() + usize::from(self.head.is_some() && !seeded);
        if heap_chunks < 2 {
            return; // the seed and one heap chunk: nothing to merge
        }
        let heap_head = self.head.iter().filter(|c| c.storage.is_some());
        let usable: usize = heap_head.chain(&self.more).map(Chunk::usable).sum();
        // Checked before anything is freed: a size that can't be one block keeps the chunks.
        let Some(layout) = usable
            .checked_add(MAX_ALIGN)
            .and_then(|raw| Layout::array::<MaybeUninit<u8>>(raw).ok())
        else {
            return;
        };
        // The old chunks go first, so the arena never holds them and the new block at once.
        let old_head = if seeded { None } else { self.head.take() };
        for chunk in old_head.into_iter().chain(self.more.drain(..)) {
            chunk.free();
        }
        *reserved -= usable;
        // The usable size stops at the combined size rather than the end of the block, so
        // `reserved` doesn't change, and the capacity limit isn't checked.
        let Ok(chunk) = Chunk::alloc(layout, usable) else {
            return; // the host is out of memory: carry on with the seed, or empty
        };
        *reserved += chunk.usable();
        if seeded {
            self.more.push(chunk); // `drain` kept the capacity, so this doesn't allocate
        } else {
            self.head = Some(chunk);
        }
    }
}

/// The memory that arena decoders store messages in.
///
/// It hands out memory by moving a pointer forward. Dropping the arena frees all of it at once, and
/// [`reset`](Arena::reset) makes all of it available again. Running out of memory is an error
/// instead of an abort. It can work without a global allocator, in a buffer you give to
/// [`with_buffer`](Arena::with_buffer). `'buf` is that buffer's lifetime, and `Arena::new` returns
/// an `Arena<'static>`.
///
/// An arena is `Send` but not `Sync`. It can move to another thread when nothing borrows it, and an
/// async task that holds an arena and the messages decoded into it can run on a multi-threaded
/// executor.
///
/// # Allocating
///
/// [`alloc`](Arena::alloc), [`alloc_slice`](Arena::alloc_slice),
/// [`alloc_from_iter`](Arena::alloc_from_iter) and
/// [`try_alloc_from_iter`](Arena::try_alloc_from_iter) put values in the arena. Each returns a
/// reference that lives as long as the borrow of the arena, so a function that
/// [builds a message](crate::example#building-messages) can put its strings and sub-messages here
/// and return it. When the arena can't hold the value, the error is [`ArenaExhausted`], which
/// `try_alloc_from_iter` converts into its items' error type. The methods don't panic themselves,
/// but code of yours that they run may: an element's `clone`, the iterator, or the `Drop` of a
/// value they couldn't place. Since the arena never runs destructors, a value that owns memory,
/// such as a `String` or a `Vec`, leaks it.
pub struct Arena<'buf> {
    // Hot bump state (plain `Cell`s so the fast path never borrows the chunk list).
    cur: Cell<NonNull<u8>>,
    limit: Cell<NonNull<u8>>,
    // Where the active chunk's usable region starts. `shrink_last` and `extend_last` act only on a
    // block inside it: a block ending at `cur` may also be in an earlier chunk that ends where the
    // active one begins.
    start: Cell<NonNull<u8>>,
    used: Cell<usize>,
    reserved: Cell<usize>,
    #[cfg(feature = "alloc")]
    grow: RefCell<Grow>,
    // Without `alloc` the seed is the only region; remember it to rewind on reset.
    #[cfg(not(feature = "alloc"))]
    seed: Cell<Option<(NonNull<u8>, NonNull<u8>)>>,
    _marker: PhantomData<&'buf mut [MaybeUninit<u8>]>,
}

// SAFETY: the raw pointers make `Arena` `!Send` by default, but they point only into memory the
// arena owns (its heap chunks) or holds a `&'buf mut` borrow of (the seed buffer), which moves with
// it. Moving the arena while something borrows it doesn't compile, and it keeps no thread-local
// state, so a move to another thread is like any other move. Once the reference an allocating
// method returned is gone, the arena never reads, drops or hands out that value again, and the
// other thread never touches a `!Send` value in it. It stays `!Sync`: the bump pointer is a plain
// `Cell`, so two threads allocating through `&Arena` at once would race.
unsafe impl Send for Arena<'_> {}

/// The padding from `addr` up to the next multiple of `align`, which must be a power of two.
#[inline(always)]
fn align_pad(addr: usize, align: usize) -> usize {
    debug_assert!(align.is_power_of_two());
    addr.wrapping_neg() & (align - 1)
}

/// Returns the `MAX_ALIGN`-aligned usable part of `[base, base + len)`, or `None` if no byte is
/// left after aligning the start. `pad < len`, so both pointers stay within or one past the block,
/// and neither is null.
fn aligned_region(base: *mut u8, len: usize) -> Option<(NonNull<u8>, NonNull<u8>)> {
    let pad = align_pad(base.addr(), MAX_ALIGN);
    if pad >= len {
        return None;
    }
    Some((
        NonNull::new(base.wrapping_add(pad))?,
        NonNull::new(base.wrapping_add(len))?,
    ))
}

impl<'buf> Arena<'buf> {
    /// Creates an arena that allocates from `buf` first.
    ///
    /// With the `alloc` feature, the arena grows on the heap once `buf` is full. Without it, this
    /// is the only constructor, and allocation fails once `buf` is full. A `buf` of 16 bytes or
    /// less is ignored.
    ///
    /// `buf` holds `MaybeUninit<u8>` because the arena can leave bytes in it uninitialized, as it
    /// does with the padding inside a message.
    ///
    /// ```
    /// use core::mem::MaybeUninit;
    ///
    /// let mut buf = [MaybeUninit::uninit(); 4096];
    /// let arena = rapidproto::Arena::with_buffer(&mut buf);
    /// ```
    pub fn with_buffer(buf: &'buf mut [MaybeUninit<u8>]) -> Self {
        let region = if buf.len() > MAX_ALIGN {
            aligned_region(buf.as_mut_ptr().cast(), buf.len())
        } else {
            None
        };
        let dangling = NonNull::<u8>::dangling();
        let (cur, limit) = region.unwrap_or((dangling, dangling));
        let reserved = region.map_or(0, |(d, l)| l.as_ptr().addr() - d.as_ptr().addr());
        Arena {
            cur: Cell::new(cur),
            limit: Cell::new(limit),
            start: Cell::new(cur),
            used: Cell::new(0),
            reserved: Cell::new(reserved),
            #[cfg(feature = "alloc")]
            grow: RefCell::new(Grow {
                head: region.map(|(data, limit)| Chunk {
                    storage: None,
                    data,
                    limit,
                }),
                more: Vec::new(),
                cursor: 0,
                next_chunk: DEFAULT_CHUNK,
                cap: usize::MAX,
            }),
            #[cfg(not(feature = "alloc"))]
            seed: Cell::new(region),
            _marker: PhantomData,
        }
    }

    /// Moves `value` into the arena and returns a reference to it.
    ///
    /// For a slice of known length, pass an array: `arena.alloc([a, b])?` gives a `&mut [T; 2]`,
    /// which coerces to `&[T]`. On `Err`, `value` is dropped.
    #[allow(clippy::mut_from_ref)]
    pub fn alloc<T>(&self, value: T) -> Result<&mut T, ArenaExhausted> {
        self.emplace(|slot| Ok(slot.write(value)))
    }

    /// Copies `src` into the arena, cloning each element.
    ///
    /// An empty `src` gives an empty slice without allocating.
    #[allow(clippy::mut_from_ref)]
    pub fn alloc_slice<T: Clone>(&self, src: &[T]) -> Result<&mut [T], ArenaExhausted> {
        let mut vec = crate::DecodeVec::<T>::new(self);
        vec.reserve(src.len())?;
        // Written through the reserved tail: the capacity check in `push` would keep a `u8`
        // slice's copy from compiling to a `memcpy`. A `clone` that panics leaves the written
        // slots unpublished.
        let dst = vec.spare_capacity_ptr();
        for (i, value) in src.iter().enumerate() {
            // SAFETY: `reserve` made room at `dst` for `src.len()` elements, and `i < src.len()`.
            // `dst` is aligned for `T`. Nothing else writes there before `advance_len` publishes
            // the slots.
            unsafe { dst.add(i).write(value.clone()) };
        }
        // SAFETY: the loop initialized the `src.len()` elements at `spare_capacity_ptr` that
        // `reserve` made room for, so `len + src.len() <= cap`.
        unsafe { vec.advance_len(src.len()) };
        Ok(vec.into_mut_slice())
    }

    /// Moves the items of `iter` into the arena as one slice.
    ///
    /// The iterator may allocate from this arena itself, as when each element refers to other
    /// values in it. When the elements are built with `?`, use
    /// [`try_alloc_from_iter`](Arena::try_alloc_from_iter).
    ///
    /// It first reserves room for the iterator's [`size_hint`](Iterator::size_hint) lower bound,
    /// which for an iterator that knows its length is the one array it needs. Past that bound the
    /// array doubles as it fills, in place while it is the arena's latest allocation and the arena
    /// has room right after it. Otherwise it moves, leaving the old array unused until a
    /// [`reset`](Arena::reset). At the end the arena takes back the room the last array doesn't
    /// use, unless the iterator allocated from the arena after that array was made. A lower bound
    /// the arena can't hold fails, even if the iterator then yields fewer items. An empty iterator
    /// allocates nothing.
    #[allow(clippy::mut_from_ref)]
    pub fn alloc_from_iter<I: IntoIterator>(
        &self,
        iter: I,
    ) -> Result<&mut [I::Item], ArenaExhausted> {
        self.try_alloc_from_iter(iter.into_iter().map(Ok))
    }

    /// Moves the `Ok` values of `iter` into the arena as one slice, and stops at the first `Err`.
    ///
    /// A closure that builds an element can allocate with `?`. Rust can't infer `E` when the result
    /// is unwrapped or converted into another error type; then name it in the closure, as the
    /// example does on `Ok`:
    ///
    /// ```
    /// use rapidproto::{Arena, ArenaExhausted, DecodeError};
    ///
    /// struct Point<'a> {
    ///     label: &'a [u8],
    /// }
    ///
    /// fn points<'a>(arena: &'a Arena<'_>) -> Result<&'a [Point<'a>], DecodeError> {
    ///     let points = arena.try_alloc_from_iter((0..3u8).map(|i| {
    ///         let label = arena.alloc_slice(&[b'p', b'0' + i])?;
    ///         Ok::<_, ArenaExhausted>(Point { label })
    ///     }))?;
    ///     Ok(points)
    /// }
    ///
    /// let mut buf = [core::mem::MaybeUninit::uninit(); 256];
    /// let arena = Arena::with_buffer(&mut buf);
    /// assert_eq!(points(&arena)?[2].label, b"p2");
    /// # Ok::<(), DecodeError>(())
    /// ```
    ///
    /// The array is reserved and grows as in [`alloc_from_iter`](Arena::alloc_from_iter). It
    /// returns the first `Err` among the items, or the arena's error when it runs out of room.
    /// Either way, the arena keeps what was allocated until a [`reset`](Arena::reset).
    #[allow(clippy::mut_from_ref)]
    pub fn try_alloc_from_iter<T, E, I>(&self, iter: I) -> Result<&mut [T], E>
    where
        I: IntoIterator<Item = Result<T, E>>,
        E: From<ArenaExhausted>,
    {
        let iter = iter.into_iter();
        let mut vec = crate::DecodeVec::new(self);
        // A safe `size_hint` may be wrong. `push` checks the capacity anyway, so a wrong bound
        // costs only memory or a failed allocation.
        vec.reserve(iter.size_hint().0)?;
        for item in iter {
            vec.push(item?)?;
        }
        vec.shrink_to_fit();
        Ok(vec.into_mut_slice())
    }

    /// Allocates `bytes` aligned to `align`. Every arena allocation goes through here. It never
    /// panics: an `align` that isn't a power of two gets `Err`, like a full arena. `pub` only for
    /// tests/host_allocator.rs; generated code allocates through `emplace` and `DecodeVec`.
    // `#[inline(always)]`: every decoded sub-message and array allocates here, so the bump inlines
    // into the decoder, where `align` is a constant and the checks fold. Growth stays out of line.
    #[doc(hidden)]
    #[inline(always)]
    pub fn alloc_bytes(&self, bytes: usize, align: usize) -> Result<NonNull<u8>, ArenaExhausted> {
        if !align.is_power_of_two() {
            return Err(ArenaExhausted);
        }
        if let Some(p) = self.try_bump(bytes, align) {
            return Ok(p);
        }
        self.allocate_slow(bytes, align)
    }

    /// Allocates a `T` and decodes into it in place instead of building it by value and copying it.
    /// `f` initializes the slot (a generated `rp_decode_into` writes each field straight into it),
    /// and the `&mut T` is returned only if `f` succeeds. On `Err` the slot is abandoned and never
    /// read; the arena doesn't free, so its bytes stay unused until a reset.
    #[doc(hidden)]
    #[allow(clippy::mut_from_ref)]
    // `#[inline(always)]`: the closure captures the sub-message's input slice by reference. Out of
    // line, the 16-byte `&[u8]` would sit in memory and be reloaded by one wide load that can't
    // forward from the two narrower stores that wrote it, which stalls. Inlined, the slice stays in
    // registers, and the element decode folds into the caller, which also saves instructions.
    #[inline(always)]
    pub fn emplace<T, E, F>(&self, f: F) -> Result<&mut T, E>
    where
        E: From<ArenaExhausted>,
        F: for<'id> FnOnce(
            crate::decode_slot::Slot<'id, T>,
        ) -> Result<crate::decode_slot::Init<'id>, E>,
    {
        let p = self
            .alloc_bytes(core::mem::size_of::<T>(), core::mem::align_of::<T>())?
            .cast::<T>();
        // SAFETY: `p` is `size_of::<T>()` freshly reserved, `align_of::<T>()`-aligned bytes nothing
        // else aliases, valid to write for the `Slot`'s (this call's) lifetime.
        let slot = unsafe { crate::decode_slot::Slot::new(p) };
        let _init = f(slot)?;
        // SAFETY: `f` returned an `Init<'id>` with this slot's fresh brand, which only
        // `Slot::write` on this slot can make, so `*p` is initialized. Nothing else aliases `p`
        // (above), and the returned `&mut T` borrows `&self`, so it can't outlive the arena.
        Ok(unsafe { &mut *p.as_ptr() })
    }

    /// Reserves uninitialized storage for `n` values of `T` and returns a pointer to the first. The
    /// caller writes each element before reading it. A zero `n`, or one whose size overflows, gets
    /// `Err`. `DecodeVec` allocates its arrays here.
    ///
    /// A zero-sized `T` (such as an empty generated message) needs no storage, so any `n > 0`
    /// yields a valid aligned pointer to a 0-byte region, as for any ZST slice.
    pub(crate) fn alloc_array<T>(&self, n: usize) -> Result<NonNull<T>, ArenaExhausted> {
        let elem = core::mem::size_of::<T>();
        if n == 0 || (elem != 0 && n > usize::MAX / elem) {
            return Err(ArenaExhausted);
        }
        let p = self.alloc_bytes(n * elem, core::mem::align_of::<T>())?;
        Ok(p.cast::<T>())
    }

    /// Shrinks the most recent allocation from `old_bytes` to `new_bytes`, so the next allocation
    /// reuses the tail. It does nothing if `new_bytes > old_bytes`, or if the `old_bytes` block at
    /// `ptr` doesn't lie in the active chunk and end at the bump cursor.
    ///
    /// [`DecodeVec::shrink_to_fit`](crate::DecodeVec::shrink_to_fit) calls it to give back an
    /// array's unused tail.
    ///
    /// # Safety
    /// `ptr` and `old_bytes` must be the start and size of one allocation from this arena, made
    /// since the last `reset`. When it reclaims, no byte from `ptr + new_bytes` to
    /// `ptr + old_bytes` may be used afterwards: the next allocation reuses them.
    // `#[inline]`: every packed fill ends here, and generated decoders instantiate the fill in
    // their own crate, where an un-hinted call would stay out of line.
    #[inline]
    pub(crate) unsafe fn shrink_last(&self, ptr: NonNull<u8>, old_bytes: usize, new_bytes: usize) {
        if new_bytes > old_bytes {
            return;
        }
        let cur = self.cur.get();
        let addr = ptr.as_ptr().addr();
        // Plain address compares form no pointer, so a `ptr` or `old_bytes` that breaks the
        // contract can't create an out-of-bounds one here. A block in an earlier chunk can also
        // end at `cur` (see `start`), hence the second check.
        if addr + old_bytes == cur.as_ptr().addr() && addr >= self.start.get().as_ptr().addr() {
            // SAFETY: the block is an allocation (the contract), so `ptr + old_bytes` does not
            // wrap; it ends at `cur` and starts at or after `start`, so moving the cursor back by
            // `old_bytes - new_bytes` keeps it in the active chunk, between `start` and `cur`.
            self.cur.set(unsafe { cur.sub(old_bytes - new_bytes) });
            self.used.set(self.used.get() - (old_bytes - new_bytes));
        }
    }

    /// Grows the most recent allocation from `old_bytes` to `new_bytes` where it lies and returns
    /// `true`. Returns `false` and changes nothing if `new_bytes < old_bytes`, if the `old_bytes`
    /// block at `ptr` doesn't lie in the active chunk and end at the bump cursor, or if the chunk
    /// has no room for the rest.
    ///
    /// [`DecodeVec`](crate::DecodeVec) calls it before it allocates a larger array and copies.
    ///
    /// # Safety
    /// `ptr` must start one allocation from this arena, made since the last `reset`, and
    /// `old_bytes` must not exceed its size. A smaller `old_bytes` gets `false`, since
    /// `ptr + old_bytes` then lies inside the allocation, and the cursor never does.
    #[inline]
    pub(crate) unsafe fn extend_last(
        &self,
        ptr: NonNull<u8>,
        old_bytes: usize,
        new_bytes: usize,
    ) -> bool {
        let Some(extra) = new_bytes.checked_sub(old_bytes) else {
            return false;
        };
        let cur = self.cur.get();
        let addr = ptr.as_ptr().addr();
        // As in `shrink_last`: address compares only, and the `start` check.
        if addr + old_bytes != cur.as_ptr().addr() || addr < self.start.get().as_ptr().addr() {
            return false;
        }
        // `cur <= limit` always holds, so this doesn't underflow.
        if extra > self.limit.get().as_ptr().addr() - cur.as_ptr().addr() {
            return false;
        }
        // SAFETY: `extra` fits between `cur` and `limit`, so the new cursor stays within (or one
        // past) the active chunk.
        self.cur.set(unsafe { cur.add(extra) });
        self.used.set(self.used.get() + extra);
        true
    }

    /// Returns the number of bytes in use, not counting alignment padding.
    pub fn bytes_used(&self) -> usize {
        self.used.get()
    }

    /// Returns the number of bytes the arena holds, in use or not, including a buffer given to
    /// [`with_buffer`](Arena::with_buffer).
    pub fn bytes_reserved(&self) -> usize {
        self.reserved.get()
    }

    /// Limits [`bytes_reserved`](Arena::bytes_reserved), so untrusted input cannot make the arena
    /// grow without bound.
    ///
    /// The arena grows only into what is left under `max_reserved_bytes`. An allocation that
    /// doesn't fit there fails with [`ArenaExhausted`], and a decode with
    /// [`ErrorKind::ArenaExhausted`](crate::ErrorKind::ArenaExhausted). There is no limit by
    /// default. Without the `alloc` feature the arena never grows, so the limit has no effect.
    pub fn set_capacity_limit(&self, max_reserved_bytes: usize) {
        #[cfg(feature = "alloc")]
        {
            self.grow.borrow_mut().cap = max_reserved_bytes;
        }
        #[cfg(not(feature = "alloc"))]
        let _ = max_reserved_bytes;
    }

    /// Makes all of the arena's memory available again.
    ///
    /// The arena keeps the memory it holds for the next decode. If it holds two or more blocks from
    /// the heap, `reset` frees them and allocates one block of their combined size in their place,
    /// so [`bytes_reserved`](Arena::bytes_reserved) doesn't change. Repeating a decode allocates
    /// nothing, and an arena from `Arena::new` stops growing once it has held your largest message.
    ///
    /// If the global allocator refuses the block, the arena keeps only the buffer given to
    /// [`with_buffer`](Arena::with_buffer), if there was one, and grows again when a decode needs
    /// more.
    // Without `#[inline]`, the merge code keeps `reset` a call in other crates, and most resets
    // have nothing to merge.
    #[inline]
    pub fn reset(&mut self) {
        self.used.set(0);
        #[cfg(feature = "alloc")]
        let first = {
            let g = self.grow.get_mut();
            // Two heap chunks put at least one in `more`. So does the seed with one heap chunk,
            // which `coalesce` leaves alone.
            if !g.more.is_empty() {
                g.coalesce(self.reserved.get_mut());
            }
            g.cursor = 0;
            g.head.as_ref().map(|head| (head.data, head.limit))
        };
        #[cfg(not(feature = "alloc"))]
        let first = self.seed.get();
        let d = NonNull::<u8>::dangling();
        let (data, limit) = first.unwrap_or((d, d));
        self.enter(data, limit);
    }

    /// Makes `[data, limit)` the active region.
    fn enter(&self, data: NonNull<u8>, limit: NonNull<u8>) {
        self.start.set(data);
        self.cur.set(data);
        self.limit.set(limit);
    }

    /// `align` must be a power of two (`alloc_bytes` checks it).
    #[inline(always)]
    fn try_bump(&self, bytes: usize, align: usize) -> Option<NonNull<u8>> {
        let cur = self.cur.get();
        // `cur <= limit` always holds, so this doesn't underflow.
        let avail = self.limit.get().as_ptr().addr() - cur.as_ptr().addr();
        let pad = align_pad(cur.as_ptr().addr(), align);
        if pad > avail || bytes > avail - pad {
            return None;
        }
        // SAFETY: `pad + bytes <= avail`, so both offsets stay within (or one past) the chunk.
        let (aligned, new_cur) = unsafe {
            let aligned = cur.add(pad);
            (aligned, aligned.add(bytes))
        };
        self.cur.set(new_cur);
        self.used.set(self.used.get() + bytes);
        Some(aligned)
    }

    #[cfg(not(feature = "alloc"))]
    #[cold]
    fn allocate_slow(&self, _bytes: usize, _align: usize) -> Result<NonNull<u8>, ArenaExhausted> {
        Err(ArenaExhausted)
    }

    #[cfg(feature = "alloc")]
    #[cold]
    #[inline(never)]
    fn allocate_slow(&self, bytes: usize, align: usize) -> Result<NonNull<u8>, ArenaExhausted> {
        {
            let mut g = self.grow.borrow_mut();
            // After a reset, reuse an already-held successor chunk if the request fits it.
            let next = g
                .chunk(g.cursor + 1)
                .filter(|c| chunk_fits(c, bytes, align))
                .map(|c| (c.data, c.limit));
            if let Some((data, limit)) = next {
                g.cursor += 1;
                self.enter(data, limit);
            } else {
                self.grow_chunk(&mut g, bytes, align)?;
            }
        }
        // The active chunk now fits; the fast path (no borrow held) completes the allocation.
        self.try_bump(bytes, align).ok_or(ArenaExhausted)
    }

    #[cfg(feature = "alloc")]
    fn grow_chunk(&self, g: &mut Grow, bytes: usize, align: usize) -> Result<(), ArenaExhausted> {
        // Usable sizes are multiples of `MAX_ALIGN`, so each old chunk would start aligned at its
        // place in the chunk `Grow::coalesce` makes. Then what fit in the old chunks fits in the
        // new one, for alignments up to `MAX_ALIGN`.
        let need = bytes
            .checked_add(align)
            .and_then(|n| n.checked_next_multiple_of(MAX_ALIGN))
            .ok_or(ArenaExhausted)?;
        let mut want = g.next_chunk.max(need);
        let reserved = self.reserved.get();
        let room = g.cap.saturating_sub(reserved);
        // +MAX_ALIGN so the block base can always be aligned up within it.
        if want.checked_add(MAX_ALIGN).is_none_or(|raw| raw > room) {
            // Past the capacity limit: take what is left under it, if that still holds the request.
            // Otherwise the limit is reported like a failed allocation.
            want = room.saturating_sub(MAX_ALIGN) & !(MAX_ALIGN - 1);
            if want < need {
                return Err(ArenaExhausted);
            }
        }
        // The layout `Chunk::free` frees the block with; `Err` past `isize::MAX`. `want` is at most
        // `room - MAX_ALIGN` here, so the sum doesn't overflow.
        let raw = want + MAX_ALIGN;
        let layout = Layout::array::<MaybeUninit<u8>>(raw).map_err(|_| ArenaExhausted)?;
        // Room in the chunk list first, so the insert below can't fail once the block is allocated.
        if g.head.is_some() {
            g.more.try_reserve(1).map_err(|_| ArenaExhausted)?;
        }
        let chunk = Chunk::alloc(layout, raw)?;
        let (data, limit, usable) = (chunk.data, chunk.limit, chunk.usable());
        if g.head.is_none() {
            g.head = Some(chunk);
            g.cursor = 0;
        } else {
            // Insert right after the current chunk (index `cursor + 1`, i.e. `more[cursor]`), so a
            // grow after reset keeps later chunks for reuse.
            let at = g.cursor;
            g.more.insert(at, chunk);
            g.cursor += 1;
        }
        self.reserved.set(reserved + usable);
        self.enter(data, limit);
        if g.next_chunk < MAX_CHUNK {
            g.next_chunk = (g.next_chunk << 1).min(MAX_CHUNK);
        }
        Ok(())
    }
}

/// Whether `bytes` aligned to `align` fit in `c`'s usable region. Compares sizes, so it forms no
/// out-of-bounds pointer.
#[cfg(feature = "alloc")]
fn chunk_fits(c: &Chunk, bytes: usize, align: usize) -> bool {
    let data = c.data.as_ptr();
    let pad = align_pad(data.addr(), align);
    let avail = c.limit.as_ptr().addr() - data.addr();
    pad <= avail && bytes <= avail - pad
}

#[cfg(feature = "alloc")]
impl Arena<'static> {
    /// Creates an empty arena that grows on the heap.
    pub fn new() -> Arena<'static> {
        let dangling = NonNull::<u8>::dangling();
        Arena {
            cur: Cell::new(dangling),
            limit: Cell::new(dangling),
            start: Cell::new(dangling),
            used: Cell::new(0),
            reserved: Cell::new(0),
            grow: RefCell::new(Grow {
                head: None,
                more: Vec::new(),
                cursor: 0,
                next_chunk: DEFAULT_CHUNK,
                cap: usize::MAX,
            }),
            _marker: PhantomData,
        }
    }
}

#[cfg(feature = "alloc")]
impl Default for Arena<'static> {
    fn default() -> Self {
        Arena::new()
    }
}

/// Prints [`bytes_used`](Arena::bytes_used) and [`bytes_reserved`](Arena::bytes_reserved).
impl fmt::Debug for Arena<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Arena")
            .field("bytes_used", &self.bytes_used())
            .field("bytes_reserved", &self.bytes_reserved())
            .finish()
    }
}

#[cfg(feature = "alloc")]
impl Drop for Arena<'_> {
    fn drop(&mut self) {
        let g = self.grow.get_mut();
        for chunk in g.head.take().into_iter().chain(g.more.drain(..)) {
            chunk.free();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn assert_aligned(p: NonNull<u8>, align: usize) {
        assert_eq!(p.as_ptr().addr() % align, 0, "mis-aligned allocation");
    }

    // Aligned to `MAX_ALIGN`, so the arena's region starts at the buffer's start and all eight
    // 8-byte cells fit; a bare `[u8; N]` is only 1-aligned. Only the no-allocator exhaustion test
    // uses it.
    #[cfg(not(feature = "alloc"))]
    #[repr(align(16))]
    struct Aligned64([MaybeUninit<u8>; 64]);

    #[test]
    fn alignment_is_honored() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        a.alloc_bytes(1, 1).unwrap(); // knock the cursor off-alignment
        for &align in &[1usize, 2, 4, 8, 16] {
            let p = a.alloc_bytes(align, align).unwrap();
            assert_aligned(p, align);
        }
    }

    #[test]
    fn debug_prints_usage() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        a.alloc_bytes(8, 8).unwrap();
        let expected = format!(
            "Arena {{ bytes_used: 8, bytes_reserved: {} }}",
            a.bytes_reserved()
        );
        assert_eq!(format!("{a:?}"), expected);
    }

    // Without an allocator, a full arena returns `Err` (no panic, no UB) and never hands out a
    // pointer beyond its seed buffer.
    #[cfg(not(feature = "alloc"))]
    #[test]
    fn no_alloc_exhaustion_is_an_error_not_a_panic() {
        let mut backing = Aligned64([MaybeUninit::uninit(); 64]);
        let buf = &mut backing.0;
        let lo = buf.as_mut_ptr().addr();
        let hi = lo + buf.len();
        let a = Arena::with_buffer(buf);
        let mut handed_out = 0usize;
        while let Ok(p) = a.alloc_bytes(8, 8) {
            let addr = p.as_ptr().addr();
            assert!(
                addr >= lo && addr + 8 <= hi,
                "allocation escaped the seed buffer"
            );
            handed_out += 1;
            assert!(handed_out <= 8, "handed out more than the buffer can hold");
        }
        assert_eq!(handed_out, 8, "should fit exactly 8 aligned 8-byte cells");
    }

    #[test]
    fn non_power_of_two_align_is_an_error_not_a_panic() {
        let mut buf = [MaybeUninit::uninit(); 64];
        let a = Arena::with_buffer(&mut buf);
        assert_eq!(a.alloc_bytes(8, 3), Err(ArenaExhausted));
        assert_eq!(a.alloc_bytes(8, 0), Err(ArenaExhausted));
    }

    #[test]
    fn writes_round_trip() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let x: &mut u64 = a.alloc(0xDEAD_BEEF_1234_5678u64).unwrap();
        let y: &mut u32 = a.alloc(0xA5A5_5A5Au32).unwrap();
        assert_eq!(*x, 0xDEAD_BEEF_1234_5678);
        assert_eq!(*y, 0xA5A5_5A5A);
        *x = 1;
        assert_eq!(*x, 1);
    }

    #[test]
    fn bytes_used_tracks_payload_and_seed_is_reserved() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        assert!(a.bytes_reserved() >= 240); // ~256 minus alignment padding of the seed region
        assert_eq!(a.bytes_used(), 0);
        a.alloc_bytes(8, 8).unwrap();
        a.alloc_bytes(16, 8).unwrap();
        assert_eq!(a.bytes_used(), 24);
    }

    #[test]
    fn shrink_last_reclaims_the_tail_of_the_last_alloc() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let p = a.alloc_bytes(64, 1).unwrap();
        assert_eq!(a.bytes_used(), 64);
        // SAFETY: `p` is a 64-byte allocation of `a`; its bytes past 16 are not used again.
        unsafe { a.shrink_last(p, 64, 16) }; // keep 16, give back 48
        assert_eq!(a.bytes_used(), 16);
        let q = a.alloc_bytes(8, 1).unwrap();
        assert_eq!(q.as_ptr().addr(), p.as_ptr().addr() + 16);
    }

    #[test]
    fn shrink_last_is_a_noop_when_not_the_last_alloc() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let p = a.alloc_bytes(64, 1).unwrap();
        // `p` is no longer the last allocation.
        let r = a.alloc_bytes(8, 1).unwrap();
        // SAFETY: `p` is a 64-byte allocation of `a`; its bytes past 16 are not used again.
        unsafe { a.shrink_last(p, 64, 16) }; // must not move the cursor
        let s = a.alloc_bytes(8, 1).unwrap();
        assert_eq!(
            s.as_ptr().addr(),
            r.as_ptr().addr() + 8,
            "cursor must be untouched"
        );
    }

    #[test]
    fn shrink_last_rejects_growth_and_handles_zero() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let p = a.alloc_bytes(32, 1).unwrap();
        // SAFETY: `p` is a 32-byte allocation of `a`; growing reclaims nothing.
        unsafe { a.shrink_last(p, 32, 48) }; // new > old: a no-op
        let q = a.alloc_bytes(8, 1).unwrap();
        assert_eq!(q.as_ptr().addr(), p.as_ptr().addr() + 32, "no-op on growth");
        // SAFETY: `q` is an 8-byte allocation of `a`, not used again.
        unsafe { a.shrink_last(q, 8, 0) }; // trim the whole last alloc
        let t = a.alloc_bytes(8, 1).unwrap();
        assert_eq!(
            t.as_ptr().addr(),
            q.as_ptr().addr(),
            "shrink-to-zero reclaims fully"
        );
    }

    #[test]
    fn extend_last_grows_the_last_alloc_in_place() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let p = a.alloc_bytes(64, 1).unwrap();
        // SAFETY: `p` is a 64-byte allocation of `a`.
        assert!(unsafe { a.extend_last(p, 64, 128) });
        assert_eq!(a.bytes_used(), 128);
        let q = a.alloc_bytes(8, 1).unwrap();
        assert_eq!(q.as_ptr().addr(), p.as_ptr().addr() + 128);
    }

    #[test]
    fn extend_last_is_a_noop_when_not_the_last_alloc() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let p = a.alloc_bytes(64, 1).unwrap();
        let r = a.alloc_bytes(8, 1).unwrap();
        // SAFETY: `p` is a 64-byte allocation of `a`.
        assert!(!unsafe { a.extend_last(p, 64, 128) });
        let s = a.alloc_bytes(8, 1).unwrap();
        assert_eq!(
            s.as_ptr().addr(),
            r.as_ptr().addr() + 8,
            "cursor must be untouched"
        );
    }

    #[test]
    fn extend_last_stops_at_the_chunk_end_and_rejects_shrinking() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let end = buf.as_ptr_range().end.addr();
        let a = Arena::with_buffer(&mut buf);
        let p = a.alloc_bytes(64, 1).unwrap();
        let fit = end - p.as_ptr().addr();
        // SAFETY: `p` is a 64-byte allocation of `a`.
        assert!(!unsafe { a.extend_last(p, 64, 32) });
        // SAFETY: as above; the failed calls changed nothing.
        assert!(!unsafe { a.extend_last(p, 64, fit + 1) });
        assert_eq!(a.bytes_used(), 64);
        // SAFETY: as above.
        assert!(unsafe { a.extend_last(p, 64, fit) });
        assert_eq!(a.bytes_used(), fit);
    }

    #[test]
    fn reset_reuses_the_seed() {
        let mut buf = [MaybeUninit::uninit(); 64];
        let mut a = Arena::with_buffer(&mut buf);
        let first = a.alloc_bytes(8, 8).unwrap().as_ptr().addr();
        a.alloc_bytes(8, 8).unwrap();
        a.reset();
        assert_eq!(a.bytes_used(), 0);
        let after = a.alloc_bytes(8, 8).unwrap().as_ptr().addr();
        assert_eq!(first, after, "reset should rewind to the seed base");
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn heap_arena_grows_past_any_chunk() {
        let a = Arena::new();
        let mut last = 0usize;
        for i in 0..5000 {
            let p = a.alloc(i as u64).unwrap();
            assert_eq!(*p, i as u64);
            last = *p as usize;
        }
        assert_eq!(last, 4999);
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn seed_then_grow_is_seamless() {
        let mut buf = [MaybeUninit::uninit(); 16];
        let a = Arena::with_buffer(&mut buf);
        for i in 0..1000u64 {
            assert!(a.alloc(i).is_ok(), "seed→heap spill must be seamless");
        }
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn big_request_bigger_than_grow_step_succeeds() {
        let a = Arena::new();
        let p = a.alloc_bytes(1 << 20, 64).unwrap();
        assert_aligned(p, 64);
    }

    // The host allocator refusing a chunk is an `Err`, not an abort.
    #[cfg(all(feature = "alloc", target_pointer_width = "64"))]
    #[cfg_attr(miri, ignore)] // Miri stops on an allocation this large instead of failing it
    #[test]
    fn host_allocation_failure_is_an_error_not_an_abort() {
        let a = Arena::new();
        assert_eq!(a.alloc_bytes(1 << 62, 1), Err(ArenaExhausted));
        // A size past `isize::MAX` never reaches the allocator.
        assert_eq!(a.alloc_bytes(usize::MAX - 64, 1), Err(ArenaExhausted));
        // The arena is still usable.
        assert!(a.alloc_bytes(64, 8).is_ok());
    }

    // The seed stays chunk 0 and is used first after every reset, and the heap chunks behind it
    // merge into one block of their combined size.
    #[cfg(feature = "alloc")]
    #[test]
    fn a_seeded_arena_keeps_its_seed_and_merges_the_heap_chunks() {
        let mut buf = [MaybeUninit::uninit(); 1024];
        let seed = buf.as_ptr_range();
        let mut a = Arena::with_buffer(&mut buf);
        let seed_bytes = a.bytes_reserved();
        let first = a.alloc_bytes(8, 8).unwrap();
        assert!(seed.contains(&first.as_ptr().cast_const().cast()));
        for i in 0..2000u64 {
            a.alloc(i).unwrap(); // spill past the seed into several heap chunks
        }
        assert!(a.grow.borrow().more.len() >= 2);
        let reserved = a.bytes_reserved();
        for _ in 0..3 {
            a.reset();
            assert_eq!(a.bytes_reserved(), reserved);
            {
                let g = a.grow.borrow();
                assert!(g.head.as_ref().is_some_and(|c| c.storage.is_none()));
                assert_eq!(g.more.len(), 1, "one heap chunk behind the seed");
            }
            // Fill the seed exactly, then the heap block with one allocation.
            assert_eq!(a.alloc_bytes(seed_bytes, 1).unwrap(), first);
            a.alloc_bytes(reserved - seed_bytes, 1).unwrap();
            assert_eq!(a.bytes_reserved(), reserved, "the heap block held it all");
        }
    }

    // After a reset, a seeded arena with one heap chunk inserts a new chunk between the seed and
    // that chunk, which is still reused behind it. The next reset merges the two.
    #[cfg(feature = "alloc")]
    #[test]
    fn a_grow_after_reset_inserts_the_chunk_mid_list() {
        let mut buf = [MaybeUninit::uninit(); 4200];
        let mut a = Arena::with_buffer(&mut buf);
        a.alloc_bytes(4000, 1).unwrap(); // in the seed
        a.alloc_bytes(8000, 1).unwrap(); // one heap chunk: nothing to merge on reset
        a.reset();
        a.alloc_bytes(4000, 1).unwrap();
        let before = a.bytes_reserved();
        a.alloc_bytes(30000, 1).unwrap(); // fits neither the seed nor the heap chunk
        let grown = a.bytes_reserved();
        assert!(grown > before);
        a.alloc_bytes(grown - before - 30000, 1).unwrap(); // fill the new chunk to its end
        a.alloc_bytes(8000, 1).unwrap();
        assert_eq!(
            a.bytes_reserved(),
            grown,
            "reused the chunk behind the inserted one"
        );
        a.reset();
        assert_eq!(a.grow.borrow().more.len(), 1, "the heap chunks merged");
        for n in [4000, 30000, 8000] {
            a.alloc_bytes(n, 1).unwrap();
        }
        assert_eq!(a.bytes_reserved(), grown);
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn alloc_array_reserves_storage() {
        let a = Arena::new();
        let p = a.alloc_array::<u32>(4).unwrap();
        assert_aligned(p.cast::<u8>(), core::mem::align_of::<u32>());
        // Initialize and read back through the raw pointer.
        for i in 0..4 {
            // SAFETY: `p` has room for 4 `u32`s, so slot `i < 4` is in bounds and aligned.
            unsafe { p.as_ptr().add(i).write(i as u32 * 10) };
        }
        for i in 0..4 {
            // SAFETY: slot `i < 4` is in bounds and was initialized above.
            assert_eq!(unsafe { *p.as_ptr().add(i) }, i as u32 * 10);
        }
        assert_eq!(a.alloc_array::<u32>(0), Err(ArenaExhausted)); // zero rejected
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn capacity_limit_makes_growth_fail_cleanly() {
        let a = Arena::new();
        a.set_capacity_limit(8 * 1024);
        let mut total = 0usize;
        // Allocate until the limit is reached, which must give an `Err`, never a panic or abort.
        let mut hit_cap = false;
        for _ in 0..100_000 {
            match a.alloc_bytes(64, 8) {
                Ok(_) => total += 64,
                Err(ArenaExhausted) => {
                    hit_cap = true;
                    break;
                }
            }
        }
        assert!(hit_cap, "the cap should eventually be reached");
        assert!(
            a.bytes_reserved() <= 8 * 1024,
            "reserved must stay within the cap"
        );
        assert!(total > 0);
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn reset_merges_the_heap_chunks_and_keeps_reserved() {
        let mut a = Arena::new();
        for i in 0..5000u64 {
            a.alloc(i).unwrap(); // force several chunk growths
        }
        let reserved_before = a.bytes_reserved();
        assert!(a.grow.borrow().more.len() >= 2);
        a.reset();
        assert_eq!(a.bytes_used(), 0);
        assert_eq!(a.bytes_reserved(), reserved_before);
        assert!(a.grow.borrow().more.is_empty(), "one chunk left");
        for i in 0..5000u64 {
            a.alloc(i).unwrap();
        }
        assert_eq!(
            a.bytes_reserved(),
            reserved_before,
            "the same allocations fit in the merged chunk"
        );
    }

    /// Makes the allocations of `seq`, `(bytes, align)` pairs, as a decode would.
    #[cfg(feature = "alloc")]
    fn run(arena: &Arena<'_>, seq: &[(usize, usize)]) -> Result<(), ArenaExhausted> {
        for &(bytes, align) in seq {
            arena.alloc_bytes(bytes, align)?;
        }
        Ok(())
    }

    /// The bytes a new heap arena reserves for `seq`.
    #[cfg(feature = "alloc")]
    fn fresh_need(seq: &[(usize, usize)]) -> usize {
        let a = Arena::new();
        run(&a, seq).unwrap();
        a.bytes_reserved()
    }

    // The same allocations in two orders: 400 small cells and then a 12000-byte array, and the
    // array first. Without the merge on reset, alternating them grows the arena to 1.7 times the
    // larger one's need.
    #[cfg(feature = "alloc")]
    fn reorder_pair() -> [Vec<(usize, usize)>; 2] {
        let cells = [(24, 8); 400];
        let array = (12_000, 4);
        let mut cells_first = cells.to_vec();
        cells_first.push(array);
        let mut array_first = vec![array];
        array_first.extend(cells);
        [cells_first, array_first]
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn a_reordered_pair_stops_growing_after_the_larger_one() {
        let pair = reorder_pair();
        let needs = pair.each_ref().map(|seq| fresh_need(seq));
        let larger = usize::from(needs[1] > needs[0]);
        let mut a = Arena::new();
        let mut reserved = Vec::new();
        for _ in 0..10 {
            for seq in &pair {
                let before = a.bytes_reserved();
                a.reset();
                assert!(a.bytes_reserved() <= before, "a reset grew the arena");
                run(&a, seq).unwrap();
                reserved.push(a.bytes_reserved());
            }
        }
        // `reserved[larger]` is the first run of the larger one; a reset follows it.
        let settled = reserved[larger + 1];
        assert!(
            reserved[larger + 1..].iter().all(|&r| r == settled),
            "{reserved:?}"
        );
        assert!(
            reserved.iter().all(|&r| r <= needs[larger]),
            "{reserved:?} {needs:?}"
        );
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn a_capacity_limit_from_one_run_of_the_larger_one_holds_in_a_reuse_loop() {
        let pair = reorder_pair();
        let larger = usize::from(fresh_need(&pair[1]) > fresh_need(&pair[0]));
        let mut a = Arena::new();
        run(&a, &pair[larger]).unwrap();
        a.set_capacity_limit(a.bytes_reserved());
        for round in 0..10 {
            for (i, seq) in pair.iter().enumerate() {
                a.reset();
                assert!(run(&a, seq).is_ok(), "round {round}, sequence {i}");
            }
        }
    }

    // Without usable sizes rounded to `MAX_ALIGN`, the chunk sized for the 5000-byte array ends
    // right after the 17-byte cell at an offset the 8-byte cell can't take, and the merged chunk
    // falls 7 bytes short of this sequence.
    #[cfg(feature = "alloc")]
    #[test]
    fn a_sequence_that_filled_a_chunk_to_its_end_fits_the_merged_chunk() {
        let seq = [(5000, 1), (17, 1), (8, 8), (8200, 1)];
        let mut a = Arena::new();
        run(&a, &seq).unwrap();
        let first = a.bytes_reserved();
        for _ in 0..3 {
            a.reset();
            run(&a, &seq).unwrap();
            assert_eq!(a.bytes_reserved(), first);
        }
        let mut limited = Arena::new();
        run(&limited, &seq).unwrap();
        limited.set_capacity_limit(limited.bytes_reserved());
        for round in 0..3 {
            limited.reset();
            assert!(run(&limited, &seq).is_ok(), "round {round}");
        }
    }

    // The smaller sequence leaves one chunk too small for the larger one, and the next growth step
    // would pass the limit, so the arena grows into what is left under it instead.
    #[cfg(feature = "alloc")]
    #[test]
    fn a_limit_from_the_larger_one_holds_when_a_smaller_one_runs_first() {
        let smaller = vec![(64, 8), (20_000, 8)];
        let larger = vec![(32, 8); 890];
        let limit = fresh_need(&larger);
        assert!(fresh_need(&smaller) < limit);
        let mut a = Arena::new();
        a.set_capacity_limit(limit);
        for round in 0..3 {
            for (name, seq) in [("smaller", &smaller), ("larger", &larger)] {
                a.reset();
                assert!(run(&a, seq).is_ok(), "round {round}, {name}");
                assert!(a.bytes_reserved() <= limit);
            }
        }
    }

    // A chunk cut down to the limit leaves room for its alignment slack, so it stays under the
    // limit. Its size is still a multiple of `MAX_ALIGN`, and the next reset merges it with the
    // first chunk.
    #[cfg(feature = "alloc")]
    #[test]
    fn a_chunk_cut_to_the_limit_stays_under_it_and_merges() {
        let mut a = Arena::new();
        a.alloc_bytes(1, 1).unwrap();
        let first = a.bytes_reserved();
        a.alloc_bytes(first - 1, 1).unwrap(); // fill the first chunk
        let limit = first + 1007;
        a.set_capacity_limit(limit);
        a.alloc_bytes(900, 8).unwrap(); // the next 8 KiB chunk would pass the limit
        let reserved = a.bytes_reserved();
        assert!(reserved <= limit, "{reserved} > {limit}");
        assert_eq!(a.alloc_bytes(100, 8), Err(ArenaExhausted)); // no room for another chunk
        a.reset();
        assert_eq!(a.bytes_reserved(), reserved);
        assert!(a.grow.borrow().more.is_empty(), "one chunk left");
        a.alloc_bytes(reserved, 1).unwrap();
        assert_eq!(a.bytes_reserved(), reserved);
    }

    /// splitmix64, so the sequences are the same on every platform and in the C++ test.
    #[cfg(feature = "alloc")]
    struct Rng(u64);

    #[cfg(feature = "alloc")]
    impl Rng {
        fn below(&mut self, n: u64) -> usize {
            self.0 = self.0.wrapping_add(0x9E37_79B9_7F4A_7C15);
            let mut z = self.0;
            z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
            z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
            ((z ^ (z >> 31)) % n) as usize
        }
    }

    /// Up to 300 allocations, mostly small cells of alignment 1 to 8, and one in 50 an array of up
    /// to 24000 bytes.
    #[cfg(feature = "alloc")]
    fn random_sequence(rng: &mut Rng) -> Vec<(usize, usize)> {
        let n = 1 + rng.below(300);
        (0..n)
            .map(|_| {
                if rng.below(50) == 0 {
                    (8 * (1 + rng.below(3000)), 8)
                } else {
                    let align = 1 << rng.below(4);
                    (align * (1 + rng.below(64)), align)
                }
            })
            .collect()
    }

    // The largest sequence runs first, so all the others come after it.
    #[cfg(feature = "alloc")]
    #[test]
    fn a_long_mixed_run_stops_growing_after_the_largest_sequence() {
        let count = if cfg!(miri) { 60 } else { 2000 };
        let mut rng = Rng(7);
        let seqs: Vec<_> = (0..count).map(|_| random_sequence(&mut rng)).collect();
        // The bytes each sequence takes in one chunk that starts aligned.
        let needs = seqs.iter().map(|seq| {
            seq.iter().fold(0usize, |end, &(bytes, align)| {
                end.next_multiple_of(align) + bytes
            })
        });
        let largest = needs.enumerate().max_by_key(|&(_, need)| need).unwrap().0;
        let mut a = Arena::new();
        run(&a, &seqs[largest]).unwrap();
        let settled = a.bytes_reserved();
        for (i, seq) in seqs.iter().enumerate() {
            a.reset();
            run(&a, seq).unwrap();
            assert_eq!(a.bytes_reserved(), settled, "sequence {i}");
        }
    }

    #[test]
    fn emplace_initializes_in_place_on_ok_and_abandons_on_err() {
        // `with_buffer` so this also runs in the no-allocator (`--no-default-features`) Miri job.
        let mut buf = [MaybeUninit::uninit(); 64];
        let a = Arena::with_buffer(&mut buf);
        // Ok: the slot is written in place; `emplace` hands back a `&mut` to the initialized value.
        let r = a
            .emplace::<u64, ArenaExhausted, _>(|slot| Ok(slot.write(0xABCD)))
            .unwrap();
        assert_eq!(*r, 0xABCD);
        // Err after a write: the `Init` proof is discarded, and `emplace` returns `Err` without
        // handing the caller a `&mut T`. Running clean, under Miri too, is the assertion.
        let e = a.emplace::<u64, ArenaExhausted, _>(|slot| {
            slot.write(1);
            Err(ArenaExhausted)
        });
        assert!(e.is_err());
    }

    // A closure can't return `Ok` without writing the slot, because only `Slot::write` makes the
    // `Init<'id>` it must return. The `compile_fail` doctest on `decode_slot::Init` pins this.

    #[test]
    fn emplace_handles_a_zero_sized_type() {
        // A ZST message (an empty one) goes through `alloc_bytes(0, _)`, here from a cursor inside
        // the buffer. Miri checks the 0-byte allocation and the write through the uninit slot.
        let mut buf = [MaybeUninit::uninit(); 64];
        let storage = buf.as_ptr_range();
        let a = Arena::with_buffer(&mut buf);
        let r = a
            .emplace::<(), ArenaExhausted, _>(|slot| Ok(slot.write(())))
            .unwrap();
        assert_eq!(*r, ());
        assert!(storage.contains(&core::ptr::from_ref(r).cast()));
    }

    #[cfg(feature = "alloc")]
    #[test]
    fn emplace_handles_a_zero_sized_type_from_a_dangling_cursor() {
        // A fresh heap arena serves a 0-byte allocation straight from its dangling cursor
        // (`try_bump` returns `cur` before any chunk exists). Writing a ZST through a `Slot` over
        // that aligned, non-null, dangling pointer must be sound; the `with_buffer` test above
        // starts from a cursor in real storage. Miri is the check.
        let a = Arena::new();
        let r = a
            .emplace::<(), ArenaExhausted, _>(|slot| Ok(slot.write(())))
            .unwrap();
        assert_eq!(*r, ());
    }

    #[test]
    fn decode_value_moves_out_on_ok_and_propagates_err() {
        let v = crate::decode_value::<u64, ArenaExhausted, _>(|slot| Ok(slot.write(123))).unwrap();
        assert_eq!(v, 123);
        let e = crate::decode_value::<u64, ArenaExhausted, _>(|slot| {
            slot.write(9);
            Err(ArenaExhausted)
        });
        assert!(e.is_err());
    }

    // A heap arena that grew, moved to another thread, then reset, reused and dropped there.
    #[cfg(feature = "alloc")]
    #[test]
    fn a_grown_arena_moves_to_another_thread() {
        let mut a = Arena::new();
        for i in 0..1000u64 {
            a.alloc(i).unwrap();
        }
        let held = a.bytes_reserved();
        std::thread::spawn(move || {
            a.reset();
            let v = a.alloc(7u64).unwrap();
            assert_eq!(*v, 7);
            assert_eq!(a.bytes_reserved(), held);
        })
        .join()
        .unwrap();
    }

    #[test]
    fn a_seeded_arena_moves_to_another_thread() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        a.alloc(1u64).unwrap();
        std::thread::scope(|s| {
            s.spawn(move || {
                let v = a.alloc(2u64).unwrap();
                assert_eq!(*v, 2);
                assert_eq!(a.bytes_used(), 16);
            });
        });
    }

    // Neither `Copy` nor `Clone`.
    #[derive(Debug, PartialEq)]
    struct Named<'a> {
        name: &'a str,
        n: u32,
    }

    #[test]
    fn alloc_moves_a_value_in() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let v = a.alloc(Named { name: "a", n: 1 }).unwrap();
        v.n = 2;
        assert_eq!(*v, Named { name: "a", n: 2 });
        let s: &[Named<'_>] = a
            .alloc([Named { name: "b", n: 3 }, Named { name: "c", n: 4 }])
            .unwrap();
        assert_eq!(s[1], Named { name: "c", n: 4 });
        assert_eq!(*a.alloc(()).unwrap(), ());
    }

    #[test]
    fn alloc_slice_copies_and_an_empty_one_allocates_nothing() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let src = [1u32, 2, 3];
        let s = a.alloc_slice(&src).unwrap();
        s[0] = 9;
        assert_eq!((s as &[u32], src), (&[9, 2, 3][..], [1, 2, 3]));
        assert_eq!(a.bytes_used(), 12);
        assert!(a.alloc_slice::<u32>(&[]).unwrap().is_empty());
        assert_eq!(a.bytes_used(), 12);
    }

    /// Counts down `clones_left` on each clone, and panics on a clone once it is 0.
    #[derive(Debug, PartialEq)]
    struct Fragile<'a> {
        text: &'a str,
        clones_left: &'a Cell<usize>,
    }

    impl Clone for Fragile<'_> {
        fn clone(&self) -> Self {
            let left = self.clones_left.get();
            assert!(left > 0, "out of clones");
            self.clones_left.set(left - 1);
            Fragile { ..*self }
        }
    }

    #[test]
    fn alloc_slice_clones_each_element() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let left = Cell::new(usize::MAX);
        let src = ["x", "y"].map(|text| Fragile {
            text,
            clones_left: &left,
        });
        let s = a.alloc_slice(&src).unwrap();
        assert_eq!((&*s, left.get()), (&src[..], usize::MAX - 2));
    }

    // A panic in the third clone reaches the caller, and the arena stays usable.
    #[test]
    fn a_clone_that_panics_leaves_the_arena_usable() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let left = Cell::new(2);
        let src = ["x", "y", "z"].map(|text| Fragile {
            text,
            clones_left: &left,
        });
        let caught = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let _ = a.alloc_slice(&src);
        }));
        assert!(caught.is_err());
        assert_eq!(a.alloc_slice(&[1u8, 2]).unwrap(), &[1, 2]);
    }

    // An exact size hint makes one array of the right size.
    #[test]
    fn alloc_from_iter_of_known_length_makes_one_array() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let s = a.alloc_from_iter(0..10u32).unwrap();
        assert_eq!(s, &[0, 1, 2, 3, 4, 5, 6, 7, 8, 9]);
        assert_eq!(a.bytes_used(), 40);
    }

    /// Yields `0..n` and reports `hint` as its size.
    struct Hinted {
        next: u64,
        n: u64,
        hint: (usize, Option<usize>),
    }

    impl Iterator for Hinted {
        type Item = u64;
        fn next(&mut self) -> Option<u64> {
            (self.next < self.n).then(|| {
                self.next += 1;
                self.next - 1
            })
        }
        fn size_hint(&self) -> (usize, Option<usize>) {
            self.hint
        }
    }

    // A lower bound too low grows the array, and one too high reserves more than the items take.
    #[test]
    fn alloc_from_iter_takes_every_item_whatever_the_size_hint() {
        let mut buf = [MaybeUninit::uninit(); 16 * 1024];
        let a = Arena::with_buffer(&mut buf);
        for hint in [(0, None), (3, Some(3)), (1000, None), (usize::MAX, None)] {
            let iter = Hinted {
                next: 0,
                n: 100,
                hint,
            };
            match a.alloc_from_iter(iter) {
                Ok(s) => assert!(s.iter().copied().eq(0..100), "{hint:?}"),
                // A bound past what any arena can hold.
                Err(ArenaExhausted) => assert_eq!(hint.0, usize::MAX),
            }
        }
    }

    #[test]
    fn a_size_hint_too_high_gives_the_tail_back() {
        let mut buf = [MaybeUninit::uninit(); 16 * 1024];
        let a = Arena::with_buffer(&mut buf);
        let iter = Hinted {
            next: 0,
            n: 100,
            hint: (1000, None),
        };
        a.alloc_from_iter(iter).unwrap();
        assert_eq!(a.bytes_used(), 800);
    }

    // The iterator allocates in the arena between the pushes, so the array is no longer the last
    // allocation when it grows and when it is trimmed.
    #[test]
    fn alloc_from_iter_lets_the_iterator_allocate_in_the_same_arena() {
        let mut buf = [MaybeUninit::uninit(); 4096];
        let a = Arena::with_buffer(&mut buf);
        let iter = Hinted {
            next: 0,
            n: 50,
            hint: (10, None),
        };
        let refs = a
            .try_alloc_from_iter(iter.map(|i| a.alloc(i * 3).map(|r| &*r)))
            .unwrap();
        assert!(refs.iter().map(|r| **r).eq((0..50).map(|i| i * 3)));
    }

    #[derive(Debug, PartialEq)]
    enum TestError {
        Arena,
        Item(u32),
    }

    impl From<ArenaExhausted> for TestError {
        fn from(_: ArenaExhausted) -> Self {
            TestError::Arena
        }
    }

    #[test]
    fn try_alloc_from_iter_stops_at_the_first_error() {
        let mut buf = [MaybeUninit::uninit(); 256];
        let a = Arena::with_buffer(&mut buf);
        let mut polled = 0;
        let items = (0..10u32).map(|i| {
            polled += 1;
            if i == 3 {
                Err(TestError::Item(i))
            } else {
                Ok(i)
            }
        });
        assert_eq!(a.try_alloc_from_iter(items), Err(TestError::Item(3)));
        assert_eq!(polled, 4);
        a.set_capacity_limit(a.bytes_reserved());
        let too_many = (0..1000u64).map(Ok::<u64, TestError>);
        assert_eq!(a.try_alloc_from_iter(too_many), Err(TestError::Arena));
    }

    // The limit stops a seeded arena from growing on the heap, so this holds with and without
    // `alloc`.
    #[test]
    fn a_full_arena_is_an_error_from_every_method() {
        let mut buf = [MaybeUninit::uninit(); 64];
        let a = Arena::with_buffer(&mut buf);
        a.set_capacity_limit(a.bytes_reserved());
        assert_eq!(a.alloc([0u8; 100]).map(|_| ()), Err(ArenaExhausted));
        assert_eq!(a.alloc_slice(&[0u8; 100]).map(|_| ()), Err(ArenaExhausted));
        assert_eq!(
            a.alloc_from_iter(0..100u64).map(|_| ()),
            Err(ArenaExhausted)
        );
        let small = a.alloc_from_iter(0..4u8).unwrap();
        assert_eq!(small, &[0, 1, 2, 3]);
    }

    #[test]
    fn alloc_from_iter_of_a_zero_sized_type() {
        let mut buf = [MaybeUninit::uninit(); 64];
        let a = Arena::with_buffer(&mut buf);
        let s = a.alloc_from_iter(core::iter::repeat_n((), 5)).unwrap();
        assert_eq!(s.len(), 5);
        assert_eq!(a.bytes_used(), 0);
    }
}
