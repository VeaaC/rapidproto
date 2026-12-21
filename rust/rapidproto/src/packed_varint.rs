//! The packed-varint decode of the arena decoders. A span of at least `KERNEL_MIN_SPAN` bytes is
//! decoded a word at a time by a kernel chosen from the varint widths at its start, and again after
//! a long run of one width, instead of a byte loop per element
//! (docs/optimizations.md#swar-varint-kernels). The C++ decoder's `decode_packed_varints` in
//! include/rapidproto/runtime.hpp has the same kernels and thresholds.
//!
//! The kernels load 8 or 64 bytes at a time through raw pointers, past the end of the current
//! varint, so every such load must sit inside a window the caller has bounds-checked
//! (`end - q >= 8`, `>= 64` or `>= 72`). The scalar tail and the 9- and 10-byte varints in `Struct`
//! and `Swar` go through `wire::read_varint_full`, which checks truncation and overflow.
//! `fixed_fill_wide` and `wire::PackedVarints::read` repeat its 10th-byte overflow rule, so a
//! change to that rule touches all three. Only a malformed varint stops a kernel, never a store, so
//! the stores stay vectorizable.
//!
//! The streaming decoder doesn't use this, because its handler call per element can't be
//! vectorized. Generated code calls [`DecodeVec::fill_packed_varints`].

use core::ptr;

use crate::decode_vec::DecodeVec;
use crate::error::{DecodeError, ErrorKind};
use crate::wire::read_varint_full;

/// Spans shorter than this skip the kernels and take the scalar loop, since the classify scan and
/// the dispatch would cost more than they save.
const KERNEL_MIN_SPAN: usize = 256;

// SWAR primitives
mod swar {
    /// MSB of each byte.
    pub const MSB: u64 = 0x8080_8080_8080_8080;
    /// Low 7 bits of each byte.
    pub const LOW7: u64 = 0x7F7F_7F7F_7F7F_7F7F;

    /// Mask of the low `n` bytes (`n` in 1..=8).
    #[inline]
    pub const fn low_byte_mask(n: usize) -> u64 {
        if n >= 8 {
            u64::MAX
        } else {
            (1u64 << (8 * n)) - 1
        }
    }

    /// Loads 8 bytes at `p` as a little-endian-logical `u64` (byte i in bits 8i..8i+7).
    ///
    /// # Safety
    /// `p` must be valid for an 8-byte read (the caller guarantees `>= 8` bytes remain).
    #[inline]
    pub unsafe fn load64(p: *const u8) -> u64 {
        // SAFETY: caller guarantees 8 readable bytes at `p`; `read_unaligned` needs no alignment.
        let w = unsafe { core::ptr::read_unaligned(p.cast::<u64>()) };
        // A big-endian host swaps the bytes into logical order, so the masks and the compaction
        // work on any host.
        if cfg!(target_endian = "little") {
            w
        } else {
            w.swap_bytes()
        }
    }

    /// Gathers the low 7 bits of each byte into a contiguous value (three SWAR compaction rounds).
    #[inline]
    pub fn compact7(x: u64) -> u64 {
        let x = ((x & 0x7F00_7F00_7F00_7F00) >> 1) | (x & 0x007F_007F_007F_007F);
        let x = ((x & 0x3FFF_0000_3FFF_0000) >> 2) | (x & 0x0000_3FFF_0000_3FFF);
        ((x & 0x0FFF_FFFF_0000_0000) >> 4) | (x & 0x0000_0000_0FFF_FFFF)
    }

    /// Movemask without SIMD: gather the MSB of each byte into 8 bits (bit i = MSB of byte i).
    #[inline]
    pub fn bytemask8(w: u64) -> u64 {
        ((w & MSB).wrapping_mul(0x0002_0408_1020_4081)) >> 56
    }

    /// 64-bit terminator mask over the 64 bytes at `p` (bit i set = byte i terminates a varint).
    ///
    /// # Safety
    /// `p` must be valid for a 64-byte read.
    #[inline]
    pub unsafe fn stopmask64(p: *const u8) -> u64 {
        let mut m = 0u64;
        for j in 0..8usize {
            // SAFETY: caller guarantees 64 readable bytes, so each `p + 8j` (j < 8) has 8 bytes.
            let w = unsafe { load64(p.add(8 * j)) };
            m |= bytemask8(!w) << (8 * j);
        }
        m
    }
}

/// Which kernel to decode a packed-varint span with. A wrong guess is only slower, never incorrect.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Kernel {
    ByteLoop, // small span or overlong/unclassifiable: the scalar loop
    Swar,     // mixed widths, some over 5 bytes: a word read per element (1-byte fast path)
    Struct,   // mixed widths, none over 5 bytes: one stopmask per block, then independent compact7s
    Bulk1,    // homogeneous 1-byte: widen 64 bytes at once
    Bulk2,    // homogeneous 2-byte: four varints per 8-byte word
    Fixed,    // homogeneous 3..=10-byte: fixed-stride decode
}

