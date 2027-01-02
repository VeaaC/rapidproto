// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The runtime that generated arena decoders depend on, built on runtime.hpp's wire readers. An
// arena decoder decodes the whole message into an Arena and returns a read-only message. Strings
// and bytes point into the input without a copy, so the message is valid only while both the arena
// and the input are alive; decode_owned keeps all three together. Besides the decode helpers, this
// header holds:
//   - Arena, the memory decoded messages live in.
//   - ArenaString, the storage of a string or bytes field.
//   - ArrayView, StringArrayView and MapView, which repeated and map accessors return.
//   - ArenaDecodeError and its to_string, which say why a decode failed.
//   - decode_owned, a decode that owns its input and arena.
//
// Only trivially destructible objects go into an Arena (create and allocate_array check it), so no
// destructor ever runs: reset() rewinds, and destroying the Arena frees everything at once.

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "rapidproto/runtime.hpp"

namespace rapidproto {

// How deep sub-messages may nest under the top-level message; each declared group adds a level too.
// One level more fails with RecursionTooDeep. kMaxGroupDepth, in runtime.hpp, separately limits how
// deep groups nest directly inside one another, and is checked first.
inline constexpr int kMaxDecodeDepth = 100;

// ── Arena ────────────────────────────────────────────────────────────────────────────────────────
// The memory decoded messages live in. It hands out aligned, uninitialized memory from a list of
// chunks, each twice the size of the one before up to kMaxChunk, or the size of a larger request.
// reset() keeps the memory for reuse, merging the heap chunks into one, and destroying the Arena
// frees it. Not thread-safe. An allocation returns nullptr when the heap is out of memory, when it
// would pass the capacity limit, or when its size can't be represented, and a decode reports that
// as ArenaDecodeError::OutOfMemory.
class Arena {
public:
    Arena() noexcept = default;
    // Starts on a buffer the caller owns and keeps alive while the arena and its messages are in
    // use. The arena never frees it and uses the heap only once it is full. A null buffer, or one
    // no larger than alignof(std::max_align_t), is ignored. The arena may skip a few bytes at the
    // start to align it; the chunk bookkeeping lives in the Arena, not in the buffer.
    Arena(void* buffer, std::size_t size) noexcept {
        if (buffer != nullptr && size > kMaxAlign) {
            adopt_buffer(buffer, size);
        }
    }
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    Arena(Arena&&) = delete;
    Arena& operator=(Arena&&) = delete;
    ~Arena() = default;  // chunks are RAII (unique_ptr storage); nothing to free by hand

