//! `osmstat` -- decode an OpenStreetMap .osm.pbf file with RapidProto and print statistics (counts,
//! tags, bounding box, top tag keys). A worked example of decoding bulky protobuf efficiently; the
//! README walks through what it shows.
//!
//! The same workload runs through BOTH decode models: the default arena model ([`walk_arena`], materialize a
//! block then read borrowed views) and, with `--stream`, the streaming visitor model ([`walk_stream`],
//! materialize nothing, one callback per field). Both print byte-identical statistics.
//!
//! Each data Blob in the file holds an independent `PrimitiveBlock`, so blocks decode in parallel by
//! default (stats merged order-independently); `--sequential` runs the same work on one thread. Framing
//! and zlib inflate (not RapidProto-specific) are in [`pbf_input`]; [`process_block`] decodes and walks
//! one block in the selected model.

mod osm;
mod pbf_input;
mod stats;
mod walk_arena;
mod walk_stream;

use std::io;
use std::path::PathBuf;
use std::process::ExitCode;

use rapidproto::Arena;
use rayon::prelude::*;

use osm::arena::{blob::Data, Blob, BlobHeader, HeaderBlock, PrimitiveBlock};
use pbf_input::{inflate, next_frame, read_file, take_blob, Stopwatch};
use stats::{feature_supported, mib_per_s, Stats};
use walk_arena::walk_block;

const USAGE: &str = "usage: osmstat [--stream] [--sequential] <file.osm.pbf>";

// Decode a Blob's payload: extract the oneof (raw bytes or zlib), then resolve to a byte slice. The
// returned slice borrows `blob_bytes` (raw) or `inflated` (zlib), so those and `blob_arena` must
// outlive it. `blob_offset` is where the Blob starts in the file, for the error messages.
fn blob_to_payload<'a>(
    blob_offset: usize,
    blob_bytes: &'a [u8],
    blob_arena: &'a Arena<'a>,
    inflated: &'a mut Vec<u8>,
) -> Result<&'a [u8], String> {
    let blob = Blob::decode(blob_bytes, blob_arena)
        .map_err(|e| format!("bad Blob at offset {blob_offset} ({e})"))?;
    let scheme = match blob.data() {
        Some(Data::Raw(v)) => return Ok(v.as_slice()),
        Some(Data::ZlibData(v)) => {
            return inflate(v, blob.raw_size().unwrap_or(0) as i64, inflated)
        }
        Some(Data::LzmaData(_)) => "lzma",
        Some(Data::ObsoleteBzip2Data(_)) => "bzip2",
        Some(Data::Lz4Data(_)) => "lz4",
        Some(Data::ZstdData(_)) => "zstd",
        None => return Err("Blob carries no data".into()),
    };
    Err(format!("unsupported blob compression '{scheme}'"))
}

// Decode one OSMData Blob (wire bytes) and walk its PrimitiveBlock into a per-block `Stats`, in the
// selected model. Self-contained (own arenas + inflate buffer), so it runs on any thread. The Blob
// container itself is decoded with the arena model either way -- `stream` selects the model for the
// PrimitiveBlock, where all the data is.
fn process_block(blob_offset: usize, blob_bytes: &[u8], stream: bool) -> Result<Stats, String> {
    let blob_arena = Arena::new();
    let mut inflated = Vec::new();
    let payload = blob_to_payload(blob_offset, blob_bytes, &blob_arena, &mut inflated)?;
    let walked = if stream {
        walk_stream::walk_block_stream(payload)
    } else {
        let arena = Arena::new();
        PrimitiveBlock::decode(payload, &arena).map(walk_block)
    };
    let mut s = walked
        .map_err(|e| format!("bad PrimitiveBlock in the Blob at offset {blob_offset} ({e})"))?;
    s.payload_bytes = payload.len() as u64;
    Ok(s)
}

// An OSMHeader block: decode it (in the selected model) and refuse any required feature we do not
// implement.
fn check_header(blob_offset: usize, blob_bytes: &[u8], stream: bool) -> Result<(), String> {
    let blob_arena = Arena::new();
    let mut inflated = Vec::new();
    let payload = blob_to_payload(blob_offset, blob_bytes, &blob_arena, &mut inflated)?;
    let bad_header = |e| format!("bad OSMHeader block in the Blob at offset {blob_offset} ({e})");
    let unsupported = if stream {
        walk_stream::unsupported_feature_stream(payload).map_err(bad_header)?
    } else {
        let arena = Arena::new();
        let hb = HeaderBlock::decode(payload, &arena).map_err(bad_header)?;
        hb.required_features()
            .iter()
            .map(|f| f.to_str_lossy())
            .find(|name| !feature_supported(name))
            .map(|name| name.into_owned())
    };
    match unsupported {
        Some(name) => Err(format!("file requires unsupported feature '{name}'")),
        None => Ok(()),
    }
}

