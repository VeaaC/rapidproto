#include "rapidproto/source.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "rapidproto/result.hpp"
#include "rapidproto/source_id.hpp"

namespace rapidproto {

SourceId SourceRegistry::add(std::string filename, std::string text) {
    const auto index = static_cast<std::uint32_t>(m_sources.size());
    m_sources.push_back({std::move(filename), std::move(text)});
    return SourceId{index};
}

const std::string& SourceRegistry::filename(SourceId id) const {
    static const std::string kEmpty;
    if (!id.valid() || id.index() >= m_sources.size()) {
        return kEmpty;
    }
    return m_sources[id.index()].filename;
}

SourceRegistry::LineCol SourceRegistry::line_col(SourceId id, std::size_t byte_offset) const {
    if (!id.valid() || id.index() >= m_sources.size()) {
        return {};
    }
    const std::string& text = m_sources[id.index()].text;
    const std::size_t end = std::min(byte_offset, text.size());
    LineCol pos;
    for (std::size_t i = 0; i < end; ++i) {
        if (text[i] == '\n') {
            ++pos.line;
            pos.column = 1;
        } else {
            ++pos.column;
        }
    }
    return pos;
}

namespace {

// "file:line:col: <severity>: message", or "<severity>: message" without a known source.
std::string render_line(SourceId source, std::size_t byte_offset, std::string_view severity,
                        const std::string& message, const SourceRegistry& registry) {
    std::string line;
    if (const std::string& name = registry.filename(source); !name.empty()) {
        const SourceRegistry::LineCol pos = registry.line_col(source, byte_offset);
        line = name + ":" + std::to_string(pos.line) + ":" + std::to_string(pos.column) + ": ";
    }
    line += severity;
    line += ": ";
    line += message;
    return line;
}

std::string render(const Error& error, std::string_view severity, const SourceRegistry& registry) {
    std::string text =
        render_line(error.source, error.byte_offset, severity, error.message, registry);
    if (error.note) {
        text += '\n';
        text += render_line(error.note->source, error.note->byte_offset, "note",
                            error.note->message, registry);
    }
    return text;
}

}  // namespace

std::string render_error(const Error& error, const SourceRegistry& registry) {
    return render(error, "error", registry);
}

std::string render_warning(const Error& warning, const SourceRegistry& registry) {
    return render(warning, "warning", registry);
}

}  // namespace rapidproto