/// Picks the kernel from the varint widths in the first 64-byte window at `p`, with `span` bytes
/// left. For `Fixed` it also returns the common width; otherwise the width is unspecified.
///
/// # Safety
/// `span` bytes must be readable at `p`. It reads nothing below `KERNEL_MIN_SPAN`, and 64 bytes
/// otherwise.
unsafe fn classify(p: *const u8, span: usize) -> (Kernel, usize) {
    if span < KERNEL_MIN_SPAN {
        return (Kernel::ByteLoop, 0);
    }
    // SAFETY: span >= KERNEL_MIN_SPAN (256) >= 64, so 64 bytes are readable at `p`.
    let stop = unsafe { swar::stopmask64(p) };
    if stop == 0 {
        // No terminator in 64 bytes: an overlong varint, which the validating scalar loop
        // rejects.
        return (Kernel::ByteLoop, 0);
    }
    // Scan every terminator: track the first varint's width (homogeneity) and the max width.
    let mut m = stop;
    let mut last: i32 = -1;
    let mut g0: i32 = -1;
    let mut maxw = 0i32;
    let mut homo = true;
    while m != 0 {
        let b = m.trailing_zeros() as i32;
        m &= m - 1;
        let w = b - last;
        last = b;
        if w > maxw {
            maxw = w;
        }
        if g0 < 0 {
            g0 = w;
        } else if w != g0 {
            homo = false;
        }
    }
    if !homo {
        return if maxw <= 5 {
            (Kernel::Struct, 0)
        } else {
            (Kernel::Swar, 0)
        };
    }
    match g0 {
        1 => (Kernel::Bulk1, 0),
        2 => (Kernel::Bulk2, 0),
        3..=10 => (Kernel::Fixed, g0 as usize),
        _ => (Kernel::ByteLoop, 0), // g0 > 10: an overlong varint, for the scalar loop to reject
    }
}

/// Reads one varint from `[q, end)` with the validating scalar reader. Returns the value and the
/// advanced pointer, or the error kind.
///
/// # Safety
/// `q <= end` and both point into one allocation (the packed span).
// `#[inline(always)]`: `read_varint_full` inlined here takes the body past LLVM's inline
// threshold, so with a plain `#[inline]` it goes out of line and every scalar element (the
// small-span fill, the kernels' tail) pays a call, which slows large packed spans.
#[inline(always)]
unsafe fn read_one(q: *const u8, end: *const u8) -> Result<(u64, *const u8), ErrorKind> {
    // SAFETY: q <= end in the same span, so this is a valid subslice of the input.
    let rest = unsafe { core::slice::from_raw_parts(q, end.offset_from(q) as usize) };
    let mut raw = 0u64;
    // `read_varint_full` has no out-of-line tail, so a multibyte value costs no call either.
    let after = read_varint_full(rest, &mut raw)?;
    Ok((raw, after.as_ptr()))
}

/// Reads one varint from `[q, end)` a word at a time. A 1-byte value takes a straight-line fast
/// path, a 2- to 8-byte value is decoded without branches from one 8-byte load, and a 9- or 10-byte
/// value (all 8 low bytes continue) falls to [`read_one`], which also reports overflow and
/// truncation.
///
/// # Safety
/// `q <= end` in one span, with at least 8 bytes in `[q, end)`.
#[inline(always)]
unsafe fn read_one_swar(q: *const u8, end: *const u8) -> Result<(u64, *const u8), ErrorKind> {
    // SAFETY: >= 8 bytes remain at q (the caller's contract).
    let b = unsafe { *q };
    if b < 0x80 {
        // SAFETY: as above, `q + 1` is within the span.
        return Ok((u64::from(b), unsafe { q.add(1) }));
    }
    // SAFETY: >= 8 bytes remain at q.
    let w = unsafe { swar::load64(q) };
    let stop = !w & swar::MSB; // the MSB of each terminating byte
    if stop == 0 {
        // SAFETY: `q <= end` in one span, `read_one`'s contract.
        return unsafe { read_one(q, end) };
    }
    let len = (stop.trailing_zeros() >> 3) as usize + 1;
    // Every bit up to and including the first terminator's MSB.
    let mask = stop ^ (stop - 1);
    // SAFETY: the terminator is among the 8 bytes at q, so `q + len <= q + 8 <= end`.
    Ok((swar::compact7(w & mask & swar::LOW7), unsafe { q.add(len) }))
}

/// Stores `conv(raw)` at `out[i]`.
///
/// # Safety
/// `i < cap` for the reserved array `out`, which the caller sized to the span's element upper
/// bound.
#[inline]
unsafe fn put<T, F: FnMut(u64) -> T>(out: *mut T, i: usize, raw: u64, conv: &mut F) {
    // SAFETY: `i` is within the reserved capacity; the slot is uninitialized, so `write` (no drop).
    unsafe { ptr::write(out.add(i), conv(raw)) };
}