    // `bytes` of uninitialized memory aligned to `align`, which must be a power of two, or nullptr
    // when the arena can't provide them (see above).
    void* allocate(std::size_t bytes, std::size_t align) noexcept {
        assert(align != 0 && (align & (align - 1)) == 0 && "align must be a power of two");
        char* const p = align_up(m_cur, align);
        // Compare sizes, never form `p + bytes`: that pointer is UB on an empty arena (p is null)
        // or when `bytes` is a huge untrusted value (it points past the end of the object).
        if (m_cur != nullptr && p <= m_limit && bytes <= static_cast<std::size_t>(m_limit - p)) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): the allocation
            m_cur = p + bytes;  // fits in the current chunk; p + bytes is now in-bounds
            m_used += bytes;
            return p;
        }
        return allocate_slow(bytes, align);
    }

    // Uninitialized memory for `n` objects of a trivially destructible T, or nullptr when `n` is 0,
    // when `n * sizeof(T)` would overflow, or when allocate fails.
    template <class T>
    T* allocate_array(std::size_t n) noexcept {
        static_assert(std::is_trivially_destructible_v<T>,
                      "Arena::allocate_array takes only trivially destructible types");
        if (n == 0 || n > SIZE_MAX / sizeof(T)) {  // reject zero and a count that would overflow
            return nullptr;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bump-allocated typed storage
        return reinterpret_cast<T*>(allocate(n * sizeof(T), alignof(T)));
    }

    // Constructs a trivially destructible T in the arena and returns it, or nullptr when allocate
    // fails. The object lasts until the arena is reset or destroyed; nothing frees it on its own.
    template <class T, class... Args>
    T* create(Args&&... args) noexcept {
        static_assert(std::is_trivially_destructible_v<T>,
                      "Arena::create takes only trivially destructible types");
        void* const mem = allocate(sizeof(T), alignof(T));
        if (mem == nullptr) {
            return nullptr;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): arena-owned, see above
        return ::new (mem) T(std::forward<Args>(args)...);
    }

    // Shrinks the latest allocation, `ptr` of `old_bytes`, to `new_bytes` and takes back the rest.
    // Does nothing unless that allocation lies in the current chunk and still ends where the
    // arena's next one would start, that is, nothing was allocated since. `old_bytes` must be its
    // real size: a wrong one that happens to reach that point would hand live memory out again.
    //
    // A packed varint field uses this to trim an array sized for one element per byte back to the
    // element count.
    void shrink_last(void* ptr, std::size_t old_bytes, std::size_t new_bytes) noexcept {
        if (ptr == nullptr || new_bytes > old_bytes || !is_last(ptr, old_bytes)) {
            return;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): within the last block
        m_cur = static_cast<char*>(ptr) + new_bytes;
        m_used -= (old_bytes - new_bytes);
    }

    // Grows the latest allocation, `ptr` of `old_bytes`, to `new_bytes` where it lies and returns
    // true. Returns false and changes nothing if `ptr` is null, if `new_bytes` is less than
    // `old_bytes`, if that allocation doesn't lie in the current chunk and end where the arena's
    // next one would start, or if the chunk has no room for the rest. `old_bytes` may be less than
    // the allocation's real size, which only makes the call return false, but never more: a larger
    // size that happens to end there would hand live memory out again.
    //
    // arena_detail::grow_array calls it before it allocates a larger array and copies. A packed
    // varint field passes less than the real size after a trim that took nothing back.
    bool extend_last(void* ptr, std::size_t old_bytes, std::size_t new_bytes) noexcept {
        if (ptr == nullptr || new_bytes < old_bytes || !is_last(ptr, old_bytes) ||
            new_bytes - old_bytes > static_cast<std::size_t>(m_limit - m_cur)) {
            return false;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): up to m_limit, checked
        m_cur += new_bytes - old_bytes;
        m_used += new_bytes - old_bytes;
        return true;
    }

    // Rewinds to the first chunk and keeps the memory for the decodes that follow. Every message
    // decoded into the arena becomes invalid. If the arena holds two or more heap chunks, reset()
    // frees them and allocates one chunk of their combined size in their place, behind the seed
    // buffer if there is one; bytes_reserved() doesn't change. If the heap can't provide that
    // chunk, the arena is left with its seed buffer, or nothing, and grows again when a decode
    // needs more.
    void reset() noexcept {
        // Two heap chunks put at least one in m_more. So does the seed buffer with one heap chunk,
        // which coalesce() leaves alone.
        if (!m_more.empty()) {
            coalesce();
        }
        m_used = 0;
        m_cursor = 0;
        if (m_live) {
            m_start = m_head.data;
            m_cur = m_head.data;
            m_limit = m_head.limit;
        } else {
            m_start = nullptr;
            m_cur = nullptr;
            m_limit = nullptr;
        }
    }

    // The bytes handed out since the last reset.
    [[nodiscard]] std::size_t bytes_used() const noexcept { return m_used; }
    // The memory the arena holds, a seed buffer included.
    [[nodiscard]] std::size_t bytes_reserved() const noexcept { return m_reserved; }

    // Limits the memory the arena may hold, as bytes_reserved() counts it. A chunk that would pass
    // the limit shrinks to what is left under it; when that is too small for the allocation, the
    // allocation fails like running out of memory, and the decode fails with
    // ArenaDecodeError::OutOfMemory. There is no limit by default; set one before decoding
    // untrusted input. A limit no larger than a seed buffer keeps the arena off the heap. A packed
    // varint field reserves one element per byte of the field and trims the array afterwards. With
    // 64-bit elements that's 8 bytes of arena per byte, and the trim leaves bytes_reserved() where
    // the reservation put it.
    void set_capacity_limit(std::size_t max_reserved_bytes) noexcept { m_cap = max_reserved_bytes; }

private:
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic, cppcoreguidelines-avoid-c-arrays,
    // modernize-avoid-c-arrays): the arena does checked pointer arithmetic over raw byte chunks and
    // owns each as a unique_ptr<char[]>, since std::array can't be sized at run time and
    // vector<char> would zero every page.

    // One block of memory. `storage` owns it, or is null for the caller's seed buffer, which the
    // arena leaves alone. `data` and `limit` bound the usable part; `data` is aligned to kMaxAlign.
    struct Chunk {
        std::unique_ptr<char[]> storage;  // null => caller-owned seed buffer (not freed)
        char* data = nullptr;             // first usable byte (kMaxAlign-aligned)
        char* limit = nullptr;            // one past the last usable byte
    };

    static constexpr std::size_t kMaxAlign = alignof(std::max_align_t);
    static constexpr std::size_t kDefaultChunk = 4096;
    // Chunk sizes double up to this and then stay. The last chunk is half empty on average, so if
    // chunks kept doubling, the memory held but unused would grow with the arena; this keeps it
    // constant. 96 KiB plus the alignment slack stays under glibc's default 128 KiB mmap threshold,
    // so a chunk comes from the heap rather than from an mmap and munmap pair.
    static constexpr std::size_t kMaxChunk = std::size_t{96} * 1024;

    // NOLINTNEXTLINE(readability-non-const-parameter): the result points into p's writable buffer;
    // a const char* parameter would only cast the const away through the integer.
    static char* align_up(char* p, std::size_t align) noexcept {
        const auto addr = reinterpret_cast<std::uintptr_t>(p);  // NOLINT(*-reinterpret-cast)
        const auto aligned = (addr + (align - 1)) & ~(static_cast<std::uintptr_t>(align) - 1);
        // NOLINTNEXTLINE(performance-no-int-to-ptr,cppcoreguidelines-pro-type-reinterpret-cast)
        return reinterpret_cast<char*>(aligned);
    }

    // Whether the `bytes` at `ptr`, a block from this arena, end where the next allocation would
    // start, inside the current chunk. A block that ends at the start of the current chunk lies in
    // an earlier one: trimming it would let the next allocation run across both chunks, and
    // growing it would run the block itself across them.
    [[nodiscard]] bool is_last(const void* ptr, std::size_t bytes) const noexcept {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): the block's end
        return static_cast<const char*>(ptr) + bytes == m_cur && m_cur != m_start;
    }

    // Chunks by index: 0 is the inline head (the seed buffer or the first grown chunk), and 1..N
    // live in m_more. With the head inline, a seeded arena that never grows never uses the heap.
    Chunk& chunk(std::size_t i) noexcept { return i == 0 ? m_head : m_more[i - 1]; }
    [[nodiscard]] const Chunk& chunk(std::size_t i) const noexcept {
        return i == 0 ? m_head : m_more[i - 1];
    }
    [[nodiscard]] std::size_t chunk_count() const noexcept {
        return m_live ? 1 + m_more.size() : 0;
    }

    void adopt_buffer(void* buffer, std::size_t size) noexcept {
        char* const base = static_cast<char*>(buffer);
        m_head.storage = nullptr;  // caller owns it
        m_head.data = align_up(base, kMaxAlign);
        m_head.limit = base + size;
        m_live = true;
        advance_to(0);
        m_reserved += static_cast<std::size_t>(m_head.limit - m_head.data);
    }

    // allocate() when the current chunk is full. Not inlined: it runs once per chunk, and inlined
    // it would copy the chunk refill into every allocation site, the flattened decoders' included.
    RP_NOINLINE void* allocate_slow(std::size_t bytes, std::size_t align) noexcept {
        // Reuse the next already-allocated chunk (after a reset), else grow a fresh one.
        if (m_cursor + 1 < chunk_count() && fits(chunk(m_cursor + 1), bytes, align)) {
            advance_to(m_cursor + 1);
        } else if (bytes > SIZE_MAX - align || !grow(bytes + align)) {  // guard the bytes+align sum
            return nullptr;
        }
        char* const p = align_up(m_cur, align);
        m_cur = p + bytes;
        m_used += bytes;
        return p;
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): bytes then align, as in allocate()
    static bool fits(const Chunk& c, std::size_t bytes, std::size_t align) noexcept {
        char* const p =
            align_up(c.data, align);  // size comparison, never `p + bytes` (see allocate)
        return p <= c.limit && bytes <= static_cast<std::size_t>(c.limit - p);
    }

    void advance_to(std::size_t i) noexcept {
        m_cursor = i;
        const Chunk& c = chunk(i);
        m_start = c.data;
        m_cur = c.data;
        m_limit = c.limit;
    }

    bool grow(std::size_t min_usable) noexcept {
        // PTRDIFF_MAX guards against new[] throwing bad_array_new_length (which the nothrow form
        // does not suppress) and leaves room to round up and add the alignment slack below.
        if (min_usable > static_cast<std::size_t>(PTRDIFF_MAX) - 2 * kMaxAlign) {
            return false;  // too large to represent: fail as if out of memory
        }
        // Usable sizes are multiples of kMaxAlign, so each old chunk would start kMaxAlign-aligned
        // at its place in the chunk coalesce() makes. Then what fit in the old chunks fits in the
        // new one, for alignments up to kMaxAlign.
        const std::size_t need = round_up(min_usable);
        std::size_t cap = m_next_chunk < need ? need : m_next_chunk;
        const std::size_t room = m_reserved < m_cap ? m_cap - m_reserved : 0;
        // +kMaxAlign so align_up of the block base can never run past the end.
        if (cap + kMaxAlign > room) {
            // Past the capacity limit: take what is left under it, if that still holds the request.
            cap = room < kMaxAlign ? 0 : round_down(room - kMaxAlign);
            if (cap < need) {
                return false;  // fail as if out of memory
            }
        }
        const std::size_t raw = cap + kMaxAlign;
        Chunk c = heap_chunk(raw, raw);
        if (!c.storage) {
            return false;
        }
        m_reserved += static_cast<std::size_t>(c.limit - c.data);
        if (!m_live) {
            m_head = std::move(c);
            m_live = true;
            m_cursor = 0;
        } else {
            // Insert right after the current chunk (global index m_cursor+1 == m_more[m_cursor]),
            // so after a reset() the chunks that followed stay behind the new one for reuse.
            m_more.insert(m_more.begin() + static_cast<std::ptrdiff_t>(m_cursor), std::move(c));
            m_cursor += 1;
        }
        advance_to(m_cursor);
        if (m_next_chunk < kMaxChunk) {
            m_next_chunk <<= 1U;  // double up to kMaxChunk, then stay
            m_next_chunk = std::min(m_next_chunk, kMaxChunk);
        }
        return true;
    }

    static std::size_t round_up(std::size_t n) noexcept {
        return (n + kMaxAlign - 1) & ~(kMaxAlign - 1);
    }
    static std::size_t round_down(std::size_t n) noexcept { return n & ~(kMaxAlign - 1); }

    // A chunk over a new heap block of `raw` bytes, or a chunk with null storage when the heap is
    // out of memory. `data` is aligned up, and the usable size is the rest of the block rounded
    // down to a multiple of kMaxAlign, or `max_usable` if that is smaller. `raw` must exceed
    // kMaxAlign and be at most PTRDIFF_MAX (see grow).
    static Chunk heap_chunk(std::size_t raw, std::size_t max_usable) noexcept {
        std::unique_ptr<char[]> storage(
            new (std::nothrow) char[raw]);  // nothrow: null when out of memory
        Chunk c;
        if (storage) {
            char* const base = storage.get();
            c.data = align_up(base, kMaxAlign);
            const std::size_t usable = round_down(static_cast<std::size_t>(base + raw - c.data));
            c.limit = c.data + std::min(usable, max_usable);
            c.storage = std::move(storage);
        }
        return c;
    }

    // reset()'s merge of two or more heap chunks. It frees them first, so the arena never holds
    // them and the new chunk at once. The new chunk's usable size is their sum, so bytes_reserved()
    // stays the same and the capacity limit isn't checked. Not inlined, to keep reset() small.
    RP_NOINLINE void coalesce() noexcept {
        const bool seeded = m_live && !m_head.storage;
        const std::size_t first_heap = seeded ? 1 : 0;
        const std::size_t count = chunk_count();
        if (count < first_heap + 2) {
            return;  // the seed buffer and one heap chunk: nothing to merge
        }
        std::size_t usable = 0;
        for (std::size_t i = first_heap; i < count; ++i) {
            const Chunk& c = chunk(i);
            usable += static_cast<std::size_t>(c.limit - c.data);
        }
        if (usable > static_cast<std::size_t>(PTRDIFF_MAX) - kMaxAlign) {
            return;  // too large for one block: keep the chunks
        }
        m_more.clear();  // frees them but keeps the capacity, so push_back below doesn't allocate
        if (!seeded) {
            m_head = Chunk{};
            m_live = false;
        }
        m_reserved -= usable;
        Chunk c = heap_chunk(usable + kMaxAlign, usable);
        if (!c.storage) {
            return;  // out of memory: the arena goes on with its seed buffer, or empty
        }
        m_reserved += static_cast<std::size_t>(c.limit - c.data);
        if (seeded) {
            m_more.push_back(std::move(c));
        } else {
            m_head = std::move(c);
            m_live = true;
        }
    }

    char* m_start = nullptr;  // the current chunk's start, for is_last
    char* m_cur = nullptr;
    char* m_limit = nullptr;
    Chunk m_head;               // chunk 0, inline: seed buffer or the first grown chunk
    std::vector<Chunk> m_more;  // chunks 1..N (heap), empty until a second chunk is needed
    std::size_t m_cursor = 0;   // index of the current chunk
    bool m_live = false;        // is m_head initialized?
    std::size_t m_used = 0;
    std::size_t m_reserved = 0;
    std::size_t m_next_chunk = kDefaultChunk;
    std::size_t m_cap = SIZE_MAX;  // the capacity limit on m_reserved; SIZE_MAX means none
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic, cppcoreguidelines-avoid-c-arrays,
    // modernize-avoid-c-arrays)
};

