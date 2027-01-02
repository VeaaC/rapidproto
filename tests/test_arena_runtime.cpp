// Unit tests for the arena runtime (arena_runtime.hpp): the bump Arena, ArenaString's borrowed
// view, the read-only ArrayView, StringArrayView and MapView, and ArenaDecodeError.

#include <catch_amalgamated.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "rapidproto/arena_runtime.hpp"
#include "rapidproto/runtime.hpp"

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

std::uintptr_t addr(const void* p) {
    return reinterpret_cast<std::uintptr_t>(p);  // NOLINT(*-reinterpret-cast)
}

// While `g_bumping` is set, the array new below serves blocks back to back from `g_bump`.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): the replaced new's state
constexpr std::size_t kBumpSize = std::size_t{64} * 1024;
alignas(__STDCPP_DEFAULT_NEW_ALIGNMENT__) std::array<unsigned char, kBumpSize> g_bump;
std::size_t g_bump_next = 0;
bool g_bumping = false;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

// Sets `g_bumping` for one scope, so a failed REQUIRE can't leave it set for later tests.
struct Bumping {
    Bumping() noexcept { g_bumping = true; }
    Bumping(const Bumping&) = delete;
    Bumping& operator=(const Bumping&) = delete;
    Bumping(Bumping&&) = delete;
    Bumping& operator=(Bumping&&) = delete;
    ~Bumping() { g_bumping = false; }
};

}  // namespace

// The array new without exceptions, replaced so that a test can place the arena's heap chunks back
// to back: Arena::heap_chunk is its only caller. Outside that test it does what the default does.
// NOLINTNEXTLINE(misc-new-delete-overloads): the bumped blocks never reach delete[]
void* operator new[](std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
    if (g_bumping) {
        constexpr std::size_t align = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
        const std::size_t start = (g_bump_next + align - 1) / align * align;
        if (start > kBumpSize || size > kBumpSize - start) {
            return nullptr;
        }
        g_bump_next = start + size;
        return &g_bump.at(start);
    }
    try {
        return ::operator new[](size);
    } catch (...) {
        return nullptr;
    }
}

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
TEST_CASE("arena: extend_last grows only the latest allocation, within its chunk", "[arena]") {
    alignas(std::max_align_t) char buffer[512];
    Arena arena(buffer, sizeof buffer);
    void* const p = arena.allocate(16, 1);
    REQUIRE(p != nullptr);
    const std::size_t used = arena.bytes_used();

    SECTION("the latest allocation grows where it lies") {
        CHECK(arena.extend_last(p, 16, 32));
        CHECK(arena.bytes_used() == used + 16);
        CHECK(addr(arena.allocate(1, 1)) == addr(p) + 32);  // the next allocation follows it
    }
    SECTION("an allocation with another one after it stays as it is") {
        const void* const next = arena.allocate(4, 1);
        REQUIRE(next != nullptr);
        CHECK_FALSE(arena.extend_last(p, 16, 32));
        CHECK(addr(arena.allocate(1, 1)) == addr(next) + 4);  // the cursor didn't move
    }
    SECTION("a size short of the allocation's, as after a trim that took nothing back, fails") {
        CHECK_FALSE(arena.extend_last(p, 12, 32));
        CHECK(arena.bytes_used() == used);
    }
    SECTION("the allocation grows to the chunk's end and no further") {
        const std::size_t fit = addr(buffer) + sizeof buffer - addr(p);
        CHECK_FALSE(arena.extend_last(p, 16, fit + 1));
        CHECK(arena.bytes_used() == used);
        CHECK(arena.extend_last(p, 16, fit));
        CHECK(arena.bytes_used() == used + fit - 16);
    }
    SECTION("a null pointer or a smaller size fails") {
        CHECK_FALSE(arena.extend_last(nullptr, 16, 32));
        CHECK_FALSE(arena.extend_last(p, 16, 8));
        CHECK(arena.bytes_used() == used);
    }
}