// The kernels' loops, one `#[inline(never)]` function each; `decode_kernel` says why.

/// Decodes 1-byte varints 64 at a time while a whole 64-byte block holds nothing else. Returns the
/// advanced `q` and the element count, `n` plus one per element written.
///
/// # Safety
/// As [`fixed_fill`].
#[inline(never)]
unsafe fn bulk1_fill<T, F: FnMut(u64) -> T>(
    mut q: *const u8,
    end: *const u8,
    mut n: usize,
    out: *mut T,
    conv: &mut F,
) -> (*const u8, usize) {
    while end.addr().wrapping_sub(q.addr()) >= 64 {
        let mut any = 0u64;
        for j in 0..8usize {
            // SAFETY: >= 64 bytes remain at q, so 8 bytes at `q + 8j` (j < 8).
            any |= unsafe { swar::load64(q.add(8 * j)) } & swar::MSB;
        }
        if any != 0 {
            break;
        }
        for i in 0..64usize {
            // SAFETY: byte `i < 64` of the 64 left is in range; the 64 1-byte varints fill slots
            // `n..n + 64`, within capacity (<= span bytes).
            unsafe { put(out, n + i, u64::from(*q.add(i)), conv) };
        }
        // SAFETY: the 64 bytes just decoded remain at q.
        q = unsafe { q.add(64) };
        n += 64;
    }
    (q, n)
}

/// Decodes 2-byte varints four at a time while a whole 8-byte word holds four of them. Returns the
/// advanced `q` and the element count, `n` plus one per element written.
///
/// # Safety
/// As [`fixed_fill`].
#[inline(never)]
unsafe fn bulk2_fill<T, F: FnMut(u64) -> T>(
    mut q: *const u8,
    end: *const u8,
    mut n: usize,
    out: *mut T,
    conv: &mut F,
) -> (*const u8, usize) {
    while end.addr().wrapping_sub(q.addr()) >= 8 {
        // SAFETY: >= 8 bytes remain at q.
        let w = unsafe { swar::load64(q) };
        if (w & swar::MSB) != 0x0080_0080_0080_0080 {
            break;
        }
        let x = w & swar::LOW7;
        let y = (x & 0x007F_007F_007F_007F) | ((x & 0x7F00_7F00_7F00_7F00) >> 1);
        // SAFETY: the four 2-byte varints fill slots `n..n + 4`, within capacity (<= span bytes),
        // and span the 8 bytes left at q.
        unsafe {
            put(out, n, u64::from(y as u16), conv);
            put(out, n + 1, u64::from((y >> 16) as u16), conv);
            put(out, n + 2, u64::from((y >> 32) as u16), conv);
            put(out, n + 3, u64::from((y >> 48) as u16), conv);
            q = q.add(8);
        }
        n += 4;
    }
    (q, n)
}

/// Decodes mixed-width varints a 64-byte block at a time: one terminator mask per block, then an
/// independent `compact7` per varint of up to 8 bytes. Returns the advanced `q` and the element
/// count, `n` plus one per element written, or the error kind of a malformed 9- or 10-byte varint.
///
/// # Safety
/// As [`fixed_fill`].
#[inline(never)]
unsafe fn struct_fill<T, F: FnMut(u64) -> T>(
    mut q: *const u8,
    end: *const u8,
    mut n: usize,
    out: *mut T,
    conv: &mut F,
) -> Result<(*const u8, usize), ErrorKind> {
    while end.addr().wrapping_sub(q.addr()) >= 72 {
        // SAFETY: >= 72 bytes remain at q, so 64 are readable.
        let mut t = unsafe { swar::stopmask64(q) };
        if t == 0 {
            break;
        }
        let mut start = 0i32;
        loop {
            let b = t.trailing_zeros() as i32;
            t &= t - 1;
            let len = (b - start + 1) as usize;
            if len <= 8 {
                let lenmask = swar::low_byte_mask(len);
                // SAFETY: `start <= b < 64` and 72 bytes remain at q, so 8 remain at `q + start`.
                let w = unsafe { swar::load64(q.add(start as usize)) };
                let r = swar::compact7(w & lenmask & swar::LOW7);
                // SAFETY: slot `n` is within capacity (<= span bytes).
                unsafe { put(out, n, r, conv) };
                n += 1;
            } else {
                // 9/10-byte varint: decode and validate with the scalar reader.
                // SAFETY: `start <= b < 64`, so `q + start` is among the 72 bytes left.
                let p = unsafe { q.add(start as usize) };
                // SAFETY: `p <= end` in the span, `read_one`'s contract.
                let (raw, _) = unsafe { read_one(p, end) }?;
                // SAFETY: slot `n` is within capacity (<= span bytes).
                unsafe { put(out, n, raw, conv) };
                n += 1;
            }
            start = b + 1;
            if t == 0 {
                break;
            }
        }
        // SAFETY: `start <= 64` and 72 bytes remain at q.
        q = unsafe { q.add(start as usize) };
    }
    Ok((q, n))
}

