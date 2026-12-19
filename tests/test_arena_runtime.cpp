// Unit tests for the arena runtime (arena_runtime.hpp): the bump Arena, the borrowed-view ArenaString,
// ArrayView/MapView read-only views, and ArenaDecodeError.

#include <catch_amalgamated.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>
#include <type_traits>
#include <vector>

#include "rapidproto/arena_runtime.hpp"
#include "rapidproto/runtime.hpp"

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

std::uintptr_t addr(const void* p) {
    return reinterpret_cast<std::uintptr_t>(p);  // NOLINT(*-reinterpret-cast)
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: allocations are aligned and non-overlapping", "[arena]") {
    Arena arena;
    for (const std::size_t align :
         {std::size_t{1}, std::size_t{2}, std::size_t{4}, std::size_t{8}, std::size_t{16}}) {
        void* const p = arena.allocate(align, align);
        REQUIRE(p != nullptr);
        CHECK(addr(p) % align == 0);
    }
    // Two distinct allocations do not overlap, and the bytes are writable.
    auto* a = static_cast<char*>(arena.allocate(64, 1));
    auto* b = static_cast<char*>(arena.allocate(64, 1));
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    std::memset(a, 0xAA, 64);
    std::memset(b, 0xBB, 64);
    CHECK(a[0] == static_cast<char>(0xAA));
    CHECK(b[0] == static_cast<char>(0xBB));
    CHECK((b >= a + 64 || a >= b + 64));  // disjoint
}

TEST_CASE("arena: grows across chunks without corrupting prior allocations", "[arena]") {
    Arena arena;
    constexpr int kN = 20000;  // 20000 * 8B = 160KB, far past the 4KB default chunk
    std::vector<std::uint64_t*> ptrs;
    ptrs.reserve(kN);
    for (int i = 0; i < kN; ++i) {
        ptrs.push_back(arena.create<std::uint64_t>(static_cast<std::uint64_t>(i)));
    }
    bool intact = true;
    for (int i = 0; i < kN; ++i) {
        const std::uint64_t* p = ptrs[static_cast<std::size_t>(i)];
        if (p == nullptr || *p != static_cast<std::uint64_t>(i)) {
            intact = false;
        }
    }
    CHECK(intact);  // every allocation valid and uncorrupted across chunk growth
    CHECK(arena.bytes_reserved() > 4096);  // multiple chunks were allocated
    CHECK(arena.bytes_used() >= static_cast<std::size_t>(kN) * sizeof(std::uint64_t));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: allocate_array, create", "[arena]") {
    Arena arena;
    CHECK(arena.allocate_array<int>(0) == nullptr);
    int* xs = arena.allocate_array<int>(4);
    REQUIRE(xs != nullptr);
    CHECK(addr(xs) % alignof(int) == 0);
    for (int i = 0; i < 4; ++i) {
        xs[i] = i * 10;
    }
    CHECK(xs[3] == 30);

    struct alignas(16) Boxed {
        explicit Boxed(int v) : value(v) {}
        int value;
    };
    REQUIRE(arena.allocate(1, 1) != nullptr);  // leaves the next allocation misaligned for Boxed
    const Boxed* const boxed = arena.create<Boxed>(42);
    REQUIRE(boxed != nullptr);
    CHECK(addr(boxed) % alignof(Boxed) == 0);
    CHECK(boxed->value == 42);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: reset rewinds and reuses chunks", "[arena]") {
    Arena arena;
    for (int i = 0; i < 5000; ++i) {
        (void)arena.create<std::uint64_t>(std::uint64_t{1});
    }
    const std::size_t reserved_after_first = arena.bytes_reserved();
    CHECK(arena.bytes_used() > 0);

    arena.reset();
    CHECK(arena.bytes_used() == 0);

    for (int i = 0; i < 5000; ++i) {  // same workload reuses the existing chunks
        REQUIRE(arena.create<std::uint64_t>(std::uint64_t{2}) != nullptr);
    }
    CHECK(arena.bytes_reserved() == reserved_after_first);  // no new chunks malloc'd
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: grow after reset keeps existing chunks reachable (no leak)", "[arena]") {
    Arena arena;
    for (int i = 0; i < 2000; ++i) {
        (void)arena.create<std::uint64_t>(std::uint64_t{1});  // build up a few small chunks
    }
    arena.reset();
    // One allocation larger than every existing chunk forces a grow; the new chunk must be spliced
    // in (not orphan the existing successors). A LeakSanitizer build proves nothing is leaked.
    constexpr std::size_t kBig = std::size_t{256} * 1024;
    auto* big = static_cast<char*>(arena.allocate(kBig, 8));
    REQUIRE(big != nullptr);
    std::memset(big, 0x5A, kBig);
    CHECK(big[kBig - 1] == static_cast<char>(0x5A));
    bool ok = true;  // the preserved chunks remain usable for subsequent allocations
    for (int i = 0; i < 2000; ++i) {
        if (arena.create<std::uint64_t>(std::uint64_t{2}) == nullptr) {
            ok = false;
        }
    }
    CHECK(ok);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: size overflow on untrusted counts/sizes is rejected, not wrapped", "[arena]") {
    Arena arena;
    // allocate_array: a count that would overflow n*sizeof(T) must fail, not under-allocate.
    CHECK(arena.allocate_array<std::uint64_t>(SIZE_MAX / sizeof(std::uint64_t) + 1) == nullptr);
    CHECK(arena.allocate_array<std::uint64_t>(SIZE_MAX) == nullptr);
    // A byte request so large that bytes+align would wrap must fail rather than malloc a tiny block.
    CHECK(arena.allocate(SIZE_MAX - 8, 8) == nullptr);
    CHECK(arena.allocate(SIZE_MAX, 16) == nullptr);
    // The arena is still usable after the rejected requests.
    auto* ok = arena.allocate_array<std::uint64_t>(4);
    REQUIRE(ok != nullptr);
    ok[3] = std::uint64_t{42};
    CHECK(ok[3] == std::uint64_t{42});
}

