#pragma once

// SourceId: a handle for one source buffer in a file set. The import resolver gives one to each
// file it loads and registers the file's name and text under it in a SourceRegistry (source.hpp).
// A default-constructed SourceId is invalid; an error carrying it, such as an unreadable entry
// file, renders without a location.

#include <cstdint>

namespace rapidproto {

class SourceId {
public:
    constexpr SourceId() noexcept = default;
    explicit constexpr SourceId(std::uint32_t index) noexcept : m_index(index) {}

    [[nodiscard]] constexpr bool valid() const noexcept { return m_index != kInvalid; }
    [[nodiscard]] constexpr std::uint32_t index() const noexcept { return m_index; }

    static constexpr SourceId invalid() noexcept { return SourceId{}; }

    friend constexpr bool operator==(SourceId a, SourceId b) noexcept {
        return a.m_index == b.m_index;
    }
    friend constexpr bool operator!=(SourceId a, SourceId b) noexcept { return !(a == b); }

private:
    static constexpr std::uint32_t kInvalid = 0xFFFF'FFFFU;
    std::uint32_t m_index = kInvalid;
};

}  // namespace rapidproto
