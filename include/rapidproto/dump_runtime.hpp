// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// Header-only support for the generated `*.rp.dump.hpp` dumpers: a writer per value category
// (`bool`, integers, `float`/`double`, JSON-escaped strings, `bytes` as lowercase hex), a small
// indenting Writer wrapping an std::ostream, and a DumpOptions bag (width / start-indent /
// skip-paths). Dependency-light so a dump header pulls in nothing heavy.
//
// Every value is formatted HERE and handed to the stream as characters, never via `operator<<` on
// the value itself. That keeps the dump text identical whatever locale and format flags the
// caller's stream carries, without the dumper reaching in to change them -- it writes to that
// stream, it does not reconfigure it, and it must not, since a stream being read concurrently
// cannot be re-imbued without a data race.

#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <locale>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace rapidproto::dump_detail {

// Internals, all of them: nothing in `dump_detail` is a consumer's supported surface -- that is
// `rapidproto::dump` and `rapidproto::DumpOptions`, at the bottom of this file. A generated
// dumper reaches in here (Writer, the write_* helpers, is_positive_zero, and the value-name
// tables dumpgen emits into this namespace), so everything below may change with the generator
// that calls it.
namespace detail {

// The 16 lowercase hex digits. std::string_view (not a C array) so it is a plain object, not a
// decayable array the strict checks flag; indexing a nibble [0,15] stays in bounds.
inline constexpr std::string_view kHexDigits = "0123456789abcdef";
inline constexpr unsigned kNibbleBits = 4;         // bits per hex digit
inline constexpr unsigned kNibbleMask = 0xF;       // low nibble
inline constexpr unsigned kFirstPrintable = 0x20;  // < this is a JSON control char needing \u00XX

// The two lowercase-hex chars of one byte, high nibble first.
inline char hex_high(unsigned char uc) noexcept {
    return kHexDigits[(uc >> kNibbleBits) & kNibbleMask];
}
inline char hex_low(unsigned char uc) noexcept {
    return kHexDigits[uc & kNibbleMask];
}

// The unsigned integer holding a float/double's bit pattern.
template <class T>
using FloatBits =
    std::conditional_t<sizeof(T) == sizeof(std::uint32_t), std::uint32_t, std::uint64_t>;

template <class T>
FloatBits<T> float_bits(T value) {
    static_assert(std::is_floating_point_v<T>, "float/double only");
    static_assert(sizeof(T) == sizeof(std::uint32_t) || sizeof(T) == sizeof(std::uint64_t),
                  "float/double only");
    FloatBits<T> bits = 0;
    std::memcpy(&bits, &value, sizeof(T));
    return bits;
}

enum class FloatClass : std::uint8_t { Finite, Nan, Inf, NegInf };

// Classify a float/double from its EXPONENT BITS rather than with std::isnan/std::isinf. Those two
// fold to a constant `false` under -ffast-math / -ffinite-math-only, and a generated dump header is
// compiled by the CONSUMER, who chooses those flags -- under which a bare `nan` or `inf` would reach
// the output and the text would no longer be JSON. Reading the bits is immune to the flag.
template <class T>
FloatClass classify(T value) {
    // Ahead of the widths below, so an unsupported type (long double) reports THIS rather than a
    // shift-count overflow from computing its exponent width.
    static_assert(sizeof(T) == sizeof(std::uint32_t) || sizeof(T) == sizeof(std::uint64_t),
                  "float/double only");
    using Bits = FloatBits<T>;
    constexpr int kWidth = static_cast<int>(sizeof(T)) * CHAR_BIT;
    constexpr int kMantissaBits = std::numeric_limits<T>::digits - 1;
    constexpr Bits kMantissaMask = (Bits{1} << kMantissaBits) - 1;
    constexpr Bits kExponentMax = (Bits{1} << (kWidth - kMantissaBits - 1)) - 1;
    const Bits bits = float_bits(value);
    if (((bits >> kMantissaBits) & kExponentMax) != kExponentMax) {
        return FloatClass::Finite;  // any exponent below all-ones is a finite value
    }
    if ((bits & kMantissaMask) != 0) {
        return FloatClass::Nan;
    }
    return (bits >> (kWidth - 1)) != 0 ? FloatClass::NegInf : FloatClass::Inf;
}

// A rendering of `value` that parses back to the IDENTICAL value, in as few digits as this search
// finds. Starts at digits10 -- the width at which a decimal literal survives a trip through the type,
// so a good first guess -- and widens only when the parse-back differs, so 0.1 stays "0.1" while
// 3.141592653589793 keeps all 16 digits it needs. max_digits10 always round-trips, which is what
// bounds the loop.
//
// NOT guaranteed minimal: the search never goes BELOW digits10, and it can only produce the
// correctly rounded form at each width. So a subnormal (which carries far less precision than
// digits10) and an exact power of two (whose round-trip interval is lopsided, admitting a shorter
// decimal that is not the correctly rounded one) both come out a little wider than necessary --
// 4.94065645841247e-324 where the minimum is 5e-324. Every such rendering still reads back exactly.
// Reaching the true minimum means starting the search at one digit, paying up to 17 parse-backs per
// value to shorten the rare case; <charconv>'s shortest-round-trip overload would be the real answer,
// but its floating-point half is too recent to rely on (libstdc++ needs GCC 11, libc++ far later),
// and feature-detecting it would make the dump text differ by toolchain.
//
// Rendered through its own classic-locale stream rather than the caller's: a dump has to stay
// machine-parseable, and an imbued locale would render the decimal separator as ','. The
// parse-back below is a classic-locale stream too -- and that IS locale-proof: both libstdc++ and
// libc++ implement num_get's float conversion via strtod_l with their cached C locale, so no
// host setlocale can reach it. What is NOT portable is the stream's failbit; only finite values
// arrive (write_float routes NaN/Inf away), and exactly TWO failures are reachable:
// - libc++ raises failbit whenever strtod sets ERANGE, which glibc/BSD do for representable
//   SUBNORMALS too -- while the correctly rounded value is stored. Consulting fail() for these
//   widened every subnormal to max_digits10 on macOS while Linux printed the narrow form, so
//   the check below reads the VALUE.
// - A rendering of +/-max() at 15 digits rounds past the overflow threshold; libstdc++ then
//   STORES +/-max() with failbit (its LWG-23 resolution; libc++ stores inf). That clamp equals
//   the wanted bits exactly when value == +/-max(), so the flag must veto that one state or the
//   loop accepts text every reader parses as Infinity.
//
// One caveat this does not cover: -ffast-math (and -Ofast) link a startup object that sets FTZ/DAZ
// process-wide, under which the float->double widening `out << value` performs reads a SUBNORMAL
// float as zero -- so a subnormal float dumps as 0 in such a program, however this header itself was
// compiled. That is the flag doing what it is asked to; doubles are unaffected, as their formatting
// performs no arithmetic.
template <class T>
std::string round_trip_text(T value) {
    static_assert(std::is_floating_point_v<T>, "float/double only");
    // The round-trip is checked on the BIT PATTERN, not with ==, which would accept a rendering
    // that turned -0.0 into 0.0. Held as an integer so the comparison is a plain integer compare.
    using Bits = FloatBits<T>;
    const Bits want = float_bits(value);

    std::ostringstream out;
    out.imbue(std::locale::classic());
    std::string text;
    for (int precision = std::numeric_limits<T>::digits10;
         precision <= std::numeric_limits<T>::max_digits10; ++precision) {
        out.str(std::string());
        out.clear();
        out.precision(precision);
        out << value;
        text = out.str();
        std::istringstream parse(text);
        parse.imbue(std::locale::classic());
        T parsed{};
        parse >> parsed;
        const Bits parsed_bits = float_bits(parsed);
        // The one flag state that lies about the value: libstdc++'s overflow clamp (see above).
        const bool overflow_clamp =
            parse.fail() && (parsed_bits == float_bits(std::numeric_limits<T>::max()) ||
                             parsed_bits == float_bits(-std::numeric_limits<T>::max()));
        if (parsed_bits == want && !overflow_clamp) {
            break;
        }
    }
    return text;
}

}  // namespace detail

