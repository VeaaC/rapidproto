// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The google_message1 and google_message2 scenarios: protobuf's own published cross-language
// benchmark payloads, anonymized production message shapes, so a number measured here can be
// checked against figures others already know. Both come from the pinned protobuf-benchmarks
// corpus source (tests/fetch_corpus.py); without it the scenarios are skipped with a note.
//
// The wire is the dataset file's `payload[0]` (a BenchmarkDataset wrapper: field 3, repeated
// bytes; each file carries one payload), unwrapped by hand in bench_arm_messages.cpp, since the
// wrapper schema isn't worth a generated decoder.
//
// Checksum convention: present fields only, every field of the schema walked. Some proto2
// defaults are non-zero (field129's default is a 21-character string), and the streaming walk is
// wire-driven, so it never sees an absent field's default; reading defaults would make the arms
// disagree. upb follows the rule twice, in a generic reflection walk (validation only) and in the
// hand-written accessor walks its timed arms run, and startup pins every walk to one checksum
// before anything is measured.
//
// google_message1 is 228 bytes, decoded repeatedly as the official suite uses it;
// google_message2 is about 84.5 KB, 98% of it one repeated group.

// Declaration only: the generated headers this arm decodes with live in its own translation unit
// (bench_arm_messages.cpp), for the placement reason in bench_baselines.hpp, and because a
// translation unit can include only one generated directory's runtime copy.

namespace rpmessages {

// Cross-validate every decoder's checksum on both payloads, then measure the two scenarios.
// Returns the harness's per-arm mismatch count (0 = clean), or -1 when the startup cross-check
// fails. An unreadable dataset skips both scenarios with a note and returns 0. Compiled only
// under RAPIDPROTO_BENCH_MESSAGES; the caller guards the call the same way.
int run_arm();

// The bench's dump mode: write both scenarios' wire bytes (payload[0], unwrapped) and their
// checksums to <dir>/external/google_message{1,2}.{bin,sum}. An unreadable dataset is skipped
// with a note; false (after a message) on a write failure.
bool dump(const char* dir);

}  // namespace rpmessages