/// Decodes mixed-width varints one at a time with [`read_one_swar`] while 8 bytes remain. Returns
/// the advanced `q` and the element count, `n` plus one per element written, or the error kind of a
/// malformed varint.
///
/// # Safety
/// As [`fixed_fill`].
#[inline(never)]
unsafe fn swar_fill<T, F: FnMut(u64) -> T>(
    mut q: *const u8,
    end: *const u8,
    mut n: usize,
    out: *mut T,
    conv: &mut F,
) -> Result<(*const u8, usize), ErrorKind> {
    while end.addr().wrapping_sub(q.addr()) >= 8 {
        // SAFETY: `q <= end` with >= 8 bytes between, `read_one_swar`'s contract.
        let (raw, next) = unsafe { read_one_swar(q, end) }?;
        q = next;
        // SAFETY: slot `n` is within capacity (<= span bytes).
        unsafe { put(out, n, raw, conv) };
        n += 1;
    }
    Ok((q, n))
}

/// Decodes a run of `W`-byte varints (`W` in 3..=8) at a fixed stride. Each element is checked
/// against the whole `W`-byte continuation pattern, and the loop stops at the first width change.
/// Returns the advanced `q` and the element count, `n` plus one per element written.
///
/// # Safety
/// `[q, end)` is a valid range in the span, and `out` has room for every index written: the count
/// stays below the reserved capacity because the element count never exceeds the span's bytes.
#[inline(never)]
unsafe fn fixed_fill<const W: usize, T, F: FnMut(u64) -> T>(
    mut q: *const u8,
    end: *const u8,
    mut n: usize,
    out: *mut T,
    conv: &mut F,
) -> (*const u8, usize) {
    let len_mask = swar::low_byte_mask(W);
    let msb_w = swar::MSB & len_mask;
    // The one accepted pattern: bytes 0..W-2 continue (MSB set), byte W-1 terminates (MSB clear).
    let one_varint = msb_w ^ (0x80u64 << (8 * (W - 1)));
    if W <= 4 {
        // Two W-byte varints (2W <= 8) fit in one load, so decode both from it.
        let msb2 = msb_w | (msb_w << (8 * W));
        let two_varints = one_varint | (one_varint << (8 * W));
        while end.addr().wrapping_sub(q.addr()) >= 8 {
            // SAFETY: >= 8 bytes remain at q.
            let w = unsafe { swar::load64(q) };
            if (w & msb2) == two_varints {
                let r0 = swar::compact7(w & len_mask & swar::LOW7);
                let r1 = swar::compact7((w >> (8 * W)) & len_mask & swar::LOW7);
                // SAFETY: n and n+1 are within capacity (<= span bytes).
                unsafe {
                    put(out, n, r0, conv);
                    put(out, n + 1, r1, conv);
                }
                n += 2;
                // SAFETY: the two varints span `2W <= 8` of the bytes left.
                q = unsafe { q.add(2 * W) };
            } else if (w & msb_w) == one_varint {
                let r = swar::compact7(w & len_mask & swar::LOW7);
                // SAFETY: n is within capacity (<= span bytes).
                unsafe { put(out, n, r, conv) };
                n += 1;
                // SAFETY: the varint spans `W <= 8` of the bytes left.
                q = unsafe { q.add(W) };
            } else {
                break;
            }
        }
    } else {
        while end.addr().wrapping_sub(q.addr()) >= 8 {
            // SAFETY: >= 8 bytes remain at q.
            let w = unsafe { swar::load64(q) };
            if (w & msb_w) != one_varint {
                break;
            }
            let r = swar::compact7(w & len_mask & swar::LOW7);
            // SAFETY: n is within capacity (<= span bytes).
            unsafe { put(out, n, r, conv) };
            n += 1;
            // SAFETY: the varint spans `W <= 8` of the bytes left.
            q = unsafe { q.add(W) };
        }
    }
    (q, n)
}