TEST_CASE("arena: a capacity limit fails allocation (the OOM path)", "[arena]") {
    // A cap below the first chunk makes every grow fail, so each allocator returns its OOM sentinel.
    Arena arena;
    arena.set_capacity_limit(64);
    CHECK(arena.allocate(128, 8) == nullptr);
    CHECK(arena.create<int>(42) == nullptr);
    CHECK(arena.allocate_array<int>(100) == nullptr);
    CHECK(arena.bytes_reserved() == 0);  // the cap blocked every reservation
}

TEST_CASE("arena: a capacity limit admits small allocations but fails an oversized one",
          "[arena]") {
    Arena arena;
    arena.set_capacity_limit(100000);
    auto* ok = arena.create<int>(7);  // fits in the first chunk
    REQUIRE(ok != nullptr);
    CHECK(*ok == 7);
    CHECK(arena.allocate(200000, 1) == nullptr);  // a chunk past the cap fails as OOM
    CHECK(*ok == 7);  // the failed grow left the earlier allocation intact
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: caller-provided initial buffer is used before any malloc", "[arena]") {
    alignas(std::max_align_t) char buffer[512];
    Arena arena(buffer, sizeof buffer);
    CHECK(arena.bytes_reserved() >= 256);  // the buffer's usable region
    void* const p = arena.allocate(64, 8);
    REQUIRE(p != nullptr);
    CHECK(p >= buffer);
    CHECK(p < buffer + sizeof(buffer));
    const std::size_t reserved_from_buffer = arena.bytes_reserved();
    // Allocations that stay within the buffer never grow (the chunk descriptor is inline, so a
    // seeded arena that fits performs zero heap allocations -- proven separately under a new-counter).
    for (int i = 0; i < 4; ++i) {
        REQUIRE(arena.allocate(16, 8) != nullptr);
    }
    CHECK(arena.bytes_reserved() == reserved_from_buffer);  // still no growth
    // Exceeding the buffer grows via a heap chunk; reserved increases.
    REQUIRE(arena.allocate(4096, 8) != nullptr);
    CHECK(arena.bytes_reserved() > reserved_from_buffer);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("ArenaString: borrows a view of the input (no copy into the arena)", "[arena][string]") {
    // make() stores a {ptr,len} VIEW into the input; it never copies, so the source must outlive the
    // ArenaString and the view aliases the source bytes.
    Arena arena;

    SECTION("empty") {
        const auto s = ArenaString::make(ByteView{}, arena);
        CHECK(s.empty());
        CHECK(s.view().empty());
        CHECK(arena.bytes_used() == 0);  // no allocation
    }

    SECTION("short value: a zero-copy borrow, no arena bytes") {
        const std::size_t before = arena.bytes_used();
        const std::string src(15, 'z');
        const auto s = ArenaString::make(src, arena);
        CHECK(s.size() == 15);
        CHECK(s.view() == src);
        CHECK(s.view().data() == src.data());  // borrows: aliases the source, not a copy
        CHECK(arena.bytes_used() == before);   // borrow: no arena allocation
    }

    SECTION("long value: still a zero-copy borrow, no arena bytes") {
        const std::size_t before = arena.bytes_used();
        const std::string src(64, 'q');
        const auto s = ArenaString::make(src, arena);
        CHECK(s.size() == 64);
        CHECK(s.view() == src);
        CHECK(s.view().data() == src.data());  // borrows the source directly
        CHECK(arena.bytes_used() == before);   // no copy regardless of length
    }

    SECTION("every length round-trips with DISTINCT bytes") {
        // Distinct bytes per index pin the ptr/len round-trip exactly (a uniform fill would not notice
        // a truncated or off-by-one length). The source outlives the view within the loop body.
        for (std::size_t n = 0; n <= 32; ++n) {
            std::string src;
            for (std::size_t i = 0; i < n; ++i) {
                src.push_back(static_cast<char>('a' + (i % 26)));
            }
            const auto s = ArenaString::make(src, arena);
            CHECK(s.size() == n);
            CHECK(s.view() == src);
        }
    }
}

TEST_CASE("ArenaString: a value larger than the 32-bit length is rejected, not truncated",
          "[arena][string]") {
    // An ArenaString stores a 32-bit length, so >4 GiB is unrepresentable -- and only reachable
    // at 64-bit (at 32-bit a size_t cannot exceed the limit).
    if constexpr (sizeof(std::size_t) > sizeof(std::uint32_t)) {
        Arena arena;
        const char backing = 'x';
        // A ByteView that *claims* >4 GiB over a 1-byte buffer. make() checks the size before any
        // copy, so it returns empty without ever reading past the buffer.
        const ByteView too_big(&backing, static_cast<std::size_t>(UINT32_MAX) + 1);
        const ArenaString s = ArenaString::make(too_big, arena);
        CHECK(s.empty());                // rejected, not truncated to a bogus low-32-bit length
        CHECK(arena.bytes_used() == 0);  // nothing was copied into the arena
    }
}

TEST_CASE("ArrayView: read-only contiguous view", "[arena][arrayview]") {
    const int data[] = {2, 4, 6, 8};
    const ArrayView<int> s(data, 4);
    CHECK(s.size() == 4);
    CHECK_FALSE(s.empty());
    CHECK(s.data() == data);
    CHECK(s[2] == 6);
    int sum = 0;
    for (const int v : s) {
        sum += v;
    }
    CHECK(sum == 20);
    CHECK(ArrayView<int>{}.empty());
}

TEST_CASE("view storage types have their pinned sizes", "[arena][arrayview][map]") {
    // ArrayView/MapView and ArenaString are all 12-byte / 4-align cells (a memcpy'd 8-byte pointer +
    // a uint32 count/length). ByteView (raw input/field type) stays 16/8. The arenagen layout planner
    // pins these via static_assert.
    CHECK(sizeof(ArrayView<int>) == 12);
    CHECK(alignof(ArrayView<int>) == 4);
    CHECK(sizeof(MapView<ArenaString>) == 12);
    CHECK(alignof(MapView<ArenaString>) == 4);
    CHECK(sizeof(ByteView) == 16);
    CHECK(sizeof(ArenaString) == 12);
    CHECK(alignof(ArenaString) == 4);

    // A normal count round-trips through the uint32 size unchanged.
    const int data[] = {2, 4, 6, 8};
    const ArrayView<int> s(data, 4);
    CHECK(s.size() == 4);
    CHECK(s.data() == data);
    CHECK(s.begin() == data);
    CHECK(s.end() == data + 4);
}

TEST_CASE("StringArrayView: indexing yields std::string_view, not ArenaString", "[arena][string]") {
    Arena arena;
    const std::string big(40, 'x');  // a longer borrowed value; the source outlives the view
    const ArenaString strings[] = {ArenaString::make("hi", arena), ArenaString::make(big, arena),
                                   ArenaString::make(ByteView{}, arena)};
    const StringArrayView v(ArrayView<ArenaString>(strings, 3));

    const std::string_view first = v[0];  // operator[] returns std::string_view, not ArenaString
    CHECK(v.size() == 3);
    CHECK(first == "hi");  // short element
    CHECK(v[1] == big);    // long element
    CHECK(v[2].empty());   // empty element
    CHECK(StringArrayView{}.empty());
}

TEST_CASE("StringArrayView: range-for yields std::string_view", "[arena][string]") {
    Arena arena;
    const ArenaString strings[] = {ArenaString::make("ab", arena), ArenaString::make("cde", arena)};
    const StringArrayView v(ArrayView<ArenaString>(strings, 2));

    std::string joined;
    for (const std::string_view s : v) {  // the iterator dereferences to std::string_view
        joined += s;
    }
    CHECK(joined == "abcde");
}

namespace {
// A minimal map entry exposing key()/value(), as a generated map Entry would.
class Entry {
public:
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): trivial test fixture
    Entry(int k, int v) : m_k(k), m_v(v) {}
    [[nodiscard]] int key() const { return m_k; }
    [[nodiscard]] int value() const { return m_v; }

private:
    int m_k;
    int m_v;
};
}  // namespace