// A block that ends where the current chunk begins lies in an earlier chunk, so while that chunk is
// still empty neither extend_last nor shrink_last may touch it. The replaced array new above places
// the chunks back to back. The arena is never destroyed or reset, since either would hand the
// bumped chunks to delete[]; a static pointer keeps it reachable.
TEST_CASE("arena: a block in an earlier chunk is never the latest allocation", "[arena]") {
    const Bumping bumping;
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): never freed, see above
    static auto* const arena = new Arena();
    // Chunk 0's size is then 9,008 or 9,024 bytes, a multiple of 16 for either maximum alignment,
    // so the next bumped block starts at its end.
    REQUIRE(arena->allocate(8999, 1) != nullptr);
    const std::size_t tail = arena->bytes_reserved() - arena->bytes_used();
    void* const block = arena->allocate(tail, 1);  // fills chunk 0 to its end
    REQUIRE(block != nullptr);
    const std::uintptr_t chunk0_end = addr(block) + tail;
    void* const next = arena->allocate(16, 1);  // chunk 1
    REQUIRE(addr(next) == chunk0_end);          // the chunks lie back to back
    arena->shrink_last(next, 16, 0);  // the cursor is back at chunk 1's start, chunk 0's end
    CHECK_FALSE(arena->extend_last(block, tail, tail + 8));
    arena->shrink_last(block, tail, tail - 8);
    CHECK(addr(arena->allocate(1, 1)) == chunk0_end);  // the cursor stayed in chunk 1
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: grow_array extends the latest array, else copies it", "[arena]") {
    Arena arena;
    auto* const xs = arena.allocate_array<std::uint32_t>(4);
    REQUIRE(xs != nullptr);
    for (std::uint32_t i = 0; i < 4; ++i) {
        xs[i] = 10 + i;
    }
    const std::size_t used = arena.bytes_used();

    SECTION("in place while it is the latest allocation") {
        CHECK(arena_detail::grow_array(arena, xs, 4, 4, 8) == xs);
        CHECK(arena.bytes_used() == used + (4 * sizeof(std::uint32_t)));
    }
    SECTION("copied when something was allocated after it") {
        const std::uint32_t* const next = arena.create<std::uint32_t>(99U);
        REQUIRE(next != nullptr);
        const std::uint32_t* const grown = arena_detail::grow_array(arena, xs, 4, 4, 8);
        REQUIRE(grown != nullptr);
        CHECK(grown != xs);
        CHECK(grown[0] == 10);
        CHECK(grown[3] == 13);
        CHECK(*next == 99);
    }
    SECTION("a count whose size overflows fails") {
        // Its size, 4 * (SIZE_MAX / 4 + 9) bytes, wraps to 32, which extend_last would accept.
        const std::size_t count = SIZE_MAX / sizeof(std::uint32_t) + 9;
        CHECK(arena_detail::grow_array(arena, xs, 4, 4, count) == nullptr);
        CHECK(arena.bytes_used() == used);
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: reset merges the heap chunks and keeps bytes_reserved()", "[arena]") {
    Arena arena;
    for (int i = 0; i < 5000; ++i) {
        (void)arena.create<std::uint64_t>(std::uint64_t{1});  // several chunks
    }
    const std::size_t reserved = arena.bytes_reserved();
    CHECK(arena.bytes_used() > 0);

    arena.reset();
    CHECK(arena.bytes_used() == 0);
    CHECK(arena.bytes_reserved() == reserved);
    // One allocation of everything the arena holds fits only if the chunks became one.
    REQUIRE(arena.allocate(reserved, 1) != nullptr);
    CHECK(arena.bytes_reserved() == reserved);

    arena.reset();
    for (int i = 0; i < 5000; ++i) {  // the same workload fits in the merged chunk
        REQUIRE(arena.create<std::uint64_t>(std::uint64_t{2}) != nullptr);
    }
    CHECK(arena.bytes_reserved() == reserved);
}