// Whether a float/double is POSITIVE zero, tested on the bit pattern so -0.0 is not. At the
// dump_detail level, not in detail:: -- generated dumpers call it directly, like the write_*
// helpers (it used to be the one generated call that reached a level deeper).
//
// This is what an implicit-presence field's "equals its default, so omit it" test must ask. Asking
// it with `==` gets -0.0 wrong: `-0.0 == 0.0` is true, so the field is dropped even though protobuf
// treats -0.0 as non-default -- it serializes the field and its JSON keeps `-0.0`. Omitting it would
// report a value the sender never wrote, and lose the sign write_float otherwise takes care to print.
template <class T>
bool is_positive_zero(T value) {
    static_assert(std::is_floating_point_v<T>, "float/double only");
    return detail::float_bits(value) == 0;
}

// Write a bool as the JSON literal `true`/`false`. Written out rather than streamed, so the result
// does not depend on the sink's `boolalpha` flag -- the Writer renders a group into a scratch buffer
// before splicing it, and flags set on the caller's stream do not reach that buffer.
inline void write_bool(std::ostream& os, bool value) {
    os << (value ? "true" : "false");
}

// Write an integer as base-10 JSON digits. The digits are formed here and emitted with an
// UNFORMATTED write, so the result depends on nothing the sink carries: `operator<<` would take the
// base from the stream's flags (`std::hex` -> `ff`, and `std::hex` is both sticky and common in the
// debugging sessions this dumper serves), a sign from `showpos`, and digit grouping from its locale
// ("1.234.567.890" under a German one) -- none of which is JSON.
template <class T>
void write_int(std::ostream& os, T value) {
    static_assert(std::is_integral_v<T>, "write_int renders the integral types");
    using Unsigned = std::make_unsigned_t<T>;
    constexpr Unsigned kRadix = 10;
    constexpr std::size_t kMaxChars = 24;  // 20 digits of a uint64 plus a sign, rounded up

    auto magnitude = static_cast<Unsigned>(value);
    const bool negative = std::is_signed_v<T> && value < 0;
    if (negative) {
        // Negated in the UNSIGNED type: `-value` overflows at the most negative value of T.
        magnitude = static_cast<Unsigned>(Unsigned{0} - magnitude);
    }
    // Filled back to front, so `cursor` ends at the first character written.
    std::array<char, kMaxChars> chars{};
    std::size_t cursor = chars.size();
    for (bool done = false; !done;) {
        chars.at(--cursor) = static_cast<char>('0' + static_cast<unsigned>(magnitude % kRadix));
        magnitude /= kRadix;
        done = magnitude == 0;
    }
    if (negative) {
        chars.at(--cursor) = '-';
    }
    os.write(&chars.at(cursor), static_cast<std::streamsize>(chars.size() - cursor));
}