/// Decodes a run of 9- or 10-byte varints at a fixed stride. Each spans more than one word, so the
/// value is built from the low 8 bytes and the one or two bytes after them. It stops at a 10th
/// byte over 1, which overflows, and leaves the error to the scalar tail (`read_varint_full`).
///
/// # Safety
/// As [`fixed_fill`].
#[inline(never)]
unsafe fn fixed_fill_wide<const W: usize, T, F: FnMut(u64) -> T>(
    mut q: *const u8,
    end: *const u8,
    mut n: usize,
    out: *mut T,
    conv: &mut F,
) -> (*const u8, usize) {
    debug_assert!(W == 9 || W == 10);
    while end.addr().wrapping_sub(q.addr()) >= W {
        // SAFETY: >= W >= 9 bytes remain, so the 8-byte load is in range.
        let w0 = unsafe { swar::load64(q) };
        if (w0 & swar::MSB) != swar::MSB {
            break; // a byte in 0..7 terminates: narrower than W
        }
        // Bits 0..55.
        let mut value = swar::compact7(w0 & swar::LOW7);
        // SAFETY: >= 9 bytes remain, so q[8] is in range.
        let b8 = unsafe { *q.add(8) };
        if W == 9 {
            if (b8 & 0x80) != 0 {
                break; // byte 8 continues: wider than 9
            }
            value |= u64::from(b8 & 0x7F) << 56;
        } else {
            // SAFETY: >= W = 10 bytes remain, so q[9] is in range.
            let b9 = unsafe { *q.add(9) };
            if (b8 & 0x80) == 0 || (b9 & 0x80) != 0 {
                break; // not 10 bytes long
            }
            if b9 > 1 {
                break; // a 10th byte over 1 overflows; the scalar tail reports it
            }
            value |= u64::from(b8 & 0x7F) << 56;
            value |= u64::from(b9) << 63;
        }
        // SAFETY: n is within capacity (<= span bytes).
        unsafe { put(out, n, value, conv) };
        n += 1;
        // SAFETY: the varint spans the W bytes checked.
        q = unsafe { q.add(W) };
    }
    (q, n)
}

/// Decodes a whole packed-varint span into `out`, applying `conv` to each raw value. Returns the
/// element count, or the error kind of a malformed varint. Only spans of at least `KERNEL_MIN_SPAN`
/// bytes reach it.
///
/// # Safety
/// `out` must have room for at least `span.len()` elements (the element-count upper bound).
// `#[inline(never)]`: the kernel is large, and an inline copy at every packed field would grow the
// decoders. Smaller spans take `decode_scalar`, which inlines into `fill_packed_varints`.
//
// Each kernel's loop is a function of its own (the `*_fill` functions), kept out of line so that it
// holds its SWAR masks in registers. Inlined into this dispatch loop, LLVM rebuilds some of them
// with a 10-byte `movabs` on every element.
#[inline(never)]
unsafe fn decode_kernel<T, F: FnMut(u64) -> T>(
    span: &[u8],
    out: *mut T,
    conv: &mut F,
) -> Result<usize, ErrorKind> {
    let core::ops::Range { start: begin, end } = span.as_ptr_range();
    let mut q = begin;
    let mut n = 0usize;
    let avail = |q: *const u8| end.addr().wrapping_sub(q.addr());

    loop {
        let q_start = q;
        // SAFETY: `q` is in the span, with `avail(q)` bytes readable from it.
        let (kern, width) = unsafe { classify(q, avail(q)) };
        match kern {
            Kernel::Bulk1 => {
                // SAFETY: `[q, end)` is the rest of the span and `out` has a slot per span byte,
                // the fill functions' contract.
                (q, n) = unsafe { bulk1_fill(q, end, n, out, conv) };
            }
            Kernel::Bulk2 => {
                // SAFETY: as for `Bulk1`.
                (q, n) = unsafe { bulk2_fill(q, end, n, out, conv) };
            }
            Kernel::Fixed => {
                // SAFETY: `[q, end)` is the rest of the span and `out` has a slot per span byte,
                // the fill functions' contract.
                (q, n) = unsafe {
                    match width {
                        3 => fixed_fill::<3, _, _>(q, end, n, out, conv),
                        4 => fixed_fill::<4, _, _>(q, end, n, out, conv),
                        5 => fixed_fill::<5, _, _>(q, end, n, out, conv),
                        6 => fixed_fill::<6, _, _>(q, end, n, out, conv),
                        7 => fixed_fill::<7, _, _>(q, end, n, out, conv),
                        8 => fixed_fill::<8, _, _>(q, end, n, out, conv),
                        9 => fixed_fill_wide::<9, _, _>(q, end, n, out, conv),
                        _ => fixed_fill_wide::<10, _, _>(q, end, n, out, conv),
                    }
                };
            }
            Kernel::Struct => {
                // SAFETY: as for `Bulk1`.
                (q, n) = unsafe { struct_fill(q, end, n, out, conv) }?;
            }
            Kernel::Swar => {
                // SAFETY: as for `Bulk1`.
                (q, n) = unsafe { swar_fill(q, end, n, out, conv) }?;
            }
            Kernel::ByteLoop => {}
        }
        if avail(q) < 512 {
            break; // little left: the scalar tail finishes it
        }
        if q.addr().wrapping_sub(q_start.addr()) < 4096 {
            break; // the kernel made little progress (mixed data, or ByteLoop): scalar tail
        }
        // a homogeneous kernel ran a long stretch then hit a width change: re-classify remainder
    }

    // Finish the remainder after the kernel (or a ByteLoop pick) with the inline scalar loop.
    let consumed = q.addr() - begin.addr();
    // SAFETY: `out + n` has room for the remaining elements (<= span.len() total); `consumed` bytes
    // were consumed, so the remaining span is `span[consumed..]`.
    let tail = unsafe { decode_scalar(&span[consumed..], out.add(n), conv) }?;
    Ok(n + tail)
}