// After a reset, a seeded arena with one heap chunk inserts a new chunk between the seed and that
// chunk, which is still reused behind it. The next reset merges the two. The sanitizer build's
// LeakSanitizer catches a chunk lost on the way.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: a grow after reset inserts the chunk before the held one", "[arena]") {
    alignas(std::max_align_t) char buffer[4200];
    Arena arena(buffer, sizeof buffer);
    const std::size_t seed_bytes = arena.bytes_reserved();
    REQUIRE(arena.allocate(4000, 1) != nullptr);  // in the seed
    REQUIRE(arena.allocate(8000, 1) != nullptr);  // one heap chunk: nothing to merge on reset
    arena.reset();
    REQUIRE(arena.allocate(4000, 1) != nullptr);
    const std::size_t before = arena.bytes_reserved();
    auto* const big = static_cast<char*>(arena.allocate(30000, 1));  // fits neither chunk
    REQUIRE(big != nullptr);
    std::memset(big, 0x5A, 30000);
    const std::size_t grown = arena.bytes_reserved();
    REQUIRE(grown > before);
    REQUIRE(arena.allocate(grown - before - 30000, 1) != nullptr);  // fill the new chunk
    REQUIRE(arena.allocate(8000, 1) != nullptr);
    CHECK(arena.bytes_reserved() == grown);  // reused the chunk behind the inserted one
    CHECK(big[29999] == static_cast<char>(0x5A));

    arena.reset();
    REQUIRE(arena.allocate(seed_bytes, 1) != nullptr);
    REQUIRE(arena.allocate(grown - seed_bytes, 1) != nullptr);  // one block: the chunks merged
    CHECK(arena.bytes_reserved() == grown);
}

// The seed stays chunk 0 and is used first after every reset, and the heap chunks behind it merge
// into one block of their combined size.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: a seeded arena keeps its seed and merges the heap chunks", "[arena]") {
    alignas(std::max_align_t) char buffer[1024];
    Arena arena(buffer, sizeof buffer);
    const std::size_t seed_bytes = arena.bytes_reserved();
    void* const first = arena.allocate(8, 8);
    REQUIRE(first == static_cast<void*>(buffer));
    for (int i = 0; i < 2000; ++i) {
        REQUIRE(arena.create<std::uint64_t>(std::uint64_t{1}) != nullptr);  // several heap chunks
    }
    const std::size_t reserved = arena.bytes_reserved();
    for (int round = 0; round < 3; ++round) {
        arena.reset();
        CHECK(arena.bytes_reserved() == reserved);
        // Fill the seed exactly, then the heap block with one allocation.
        CHECK(arena.allocate(seed_bytes, 1) == first);
        REQUIRE(arena.allocate(reserved - seed_bytes, 1) != nullptr);
        CHECK(arena.bytes_reserved() == reserved);
    }
}