// Write a float/double as JSON. Finite values print with enough digits to read back exactly, so the
// dump neither truncates (the stream default of 6 significant digits loses a double) nor pads every
// value out to max_digits10 -- though not always in the fewest digits possible (see round_trip_text).
// Non-finite values have no JSON number form and take protobuf's JSON convention: the quoted strings
// "NaN" / "Infinity" / "-Infinity".
template <class T>
void write_float(std::ostream& os, T value) {
    static_assert(std::is_floating_point_v<T>, "write_float renders float/double");
    switch (detail::classify(value)) {
        case detail::FloatClass::Nan:
            os << "\"NaN\"";  // protobuf JSON ignores a NaN's sign too
            break;
        case detail::FloatClass::Inf:
            os << "\"Infinity\"";
            break;
        case detail::FloatClass::NegInf:
            os << "\"-Infinity\"";
            break;
        case detail::FloatClass::Finite:
            os << detail::round_trip_text(value);
            break;
    }
}

// Write `s` as a JSON string body (no surrounding quotes): escape the mandatory control/quote/backslash
// characters, pass everything else (incl. UTF-8) through verbatim.
inline void write_json_escaped(std::ostream& os, std::string_view s) {
    for (const char ch : s) {
        const auto uc = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':
                os << "\\\"";
                break;
            case '\\':
                os << "\\\\";
                break;
            case '\n':
                os << "\\n";
                break;
            case '\r':
                os << "\\r";
                break;
            case '\t':
                os << "\\t";
                break;
            default:
                if (uc < detail::kFirstPrintable) {  // other control char -> \u00XX
                    os << "\\u00" << detail::hex_high(uc) << detail::hex_low(uc);
                } else {
                    os << ch;
                }
        }
    }
}

