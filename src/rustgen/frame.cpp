// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The Rust generator's request frame (see rapidproto/rustgen/frame.hpp): decode it, resolve and
// analyze the schema it carries, and run the shared generation tail.

#include "rapidproto/rustgen/frame.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "rapidproto/arenagen/modes.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/rustgen/generator.hpp"  // RustOptions
#include "rapidproto/rustgen/names.hpp"      // is_raw_ineligible
#include "rapidproto/rustgen/pipeline.hpp"
#include "rapidproto/source.hpp"

namespace rapidproto::rustgen {
namespace {

constexpr unsigned kBitsPerByte = 8;
constexpr std::uint32_t kByteMask = 0xFFU;
constexpr std::size_t kU32Bytes = 4;  // width of a little-endian u32 (and of each length prefix)

// A forward cursor over the frame. Every read is bounds-checked against the end, so a truncated or
// hostile frame fails cleanly rather than reading out of bounds. The first failure sticks: later
// reads return empty values without advancing, and the caller checks ok() before using anything.
// Holds a view of the input (which outlives it) and reads by index, so there is no raw pointer
// arithmetic.
class FrameReader {
public:
    explicit FrameReader(std::string_view data) : m_data(data) {}

    void expect_magic() {
        static constexpr std::string_view kMagic = "RPWF6\n";
        // substr clamps to what is present, so a short input simply compares unequal -- no throw.
        if (m_data.substr(m_pos, kMagic.size()) != kMagic) {
            fail("input is not a RPWF6 frame");
            return;
        }
        m_pos += kMagic.size();
    }

    [[nodiscard]] std::uint32_t u32() {
        if (!ok() || m_data.size() - m_pos < kU32Bytes) {
            fail("truncated frame: expected a 4-byte length");
            return 0;
        }
        // Little-endian, byte by byte -- independent of the host's endianness.
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < kU32Bytes; ++i) {
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(m_data[m_pos + i]))
                     << (kBitsPerByte * i);
        }
        m_pos += kU32Bytes;
        return value;
    }

    [[nodiscard]] std::uint8_t u8() {
        if (!ok() || m_data.size() - m_pos < 1) {
            fail("truncated frame: expected a byte");
            return 0;
        }
        return static_cast<std::uint8_t>(m_data[m_pos++]);
    }

    [[nodiscard]] std::string bytes() {
        const std::uint32_t len = u32();
        if (!ok() || m_data.size() - m_pos < len) {
            fail("truncated frame: declared length runs past the input");
            return {};
        }
        std::string out(m_data.substr(m_pos, len));
        m_pos += len;
        return out;
    }

    void expect_end() {
        if (ok() && m_pos != m_data.size()) {
            fail("trailing bytes after the frame");
        }
    }

    // Bytes not yet consumed. Used to cap a count-driven reserve() at what the input could possibly
    // hold, so a hostile count cannot turn a tiny frame into a huge (aborting) allocation.
    [[nodiscard]] std::size_t remaining() const { return m_data.size() - m_pos; }

    [[nodiscard]] bool ok() const { return m_error.empty(); }
    [[nodiscard]] const std::string& error() const { return m_error; }

private:
    void fail(std::string message) {
        if (ok()) {
            m_error = std::move(message);
        }
    }

    std::string_view m_data;
    std::size_t m_pos = 0;
    std::string m_error;
};

// A path from the crate root: `crate`, then `::`-separated ASCII identifiers, each optionally raw, and
// none that cannot name a module below the root, raw or not. Generated paths and the macros' crate-root
// names embed it. A bare keyword gets through (`gen` is an identifier in older editions); rustc reports
// that one.
bool is_module_path(std::string_view path) {
    constexpr std::string_view kRoot = "crate";
    constexpr std::string_view kSeparator = "::";
    constexpr std::string_view kRaw = "r#";
    if (path.substr(0, kRoot.size()) != kRoot) {
        return false;
    }
    path.remove_prefix(kRoot.size());
    const auto alpha = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    while (!path.empty()) {
        if (path.substr(0, kSeparator.size()) != kSeparator) {
            return false;
        }
        path.remove_prefix(kSeparator.size());
        const std::string_view seg = path.substr(0, path.find(kSeparator));
        path.remove_prefix(seg.size());
        const std::string_view name =
            seg.substr(0, kRaw.size()) == kRaw ? seg.substr(kRaw.size()) : seg;
        if (name.empty() || name == "_" || is_raw_ineligible(name) || !alpha(name.front()) ||
            !std::all_of(name.begin(), name.end(), [&](char c) { return alpha(c) || digit(c); })) {
            return false;
        }
    }
    return true;
}