namespace {

using Sequence = std::vector<std::pair<std::size_t, std::size_t>>;  // (bytes, align) allocations

// Makes the allocations of `seq` as a decode would; false on the first refused one.
bool run(Arena& arena, const Sequence& seq) {
    for (const auto& [bytes, align] : seq) {
        if (arena.allocate(bytes, align) == nullptr) {
            return false;
        }
    }
    return true;
}

// The bytes a new heap arena reserves for `seq`.
std::size_t fresh_need(const Sequence& seq) {
    Arena arena;
    REQUIRE(run(arena, seq));
    return arena.bytes_reserved();
}

// The same allocations in two orders: 400 small cells and then a 12000-byte array, and the array
// first. Without the merge on reset, alternating them grows the arena to 1.7 times the larger one's
// need.
std::array<Sequence, 2> reorder_pair() {
    const Sequence cells(400, {24, 8});
    const std::pair<std::size_t, std::size_t> array{12000, 4};
    Sequence cells_first = cells;
    cells_first.push_back(array);
    Sequence array_first{array};
    array_first.insert(array_first.end(), cells.begin(), cells.end());
    return {cells_first, array_first};
}

// splitmix64, so the sequences are the same on every platform and in the Rust test.
class Rng {
public:
    explicit Rng(std::uint64_t seed) : m_state(seed) {}
    std::size_t below(std::uint64_t n) {
        m_state += 0x9E3779B97F4A7C15U;
        std::uint64_t z = m_state;
        z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9U;
        z = (z ^ (z >> 27U)) * 0x94D049BB133111EBU;
        return (z ^ (z >> 31U)) % n;
    }

private:
    std::uint64_t m_state;
};

// Up to 300 allocations, mostly small cells of alignment 1 to 8, and one in 50 an array of up to
// 24000 bytes.
Sequence random_sequence(Rng& rng) {
    Sequence seq(1 + rng.below(300));
    for (auto& [bytes, align] : seq) {
        if (rng.below(50) == 0) {
            bytes = 8 * (1 + rng.below(3000));
            align = 8;
        } else {
            align = std::size_t{1} << rng.below(4);
            bytes = align * (1 + rng.below(64));
        }
    }
    return seq;
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: a reordered pair stops growing after the larger one", "[arena]") {
    const std::array<Sequence, 2> pair = reorder_pair();
    const std::array<std::size_t, 2> needs{fresh_need(pair[0]), fresh_need(pair[1])};
    const std::size_t larger = needs[1] > needs[0] ? 1 : 0;
    Arena arena;
    std::vector<std::size_t> reserved;
    for (int round = 0; round < 10; ++round) {
        for (const Sequence& seq : pair) {
            const std::size_t before = arena.bytes_reserved();
            arena.reset();
            CHECK(arena.bytes_reserved() <= before);  // a reset never grows the arena
            REQUIRE(run(arena, seq));
            reserved.push_back(arena.bytes_reserved());
        }
    }
    // reserved[larger] is the first run of the larger one; a reset follows it.
    for (std::size_t i = larger + 1; i < reserved.size(); ++i) {
        CHECK(reserved[i] == reserved[larger + 1]);
    }
    for (const std::size_t r : reserved) {
        CHECK(r <= std::max(needs[0], needs[1]));
    }
}

TEST_CASE("arena: a capacity limit from one run of the larger one holds in a reuse loop",
          "[arena]") {
    const std::array<Sequence, 2> pair = reorder_pair();
    const Sequence& larger = fresh_need(pair[1]) > fresh_need(pair[0]) ? pair[1] : pair[0];
    Arena arena;
    REQUIRE(run(arena, larger));
    arena.set_capacity_limit(arena.bytes_reserved());
    for (int round = 0; round < 10; ++round) {
        for (const Sequence& seq : pair) {
            arena.reset();
            CHECK(run(arena, seq));
        }
    }
}

// Where kMaxAlign is 16 and usable sizes aren't rounded to it, the chunk sized for the 5000-byte
// array ends right after the 17-byte cell at an offset the 8-byte cell can't take, and the merged
// chunk falls 7 bytes short of this sequence.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: a sequence that filled a chunk to its end fits the merged chunk", "[arena]") {
    const Sequence seq{{5000, 1}, {17, 1}, {8, 8}, {8200, 1}};
    Arena arena;
    REQUIRE(run(arena, seq));
    const std::size_t first = arena.bytes_reserved();
    for (int round = 0; round < 3; ++round) {
        arena.reset();
        REQUIRE(run(arena, seq));
        CHECK(arena.bytes_reserved() == first);
    }
    Arena limited;
    REQUIRE(run(limited, seq));
    limited.set_capacity_limit(limited.bytes_reserved());
    for (int round = 0; round < 3; ++round) {
        limited.reset();
        CHECK(run(limited, seq));
    }
}