// Write `s` (raw bytes) as lowercase hex, two chars per byte, unbounded.
inline void write_hex(std::ostream& os, std::string_view s) {
    for (const char ch : s) {
        const auto uc = static_cast<unsigned char>(ch);
        os << detail::hex_high(uc) << detail::hex_low(uc);
    }
}

// A width-adaptive JSON-like writer. Each object/array is a `group(...)`: the writer first renders it
// COMPACT (single line) into a scratch buffer and, if that fits the remaining width budget, splices it
// verbatim; otherwise it re-emits the group MULTI-LINE (one entry per line, 2-space indent) and each
// child independently retries compact. So a group is multi-line only if it (or a descendant) can't fit
// -- which forces every ancestor multi-line too, while siblings/children stay free to be compact.
// An ARRAY gets one tier in between: before falling back to one entry per line it tries a GRID of
// aligned columns (see try_grid), which keeps a long list of scalars readable in a few lines.
//
// Cost stays ~linear: a group that fits is rendered once (its buffer is reused as output); a group that
// doesn't wastes at most `width` chars on the failed compact probe -- `overflowed()` lets generated
// loops bail the moment the buffer exceeds the budget, so a too-wide array isn't rendered in full.
class Writer {
public:
    static constexpr std::size_t kDefaultWidth = 120;  // the default line-width budget

