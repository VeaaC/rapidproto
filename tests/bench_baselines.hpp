// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The third-party baseline arms of the arena benchmark, declared here and defined in their own
// translation units.
//
// GCC's inline-growth budget belongs to a whole translation unit, so code that shares one with the
// RapidProto decoders compiles differently whenever they change size. A baseline beside them would
// move with the code under test, and in an A/B across two builds the control would move as far as
// the signal. In its own object a baseline is unaffected by the RapidProto arms, so a delta it
// shows across two builds is placement or link noise (docs/benchmark-method.md#code-placement). The
// same rule gives the compute, Google-payload and OSM arms files of their own.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "rapidproto/runtime.hpp"

namespace rpbaseline {

// Peak memory of a protoc parse, for the like-with-like comparison against the arena's
// bytes_used / bytes_reserved: the Arena's own figures plus the heap buffers of the message's long
// strings, which the Arena doesn't count.
struct ProtocMemory {
    std::size_t used;
    std::size_t held;
};

// Each entry point parses and checksums in its own translation unit; exporting only the checksum
// would leave the parse, the measured work, in the caller's. Each checksum is computed as the
// matching RapidProto arm computes it, so a mismatch is a correctness failure.
std::uint64_t protoc_dataset(const std::string& buf);
std::uint64_t protoc_big_set(const std::string& buf);
std::uint64_t protoc_wide(const std::string& buf);
std::uint64_t protoc_record(const std::string& buf);
std::uint64_t protoc_record_sparse(const std::string& buf);
std::uint64_t protoc_big(const std::string& buf);
std::uint64_t protoc_big_zz(const std::string& buf);
std::uint64_t protoc_big_kinds(const std::string& buf);
// The same parses into one long-lived protoc Arena per message type, Reset() before each parse.
std::uint64_t protoc_dataset_warm(const std::string& buf);
std::uint64_t protoc_big_set_warm(const std::string& buf);
std::uint64_t protoc_wide_warm(const std::string& buf);
std::uint64_t protoc_record_warm(const std::string& buf);
ProtocMemory protoc_dataset_memory(const std::string& buf);
#if __has_include(<protozero/pbf_reader.hpp>)
#define RAPIDPROTO_HAVE_PROTOZERO 1
std::uint64_t protozero_dataset(::rapidproto::ByteView buf);
std::uint64_t protozero_big(::rapidproto::ByteView buf);
std::uint64_t protozero_big_zz(::rapidproto::ByteView buf);
std::uint64_t protozero_big_kinds(::rapidproto::ByteView buf);
#endif

}  // namespace rpbaseline
