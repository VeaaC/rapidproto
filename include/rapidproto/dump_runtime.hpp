// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The runtime of the debug dumpers that `rapidprotoc --dump` generates. rapidproto::dump prints a
// decoded arena message as JSON-like text, returned as a std::string or written to a std::ostream,
// with DumpOptions for the line width, the starting indent and fields to leave out. The generated
// dumpers build on dump_detail: a writer per kind of value (bool, integers, float and double,
// escaped strings, bytes as lowercase hex) and Writer, which lays the text out to the line width.
//
// Each value is formatted here and written to the stream as characters, never with `operator<<` on
// the value, so the caller's locale and format flags don't change the text. dump(os, ...) clears a
// pending std::setw and leaves the stream's flags and locale as they were.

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

// Everything in dump_detail is internal; the supported API is rapidproto::dump and
// rapidproto::DumpOptions, at the end of this file. Generated dumpers call into dump_detail
// (Writer, the write_* functions, is_positive_zero, and the enum-name tables the generator puts in
// this namespace), so it changes along with the generator.
namespace detail {

// The 16 lowercase hex digits, as a std::string_view, since the strict checks flag a C array. A
// nibble, 0 to 15, always indexes within it.
inline constexpr std::string_view kHexDigits = "0123456789abcdef";
inline constexpr unsigned kNibbleBits = 4;         // bits per hex digit
inline constexpr unsigned kNibbleMask = 0xF;       // low nibble
inline constexpr unsigned kFirstPrintable = 0x20;  // below this, JSON needs a \u00XX escape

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

// Classifies a float or double by its exponent bits, not with std::isnan and std::isinf, which fold
// to `false` under -ffast-math or -ffinite-math-only. A generated dump header is compiled with the
// user's flags, and a bare `nan` or `inf` in the output would not be JSON.
template <class T>
FloatClass classify(T value) {
    // First, so an unsupported type such as long double fails here and not with a shift-count
    // overflow below.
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

// A finite `value` as text that reads back to the same bits, in as few digits as this search finds.
// It starts at digits10, so 0.1 stays "0.1", and adds a digit until the text reads back unchanged,
// which it always does by max_digits10; 3.141592653589793 keeps all 16 digits. The text isn't
// always the shortest possible: the search never goes below digits10 and only produces the
// correctly rounded form at each width, so a subnormal or an exact power of two can come out wider,
// such as 4.94065645841247e-324 for 5e-324. std::to_chars would give the shortest text, but not
// every supported standard library has it for floats, and a fallback would make the text differ
// by toolchain.
//
// Both the rendering and the read-back use the classic locale, since an imbued one could write ','
// as the decimal separator. The read-back's failbit differs between standard libraries, so the loop
// compares the value read back: libc++ sets failbit for a subnormal it reads correctly. The one
// failbit state it does heed is libstdc++ reading the 15- or 16-digit text of a double's +/-max(),
// which rounds past the largest double, as +/-max(); other readers take that text as infinity.
//
// A program linked with -ffast-math or -Ofast flushes subnormals to zero, and there a subnormal
// float prints as 0; doubles are unaffected.
template <class T>
std::string round_trip_text(T value) {
    static_assert(std::is_floating_point_v<T>, "float/double only");
    // Compared as bits rather than with ==, which would accept text that turned -0.0 into 0.0.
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
        // libstdc++'s clamp of an overflowing +/-max() (see above).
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

// Whether a float or double is +0.0, tested on its bits so that -0.0 isn't. Generated dumpers leave
// out a field without presence when it holds its default, and they ask this rather than `== 0.0`,
// which is true for -0.0 too. Protobuf treats -0.0 as set: it serializes the field and its JSON
// keeps the sign.
template <class T>
bool is_positive_zero(T value) {
    static_assert(std::is_floating_point_v<T>, "float/double only");
    return detail::float_bits(value) == 0;
}

// Writes `true` or `false`. It writes a string literal, so the stream's boolalpha flag doesn't
// matter. Relying on the caller's flags wouldn't work anyway: Writer renders a group into a scratch
// buffer first, which doesn't have them.
inline void write_bool(std::ostream& os, bool value) {
    os << (value ? "true" : "false");
}

// Writes an integer in decimal. The digits are formed here and written unformatted, so nothing set
// on the stream applies. `operator<<` would honor std::hex, which sticks to the stream once set,
// std::showpos and the locale's digit grouping ("1.234.567.890" under a German one).
template <class T>
void write_int(std::ostream& os, T value) {
    static_assert(std::is_integral_v<T>, "write_int renders the integral types");
    using Unsigned = std::make_unsigned_t<T>;
    constexpr Unsigned kRadix = 10;
    constexpr std::size_t kMaxChars = 24;  // 20 digits of a uint64 plus a sign, rounded up

    auto magnitude = static_cast<Unsigned>(value);
    const bool negative = std::is_signed_v<T> && value < 0;
    if (negative) {
        // Negated as unsigned, since `-value` overflows for the most negative T.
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

// Writes a float or double as JSON. A finite value gets enough digits to read back exactly, where
// the stream's default of 6 would lose precision, though not always the fewest possible (see
// round_trip_text). NaN and the infinities have no JSON number form and print as protobuf's JSON
// does: "NaN", "Infinity" and "-Infinity", in quotes.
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

// Writes `s` as the body of a JSON string, without the quotes. Escapes the quote, the backslash and
// control characters, and copies every other byte as it is. Valid UTF-8 passes through, and so does
// invalid UTF-8, which leaves the text invalid JSON.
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
                if (uc < detail::kFirstPrintable) {  // another control character: \u00XX
                    os << "\\u00" << detail::hex_high(uc) << detail::hex_low(uc);
                } else {
                    os << ch;
                }
        }
    }
}

// Writes `s` as lowercase hex, two characters per byte.
inline void write_hex(std::ostream& os, std::string_view s) {
    for (const char ch : s) {
        const auto uc = static_cast<unsigned char>(ch);
        os << detail::hex_high(uc) << detail::hex_low(uc);
    }
}

// Lays the JSON-like text out to a line width. Each object or array is a group(): the Writer first
// renders it on one line into a scratch buffer and splices that in if it fits in what is left of
// the line. Otherwise it writes the group one entry per line, two spaces deeper, and each entry
// makes its own one-line attempt. So a group breaks only when it, or something inside it, doesn't
// fit, and its ancestors break with it. An array tries a grid of aligned columns (try_grid) before
// one entry per line.
//
// An attempt stops writing once it can't succeed: a one-line attempt when it passes the width
// left on the line, a grid attempt when a cell is wider than the line or the cells pass the
// collection caps. After that, a nested group writes nothing, begin_field() skips its field,
// string() and bytes() write only enough to fail the attempt, and generated loops over repeated
// and map fields stop. So a dump costs about the size of its output, plus the line width for each
// group that breaks into lines, plus, for an array whose grid fails, up to its one-line length
// (at most kMaxGridBytes).
class Writer {
public:
    static constexpr std::size_t kDefaultWidth = 120;  // the default line width

    // `width` is the line width, `start_indent` the nesting level the text starts at, and `skip`
    // the paths to leave out (DumpOptions::skip), or null.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    explicit Writer(std::ostream& os, std::size_t width = kDefaultWidth,
                    std::size_t start_indent = 0,
                    const std::vector<std::string_view>* skip = nullptr)
        // A deeper start indent leaves less of the width. The indent is clamped to kMaxIndent, so
        // the cast to int is defined and newline() can't print billions of spaces.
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

    // Where generated code writes a value: the scratch buffer during an attempt, the caller's
    // stream otherwise.
    std::ostream& os() noexcept { return *m_sink; }

    // True once the current attempt can't succeed. Generated loops over repeated and map fields
    // check it and stop. While try_grid collects cells, that is when grid_capped() rules the grid out.
    bool overflowed() noexcept {
        if (m_collecting) {
            return grid_capped();
        }
        return m_compact && static_cast<std::size_t>(m_buf.tellp()) > m_avail;
    }

    // Writes a string value, quoted and escaped. If the whole string can't fit in the current
    // attempt, writes only enough of it to fail the attempt, so a long string isn't rendered once
    // for every group around it.
    void string(std::string_view s) {
        const std::size_t room = attempt_room();
        if (s.size() + 2 > room) {
            s = s.substr(0, room);
        }
        *m_sink << '"';
        write_json_escaped(*m_sink, s);
        *m_sink << '"';
    }

    // Writes a bytes value as quoted hex, cut short in an attempt like string().
    void bytes(std::string_view s) {
        const std::size_t room = attempt_room();
        if (2 * s.size() + 2 > room) {
            s = s.substr(0, room);
        }
        *m_sink << '"';
        write_hex(*m_sink, s);
        *m_sink << '"';
    }

    // Writes the `"key": ` before an object entry's value.
    void key(std::string_view name) {
        *m_sink << '"' << name << "\": ";
        if (!m_compact) {
            m_column += name.size() + kKeyPunctWidth;  // the two quotes, the colon, and the space
        }
    }

    // Writes the separator before an entry: `, ` on one line, or `,`, a newline and the indent when
    // broken into lines. `first` is the group's own flag, which this clears; the first entry gets
    // no comma, and on one line no space either.
    void entry_sep(bool& first) {
        m_entered = true;
        if (m_compact) {
            // Collecting grid cells: an entry boundary closes the cell being built instead of
            // writing a separator, which render_grid supplies. try_grid closes the last cell once
            // body() returns.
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

    // ── Leaving fields out by path ───────────────────────────────────────────────────────────────
    // Generated dumpers call begin_field() for every field except the has_unknown_fields entry. A
    // field whose dotted path from the dumped message, such as "people.address.city", is in the
    // skip list is left out, with no separator, key or value. push_path() and pop_path() track the
    // path through message, repeated-message and map fields; other fields need no push.

    // Whether the caller listed the current path plus `leaf` to skip.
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

    // Starts an object entry. Returns false and writes nothing if its path is listed to skip, or
    // during an attempt that has already failed; otherwise writes the separator and the `"key": `
    // and returns true for the caller's value.
    bool begin_field(bool& first, std::string_view name) {
        if (skipped(name)) {
            return false;
        }
        if (m_compact && overflowed()) {
            m_entered = true;  // the group isn't empty, but a failed attempt needs no more of it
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

    // Writes an object or array whose entries `body` writes: on one line if it fits, broken into
    // lines if not. Inside an attempt it renders straight into the scratch buffer. `body` can run
    // three times, for the one-line attempt, for try_grid's collection and for the broken-up text,
    // so it is taken by const reference and never moved from.
    template <class Body>
    void group(char open_ch, char close_ch, const Body& body) {
        if (m_compact) {
            if (overflowed()) {
                return;  // the attempt has already failed, so the body would only be thrown away
            }
            // A nested group's entries aren't cells of the array being collected. Suspend
            // collection, so only the collecting body's entry_sep calls close a cell.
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
        m_entered = false;
        *m_sink << open_ch;
        body();
        *m_sink << close_ch;
        m_compact = false;
        m_sink = &m_out;
        const std::string s = m_buf.str();
        if (s.size() <= avail) {  // the one-line form fits: splice it in
            m_out << s;
            m_column += s.size();
            return;
        }
        // Too wide: break it into lines. An empty group still closes on the same line.
        const bool any = m_entered;
        // An array gets one more try before one entry per line: as many aligned columns as fit. An
        // object never does, since its `"key": value` entries read worse in columns. An array of
        // objects still can, as each element is one whole cell.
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
    // ── Grid layout (arrays only) ────────────────────────────────────────────────────────────────
    // An array too wide for one line can go in aligned columns instead of one entry per line:
    // collect each entry as a cell (entry_sep marks where one ends), then use the most columns that
    // fit. A cell that spans lines or is wider than the line, an array past a collection cap, or
    // room for fewer than two columns means one entry per line after all.

    // How many more characters make the current attempt fail, which is what is left of its budget
    // plus one: the width left on the line, or for a grid, the line width for this cell and the
    // collection's byte cap. Unlimited outside an attempt.
    std::size_t attempt_room() noexcept {
        if (!m_compact) {
            return std::numeric_limits<std::size_t>::max();
        }
        const auto cell = static_cast<std::size_t>(m_buf.tellp());
        if (!m_collecting) {
            return cell <= m_avail ? m_avail - cell + 1 : 0;
        }
        const std::size_t total = m_cell_bytes + cell;
        const std::size_t total_room = total <= kMaxGridBytes ? kMaxGridBytes - total + 1 : 0;
        const std::size_t cell_room = cell <= m_cell_limit ? m_cell_limit - cell + 1 : 0;
        return total_room < cell_room ? total_room : cell_room;
    }

    // Whether the grid is ruled out: a cell wider than the line, counting the one still being
    // built, or more cells or bytes than the collection caps. Generated loops ask it to stop early
    // and try_grid to reject the grid. Once true it stays true while collecting, so a loop that
    // stopped always gets its grid rejected, and a cut-short set of cells never reaches
    // render_grid.
    bool grid_capped() noexcept {
        const auto cell = static_cast<std::size_t>(m_buf.tellp());
        return m_cell_too_wide || cell > m_cell_limit || m_cells.size() > kMaxGridCells ||
               m_cell_bytes + cell > kMaxGridBytes;
    }

    // Close the cell currently in the scratch buffer and start a new one.
    void push_cell() {
        std::string cell = m_buf.str();
        m_cell_too_wide = m_cell_too_wide || cell.size() > m_cell_limit;
        m_cell_bytes += cell.size();
        m_cells.push_back(std::move(cell));
        m_buf.str(std::string());
        m_buf.clear();
    }

    // Whether a cell looks like a number. Numeric columns are right-aligned so digits line up by
    // place value; anything else (strings, bools, nested objects) is left-aligned.
    static bool numeric_cell(std::string_view s) noexcept {
        if (s.empty() || (s.front() != '-' && (s.front() < '0' || s.front() > '9'))) {
            return false;
        }
        // Covers ints, decimals and scientific notation; a bool or a quoted string fails the
        // leading check above. Character-set based so this header stays free of <algorithm>.
        return s.find_first_not_of("0123456789+-.eE") == std::string_view::npos;
    }

    // Collects the array's entries and writes them as a grid. Returns false, having written
    // nothing, if a grid won't work; the caller then runs `body` again for one entry per line.
    template <class Body>
    bool try_grid(const Body& body) {
        m_cells.clear();
        m_cell_bytes = 0;
        // A cell wider than the line can't be in any grid.
        const std::size_t line = static_cast<std::size_t>(m_indent + 1) * kIndentWidth;
        m_cell_limit = m_width > line ? m_width - line : 0;
        m_cell_too_wide = false;
        m_buf.str(std::string());
        m_buf.clear();
        m_sink = &m_buf;
        m_compact = true;
        m_collect = true;
        // Unlike m_collect, this stays set inside nested groups. While it is set, overflowed()
        // asks grid_capped(), so a cell is cut short only once the grid is ruled out.
        m_collecting = true;
        body();
        m_collecting = false;
        m_collect = false;
        m_compact = false;
        m_sink = &m_out;
        push_cell();  // body() returning ends the last entry
        // A cap stopped the collection part-way, so the cells are incomplete, and rendering them
        // would silently drop elements.
        if (grid_capped()) {
            return false;
        }
        bool all_numeric = true;
        for (const std::string& cell : m_cells) {
            // Values are escaped (a newline becomes \n) and nested groups stay on one line here, so
            // no cell should span lines. One that did would make the grid unreadable, so check.
            if (cell.find('\n') != std::string::npos) {
                return false;
            }
            all_numeric = all_numeric && numeric_cell(cell);
        }
        const std::size_t n = m_cells.size();
        const std::size_t inner = static_cast<std::size_t>(m_indent + 1) * kIndentWidth;
        // A column takes its widest cell plus that cell's ',', and one space separates columns, so
        // each takes at least kCellPunctWidth + 1, which caps how many could fit.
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
            return false;  // not even two columns fit: one entry per line reads better
        }
        render_grid(cols, widths, all_numeric);
        return true;
    }

    // Writes the collected cells in `cols` aligned columns, row by row, so the elements still read
    // left to right. Padding only ever goes before a cell, so no line ends in spaces.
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
                // Right-align every cell as if a comma followed it, so the last cell, which has
                // none, still lines its digits up with the column above it.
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

    static constexpr std::size_t kIndentWidth = 2;   // columns per nesting level
    static constexpr std::size_t kMaxIndent = 1024;  // clamp for DumpOptions::indent (see the ctor)
    static constexpr std::size_t kCellPunctWidth = 1;  // a grid cell's trailing ','
    static constexpr std::size_t kMinGridColumns = 2;  // fewer read worse than one per line
    // The collection caps: an array with more cells or bytes than this stays one entry per line.
    static constexpr std::size_t kMaxGridCells = 4096;
    static constexpr std::size_t kMaxGridBytes = std::size_t{64} * 1024;
    static constexpr std::size_t kKeyPunctWidth = 4;  // the quotes, colon and space of `"key": `

    // The caller's stream, held for the Writer's lifetime.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    std::ostream& m_out;
    std::ostream* m_sink;      // where values go now: &m_out, or &m_buf during an attempt
    std::ostringstream m_buf;  // the scratch buffer for an attempt
    std::size_t m_width;       // the line width
    const std::vector<std::string_view>*
        m_skip;               // the caller's skip paths (DumpOptions::skip), or null
    std::size_t m_avail = 0;  // the width left for the current one-line attempt
    std::size_t m_column;     // current column on the caller's stream (starts at the start indent)
    int m_indent;             // current nesting depth (starts at DumpOptions::indent)
    bool m_compact = false;   // rendering an attempt into m_buf
    bool m_collect = false;   // at a cell boundary: entry_sep closes a cell instead of separating
    bool m_collecting = false;  // anywhere inside a grid collection, nested groups included
    bool m_entered = false;     // the current attempt has seen an entry: its group isn't empty
    std::string m_path;         // current dotted path prefix (no trailing dot)
    std::vector<std::size_t> m_path_stack;  // saved m_path lengths, for pop_path()
    std::vector<std::string> m_cells;       // the array entries collected for a grid
    std::size_t m_cell_bytes = 0;           // their total size, against kMaxGridBytes
    std::size_t m_cell_limit = 0;           // the widest cell a grid could hold
    bool m_cell_too_wide = false;           // a collected cell was wider than m_cell_limit
};

// What the generated dump headers specialize, once per message type. It is defined rather than only
// declared, so dumping a type without its `--dump` header, or a streaming type, fails with the
// message below instead of "incomplete type 'dumper<...>' used in nested name specifier".
template <class T>
struct dumper {
    static_assert(
        sizeof(T) == 0,
        "rapidproto::dump takes an arena message by reference and needs its .rp.dump.hpp, "
        "which rapidprotoc --dump writes");
};

}  // namespace rapidproto::dump_detail

namespace rapidproto {

// Options for rapidproto::dump. An integer converts to options with that width, so `dump(m, 120)`
// sets the width alone.
struct DumpOptions {
    std::size_t width = dump_detail::Writer::kDefaultWidth;  // the line width, 120 by default
    std::size_t indent = 0;  // the nesting level the text starts at, 2 columns per level
    // Fields to leave out, by dotted path from the dumped message, such as "people.email". Naming a
    // message, repeated or map field leaves all of it out. A bare name matches a top-level field
    // only. A oneof's name, a map key or a path that names no field matches nothing and is ignored.
    // The views must stay valid until dump returns.
    std::vector<std::string_view> skip;

    DumpOptions() = default;
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): `dump(m, 120)`.
    DumpOptions(std::size_t width_) : width(width_) {}
};

// Returns a decoded arena message as JSON-like text for debugging. Needs the schema's `--dump`
// header; see docs/dumper.md.
template <class T>
[[nodiscard]] std::string dump(const T& m, const DumpOptions& opts = {}) {
    std::ostringstream ss;
    dump_detail::Writer w(ss, opts.width, opts.indent, &opts.skip);
    dump_detail::dumper<T>::write(m, w);
    return ss.str();
}

// Writes the same text to `os`. It clears a pending std::setw first. The stream's locale and format
// flags don't affect the text, and the dump leaves them as they were.
template <class T>
void dump(std::ostream& os, const T& m, const DumpOptions& opts = {}) {
    os.width(0);
    dump_detail::Writer w(os, opts.width, opts.indent, &opts.skip);
    dump_detail::dumper<T>::write(m, w);
}

}  // namespace rapidproto