TEST_CASE("MapView: linear find is last-wins", "[arena][map]") {
    const Entry entries[] = {{1, 10}, {2, 20}, {1, 11}, {3, 30}};  // key 1 appears twice
    const MapView<Entry> m(ArrayView<Entry>(entries, 4));
    CHECK(m.size() == 4);  // the raw wire entries: a duplicate key is not collapsed
    REQUIRE(m.find(1) != m.end());
    CHECK(m.find(1)->value() == 11);  // last duplicate wins
    CHECK(m.find(2)->value() == 20);
    CHECK(m.find(99) == m.end());
    CHECK(MapView<Entry>{}.empty());
}

TEST_CASE("MapView: a miss compares equal to end(), on every map shape", "[arena][map]") {
    // find() returning nullptr while end() was one-past-the-end made `find(k) != end()` -- the
    // habit every std::map user has -- true for a MISS on a non-empty map, and then the caller
    // dereferenced null. It was accidentally correct on an empty map, so a test could not see it.
    const Entry entries[] = {{1, 10}, {2, 20}};
    const MapView<Entry> full(ArrayView<Entry>(entries, 2));
    CHECK(full.find(99) == full.end());
    CHECK_FALSE(full.find(99) != full.end());
    CHECK(full.find(1) != full.end());

    const MapView<Entry> none;
    CHECK(none.find(1) == none.end());
    CHECK(none.begin() == none.end());
}