// A failure whose `rendered` diagnostic is ready to print.
FrameResult failure(FrameStatus status, std::string rendered) {
    return FrameResult{status, std::move(rendered), {}};
}

// A failure with no location, rendered as "error: <message>".
FrameResult failure_at_nowhere(FrameStatus status, const std::string& message) {
    return failure(status, render_error(Error{0, message}, SourceRegistry{}));
}

// A decoded frame.
struct Request {
    std::vector<std::string> entries;
    std::unordered_map<std::string, std::string> sources;  // name -> body (the host's superset)
    std::vector<std::pair<std::string, std::string>> profiles;  // name, `.modes` text
    std::vector<std::pair<std::string, std::string>> flags;     // flag, name
    bool unknown_all = false;
    bool emit_arena = false;
    bool emit_stream = false;
    bool emit_serde = false;
    std::string module_path;
};

// Decode the frame into `request`; the reader's error if it is malformed.
std::optional<std::string> read_request(std::string_view frame, Request& request) {
    FrameReader reader(frame);
    reader.expect_magic();

    const std::uint32_t n_entries = reader.u32();
    // Clamp the reserve to what the rest of the frame could hold (each entry is at least its 4-byte
    // length prefix): a hostile count alone must not drive a huge allocation. A count that overstates
    // the real data stops the loop at the first failed read.
    request.entries.reserve(std::min<std::size_t>(n_entries, reader.remaining() / kU32Bytes));
    for (std::uint32_t i = 0; i < n_entries && reader.ok(); ++i) {
        request.entries.push_back(reader.bytes());
    }

    const std::uint32_t n_files = reader.u32();
    // Each file is at least two length prefixes (name + body), so cap likewise.
    request.sources.reserve(
        std::min<std::size_t>(n_files, reader.remaining() / (kU32Bytes + kU32Bytes)));
    for (std::uint32_t i = 0; i < n_files && reader.ok(); ++i) {
        std::string name = reader.bytes();
        std::string body = reader.bytes();
        request.sources.emplace(std::move(name), std::move(body));
    }

    // Profiles and flag entries are pairs of strings, at least two length prefixes each.
    for (auto* pairs : {&request.profiles, &request.flags}) {
        const std::uint32_t n_pairs = reader.u32();
        pairs->reserve(
            std::min<std::size_t>(n_pairs, reader.remaining() / (kU32Bytes + kU32Bytes)));
        for (std::uint32_t i = 0; i < n_pairs && reader.ok(); ++i) {
            std::string first = reader.bytes();
            std::string second = reader.bytes();
            pairs->emplace_back(std::move(first), std::move(second));
        }
    }
    request.unknown_all = reader.u8() != 0;
    request.emit_arena = reader.u8() != 0;
    request.emit_stream = reader.u8() != 0;
    request.emit_serde = reader.u8() != 0;
    request.module_path = reader.bytes();
    reader.expect_end();
    if (!reader.ok()) {
        return reader.error();
    }
    return std::nullopt;
}

// What is wrong with the request's options, if anything.
std::optional<std::string> check_options(const Request& request) {
    if (request.entries.empty()) {
        return "no entry files given";
    }
    if (!request.emit_arena && !request.emit_stream) {
        return "the arena and the streaming decoders are both turned off";
    }
    for (const auto& [flag, name] : request.flags) {
        if (flag != "--drop" && flag != "--raw" && flag != "--unknown") {
            return "unknown profile flag '" + flag + "'";
        }
    }
    if (!is_module_path(request.module_path)) {
        return "module path '" + request.module_path +
               "' must be `crate` or a path from it of ASCII identifiers, such as `crate::proto`";
    }
    return std::nullopt;
}