struct Args {
    path: PathBuf,
    sequential: bool,
    stream: bool,
}

// `None` for anything but one file and the two flags, such as `--help`: `main` prints the usage line.
// `args_os`, since a file name needn't be UTF-8.
fn parse_args() -> Option<Args> {
    let mut path = None;
    let mut sequential = false;
    let mut stream = false;
    for arg in std::env::args_os().skip(1) {
        match arg.to_str() {
            Some("--sequential") => sequential = true,
            Some("--stream") => stream = true,
            _ if arg.as_encoded_bytes().starts_with(b"-") => return None,
            _ if path.is_some() => return None,
            _ => path = Some(PathBuf::from(arg)),
        }
    }
    Some(Args {
        path: path?,
        sequential,
        stream,
    })
}

fn run(args: &Args) -> Result<(), String> {
    let mut clock = Stopwatch::new();
    let file = read_file(&args.path)?;
    let t_read = clock.take();

    // Framing pass: decode each BlobHeader, feature-check the OSMHeader, collect the OSMData blob
    // slices (they borrow `file`) with where each starts. Unknown blob types are reserved for future
    // use, so they're skipped.
    let mut offset = 0;
    let mut data_blobs: Vec<(usize, &[u8])> = Vec::new();
    let mut header_seen = false;
    while let Some(hbytes) = next_frame(&file, &mut offset)? {
        // Where the BlobHeader and the Blob start in the file, for the error messages.
        let header_offset = offset - hbytes.len();
        let blob_offset = offset;
        let frame_arena = Arena::new();
        let bh = BlobHeader::decode(hbytes, &frame_arena)
            .map_err(|e| format!("bad BlobHeader at offset {header_offset} ({e})"))?;
        let is_header = bh.r#type() == "OSMHeader";
        let is_data = bh.r#type() == "OSMData";
        let blob = take_blob(&file, &mut offset, bh.datasize())?;
        if is_header {
            check_header(blob_offset, blob, args.stream)?;
            header_seen = true;
        } else if is_data {
            data_blobs.push((blob_offset, blob));
        }
    }
    if !header_seen {
        return Err("no OSMHeader block; is this an .osm.pbf file?".into());
    }
    let t_frame = clock.take();

    // Decode + walk every data block. The blocks are independent, so parallel is the default: each
    // rayon task owns its arenas; `fold` accumulates within a worker and `reduce` merges the workers
    // in file order, keeping the first error, so a bad file names the same block as a sequential
    // run. Sequential is the same `process_block` folded on one thread.
    clock.take();
    let stream = args.stream;
    let stats: Stats = if args.sequential {
        data_blobs
            .iter()
            .try_fold(Stats::default(), |mut acc, &(at, b)| {
                acc.merge(process_block(at, b, stream)?);
                Ok::<_, String>(acc)
            })?
    } else {
        data_blobs
            .par_iter()
            .fold(
                || Ok(Stats::default()),
                |acc: Result<Stats, String>, &(at, b)| {
                    let mut acc = acc?;
                    acc.merge(process_block(at, b, stream)?);
                    Ok(acc)
                },
            )
            .reduce(
                || Ok(Stats::default()),
                |a, b| {
                    let mut a = a?;
                    a.merge(b?);
                    Ok(a)
                },
            )?
    };
    let t_process = clock.take();

    let out = io::stdout();
    stats
        .print(&mut out.lock())
        .map_err(|e| format!("write stats: {e}"))?;

    let mode = if args.sequential {
        "sequential, 1 thread".to_owned()
    } else {
        format!("parallel, {} threads", rayon::current_num_threads())
    };
    let model = if args.stream { "stream" } else { "arena" };
    eprintln!("model            {model} ({mode})");
    eprintln!(
        "read             {t_read:.3}s ({:.1} MiB/s, {} bytes)",
        mib_per_s(file.len() as u64, t_read),
        file.len()
    );
    eprintln!("frame            {t_frame:.3}s");
    eprintln!(
        "process          {t_process:.3}s ({:.1} MiB/s of payload, {} payload bytes)",
        mib_per_s(stats.payload_bytes, t_process),
        stats.payload_bytes
    );
    Ok(())
}

fn main() -> ExitCode {
    let Some(args) = parse_args() else {
        eprintln!("{USAGE}");
        return ExitCode::from(2);
    };
    match run(&args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("osmstat: {msg}");
            ExitCode::from(1)
        }
    }
}