    // width/indent order is stable and documented; DumpOptions (the recommended entry) names them.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    explicit Writer(std::ostream& os, std::size_t width = kDefaultWidth,
                    std::size_t start_indent = 0,
                    const std::vector<std::string_view>* skip = nullptr)
        // A deeper start indent raises m_column, which shrinks the width budget accordingly. Clamp an
        // absurd caller value to kMaxIndent so the size_t->int cast stays well-defined and newline()
        // can't spin printing billions of spaces (no real dump nests anywhere near this deep).
        : m_out(os),
          m_sink(&os),
          m_width(width),
          m_skip(skip),
          m_column((start_indent < kMaxIndent ? start_indent : kMaxIndent) * kIndentWidth),
          m_indent(static_cast<int>(start_indent < kMaxIndent ? start_indent : kMaxIndent)) {}

    ~Writer() = default;

    // Holds a reference to the caller's stream: neither copying nor moving one is meaningful.
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    Writer(Writer&&) = delete;
    Writer& operator=(Writer&&) = delete;

    // The active sink the generated value-writers stream into: the scratch buffer during a compact
    // probe, the real output otherwise.
    std::ostream& os() noexcept { return *m_sink; }

    // True once the in-progress compact probe has exceeded its width budget. Generated loops check it
    // and `break` -- the group is going multi-line anyway, so there is no point rendering the rest.
    // While collecting grid cells the budget is instead the collection cap: one cell is small, but a
    // huge array would otherwise materialize every element before we learn the grid can't work.
    bool overflowed() noexcept {
        if (m_collecting) {
            return grid_capped();
        }
        return m_compact && static_cast<std::size_t>(m_buf.tellp()) > m_avail;
    }

    // A string value, quoted and escaped. A probe that the whole string would take past its budget
    // gets only enough of it to fail, so a long string isn't rendered once per enclosing group.
    void string(std::string_view s) {
        const std::size_t room = probe_room();
        if (s.size() + 2 > room) {
            s = s.substr(0, room);
        }
        *m_sink << '"';
        write_json_escaped(*m_sink, s);
        *m_sink << '"';
    }

    // A bytes value as quoted hex, cut short in a failing probe like string().
    void bytes(std::string_view s) {
        const std::size_t room = probe_room();
        if (2 * s.size() + 2 > room) {
            s = s.substr(0, room);
        }
        *m_sink << '"';
        write_hex(*m_sink, s);
        *m_sink << '"';
    }

    // The `"key": ` prefix before an object entry's value.
    void key(std::string_view name) {
        *m_sink << '"' << name << "\": ";
        if (!m_compact) {
            m_column += name.size() + kKeyPunctWidth;  // the two quotes, the colon, and the space
        }
    }

    // The separator before an entry: `, ` inline, or `,` + newline + indent when multi-line. `first`
    // is a per-group flag the caller flips (no separator before the first entry).
    void entry_sep(bool& first) {
        if (m_compact) {
            // Collecting grid cells: an entry boundary CLOSES the cell being built instead of writing
            // a separator (the grid renderer supplies its own). The final cell is closed by try_grid
            // once body() returns.
            if (m_collect) {
                if (!first) {
                    push_cell();
                }
                first = false;
                return;
            }
            if (!first) {
                *m_sink << ", ";
            }
            first = false;
            return;
        }
        if (!first) {
            *m_sink << ',';
        }
        first = false;
        newline();
        m_column = static_cast<std::size_t>(m_indent) * kIndentWidth;
    }

    // ── skip support (dynamic, by qualified field path) ──────────────────────────────────────────
    // The generated dumper calls begin_field() for every field. A field whose dotted path (e.g.
    // "people.address.city") is in the caller's skip list is omitted entirely -- no separator, no key,
    // no value. push_path()/pop_path() maintain the path prefix as the dumper recurses into
    // message / repeated-message / map fields (leaf and repeated-scalar fields need no push).

    // The field's full path is the current prefix + `leaf`; return true if the caller listed it to skip.
    bool skipped(std::string_view leaf) {
        if (m_skip == nullptr || m_skip->empty()) {
            return false;
        }
        const std::size_t base = m_path.size();
        if (base != 0) {
            m_path.push_back('.');
        }
        m_path.append(leaf.data(), leaf.size());
        bool hit = false;
        for (const std::string_view path : *m_skip) {
            if (path == m_path) {
                hit = true;
                break;
            }
        }
        m_path.resize(base);  // restore the prefix; push_path() is what actually descends
        return hit;
    }

    // Begin one object entry: skip it (return false, emit nothing) if its path is listed, else write the
    // separator and the `"key": ` prefix and return true so the caller emits the value.
    bool begin_field(bool& first, std::string_view name) {
        if (skipped(name)) {
            return false;
        }
        entry_sep(first);
        key(name);
        return true;
    }

    void push_path(std::string_view name) {
        m_path_stack.push_back(m_path.size());
        if (!m_path.empty()) {
            m_path.push_back('.');
        }
        m_path.append(name.data(), name.size());
    }
    void pop_path() {
        m_path.resize(m_path_stack.back());
        m_path_stack.pop_back();
    }

    // Emit an object/array whose entries are produced by `body` (a re-runnable callable). Compact-first,
    // multi-line on overflow. Nested inside an ongoing compact probe, render straight into the buffer.
    // `body` is taken by const-ref (not a forwarding reference): it is invoked up to twice -- once for
    // the compact probe, once for the multi-line re-emit -- so it can never be forwarded/moved-from.
    template <class Body>
    void group(char open_ch, char close_ch, const Body& body) {
        if (m_compact) {
            if (overflowed()) {
                // This probe has already failed, so the body would only be discarded. The brackets
                // keep the buffer non-empty, which tells the caller the enclosing group isn't empty.
                *m_sink << open_ch << close_ch;
                return;
            }
            // A nested group's own entries are not cells of the array being collected -- suspend
            // collection so only the collecting body's entry_sep calls close a cell.
            const bool outer_collect = m_collect;
            m_collect = false;
            *m_sink << open_ch;
            body();
            *m_sink << close_ch;
            m_collect = outer_collect;
            return;
        }
        const std::size_t avail = m_width > m_column ? m_width - m_column : 0;
        m_buf.str(std::string());
        m_buf.clear();
        m_sink = &m_buf;
        m_compact = true;
        m_avail = avail;
        *m_sink << open_ch;
        body();
        *m_sink << close_ch;
        m_compact = false;
        m_sink = &m_out;
        const std::string s = m_buf.str();
        if (s.size() <= avail) {  // the compact form fits -> splice it verbatim
            m_out << s;
            m_column += s.size();
            return;
        }
        // Too wide: re-emit multi-line. The compact form's length tells us whether the group is empty
        // (just the two brackets) so an empty group still closes on the same line.
        const bool any = s.size() > kEmptyGroupChars;
        // An ARRAY gets one more chance before one-entry-per-line: lay the entries out in as many
        // aligned columns as fit. An OBJECT never grids -- packing its OWN `"key": value` entries
        // into columns reads worse than one per line (aligning on the colon would be a different
        // feature). An array whose ELEMENTS are objects does still grid: each element is one
        // complete, self-contained cell, which is exactly what a column should hold.
        if (open_ch == '[' && any && try_grid(body)) {
            return;
        }
        m_out << open_ch;
        ++m_indent;
        body();
        --m_indent;
        if (any) {
            newline();
        }
        m_out << close_ch;
        m_column = static_cast<std::size_t>(m_indent) * kIndentWidth + 1;  // +1: the close bracket
    }

    void newline() {
        m_out << '\n';
        for (int i = 0; i < m_indent; ++i) {
            m_out << "  ";
        }
    }