// The request's field modes into `modes`; the rendered error if a profile is malformed or names
// something that does not exist. The profiles and flag entries are the C++ CLI's --field-modes and
// --drop/--raw/--unknown, the flag entries first, as the C++ CLI applies them; the global
// --unknown-present rides as its own flag.
std::optional<std::string> resolve_modes(const Request& request, const ResolvedFileSet& set,
                                         const SymbolTable& symbols, arenagen::FieldModes& modes) {
    if (request.profiles.empty() && request.flags.empty() && !request.unknown_all) {
        return std::nullopt;
    }
    arenagen::FieldModesSpec spec;
    spec.unknown_all = request.unknown_all;
    for (const auto& [flag, name] : request.flags) {
        if (flag == "--unknown") {
            spec.unknowns.push_back({name, arenagen::Origin::from_flag(flag)});
        } else {
            spec.entries.push_back(
                {flag == "--drop" ? arenagen::FieldMode::Drop : arenagen::FieldMode::Raw, name,
                 arenagen::Origin::from_flag(flag)});
        }
    }
    SourceRegistry profiles;  // so an error about an entry can point at its line
    for (const auto& [name, text] : request.profiles) {
        if (auto r = arenagen::parse_modes_file(text, profiles.add(name, text), spec); !r) {
            return render_error(r.error(), profiles);
        }
    }
    auto resolved = arenagen::resolve_field_modes(spec, set, symbols);
    if (!resolved) {
        return render_error(resolved.error(), profiles);
    }
    modes = std::move(resolved).value();
    return std::nullopt;
}

FrameResult generate(const Request& request) {
    // The resolver reads every source through this map; the embedded well-known types are still
    // consulted as a fallback (the host need not carry them).
    ResolverConfig config;
    config.source_provider = [&request](const std::string& name) -> std::optional<std::string> {
        const auto it = request.sources.find(name);
        if (it == request.sources.end()) {
            return std::nullopt;
        }
        return it->second;
    };

    SourceRegistry registry;  // populated as files load, so errors render as file:line:col
    auto resolved = resolve(request.entries, config, registry);
    if (!resolved) {
        return failure(FrameStatus::kResolveError, render_error(resolved.error(), registry));
    }
    ResolvedFileSet set = std::move(resolved).value();

    auto analyzed = analyze(set);
    if (!analyzed) {
        return failure(FrameStatus::kResolveError, render_error(analyzed.error(), registry));
    }
    const SymbolTable symbols = std::move(analyzed).value();

    arenagen::FieldModes modes;
    if (auto error = resolve_modes(request, set, symbols, modes)) {
        return failure(FrameStatus::kModesError, std::move(*error));
    }

    std::string warnings;
    for (const Error& warning : symbols.warnings) {
        warnings += render_warning(warning, registry);
        warnings += '\n';
    }

    // Plan layouts and emit the merged module tree through the shared post-analysis pipeline, the
    // exact tail native rustgen runs (see rustgen/pipeline.hpp) -- so the two cannot drift.
    const RustOptions options{request.emit_arena, request.emit_stream, request.module_path,
                              request.emit_serde};
    return FrameResult{FrameStatus::kOk, generate_rust(set, symbols, modes, options),
                       std::move(warnings)};
}

}  // namespace

FrameResult run_frame(std::string_view frame) {
    Request request;
    if (auto error = read_request(frame, request)) {
        return failure_at_nowhere(FrameStatus::kBadFrame, *error);
    }
    if (auto error = check_options(request)) {
        return failure_at_nowhere(FrameStatus::kBadFrame, *error);
    }
    return generate(request);
}

std::string frame_output(const FrameResult& result) {
    if (result.status != FrameStatus::kOk) {
        return result.text;
    }
    std::string out;
    out.reserve(kU32Bytes + result.warnings.size() + result.text.size());
    const auto length = static_cast<std::uint32_t>(result.warnings.size());
    for (std::size_t i = 0; i < kU32Bytes; ++i) {
        out.push_back(static_cast<char>((length >> (kBitsPerByte * i)) & kByteMask));
    }
    out += result.warnings;
    out += result.text;
    return out;
}

}  // namespace rapidproto::rustgen