/// The validating scalar varint loop over a whole span: the small-span path of
/// `fill_packed_varints`, which it inlines into, and the tail of [`decode_kernel`]. Returns the
/// element count or the error kind of a malformed varint.
///
/// # Safety
/// `out` must have room for at least `span.len()` elements (the element-count upper bound).
#[inline(always)]
unsafe fn decode_scalar<T, F: FnMut(u64) -> T>(
    span: &[u8],
    out: *mut T,
    conv: &mut F,
) -> Result<usize, ErrorKind> {
    let core::ops::Range { start: mut q, end } = span.as_ptr_range();
    let mut n = 0usize;
    while q < end {
        // A 1-byte value is read here directly; `read_one`'s slice-based reader would re-check the
        // remaining length and bound the advance on every element.
        // SAFETY: `q < end`, so one byte is readable.
        let b = unsafe { *q };
        let raw = if b < 0x80 {
            // SAFETY: `q < end`, so `q + 1 <= end`.
            q = unsafe { q.add(1) };
            u64::from(b)
        } else {
            // SAFETY: `q < end` in the span, `read_one`'s contract.
            let (raw, next) = unsafe { read_one(q, end) }?;
            q = next;
            raw
        };
        // SAFETY: slot `n` is within capacity (<= span bytes, each element takes at least one).
        unsafe { put(out, n, raw, conv) };
        n += 1;
    }
    Ok(n)
}

impl<'a, T> DecodeVec<'a, T> {
    /// Decodes a whole packed-varint `span` into `self`, applying `conv` to each raw value.
    ///
    /// Reserves the span's element upper bound (each varint is at least 1 byte), fills it with the
    /// SWAR kernel (large spans) or the scalar loop (small spans), then trims the over-estimate.
    /// Generated decoders call this for every packed-varint field, so the `unsafe` stays here.
    // A plain `#[inline]`: forcing this into the generated decoders measured slower on small packed
    // arrays.
    #[inline]
    pub fn fill_packed_varints<F>(&mut self, span: &[u8], mut conv: F) -> Result<(), DecodeError>
    where
        F: FnMut(u64) -> T,
    {
        if span.is_empty() {
            return Ok(());
        }
        // Counting the varints first would size the array exactly, but that second pass over the
        // span measured slower on long arrays of multibyte varints.
        self.reserve(span.len())
            .map_err(|_| DecodeError::new(ErrorKind::ArenaExhausted))?;
        let tail = self.spare_capacity_ptr();
        // Small spans take the inline scalar loop, large ones the out-of-line kernel.
        // `reserve(span.len())` left `span.len()` free slots at `tail`, and the element count never
        // exceeds `span.len()` (each element takes at least a byte), so every write is in bounds.
        let written = if span.len() >= KERNEL_MIN_SPAN {
            // SAFETY: `tail` has room for `span.len()` elements (above).
            unsafe { decode_kernel(span, tail, &mut conv) }
        } else {
            // SAFETY: `tail` has room for `span.len()` elements (above).
            unsafe { decode_scalar(span, tail, &mut conv) }
        }
        .map_err(DecodeError::new)?;
        // SAFETY: `written` elements were initialized contiguously at `tail`.
        unsafe { self.advance_len(written) };
        self.shrink_to_fit();
        Ok(())
    }
}

#[cfg(all(test, feature = "alloc"))]
mod tests {
    use super::*;
    use crate::arena::Arena;

    // Encode `v` as a LEB128 varint into `out`.
    fn put_varint(out: &mut alloc::vec::Vec<u8>, mut v: u64) {
        loop {
            let b = (v & 0x7F) as u8;
            v >>= 7;
            if v != 0 {
                out.push(b | 0x80);
            } else {
                out.push(b);
                break;
            }
        }
    }

    fn decode_u64(span: &[u8]) -> alloc::vec::Vec<u64> {
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        v.fill_packed_varints(span, |raw| raw).unwrap();
        v.into_slice().to_vec()
    }

    fn check(values: &[u64]) {
        let mut span = alloc::vec::Vec::new();
        for &x in values {
            put_varint(&mut span, x);
        }
        assert_eq!(decode_u64(&span), values, "span len {}", span.len());
    }

    // Miri runs these tests orders of magnitude slower than native code, so under it the long runs
    // are cut to a tenth, still long enough for the kernel each test targets.
    fn runs(n: u64) -> u64 {
        if cfg!(miri) {
            n / 10
        } else {
            n
        }
    }

    #[test]
    fn empty_span() {
        assert_eq!(decode_u64(&[]), alloc::vec::Vec::<u64>::new());
    }

    #[test]
    fn small_span_uses_scalar_loop() {
        check(&[0, 1, 127, 128, 300, 16384, u64::MAX]);
    }