private:
    // ── grid layout (arrays only) ────────────────────────────────────────────────────────────────
    // When an array is too wide for one line, render it as aligned COLUMNS rather than one entry per
    // line: collect each entry as its own cell (entry_sep marks the boundaries), then pick the widest
    // column count that fits. Falls back to one-per-line whenever a grid can't work -- a multi-line
    // cell, an array past the collection cap, or not even two columns fitting.

    // How many more characters the current probe takes before it fails: the width budget, or the
    // grid collection's byte cap. Unlimited outside a probe.
    std::size_t probe_room() noexcept {
        if (!m_compact) {
            return std::numeric_limits<std::size_t>::max();
        }
        std::size_t used = static_cast<std::size_t>(m_buf.tellp());
        std::size_t limit = m_avail;
        if (m_collecting) {
            used += m_cell_bytes;
            limit = kMaxGridBytes;
        }
        return used <= limit ? limit - used + 1 : 0;
    }

    // Has collection hit a cap? Counts the cell still being built, so no single cell can grow
    // unbounded either. Both the generated loops (to bail early) and try_grid's post-check consult
    // this, and it only ever grows -- so a loop that bailed is guaranteed to be rejected afterwards,
    // and a truncated cell set can never reach the renderer.
    bool grid_capped() noexcept {
        return m_cells.size() > kMaxGridCells ||
               m_cell_bytes + static_cast<std::size_t>(m_buf.tellp()) > kMaxGridBytes;
    }

    // Close the cell currently in the scratch buffer and start a new one.
    void push_cell() {
        std::string cell = m_buf.str();
        m_cell_bytes += cell.size();
        m_cells.push_back(std::move(cell));
        m_buf.str(std::string());
        m_buf.clear();
    }

    // Does a cell look like a number? Numeric columns are RIGHT-aligned so digits line up by place
    // value; anything else (strings, bools, nested objects) is left-aligned.
    static bool numeric_cell(std::string_view s) noexcept {
        if (s.empty() || (s.front() != '-' && (s.front() < '0' || s.front() > '9'))) {
            return false;
        }
        // Covers ints, decimals and scientific notation; a bool or a quoted string fails the leading
        // check above. Character-set based so this header stays free of <algorithm>.
        return s.find_first_not_of("0123456789+-.eE") == std::string_view::npos;
    }

    // Collect the array's entries, then render them as a grid. Returns false (having emitted nothing)
    // if a grid isn't possible, leaving the caller to fall back -- safe because `body` is re-runnable.
    template <class Body>
    bool try_grid(const Body& body) {
        m_cells.clear();
        m_cell_bytes = 0;
        m_buf.str(std::string());
        m_buf.clear();
        m_sink = &m_buf;
        m_compact = true;
        m_collect = true;
        m_collecting = true;  // unlike m_collect, stays set inside nested groups: while collecting,
                              // overflowed() means "capped", so no cell is ever truncated on width
        body();
        m_collecting = false;
        m_collect = false;
        m_compact = false;
        m_sink = &m_out;
        push_cell();  // body() returning ends the last entry
        // A cap stopped the collection mid-array, so the cells are incomplete and rendering them
        // would silently drop elements.
        if (grid_capped()) {
            return false;
        }
        bool all_numeric = true;
        for (const std::string& cell : m_cells) {
            // Values are escaped (a newline becomes \n) and nested groups render compact here, so a
            // cell should never span lines -- but a grid of multi-line cells would be unreadable, so
            // verify rather than assume.
            if (cell.find('\n') != std::string::npos) {
                return false;
            }
            all_numeric = all_numeric && numeric_cell(cell);
        }
        const std::size_t n = m_cells.size();
        const std::size_t inner = static_cast<std::size_t>(m_indent + 1) * kIndentWidth;
        // A column costs its widest cell plus that cell's ',', and columns are separated by one
        // further space -- so each costs at least kCellPunctWidth + 1, capping how many could fit.
        std::size_t cols = (m_width > inner ? m_width - inner + 1 : 0) / (kCellPunctWidth + 1);
        cols = cols < n ? cols : n;
        std::vector<std::size_t> widths;
        for (; cols >= kMinGridColumns; --cols) {
            widths.assign(cols, 0);
            for (std::size_t i = 0; i < n; ++i) {
                const std::size_t cell_w = m_cells[i].size() + kCellPunctWidth;
                std::size_t& w = widths[i % cols];
                w = cell_w > w ? cell_w : w;
            }
            std::size_t total = inner + (cols - 1);  // the space following each column's comma
            for (const std::size_t w : widths) {
                total += w;
            }
            if (total <= m_width) {
                break;
            }
        }
        if (cols < kMinGridColumns) {
            return false;  // not even two columns fit -> one entry per line reads better
        }
        render_grid(cols, widths, all_numeric);
        return true;
    }

    // Emit the collected cells as `cols` aligned columns, row-major so index order still reads
    // left-to-right. Padding is only ever written BEFORE a cell, so no line gains trailing spaces.
    void render_grid(std::size_t cols, const std::vector<std::size_t>& widths, bool all_numeric) {
        const std::size_t n = m_cells.size();
        m_out << '[';
        ++m_indent;
        const std::size_t inner = static_cast<std::size_t>(m_indent) * kIndentWidth;
        std::size_t pos = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t col = i % cols;
            if (col == 0) {
                newline();
                pos = inner;
            }
            std::size_t start = inner;
            for (std::size_t k = 0; k < col; ++k) {
                start += widths[k] + 1;
            }
            for (; pos < start; ++pos) {
                m_out << ' ';
            }
            const std::string& cell = m_cells[i];
            if (all_numeric) {
                // Right-align on width+comma uniformly, so the final cell (which has no comma) still
                // lines its digits up with the column above it.
                for (std::size_t s = cell.size() + kCellPunctWidth; s < widths[col]; ++s) {
                    m_out << ' ';
                    ++pos;
                }
            }
            m_out << cell;
            pos += cell.size();
            if (i + 1 < n) {
                m_out << ',';
                ++pos;
            }
        }
        --m_indent;
        newline();
        m_out << ']';
        m_column = static_cast<std::size_t>(m_indent) * kIndentWidth + 1;  // +1: the close bracket
        m_cells.clear();
        m_cells.shrink_to_fit();  // don't retain a large array's cells for the Writer's lifetime
    }

    static constexpr std::size_t kIndentWidth = 2;   // columns per nesting level (a 2-space indent)
    static constexpr std::size_t kMaxIndent = 1024;  // clamp for DumpOptions::indent (see the ctor)
    static constexpr std::size_t kCellPunctWidth = 1;  // a grid cell's trailing ','
    static constexpr std::size_t kMinGridColumns =
        2;  // below this, one entry per line reads better
    static constexpr std::size_t kMaxGridCells =
        4096;  // collection caps -- an array past either of
    static constexpr std::size_t kMaxGridBytes =
        std::size_t{64} * 1024;                       // these stays one-per-line
    static constexpr std::size_t kKeyPunctWidth = 4;  // a `"key": `'s two quotes + colon + space
    static constexpr std::size_t kEmptyGroupChars =
        2;  // an empty group's compact form is just `[]`/`{}`

    // A Writer wraps a caller-owned ostream for its lifetime (like a stream manipulator); the
    // reference is the point of the type.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    std::ostream& m_out;       // the real output
    std::ostream* m_sink;      // where os()/emit go now: &m_out, or &m_buf during a compact probe
    std::ostringstream m_buf;  // scratch for the compact probe
    std::size_t m_width;       // line-width budget
    const std::vector<std::string_view>*
        m_skip;               // caller's skip paths (DumpOptions::skip), or null
    std::size_t m_avail = 0;  // remaining width for the current compact probe
    std::size_t m_column;  // current column on the real output's line (set from the start indent)
    int m_indent;          // current nesting depth (starts at DumpOptions::indent)
    bool m_compact = false;
    bool m_collect = false;     // at a cell boundary: entry_sep closes a cell instead of separating
    bool m_collecting = false;  // anywhere inside a grid collection, nested groups included
    std::string m_path;         // current dotted path prefix (no trailing dot)
    std::vector<std::size_t> m_path_stack;  // saved m_path lengths, for pop_path()
    std::vector<std::string> m_cells;       // the array entries collected for a grid
    std::size_t m_cell_bytes = 0;           // their total size, against kMaxGridBytes
};