// ── ArenaString ──────────────────────────────────────────────────────────────────────────────────
// A read-only string or bytes value that points into the input, without a copy, so its view() is
// valid as long as the input is. Trivially copyable and destructible.
//
// The pointer is kept in a char[8], read and written with memcpy, next to a uint32 length, so the
// cell is 12 bytes with alignment 4 and the layout planner can pack a string field next to 4-byte
// fields; a `const char*` member would align it to 8 and pad it to 16. A uint32 length is enough
// because the top-level decode rejects an input over UINT32_MAX bytes (rp_fail_input_too_large).
// arenagen's kStringSize must match the size; a static_assert there checks it.
// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays,
// bugprone-multi-level-implicit-pointer-conversion, bugprone-sizeof-expression): the pointer lives
// in a char[8], goes in and out through memcpy of `&ptr`, and sizeof is meant for the pointer.
class ArenaString {
public:
    ArenaString() noexcept = default;  // empty view

    // Points at `s` without a copy; `arena` is unused. A value longer than UINT32_MAX bytes gives
    // an empty string, which a decode never sees, since its whole input is shorter than that.
    static ArenaString make(ByteView s, Arena& arena) noexcept {
        (void)arena;
        ArenaString out;
        if (s.size() > UINT32_MAX) {
            return out;  // too long for 32 bits: empty (no decode input is this long)
        }
        const char* const p = s.data();
        std::memcpy(out.m_ptr, &p, sizeof p);
        out.m_len = static_cast<std::uint32_t>(s.size());
        return out;
    }