// The smaller sequence leaves one chunk too small for the larger one, and the next growth step
// would pass the limit, so the arena grows into what is left under it instead.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: a limit from the larger one holds when a smaller one runs first", "[arena]") {
    const Sequence smaller{{64, 8}, {20000, 8}};
    const Sequence larger(890, {32, 8});
    const std::size_t limit = fresh_need(larger);
    REQUIRE(fresh_need(smaller) < limit);
    Arena arena;
    arena.set_capacity_limit(limit);
    for (int round = 0; round < 3; ++round) {
        for (const Sequence* seq : {&smaller, &larger}) {
            arena.reset();
            CHECK(run(arena, *seq));
            CHECK(arena.bytes_reserved() <= limit);
        }
    }
}

// A chunk cut down to the limit leaves room for its alignment slack, so it stays under the limit.
// Its size is still a multiple of kMaxAlign, and the next reset merges it with the first chunk.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: a chunk cut to the limit stays under it and merges", "[arena]") {
    Arena arena;
    REQUIRE(arena.allocate(1, 1) != nullptr);
    const std::size_t first = arena.bytes_reserved();
    REQUIRE(arena.allocate(first - 1, 1) != nullptr);  // fill the first chunk
    const std::size_t limit = first + 1007;
    arena.set_capacity_limit(limit);
    REQUIRE(arena.allocate(900, 8) != nullptr);  // the next 8 KiB chunk would pass the limit
    const std::size_t reserved = arena.bytes_reserved();
    CHECK(reserved <= limit);
    CHECK(arena.allocate(100, 8) == nullptr);  // no room for another chunk
    arena.reset();
    CHECK(arena.bytes_reserved() == reserved);
    REQUIRE(arena.allocate(reserved, 1) != nullptr);  // one block: the chunks merged
    CHECK(arena.bytes_reserved() == reserved);
}

