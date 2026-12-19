// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The OSM PBF scenarios: a real OpenStreetMap extract (a pinned Geofabrik snapshot,
// tests/fetch_osm_dataset.py) decoded against libosmium, the de facto standard C++ OSM library,
// compiled from the corpus pin. There are two scenarios because every blob must be inflated with
// zlib before any protobuf work starts:
//
//   osm_blocks: every PrimitiveBlock inflated once, untimed; the arms decode and walk the
//     payloads, which isolates the protobuf layer (protoc, arena-warm, arena-cold, streamgen).
//     protoc and arena-warm get the same reuse: protoc keeps one message across blocks (its usual
//     repeated-parse idiom, and its fastest) and arena-warm resets one arena. arena-cold builds a
//     new arena per block. libosmium can't take part, since its public API starts at the blob
//     framing.
//   osm_file: the raw file bytes in memory; the arms do everything (framing, blob decode,
//     inflate, block decode, walk): arena-warm, streamgen and libosmium.
//
// Like the compute and messages arms, this lives in its own translation unit, for the reason
// bench_baselines.hpp gives.
//
// Checksum convention: the same work in every arm, checked before anything is timed. Per entity:
// a type-weighted id; the coordinates by osmium's formula ((raw*granularity+offset)/100 as
// int32); metadata when present (version, timestamp in seconds via (raw*date_granularity)/1000,
// changeset, uid, first byte of the username); the first byte of every tag key and tag value
// (which forces the string-table lookup without measuring strlen); each way ref and relation
// member id (both delta-decoded to absolute values), the first byte of each member role, and the
// member type. All sums wrap in uint64. The streaming arm consumes the DenseInfo and Info columns
// and all key, value, role and type index arrays through handlers rather than skipping them, so
// no arm skips work the others do. Its two passes per block (string table first) are timed as
// part of the arm.
//
// Where the arms' work still differs:
//   - libosmium always builds full OSM objects: entities are built in its buffers, usernames
//     copied in, before a handler sees them. The arena arm is the comparison that also builds a
//     decoded message.
//   - Both rapidproto osm_file arms decode the small per-blob envelope (BlobHeader and Blob for
//     each of 247 blobs, 494 messages) through one shared arena-decoder helper, at equal and
//     negligible cost. Both also decode and discard the OSMHeader block, which libosmium reads
//     internally.
//   - The convention replicates osmium's conversions only as far as the pinned dataset uses
//     them. A history or anonymous-edit dataset (uid < 0, visible flags, which osmium clamps or
//     handles specially) and files with plain non-dense Nodes or uncompressed blobs aren't
//     covered by the cross-check on this dataset; such a file would fail the check rather than
//     be mismeasured.
//
// Threads: the harness pins the whole process to one core, and run_arm() forces that pin before
// libosmium's lazy worker pool starts (the pool inherits the affinity of the thread that first
// touches it), so every arm gets one core's worth of CPU whatever the scenario filter. The
// numbers are single-core throughput. The libosmium arm is marked `threaded`, so the harness
// compares the osm_file scenario on wall time (the cycle counters see only the calling thread)
// and leaves out the arm's cyc/B and ins/B.

namespace rposm {

// Cross-validate every arm's checksum on the dataset, then measure the two scenarios. Returns
// the harness's per-arm mismatch count (0 = clean), or -1 when the startup cross-check fails (a
// decoder rejects a block or the checksums disagree). An unreadable dataset skips both scenarios
// with a note and returns 0. Compiled only under RAPIDPROTO_BENCH_OSM; the caller guards the
// call the same way.
int run_arm();

// The bench's dump mode: write the two scenarios' inputs under <dir>/external/, each with its
// checksum as <stem>.sum: the raw file as osm_file.bin, and the inflated PrimitiveBlock payloads
// as the pool osm_blocks.pool (the bench_payloads.hpp pool format; osm_blocks decodes the whole
// pool per call). An unreadable dataset is skipped with a note; false (after a message) on a
// write failure or a block that doesn't decode.
bool dump(const char* dir);

}  // namespace rposm
