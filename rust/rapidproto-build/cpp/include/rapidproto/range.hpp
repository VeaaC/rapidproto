#pragma once

// Range<T>: a minimal, non-owning, read-only view over a contiguous sequence
// of T (a C++17 stand-in for std::span). Used throughout the parser as the
// input cursor: combinators consume a Range and return a smaller subspan of it.
//
// Lifetime: a Range never owns its storage. The underlying buffer (source
// string, token vector, ...) must outlive every Range that views into it.

#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace rapidproto {

template <typename T>
class Range {
public:
    using value_type = T;
    using const_iterator = const T*;

    constexpr Range() noexcept = default;

    constexpr Range(const T* data, std::size_t size) noexcept : m_data(data), m_size(size) {}

    // Precondition: first <= last (both into the same buffer).
    constexpr Range(const T* first, const T* last) noexcept
        : m_data(first), m_size(static_cast<std::size_t>(last - first)) {}

    // From a C array, like std::span: the extent is N, so a string literal's trailing '\0' is
    // included. Use the string or string_view constructor for character-exact bounds. Only a
    // reference to a C array lets N be deduced.
    template <std::size_t N>
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays)
    constexpr Range(const T (&arr)[N]) noexcept : m_data(arr), m_size(N) {}

    Range(const std::vector<T>& vec) noexcept : m_data(vec.data()), m_size(vec.size()) {}

    // Char-only conveniences. U defaults to T and isn't deduced from the concrete parameter type,
    // so for a non-char T these constructors drop out of overload resolution and is_constructible
    // is false, where they would otherwise be selected and fail in the body. tests/test_range.cpp
    // checks it.
    template <typename U = T, std::enable_if_t<std::is_same_v<U, char>, int> = 0>
    Range(const std::string& str) noexcept : m_data(str.data()), m_size(str.size()) {}

    template <typename U = T, std::enable_if_t<std::is_same_v<U, char>, int> = 0>
    constexpr Range(std::string_view str) noexcept : m_data(str.data()), m_size(str.size()) {}

    // No construction from an owning temporary, whose buffer would die at the end of the
    // full-expression. A string_view temporary owns nothing, so it stays allowed.
    Range(std::vector<T>&&) = delete;
    template <typename U = T, std::enable_if_t<std::is_same_v<U, char>, int> = 0>
    Range(std::string&&) = delete;

    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): Range stands in for the span
    // type the guideline recommends, and pointer math is how it's implemented.
    [[nodiscard]] constexpr const_iterator begin() const noexcept { return m_data; }
    [[nodiscard]] constexpr const_iterator end() const noexcept { return m_data + m_size; }
    [[nodiscard]] constexpr std::size_t size() const noexcept { return m_size; }
    [[nodiscard]] constexpr bool empty() const noexcept { return m_size == 0; }
    [[nodiscard]] constexpr const T* data() const noexcept { return m_data; }

    // Precondition: i < size(). front() requires !empty(). Neither checks bounds.
    //
    // GCC 13's -Wdangling-reference fires on `f()[i]` and `f().front()` when f() returns a Range,
    // though the element lives in the viewed buffer rather than in the Range. Disabling it at these
    // declarations covers every call site. GCC 14 treats Range as a view on its own and still
    // reports a Range over a container owned by a temporary, so the pragma is for GCC 13 only.
#if defined(__GNUC__) && !defined(__clang__) && !defined(__NVCOMPILER) && __GNUC__ == 13
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-reference"
#endif
    constexpr const T& operator[](std::size_t i) const noexcept { return m_data[i]; }
    [[nodiscard]] constexpr const T& front() const noexcept { return m_data[0]; }
#if defined(__GNUC__) && !defined(__clang__) && !defined(__NVCOMPILER) && __GNUC__ == 13
#pragma GCC diagnostic pop
#endif

    // Both subspans clamp to bounds (never read past end), so an over-long
    // offset/count yields a shorter or empty Range rather than UB.
    [[nodiscard]] constexpr Range subspan(std::size_t offset) const noexcept {
        offset = offset < m_size ? offset : m_size;
        return Range(m_data + offset, m_size - offset);
    }

    [[nodiscard]] constexpr Range subspan(std::size_t offset, std::size_t count) const noexcept {
        offset = offset < m_size ? offset : m_size;
        const std::size_t avail = m_size - offset;
        count = count < avail ? count : avail;
        return Range(m_data + offset, count);
    }

    template <typename U = T, std::enable_if_t<std::is_same_v<U, char>, int> = 0>
    [[nodiscard]] constexpr std::string_view to_string_view() const noexcept {
        return std::string_view(m_data, m_size);
    }

    friend constexpr bool operator==(const Range& a, const Range& b) {
        if (a.m_size != b.m_size) {
            return false;
        }
        for (std::size_t i = 0; i < a.m_size; ++i) {
            if (!(a.m_data[i] == b.m_data[i])) {
                return false;
            }
        }
        return true;
    }
    friend constexpr bool operator!=(const Range& a, const Range& b) { return !(a == b); }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)

private:
    const T* m_data = nullptr;
    std::size_t m_size = 0;
};

}  // namespace rapidproto