// The extension point the generated headers specialize, one per message type. DEFINED, not merely
// declared, so a user who forgot the `--dump` header or passed a streaming type reads a sentence
// instead of "incomplete type 'dumper<...>' used in nested name specifier".
template <class T>
struct dumper {
    static_assert(
        sizeof(T) == 0,
        "rapidproto::dump takes an arena message by reference and needs its .rp.dump.hpp, "
        "which rapidprotoc --dump writes");
};

}  // namespace rapidproto::dump_detail

namespace rapidproto {

// Options for rapidproto::dump. An integer converts, so `dump(m, 120)` sets the width only.
struct DumpOptions {
    std::size_t width = dump_detail::Writer::kDefaultWidth;  // line-width budget
    std::size_t indent = 0;  // nesting level to start at (each level = 2 columns)
    // Qualified field paths to omit, e.g. {"people.email"}. A path names a message/container field to
    // drop its whole subtree. Views must outlive the dump call.
    std::vector<std::string_view> skip;

    DumpOptions() = default;
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): `dump(m, 120)`.
    DumpOptions(std::size_t width_) : width(width_) {}
};

// Dump a decoded arena message as JSON-like debug text. Needs the schema's `--dump` header included;
// see docs/dumper.md. No stream setup: every value is formatted into characters by the runtime, so
// the text is identical whatever locale or format flags the caller's stream carries.
template <class T>
[[nodiscard]] std::string dump(const T& m, const DumpOptions& opts = {}) {
    std::ostringstream ss;
    dump_detail::Writer w(ss, opts.width, opts.indent, &opts.skip);
    dump_detail::dumper<T>::write(m, w);
    return ss.str();
}

template <class T>
void dump(std::ostream& os, const T& m, const DumpOptions& opts = {}) {
    os.width(0);
    dump_detail::Writer w(os, opts.width, opts.indent, &opts.skip);
    dump_detail::dumper<T>::write(m, w);
}

}  // namespace rapidproto