    #[test]
    fn homogeneous_1_byte_bulk1() {
        // More than `KERNEL_MIN_SPAN` one-byte varints: Bulk1.
        let vals: alloc::vec::Vec<u64> = (0..2000u64).map(|i| i % 128).collect();
        check(&vals);
    }

    #[test]
    fn homogeneous_2_byte_bulk2() {
        // Values 128..=16383 all encode in 2 bytes: Bulk2.
        let vals: alloc::vec::Vec<u64> = (0..runs(2000)).map(|i| 128 + (i % 16000)).collect();
        check(&vals);
    }

    #[test]
    fn homogeneous_fixed_widths_3_through_10() {
        // For each W in 3..=10, a base value whose encoding is W bytes long.
        let per_width = [
            (3usize, 1u64 << 14), // 16384: 3 bytes
            (4, 1 << 21),
            (5, 1 << 28),
            (6, 1 << 35),
            (7, 1 << 42),
            (8, 1 << 49),
            (9, 1 << 56),
            (10, 1 << 63),
        ];
        for (w, base) in per_width {
            let vals: alloc::vec::Vec<u64> = (0..runs(1500)).map(|i| base + (i & 0x3F)).collect();
            for v in [base, base + 0x3F] {
                let mut probe = alloc::vec::Vec::new();
                put_varint(&mut probe, v);
                assert_eq!(probe.len(), w);
            }
            check(&vals);
        }
    }

    #[test]
    fn narrow_mixed_struct() {
        // Mixed widths of 1 to 5 bytes: Struct.
        let vals: alloc::vec::Vec<u64> = (0..runs(3000))
            .map(|i| match i % 5 {
                0 => i % 100,           // 1 byte
                1 => 200 + (i % 10000), // 2 bytes
                2 => 1 << 20,           // 3 bytes
                3 => 1 << 24,           // 4 bytes
                _ => 1 << 30,           // 5 bytes
            })
            .collect();
        check(&vals);
    }

    // Encode `values` as one packed span, asserting the classifier sends it to the Swar kernel.
    fn swar_span(values: &[u64]) -> alloc::vec::Vec<u8> {
        let mut span = alloc::vec::Vec::new();
        for &x in values {
            put_varint(&mut span, x);
        }
        // SAFETY: the whole span is readable at its start.
        assert!(unsafe { classify(span.as_ptr(), span.len()) }.0 == Kernel::Swar);
        span
    }

    // 1-byte values with every third one 10 bytes wide.
    fn swar_prefix_values() -> alloc::vec::Vec<u64> {
        (0..100u64)
            .map(|i| if i % 3 == 0 { u64::MAX } else { i })
            .collect()
    }

    // The Swar span of `swar_prefix_values`.
    fn swar_prefix() -> alloc::vec::Vec<u8> {
        swar_span(&swar_prefix_values())
    }

    #[test]
    fn wide_mixed_swar() {
        // Wide values mixed in (some over 5 bytes): Swar. The classifier reads only the first
        // 64-byte window, so the mix has to start at the front.
        let vals: alloc::vec::Vec<u64> = (0..runs(3000))
            .map(|i| if i % 7 == 0 { u64::MAX - i } else { i % 50 })
            .collect();
        swar_span(&vals);
        check(&vals);
    }

    #[test]
    fn wide_mixed_swar_every_width() {
        // Widths 1..=10 in turn: the Swar kernel's word read decodes every 2..=8-byte width, and
        // the 9- and 10-byte ones fall back to the validating reader.
        let vals: alloc::vec::Vec<u64> = (0..runs(3000))
            .map(|i| match i % 10 {
                9 => u64::MAX - i,
                w => (1u64 << (7 * w)) + i % 7, // w + 1 bytes
            })
            .collect();
        let span = swar_span(&vals);
        assert_eq!(decode_u64(&span), vals);
    }

    // The error kind `fill_packed_varints` reports for `span`.
    fn decode_err(span: &[u8]) -> ErrorKind {
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        v.fill_packed_varints(span, |raw| raw).unwrap_err().kind()
    }

    #[test]
    fn swar_overflow_fails() {
        // A 10-byte varint whose last byte is > 1 overflows. At least 8 bytes remain at it, so the
        // Swar loop's fallback reads it.
        let mut span = swar_prefix();
        span.resize(span.len() + 9, 0x80);
        span.push(0x02);
        assert_eq!(decode_err(&span), ErrorKind::VarintOverflow);
    }

    #[test]
    fn swar_truncation_fails() {
        // A varint cut off at the end of the span: with 9 bytes left the Swar loop's fallback reads
        // it, with 7 the scalar tail does.
        for left in [9usize, 7] {
            let mut span = swar_prefix();
            span.resize(span.len() + left, 0x80);
            assert_eq!(decode_err(&span), ErrorKind::Truncated);
        }
    }