// The largest sequence runs first, so all the others come after it.
TEST_CASE("arena: a long mixed run stops growing after the largest sequence", "[arena]") {
    Rng rng(7);
    std::vector<Sequence> seqs(2000);
    for (Sequence& seq : seqs) {
        seq = random_sequence(rng);
    }
    // The bytes each sequence takes in one chunk that starts aligned.
    std::size_t largest = 0;
    std::size_t largest_need = 0;
    for (std::size_t i = 0; i < seqs.size(); ++i) {
        std::size_t end = 0;
        for (const auto& [bytes, align] : seqs[i]) {
            end = (end + align - 1) / align * align + bytes;
        }
        if (end > largest_need) {
            largest = i;
            largest_need = end;
        }
    }
    Arena arena;
    REQUIRE(run(arena, seqs[largest]));
    const std::size_t settled = arena.bytes_reserved();
    std::size_t grew = 0;
    for (const Sequence& seq : seqs) {
        arena.reset();
        REQUIRE(run(arena, seq));
        if (arena.bytes_reserved() != settled) {
            ++grew;
        }
    }
    CHECK(grew == 0);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("arena: size overflow on untrusted counts/sizes is rejected, not wrapped", "[arena]") {
    Arena arena;
    // allocate_array: a count that would overflow n*sizeof(T) must fail, not under-allocate.
    CHECK(arena.allocate_array<std::uint64_t>(SIZE_MAX / sizeof(std::uint64_t) + 1) == nullptr);
    CHECK(arena.allocate_array<std::uint64_t>(SIZE_MAX) == nullptr);
    // A byte request so large that bytes+align would wrap must fail, not allocate a tiny block.
    CHECK(arena.allocate(SIZE_MAX - 8, 8) == nullptr);
    CHECK(arena.allocate(SIZE_MAX, 16) == nullptr);
    // The arena is still usable after the rejected requests.
    auto* ok = arena.allocate_array<std::uint64_t>(4);
    REQUIRE(ok != nullptr);
    ok[3] = std::uint64_t{42};
    CHECK(ok[3] == std::uint64_t{42});
}

TEST_CASE("arena: a capacity limit fails allocation (the OOM path)", "[arena]") {
    // A capacity limit too small for any chunk fails every grow, so each allocator returns null.
    Arena arena;
    arena.set_capacity_limit(8);
    CHECK(arena.allocate(128, 8) == nullptr);
    CHECK(arena.create<int>(42) == nullptr);
    CHECK(arena.allocate_array<int>(100) == nullptr);
    CHECK(arena.bytes_reserved() == 0);  // the limit blocked every reservation
}

TEST_CASE("arena: a capacity limit admits small allocations but fails an oversized one",
          "[arena]") {
    Arena arena;
    arena.set_capacity_limit(100000);
    auto* ok = arena.create<int>(7);  // fits in the first chunk
    REQUIRE(ok != nullptr);
    CHECK(*ok == 7);
    CHECK(arena.allocate(200000, 1) == nullptr);  // a chunk past the limit fails as OOM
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
    // Allocations that stay within the buffer grow no chunk: `bytes_reserved()` doesn't change.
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
    // make() stores a {ptr, len} view into the input and never copies, so the view aliases the
    // source bytes, and the source must outlive the ArenaString.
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
        // Distinct bytes per index pin the ptr/len round trip; a uniform fill would miss a
        // truncated or off-by-one length. The source outlives the view within the loop body.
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
    // An ArenaString stores a 32-bit length, so it can't hold more than 4 GiB; only a 64-bit
    // size_t can ask for more.
    if constexpr (sizeof(std::size_t) > sizeof(std::uint32_t)) {
        Arena arena;
        const char backing = 'x';
        // A ByteView that claims more than 4 GiB over a 1-byte buffer. make() checks the size
        // before forming the view, so it returns empty without reading past the buffer.
        const ByteView too_big(&backing, static_cast<std::size_t>(UINT32_MAX) + 1);
        const ArenaString s = ArenaString::make(too_big, arena);
        CHECK(s.empty());                // rejected, not truncated to a bogus low-32-bit length
        CHECK(arena.bytes_used() == 0);  // no arena allocation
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
    // ArrayView, MapView and ArenaString are 12-byte, 4-aligned cells: an 8-byte pointer stored by
    // memcpy and a uint32 count or length. The arena layout planner and arena_runtime.hpp
    // static_assert the same sizes. ByteView, the raw input and field type, stays 16 bytes.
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
    // A miss returns end() on empty and non-empty maps alike, so `find(k) != end()` works as it
    // does for a std::map.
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

// The iterator converts to neither bool nor a pointer: end() is non-null on a non-empty map, so a
// test like `if (m.find(k))` would pass for a miss, and it must not compile.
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
    // The top-level decode rejects an input over UINT32_MAX bytes up front. Every repeated or map
    // entry costs at least one input byte, so that bounds every element count (and every string
    // length) to the uint32 size of ArrayView and MapView. A test can't build a 4 GiB input, so
    // only the failure wiring is tested.
    ArenaDecodeError e;
    rp_fail_input_too_large(&e);
    CHECK(e.code == ArenaDecodeError::Code::InputTooLarge);
    CHECK_FALSE(e.ok());
    rp_fail_input_too_large(nullptr);  // a null err must be a safe no-op
}

// GCC 13 and 14 warn -Wdangling-reference when a `const&` is bound to an element of a view that
// an accessor returned by value, a false positive only user code would otherwise meet. Keeping
// that shape in the warning-checked build makes a regression fail ./check.sh rather than a user's
// build.
namespace {

struct ViewHolder {
    // A generated accessor returns its view by value, and indexing that temporary is the ordinary
    // way to read an element; the element lives in the arena, not in the view.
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
    // The address of element 0 is the assertion: the reference must point into `backing`, which
    // outlives every temporary view.
    // NOLINTNEXTLINE(readability-container-data-pointer): the address is what is under test
    CHECK(&holder.values()[0] == backing.data());
    CHECK(sum_through_temporary(holder) == 24);
}