TEST_CASE("MapView: the iterator is a forward iterator", "[arena][map]") {
    const Entry entries[] = {{1, 10}, {2, 20}};
    const MapView<Entry> full(ArrayView<Entry>(entries, 2));
    std::size_t seen = 0;
    for (const Entry& e : full) {
        (void)e;
        ++seen;
    }
    CHECK(seen == 2);
    CHECK(std::distance(full.begin(), full.end()) == 2);
}

// The old spellings must not compile rather than report the wrong answer quietly: an iterator that
// converted to bool or to a pointer would reinstate the bug in mirror image, since end() is
// non-null on a non-empty map.
static_assert(!std::is_constructible_v<bool, MapView<Entry>::const_iterator>,
              "MapView iterators must not be testable as bools");
static_assert(!std::is_convertible_v<MapView<Entry>::const_iterator, const Entry*>,
              "MapView iterators must not decay to a pointer");

TEST_CASE("ArenaDecodeError: ok() reflects the code", "[arena]") {
    ArenaDecodeError e;
    CHECK(e.ok());
    e.code = ArenaDecodeError::Code::OutOfMemory;
    CHECK_FALSE(e.ok());
}

TEST_CASE("ArenaDecodeError: rp_fail_input_too_large sets InputTooLarge", "[arena]") {
    // The top-level decode rejects a >UINT32_MAX input up front: every repeated/map entry costs
    // >=1 input byte, so a <=UINT32_MAX input bounds every element count to the uint32 ArrayView/
    // MapView size (and every string length). The runtime path is a defensive guard -- a >4 GiB
    // input can't be built with a practical test buffer, so only the failure wiring is exercised.
    ArenaDecodeError e;
    rp_fail_input_too_large(&e);
    CHECK(e.code == ArenaDecodeError::Code::InputTooLarge);
    CHECK_FALSE(e.ok());
    rp_fail_input_too_large(nullptr);  // a null err must be a safe no-op
}

