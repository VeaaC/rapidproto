//! File reading, blob framing and zlib inflate -- the generic .osm.pbf container handling that gets to
//! the protobuf bytes, none of it RapidProto-specific (`main` does the decode). Each function's error
//! is the message `main` prints.
//!
//! A .osm.pbf is a sequence of `[4-byte big-endian length][BlobHeader][Blob]`: the BlobHeader names the
//! blob's type and size, the Blob wraps the payload raw or zlib-deflated.

use std::io::Read;
use std::time::Instant;

use flate2::read::ZlibDecoder;

// The spec keeps a BlobHeader under 64 KiB and a Blob's uncompressed payload under 32 MiB ("should"
// for writers, so the inflate cap allows 2x headroom). These bounds cap every allocation made from
// untrusted input.
pub const MAX_BLOB_HEADER: u32 = 64 * 1024;
pub const MAX_BLOB: i64 = 32 * 1024 * 1024;
pub const MAX_RAW_SIZE: i64 = 2 * MAX_BLOB;

/// One framing step: the BlobHeader bytes at `*offset`, advancing past them. `Ok(None)` at the end of
/// the file.
pub fn next_frame<'a>(file: &'a [u8], offset: &mut usize) -> Result<Option<&'a [u8]>, String> {
    if *offset == file.len() {
        return Ok(None);
    }
    if file.len() - *offset < 4 {
        return Err(format!("truncated frame length at offset {offset}"));
    }
    let b = |i: usize| file[*offset + i] as u32;
    let header_len = (b(0) << 24) | (b(1) << 16) | (b(2) << 8) | b(3);
    if header_len >= MAX_BLOB_HEADER || (file.len() - *offset - 4) < header_len as usize {
        return Err(format!(
            "bad BlobHeader length {header_len} at offset {offset}"
        ));
    }
    *offset += 4;
    let header = &file[*offset..*offset + header_len as usize];
    *offset += header_len as usize;
    Ok(Some(header))
}

/// The Blob bytes after a frame's header, sized by the BlobHeader's `datasize` field.
pub fn take_blob<'a>(
    file: &'a [u8],
    offset: &mut usize,
    datasize: i32,
) -> Result<&'a [u8], String> {
    if datasize < 0 || datasize as i64 > MAX_BLOB || (file.len() - *offset) < datasize as usize {
        return Err(format!("bad Blob datasize {datasize} at offset {offset}"));
    }
    let blob = &file[*offset..*offset + datasize as usize];
    *offset += datasize as usize;
    Ok(blob)
}

/// Resolve a Blob's payload once `main` has extracted the oneof members: raw bytes pass through, zlib
/// inflates into the caller's reused buffer (sized to `raw_size`). The returned slice borrows `raw` or
/// `inflated`.
pub fn blob_payload<'a>(
    raw: &'a [u8],
    deflated: &[u8],
    raw_size: i64,
    inflated: &'a mut Vec<u8>,
) -> Result<&'a [u8], String> {
    if deflated.is_empty() {
        return Ok(raw);
    }
    if raw_size <= 0 || raw_size > MAX_RAW_SIZE {
        return Err(format!("bad raw_size {raw_size}"));
    }
    inflated.clear();
    inflated.reserve(raw_size as usize);
    // The blob's zlib stream must inflate to EXACTLY `raw_size` bytes. Cap the reader at `raw_size + 1`
    // so a hostile stream stays bounded AND an oversized one reads one byte too many -- then the exact
    // length check below rejects both too-short and too-long.
    let mut dec = ZlibDecoder::new(deflated).take(raw_size as u64 + 1);
    match dec.read_to_end(inflated) {
        Ok(got) if got as i64 == raw_size => Ok(inflated),
        Ok(got) if got as i64 > raw_size => {
            Err(format!("zlib data doesn't end at raw_size {raw_size}"))
        }
        Ok(got) => Err(format!(
            "zlib data inflates to {got} bytes, not raw_size {raw_size}"
        )),
        Err(e) => Err(format!("zlib inflate failed ({e})")),
    }
}

/// Read a whole file into memory (the whole payload is mapped at once -- the planet file is large but
/// this keeps the example simple and the framing a plain slice walk).
pub fn read_file(path: &str) -> Result<Vec<u8>, String> {
    std::fs::read(path).map_err(|e| format!("cannot read '{path}': {e}"))
}

/// Wall-clock timing for the stderr report.
pub struct Stopwatch {
    t0: Instant,
}

impl Stopwatch {
    pub fn new() -> Self {
        Self { t0: Instant::now() }
    }

    /// Seconds since the last `take` (or construction), and reset.
    pub fn take(&mut self) -> f64 {
        let now = Instant::now();
        let s = now.duration_since(self.t0).as_secs_f64();
        self.t0 = now;
        s
    }
}
