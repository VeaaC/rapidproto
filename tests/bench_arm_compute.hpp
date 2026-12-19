// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The large real-world schema arm (googleapis compute.proto `Instance`), in its own translation
// unit; bench_baselines.hpp says why measured code gets a file of its own.
#pragma once

namespace rpcompute {

// Decodes the build-generated payload and reports the arm. Returns false when the payload decodes
// to a zero checksum or the cold and warm arms disagree; a missing or unreadable payload aborts.
// No test decodes compute.proto, so these are the C++ decoder's only checks on it.
bool run_arm();

// The bench's dump mode: write the payload and its checksum to
// <dir>/external/compute_instance.{bin,sum}. False (after a message) on a write failure; a
// missing payload aborts, as in run_arm().
bool dump(const char* dir);

}  // namespace rpcompute
