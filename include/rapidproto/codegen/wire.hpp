// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// Wire-format facts the C++ generators share: how to read each scalar, which wire types can be
// packed, and the file names of the headers a generated header includes. Each generator picks a
// non-scalar field's wire type itself. The conversion strings name ::rapidproto helpers defined in
// runtime.hpp, which arena_runtime.hpp includes.
//
// rust/rapidproto-build/cpp/ has a copy of this file (see emit.hpp).

#include <string>
#include <string_view>
#include <unordered_map>

namespace rapidproto::codegen {

// Wire facts for a scalar proto type: its wire type, and the conversion that wraps the raw read.
struct ScalarWire {
    std::string_view
        wire;  // WireType enumerator; the reader is derived from it (each generator emits
               // the matching rapidproto::wire::read_* call)
    std::string_view pre;   // conversion prefix wrapping the raw read
    std::string_view post;  // conversion suffix
    // For the varint types: the rapidproto::wire:: conversion functor the arena decoder's
    // packed-varint kernel is templated on, so decode_packed_varints instantiates once per type,
    // not per field (see runtime.hpp). Empty for the other types, whose packed paths skip it.
    std::string_view packed_conv;
};

// The wire/conversion facts for a scalar proto type, or nullptr if `type` is not a scalar keyword.
inline const ScalarWire* find_scalar_wire(std::string_view type) {
    static const std::unordered_map<std::string_view, ScalarWire> kTable = {
        {"int32",
         {"Varint", "::rapidproto::varint_to_int32(", ")", "::rapidproto::wire::conv_int32"}},
        {"int64",
         {"Varint", "::rapidproto::varint_to_int64(", ")", "::rapidproto::wire::conv_int64"}},
        {"uint32",
         {"Varint", "static_cast<std::uint32_t>(", ")", "::rapidproto::wire::conv_uint32"}},
        {"uint64", {"Varint", "", "", "::rapidproto::wire::conv_uint64"}},
        {"sint32",
         {"Varint", "::rapidproto::zigzag_decode_32(static_cast<std::uint32_t>(", "))",
          "::rapidproto::wire::conv_sint32"}},
        {"sint64",
         {"Varint", "::rapidproto::zigzag_decode_64(", ")", "::rapidproto::wire::conv_sint64"}},
        {"bool", {"Varint", "::rapidproto::varint_to_bool(", ")", "::rapidproto::wire::conv_bool"}},
        {"fixed32", {"I32", "", "", ""}},
        {"sfixed32", {"I32", "static_cast<std::int32_t>(", ")", ""}},
        {"float", {"I32", "::rapidproto::bit_cast_float(", ")", ""}},
        {"fixed64", {"I64", "", "", ""}},
        {"sfixed64", {"I64", "static_cast<std::int64_t>(", ")", ""}},
        {"double", {"I64", "::rapidproto::bit_cast_double(", ")", ""}},
        {"string", {"Len", "", "", ""}},
        {"bytes", {"Len", "", "", ""}},
    };
    const auto it = kTable.find(type);
    return it != kTable.end() ? &it->second : nullptr;
}

// The C++ type of a numeric or bool proto scalar (int32 -> std::int32_t, fixed64 -> std::uint64_t,
// ...), or "" for anything else. string and bytes are left out because their C++ type differs per
// generator (streamgen's `std::string_view`, the arena's `ArenaString`).
inline std::string_view cpp_numeric_type(std::string_view type) {
    static const std::unordered_map<std::string_view, std::string_view> kTable = {
        {"int32", "std::int32_t"},
        {"sint32", "std::int32_t"},
        {"sfixed32", "std::int32_t"},
        {"uint32", "std::uint32_t"},
        {"fixed32", "std::uint32_t"},
        {"int64", "std::int64_t"},
        {"sint64", "std::int64_t"},
        {"sfixed64", "std::int64_t"},
        {"uint64", "std::uint64_t"},
        {"fixed64", "std::uint64_t"},
        {"float", "float"},
        {"double", "double"},
        {"bool", "bool"},
    };
    const auto it = kTable.find(type);
    return it != kTable.end() ? it->second : std::string_view{};
}

// Whether a repeated element of this wire type may also arrive packed in one Len payload: the
// numeric scalars and enums, everything but length-delimited types and groups.
inline bool is_packable_wire(std::string_view wire) {
    return wire != "Len" && wire != "SGroup";
}

// The rapidproto::wire:: reader and the raw local type for the three numeric wire types. Callers
// handle Len and groups themselves; anything other than I32 and I64 gets the varint reader.
struct WireRead {
    std::string_view reader;    // ::rapidproto::wire::<reader>
    std::string_view raw_type;  // the local integer the reader fills
};
inline WireRead wire_read(std::string_view wire) {
    if (wire == "I32") {
        return {"read_fixed32", "std::uint32_t"};
    }
    if (wire == "I64") {
        return {"read_fixed64", "std::uint64_t"};
    }
    return {"read_varint", "std::uint64_t"};  // Varint
}

// The generated header file name for an imported .proto path: strip the ".proto" suffix and append
// the generator's own extension (e.g. ".rp.stream.hpp" / ".rp.hpp").
inline std::string import_header(std::string_view path, std::string_view extension) {
    constexpr std::string_view kProto = ".proto";
    if (path.size() >= kProto.size() && path.substr(path.size() - kProto.size()) == kProto) {
        path.remove_suffix(kProto.size());
    }
    return std::string(path) + std::string(extension);
}

// The include for a header generated beside the current one: `filename`'s last path component,
// with ".proto" swapped for `extension`. A schema's decoders, common header and dumper are written
// into one directory (cli::header_path gives them one stem), so a quote-include by basename
// resolves with no -I, even under a subdirectory such as google/protobuf/. `filename` is the
// file's import path, possibly with directories or absolute.
inline std::string sibling_include(std::string_view filename, std::string_view extension) {
    const auto slash = filename.find_last_of('/');
    if (slash != std::string_view::npos) {
        filename.remove_prefix(slash + 1);
    }
    return import_header(filename, extension);
}
inline std::string common_sibling_include(std::string_view filename) {
    return sibling_include(filename, ".rp.common.hpp");
}

}  // namespace rapidproto::codegen