    #[test]
    fn scalar_loop_fails_on_a_bad_varint_after_one_byte_values() {
        // A small span (the scalar loop) whose bad varint follows 1-byte values.
        assert_eq!(decode_err(&[1, 2, 0x80]), ErrorKind::Truncated);
        let mut span = alloc::vec![5, 0x7f];
        span.resize(span.len() + 9, 0xff);
        span.push(0x02);
        assert_eq!(decode_err(&span), ErrorKind::VarintOverflow);
    }

    #[test]
    fn swar_non_canonical_padding() {
        // Zero-padded encodings (1 as 0x81 0x80 0x80 0x00, 300 as 0xac 0x82 0x00) decode to their
        // values.
        let mut span = swar_prefix();
        let mut expected = swar_prefix_values();
        for _ in 0..50 {
            span.extend_from_slice(&[0x81, 0x80, 0x80, 0x00, 0xac, 0x82, 0x00, 0x07]);
            expected.extend([1, 300, 7]);
        }
        assert_eq!(decode_u64(&span), expected);
    }

    #[test]
    fn re_classify_across_regime_change() {
        // A long run of one width (which picks a kernel), then other widths, long enough to
        // re-classify: the kernel covers at least 4096 bytes, and at least 512 remain. So the first
        // run keeps its length under Miri.
        let mut vals: alloc::vec::Vec<u64> = (0..6000u64).map(|_| 1).collect(); // 1-byte run
        vals.extend((0..runs(3000)).map(|i| 128 + (i % 16000))); // 2-byte run
        vals.extend((0..runs(3000)).map(|i| if i % 7 == 0 { u64::MAX } else { i % 50 }));
        check(&vals);
    }

    #[test]
    fn conv_is_applied_per_element() {
        let arena = Arena::new();
        let mut v = DecodeVec::<i32>::new(&arena);
        let mut span = alloc::vec::Vec::new();
        for i in 0..1000u64 {
            put_varint(&mut span, i);
        }
        v.fill_packed_varints(&span, |raw| raw as i32).unwrap();
        let got = v.into_slice();
        assert_eq!(got.len(), 1000);
        for (i, &x) in got.iter().enumerate() {
            assert_eq!(x, i as i32);
        }
    }

    #[test]
    fn truncated_varint_errors_without_panic() {
        // A valid large run, then a dangling continuation byte at the end.
        let mut span = alloc::vec::Vec::new();
        for _ in 0..500 {
            put_varint(&mut span, 300); // 2-byte each
        }
        span.push(0x80); // continuation with no terminator
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        let err = v.fill_packed_varints(&span, |raw| raw).unwrap_err();
        assert_eq!(err.kind(), ErrorKind::Truncated);
    }

    #[test]
    fn spans_around_the_kernel_min_span_boundary() {
        // 1-byte varints, so the element count is the span's length in bytes: 255 (the scalar
        // loop), 256 (the smallest span the kernels take) and 257.
        for n in [255usize, 256, 257] {
            let vals: alloc::vec::Vec<u64> = (0..n as u64).map(|i| i % 128).collect();
            check(&vals);
        }
    }

    #[test]
    fn ten_byte_overflow_bails_to_tail_and_reports_overflow() {
        // A run of 10-byte varints (a value with bit 63 set takes 10 bytes) picks the Fixed(10)
        // kernel. Then a 10-byte varint whose 10th byte is over 1 sets bits above 63:
        // `fixed_fill_wide::<10>` must leave it to the validating tail, which reports
        // VarintOverflow, never a wrong value or a panic.
        let mut span = alloc::vec::Vec::new();
        for _ in 0..40 {
            put_varint(&mut span, 1u64 << 63); // 10 bytes each, 400 in all: Fixed(10)
        }
        span.resize(span.len() + 9, 0x80); // nine continuation bytes
        span.push(0x02); // a 10th byte over 1: overflow
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        let err = v.fill_packed_varints(&span, |raw| raw).unwrap_err();
        assert_eq!(err.kind(), ErrorKind::VarintOverflow);
    }

    #[test]
    fn two_segments_reserve_into_nonempty() {
        // A packed field can arrive in two wire segments: the second fill appends into a DecodeVec
        // that already holds elements (reserve-into-nonempty, then relocate-on-grow).
        let arena = Arena::new();
        let mut v = DecodeVec::<u64>::new(&arena);
        let seg1: alloc::vec::Vec<u64> = (0..300u64).map(|i| 128 + (i % 16000)).collect(); // 2-byte
        let seg2: alloc::vec::Vec<u64> = (0..400u64).map(|i| i % 64).collect(); // 1-byte
        let mut b1 = alloc::vec::Vec::new();
        for &x in &seg1 {
            put_varint(&mut b1, x);
        }
        let mut b2 = alloc::vec::Vec::new();
        for &x in &seg2 {
            put_varint(&mut b2, x);
        }
        v.fill_packed_varints(&b1, |raw| raw).unwrap();
        v.fill_packed_varints(&b2, |raw| raw).unwrap();
        let got = v.into_slice();
        let mut expected = seg1.clone();
        expected.extend(seg2);
        assert_eq!(got, &expected[..]);
    }
}
