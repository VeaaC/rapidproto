#pragma once

// Result<T>: a value or an Error, returned by the lexer, the parsers and every pass that can fail.
// An Error names a source buffer, a byte offset into it and a message; render_error (source.hpp),
// which both CLIs print through, turns it into "file:line:col: error: message".
//
// RP_TRY(target, expr) unwraps a Result: on an error it returns the error from the enclosing
// function, which must return a Result too; otherwise it binds `target` to a reference to the
// value.

#include <cstddef>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

#include "rapidproto/range.hpp"
#include "rapidproto/source_id.hpp"

namespace rapidproto {

// A second line under an Error: what to do about it, or where the other half of a conflict is.
struct Note {
    SourceId source;  // with byte_offset, where the note points; invalid() for nowhere
    std::size_t byte_offset = 0;
    std::string message;
};

struct Error {
    SourceId source;  // which source buffer; invalid() if not tied to one
    // Offset into that source's text. A parser error holds a token index here until the
    // resolver's parse_source maps it to bytes.
    std::size_t byte_offset = 0;
    std::string message;
    std::optional<Note> note;
    // A committed error: the combinators that backtrack (alt, many, opt, separated_list) propagate
    // it instead of trying something else. cut() sets it, and so do the few parsers that commit
    // without cut().
    bool fatal = false;

    Error() = default;

    // Single source: the lexer and parser work on one buffer, so an offset and a message suffice.
    // `source` stays invalid until a caller that knows the buffer sets it.
    Error(std::size_t offset, std::string msg) : byte_offset(offset), message(std::move(msg)) {}

    // Cross-file: explicitly identify the source the offset indexes into.
    Error(SourceId src, std::size_t offset, std::string msg)
        : source(src), byte_offset(offset), message(std::move(msg)) {}
};

template <typename T>
class [[nodiscard]] Result {
    // Result<Error> would make the two constructors below ambiguous, so a static_assert refuses it
    // with a clear message.
    static_assert(!std::is_same_v<T, Error>,
                  "Result<Error> is ill-formed; wrap the error in a distinct success type.");

public:
    // Implicit, so a function can `return value;` or `return error;`.
    Result(T value) : m_data(std::move(value)) {}
    Result(Error error) : m_data(std::move(error)) {}

    [[nodiscard]] bool is_ok() const noexcept { return std::holds_alternative<T>(m_data); }
    [[nodiscard]] bool is_err() const noexcept { return std::holds_alternative<Error>(m_data); }
    explicit operator bool() const noexcept { return is_ok(); }

    // Precondition: is_ok(). On an error, value() throws std::bad_variant_access, or aborts in the
    // wasm build, which has no exceptions.
    T& value() & { return std::get<T>(m_data); }
    [[nodiscard]] const T& value() const& { return std::get<T>(m_data); }
    T&& value() && { return std::get<T>(std::move(m_data)); }

    // Precondition: is_err().
    Error& error() & { return std::get<Error>(m_data); }
    [[nodiscard]] const Error& error() const& { return std::get<Error>(m_data); }
    Error&& error() && { return std::get<Error>(std::move(m_data)); }

private:
    std::variant<T, Error> m_data;
};

// A parser's success payload: the value it produced plus the unconsumed input.
template <typename Output, typename Input>
struct Parsed {
    Range<Input> remaining;
    Output value;
};

}  // namespace rapidproto

// RP_TRY declares variables in the caller's scope, so it has to be a statement of its own inside
// a braced block, never the unbraced body of an if, for or while.
//
// The temporary's name pastes in __COUNTER__ rather than __LINE__, so two RP_TRYs on one line
// don't collide. RP_TRY_IMPL takes the counter once, so all three pastes share it, and RP_CONCAT's
// two levels expand it before pasting.
// NOLINTBEGIN(cppcoreguidelines-macro-usage, bugprone-macro-parentheses): a function can't return
// from its caller, and TARGET can't be parenthesized because it's a declaration's name.
#define RP_CONCAT_(a, b) a##b
#define RP_CONCAT(a, b) RP_CONCAT_(a, b)

// clang-format off
#define RP_TRY(TARGET, EXPR) RP_TRY_IMPL(TARGET, EXPR, __COUNTER__)
#define RP_TRY_IMPL(TARGET, EXPR, ID)                                              \
    auto RP_CONCAT(rp_try_tmp_, ID) = (EXPR);                                      \
    if (!RP_CONCAT(rp_try_tmp_, ID)) {                                             \
        return std::move(RP_CONCAT(rp_try_tmp_, ID).error());                      \
    }                                                                              \
    auto& TARGET = RP_CONCAT(rp_try_tmp_, ID).value()
// clang-format on
// NOLINTEND(cppcoreguidelines-macro-usage, bugprone-macro-parentheses)