    // The pointer into the input, null only for a default-constructed ArenaString. A raw message
    // field uses that for presence: a present payload points into the input even when it is empty.
    [[nodiscard]] const char* data() const noexcept {
        const char* p = nullptr;
        std::memcpy(&p, m_ptr, sizeof p);
        return p;
    }
    [[nodiscard]] std::string_view view() const noexcept { return {data(), m_len}; }
    [[nodiscard]] std::size_t size() const noexcept { return m_len; }
    [[nodiscard]] bool empty() const noexcept { return m_len == 0; }

private:
    char m_ptr[8] = {};  // the pointer, as bytes, so the cell aligns to 4
    std::uint32_t m_len = 0;
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays,
// bugprone-multi-level-implicit-pointer-conversion, bugprone-sizeof-expression)
// NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)
static_assert(sizeof(ArenaString) == 12 && alignof(ArenaString) == 4 &&
              std::is_trivially_destructible_v<ArenaString>);

// ── ArrayView / MapView ──────────────────────────────────────────────────────────────────────────
// A read-only view of an array in the arena, which repeated-field accessors return. Like
// ArenaString, it keeps its pointer in a char[8] next to a uint32 count, so it is 12 bytes with
// alignment 4. The constructor narrows `size` to uint32 without a check. Counts fit because the
// top-level decode rejects an input over UINT32_MAX bytes and every element takes at least one
// byte of it.
// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays,
// cppcoreguidelines-pro-bounds-pointer-arithmetic): a 12-byte cell laid out by hand, its pointer
// copied through memcpy, and a span, which is pointer arithmetic.
template <class T>
class ArrayView {
public:
    ArrayView() noexcept = default;
    ArrayView(const T* data, std::size_t size) noexcept : m_size(static_cast<std::uint32_t>(size)) {
        std::memcpy(m_data, &data, sizeof data);
    }