// A regression guard for a compiler warning that only appears in CONSUMER code: our own sources
// never index a view an accessor returned by value, so GCC's -Wdangling-reference on that shape
// reached a user rather than this repo's build. Keeping the pattern inside the warning-checked build
// makes a reintroduction fail ./check.sh instead of a downstream project's CI. (The packed-varint
// mask fix in the same change needs no guard here: no supported compiler diagnoses it, and
// test_packed_kernels.cpp already drives every width through the kernel above its 256-byte gate.)
namespace {

struct ViewHolder {
    // A generated accessor returns its view BY VALUE; indexing that temporary is the ordinary way to
    // read an element, and it made GCC 13/14 warn -Wdangling-reference (a false positive: the
    // element lives in the arena, not in the view).
    [[nodiscard]] ArrayView<std::uint32_t> values() const noexcept { return m_values; }
    ArrayView<std::uint32_t> m_values;
};

std::uint32_t sum_through_temporary(const ViewHolder& h) {
    std::uint32_t total = 0;
    for (std::size_t i = 0; i < h.values().size(); ++i) {
        const std::uint32_t& element = h.values()[i];  // the shape that warned
        total += element;
    }
    return total;
}

}  // namespace

TEST_CASE("ArrayView: indexing a by-value accessor reads the arena, not a temporary", "[arena]") {
    const std::array<std::uint32_t, 3> backing{7, 8, 9};
    const ViewHolder holder{ArrayView<std::uint32_t>{backing.data(), backing.size()}};
    // Taking the address of element 0 IS the assertion: the reference must point into `backing`,
    // which outlives every temporary view.
    // NOLINTNEXTLINE(readability-container-data-pointer): the address is what is under test
    CHECK(&holder.values()[0] == backing.data());
    CHECK(sum_through_temporary(holder) == 24);
}