    [[nodiscard]] const T* data() const noexcept {
        const T* p = nullptr;
        std::memcpy(&p, m_data, sizeof p);
        return p;
    }
    [[nodiscard]] std::size_t size() const noexcept { return m_size; }
    [[nodiscard]] bool empty() const noexcept { return m_size == 0; }
    // GCC 13 and later warn with -Wdangling-reference on `msg.field()[i]`: the accessor returns the
    // view by value, and GCC assumes the returned reference points into that temporary. It points
    // into the arena, which outlives both. Disabling the warning at this declaration silences it at
    // every call site. GCC 14's [[gnu::no_dangling]] would do the same for the class, but GCC 13
    // ignores that attribute. In exchange, indexing a view over storage that a temporary owns, as
    // in `make_owner().values()[0]`, doesn't warn either. data(), begin() and end() return
    // pointers, which the warning never covers.
#if defined(__GNUC__) && !defined(__clang__) && !defined(__NVCOMPILER) && __GNUC__ >= 13
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-reference"
#endif
    const T& operator[](std::size_t i) const noexcept { return data()[i]; }
#if defined(__GNUC__) && !defined(__clang__) && !defined(__NVCOMPILER) && __GNUC__ >= 13
#pragma GCC diagnostic pop
#endif
    [[nodiscard]] const T* begin() const noexcept { return data(); }
    [[nodiscard]] const T* end() const noexcept { return data() + m_size; }

private:
    char m_data[8] = {};  // the data pointer, as bytes (see the class comment)
    std::uint32_t m_size = 0;
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays,
// cppcoreguidelines-pro-bounds-pointer-arithmetic)
// NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)
static_assert(sizeof(ArrayView<int>) == 12 && alignof(ArrayView<int>) == 4 &&
              std::is_trivially_destructible_v<ArrayView<int>>);

// ── StringArrayView ──────────────────────────────────────────────────────────────────────────────
// What the accessor of a repeated string, bytes or raw message field returns: a read-only view of
// an ArenaString array in the arena that yields each element as a std::string_view into the input.
class StringArrayView {
public:
    StringArrayView() noexcept = default;
    explicit StringArrayView(ArrayView<ArenaString> strings) noexcept : m_strings(strings) {}

    [[nodiscard]] std::size_t size() const noexcept { return m_strings.size(); }
    [[nodiscard]] bool empty() const noexcept { return m_strings.empty(); }
    std::string_view operator[](std::size_t i) const noexcept { return m_strings[i].view(); }

    // An input iterator: it dereferences to a std::string_view by value, which covers range-for and
    // single-pass use. For random access, use operator[].
    class iterator {
    public:
        using iterator_category = std::input_iterator_tag;
        using value_type = std::string_view;
        using difference_type = std::ptrdiff_t;
        using pointer = void;
        using reference = std::string_view;

        iterator() noexcept = default;
        explicit iterator(const ArenaString* p) noexcept : m_p(p) {}
        std::string_view operator*() const noexcept { return m_p->view(); }
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): an iterator's advance
        iterator& operator++() noexcept {
            ++m_p;
            return *this;
        }
        iterator operator++(int) noexcept {
            iterator prev = *this;
            ++m_p;
            return prev;
        }
        // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        bool operator==(const iterator& o) const noexcept { return m_p == o.m_p; }
        bool operator!=(const iterator& o) const noexcept { return m_p != o.m_p; }

    private:
        const ArenaString* m_p = nullptr;
    };

    [[nodiscard]] iterator begin() const noexcept { return iterator(m_strings.begin()); }
    [[nodiscard]] iterator end() const noexcept { return iterator(m_strings.end()); }

private:
    ArrayView<ArenaString> m_strings;
};

// A read-only view of a map field's entries in input order, each a generated Entry with key() and
// value(). Duplicate keys all stay, in iteration and in size(). find() scans the entries and
// returns the last one with the key, as protobuf keeps the last value, or end() if none has it.
template <class Entry>
class MapView {
public:
    // A forward iterator over the entries. It converts to neither a pointer nor bool, so a
    // pointer-style test of find()'s result, such as `if (auto* e = find(k))` or `== nullptr`,
    // doesn't compile. Compare with end().
    class const_iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Entry;
        using reference = const Entry&;
        using pointer = const Entry*;
        using difference_type = std::ptrdiff_t;

        const_iterator() noexcept = default;
        explicit const_iterator(const Entry* entry) noexcept : m_entry(entry) {}

        reference operator*() const noexcept { return *m_entry; }
        pointer operator->() const noexcept { return m_entry; }
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): advancing over the
        // entry array is what an iterator is; the array's bounds are the caller's `end()`.
        const_iterator& operator++() noexcept {
            ++m_entry;
            return *this;
        }
        const_iterator operator++(int) noexcept {
            const const_iterator before = *this;
            ++m_entry;
            return before;
        }
        // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        friend bool operator==(const_iterator a, const_iterator b) noexcept {
            return a.m_entry == b.m_entry;
        }
        friend bool operator!=(const_iterator a, const_iterator b) noexcept {
            return a.m_entry != b.m_entry;
        }

    private:
        const Entry* m_entry = nullptr;
    };

    MapView() noexcept = default;
    explicit MapView(ArrayView<Entry> entries) noexcept : m_entries(entries) {}

    [[nodiscard]] std::size_t size() const noexcept { return m_entries.size(); }
    [[nodiscard]] bool empty() const noexcept { return m_entries.empty(); }
    [[nodiscard]] const_iterator begin() const noexcept {
        return const_iterator(m_entries.begin());
    }
    [[nodiscard]] const_iterator end() const noexcept { return const_iterator(m_entries.end()); }

    template <class Key>
    [[nodiscard]] const_iterator find(const Key& key) const noexcept {
        const Entry* hit = m_entries.end();
        for (const Entry& e : m_entries) {
            if (e.key() == key) {
                hit = &e;  // keep scanning: last duplicate wins
            }
        }
        return const_iterator(hit);
    }

private:
    ArrayView<Entry> m_entries;
};
// MapView wraps a single ArrayView, so it inherits the 12-byte / 4-align cell.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)
static_assert(sizeof(MapView<ArenaString>) == 12 && alignof(MapView<ArenaString>) == 4 &&
              std::is_trivially_destructible_v<MapView<ArenaString>>);

// ── Decode failure ───────────────────────────────────────────────────────────────────────────────
// Why an arena decode failed. A decode fills it in on failure when the caller passes one, and
// leaves it untouched on success, so test the returned pointer rather than ok().
struct ArenaDecodeError {
    enum class Code : std::uint8_t {
        None,
        Wire,              // the input breaks the wire format (see `wire`)
        OutOfMemory,       // the arena couldn't allocate (no memory, or past its capacity limit)
        RecursionTooDeep,  // sub-messages nested deeper than kMaxDecodeDepth
        MissingRequired,   // a `required` field is absent (see `field_number`)
        RepeatedSingularMessage,  // a non-repeated message field occurs twice (see `field_number`)
        // Never reported: strings point into the input, so storing one can't fail. It stays so
        // that the other codes keep their values.
        StringTooLong,
        InputTooLarge,  // the input is over UINT32_MAX bytes, too long for 32-bit counts
    };

    Code code = Code::None;
    WireError wire = WireError::None;  // set when code == Wire
    std::uint32_t field_number = 0;    // for MissingRequired and RepeatedSingularMessage

    [[nodiscard]] constexpr bool ok() const noexcept { return code == Code::None; }
};

// The error as a short lowercase phrase, such as "missing required field 3".
[[nodiscard]] inline std::string to_string(const ArenaDecodeError& error) {
    using Code = ArenaDecodeError::Code;
    switch (error.code) {
        case Code::None:
            return "no error";
        case Code::Wire:
            return to_string(error.wire);
        case Code::OutOfMemory:
            return "arena exhausted";
        case Code::RecursionTooDeep:
            return "depth limit exceeded";
        case Code::MissingRequired:
            return "missing required field " + std::to_string(error.field_number);
        case Code::RepeatedSingularMessage:
            return "sub-message in field " + std::to_string(error.field_number) + " occurs twice";
        case Code::StringTooLong:
            return "string too long";
        case Code::InputTooLarge:
            return "input of 4 GiB or more";
    }
    return "unknown decode error";
}

// ── Failure helpers for generated decoders ───────────────────────────────────────────────────────
// Each records a failure in `*err` unless `err` is null, which means the caller doesn't need the
// reason. The generated code returns false or nullptr right after.
//
// RP_COLD marks the branch to each call as the unlikely one, and RP_NOINLINE keeps the call, which
// carries that hint, from being inlined away; a flattened decoder would otherwise inline it.

RP_COLD RP_NOINLINE inline void rp_fail_wire(ArenaDecodeError* err, WireError code) noexcept {
    if (err != nullptr) {
        err->code = ArenaDecodeError::Code::Wire;
        err->wire = code;
    }
}
RP_COLD RP_NOINLINE inline void rp_fail_oom(ArenaDecodeError* err) noexcept {
    if (err != nullptr) {
        err->code = ArenaDecodeError::Code::OutOfMemory;
    }
}
// The input is over UINT32_MAX bytes. The top-level decode checks this before anything else, which
// keeps every element count and string length in the message within 32 bits.
RP_COLD RP_NOINLINE inline void rp_fail_input_too_large(ArenaDecodeError* err) noexcept {
    if (err != nullptr) {
        err->code = ArenaDecodeError::Code::InputTooLarge;
    }
}
RP_COLD RP_NOINLINE inline void rp_fail_recursion(ArenaDecodeError* err) noexcept {
    if (err != nullptr) {
        err->code = ArenaDecodeError::Code::RecursionTooDeep;
    }
}
RP_COLD RP_NOINLINE inline void rp_fail_missing_required(ArenaDecodeError* err,
                                                         std::uint32_t field_number) noexcept {
    if (err != nullptr) {
        err->code = ArenaDecodeError::Code::MissingRequired;
        err->field_number = field_number;
    }
}
RP_COLD RP_NOINLINE inline void rp_fail_repeated_singular(ArenaDecodeError* err,
                                                          std::uint32_t field_number) noexcept {
    if (err != nullptr) {
        err->code = ArenaDecodeError::Code::RepeatedSingularMessage;
        err->field_number = field_number;
    }
}

// ── decode_owned ─────────────────────────────────────────────────────────────────────────────────
// Decodes `input` and returns the message in a shared_ptr that also owns the input and a default
// Arena, so the message, and every string_view it hands out, stays valid while any copy of the
// pointer lives. Returns an empty shared_ptr when the decode fails, with the reason in `*err`
// unless `err` is null. The arena has no capacity limit, so for untrusted input call T::decode with
// an arena you have limited. T::decode also decodes input you keep alive yourself, without a move.
template <class T>
[[nodiscard]] std::shared_ptr<const T> decode_owned(std::string input,
                                                    ArenaDecodeError* err = nullptr) {
    struct OwnedArena {
        std::string input;  // the bundle never moves and nothing writes to it, so .data() is stable
        Arena arena;        // never moves, so pointers into it stay valid
    };
    auto bundle = std::make_shared<OwnedArena>();
    bundle->input = std::move(input);
    const T* root =
        T::decode(ByteView{bundle->input.data(), bundle->input.size()}, bundle->arena, err);
    if (root == nullptr) {
        return {};  // decode failed: drop the bundle, return empty
    }
    // The aliasing constructor: the pointer owns the bundle and points at the message.
    return std::shared_ptr<const T>(std::move(bundle), root);
}

// ── Sub-message decode ───────────────────────────────────────────────────────────────────────────
// Each message keeps its decoder in a private static, rp_decode_into. A parent decodes a
// sub-message through this forwarder, which every message befriends, so the decoder stays out of
// the public API. It is defined here once, so two generated headers in one translation unit don't
// both define it, and the call reads `::rapidproto::arena_detail::decode_into(sub, ...)` whatever
// namespace the sub-message is in.
namespace arena_detail {
template <class T>
[[nodiscard]] bool decode_into(T& out, ByteView body, Arena& arena, int depth,
                               ArenaDecodeError* err) noexcept {
    return T::rp_decode_into(out, body, arena, depth, err);
}

// Grows the arena array `acc`, which has room for `cap` elements and holds `n`, to a capacity of
// `new_cap`: in place when Arena::extend_last can, else by copying the elements to a new arena
// array. Returns the array, or nullptr when the arena can't allocate. Generated decoders call it
// for every grow after an array's first allocation. Out of line, so that a grow site is one call
// rather than a copy loop.
template <class T>
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): count, capacity, then the new capacity
RP_NOINLINE T* grow_array(Arena& arena, T* acc, std::size_t n, std::size_t cap,
                          std::size_t new_cap) noexcept {
    // Skips extend_last for a count whose size overflows, which could wrap to a size it accepts;
    // allocate_array then rejects the count.
    if (new_cap <= SIZE_MAX / sizeof(T) &&
        arena.extend_last(acc, cap * sizeof(T), new_cap * sizeof(T))) {
        return acc;
    }
    T* const grown = arena.allocate_array<T>(new_cap);
    if (grown == nullptr) {
        return nullptr;
    }
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): both arrays hold n elements
    for (std::size_t i = 0; i < n; ++i) {
        grown[i] = acc[i];
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    return grown;
}

// True when the host stores fixed32 and fixed64 values the way the wire does (little-endian), so
// the decoder can copy a packed fixed-width span into its array with one memcpy. Otherwise it reads
// one element at a time. It is wire::kIsLittleEndian, the one byte-order test.
inline constexpr bool kFixedIsNativeLE = wire::kIsLittleEndian;

// Decodes the packed-varint span [vp, ve) into `dst`, which has room for one element per byte, and
// returns the element count. On a malformed varint returns SIZE_MAX with `*err` set. The generated
// decoder calls it for a span of at least wire::kPackedKernelMinSpan bytes, and
// decode_packed_varints_small calls it for a shorter span that ends inside a varint.
//
// RP_NOINLINE because the generated decoder (each message's rp_decode_into) is flattened, and
// inlining this kernel at every packed field would grow it with the field count. One instantiation
// per <Elem, Conv>, that is per protobuf scalar type and per enum, serves every field of that type.
// The generated caller keeps the array's first allocation, the loop for short spans
// (decode_packed_varints_small) and the final trim inline.
template <class Elem, class Conv>
RP_NOINLINE std::size_t decode_packed_varints_large(const std::uint8_t* vp, const std::uint8_t* ve,
                                                    Elem* dst, ArenaDecodeError* err) noexcept {
    WireError we = WireError::None;
    const std::size_t dc =
        wire::decode_packed_varints(vp, ve, &we, wire::array_sink<Elem, Conv>{dst});
    if (dc == static_cast<std::size_t>(-1)) {
        rp_fail_wire(err, we);
    }
    return dc;
}

// Reads a varint into `*out` like wire::read_varint, for decode_packed_varints_small, which knows
// that a byte under 0x80 sits at or after `p` before the end of the span, so the varint can't run
// past it and the reader needs no end. Fails on a varint longer than ten bytes or above 64 bits.
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// cppcoreguidelines-pro-bounds-pointer-arithmetic): the wire format's masks and shifts, and cursor
// arithmetic, as in the readers in runtime.hpp
inline const std::uint8_t* read_varint_terminated(const std::uint8_t* p, std::uint64_t* out,
                                                  WireError* err) noexcept {
    if ((*p & 0x80U) == 0U) {  // 1-byte fast path
        *out = *p;
        return p + 1;
    }
    std::uint64_t result = 0;
    for (unsigned shift = 0; shift < 63U; shift += 7U) {  // bytes 1 to 9
        const std::uint8_t b = *p;
        ++p;
        result |= static_cast<std::uint64_t>(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0U) {
            *out = result;
            return p;
        }
    }
    if (*p > 1U) {  // the 10th byte may only contribute bit 63, so it also ends the varint
        *err = WireError::VarintOverflow;
        return nullptr;
    }
    *out = result | (static_cast<std::uint64_t>(*p) << 63U);
    return p + 1;
}
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// cppcoreguidelines-pro-bounds-pointer-arithmetic)

// decode_packed_varints_large for a span under wire::kPackedKernelMinSpan, with the same contract.
// It is a validating byte loop, since the kernels never run on a span this short. Short packed
// fields are the common case, and the flattened rp_decode_into inlines this loop with no call and
// no kernel setup. RP_FLATTEN pulls read_varint_terminated into the loop, which Clang's flatten on
// rp_decode_into alone wouldn't reach.
//
// When the span's last byte ends a varint, no varint in the span can run past the end, so the loop
// tests for the end once per varint rather than once per byte. A span that ends inside a varint is
// malformed, and decode_packed_varints_large finds its first error.
template <class Elem, class Conv>
RP_FLATTEN std::size_t decode_packed_varints_small(const std::uint8_t* vp, const std::uint8_t* ve,
                                                   Elem* dst, ArenaDecodeError* err) noexcept {
    if (vp == ve) {
        return 0;
    }
    // NOLINTNEXTLINE(*-pro-bounds-pointer-arithmetic, *-magic-numbers): the last byte's high bit
    if ((ve[-1] & 0x80U) != 0U) {
        return decode_packed_varints_large<Elem, Conv>(vp, ve, dst, err);
    }
    const wire::array_sink<Elem, Conv> sink{dst};
    std::size_t n = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-do-while): the span isn't empty here
    do {
        std::uint64_t raw = 0;
        WireError we = WireError::None;
        const std::uint8_t* const np = read_varint_terminated(vp, &raw, &we);
        if (np == nullptr) {
            rp_fail_wire(err, we);
            return static_cast<std::size_t>(-1);
        }
        vp = np;
        sink.put(n, raw);
        ++n;
    } while (vp < ve);
    return n;
}
}  // namespace arena_detail

}  // namespace rapidproto
