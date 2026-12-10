# Reading OpenStreetMap files

The two C++ programs in [`examples/osm-pbf/`](../examples/osm-pbf/) read an
[OpenStreetMap](https://www.openstreetmap.org/) PBF file and print statistics about it.
`osmstat-arena` builds each block of the file in an arena with the [arena decoder](arena.md), then
reads it. `osmstat-stream` counts while the [streaming decoder](streaming.md) decodes. It builds
nothing and holds no decoded block in memory. All the decoding happens in
[`osmstat_arena.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osmstat_arena.cpp)
and
[`osmstat_stream.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osmstat_stream.cpp).
[`pbf_input.hpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/pbf_input.hpp)
reads the file for both programs, cuts it into pieces and inflates the zlib-compressed ones.
[`osm_stats.hpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osm_stats.hpp)
keeps their counters and prints them.

After [building them](#building-and-running), run one on the 377-byte test file
[`testdata/mini.osm.pbf`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/testdata/mini.osm.pbf):

```sh
./build/release/examples/osm-pbf/osmstat-arena examples/osm-pbf/testdata/mini.osm.pbf
```

```text
blocks           2
nodes            4 (dense 3, plain 1)
ways             1 (refs 3)
relations        1 (members 2)
tags             7 (nodes 4, ways 2, relations 1)
metadata rows    5
id sum           0000000000002ee9
bbox             lat [53.0000000, 53.0000020]  lon [8.7999999, 8.8000020]
distinct keys    3
  key amenity                  3
  key highway                  2
  key name                     2
```

`osmstat-stream` prints the same lines. `metadata rows` counts the entities that come with
metadata. `id sum` adds up every entity's id, wrapping at 64 bits, and prints the total in hex as a
quick check that two runs saw the same entities. The list under `distinct keys` stops at the ten
most-used keys.

## The format

OpenStreetMap maps the world with nodes, ways and relations. A node is a point with a latitude and
a longitude. A way is an ordered list of nodes, such as a road. A relation groups other entities,
for example the ways of a bus route. Any of them can carry tags. A tag is a pair of strings, a key
and a value, such as `highway=residential`. A
[PBF file](https://wiki.openstreetmap.org/wiki/PBF_Format) stores them in Protobuf messages from
two proto2 schemas,
[`fileformat.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/proto/fileformat.proto)
and
[`osmformat.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/proto/osmformat.proto).

```proto
message BlobHeader {
  required string type = 1;
  optional bytes indexdata = 2;
  required int32 datasize = 3;
}

message Blob {
  optional int32 raw_size = 2;
  oneof data {
    bytes raw = 1;
    bytes zlib_data = 3;
    bytes lzma_data = 4;
    bytes OBSOLETE_bzip2_data = 5 [deprecated=true];
    bytes lz4_data = 6;
    bytes zstd_data = 7;
  }
}
```

The file is cut into frames. Each frame opens with the size of its `BlobHeader`, written as a
4-byte big-endian number. The header's `type` says what the blob holds, and its `datasize` gives
the length of the `Blob` after it. The blob's payload sits in the `data` oneof, either uncompressed
in `raw` or compressed in one of five ways. For a compressed payload, `raw_size` gives the size it
inflates to. Files usually use zlib.

The first blob is of type `"OSMHeader"` and holds a `HeaderBlock`. Its `required_features` lists
what a reader must support to read the file. A reader that doesn't know one of them has to refuse
it. In practice every blob after it is `"OSMData"` and holds a `PrimitiveBlock`:

```proto
message PrimitiveBlock {
  required StringTable stringtable = 1;
  repeated PrimitiveGroup primitivegroup = 2;
  optional int32 granularity = 17 [default=100];
  optional int64 lat_offset = 19 [default=0];
  optional int64 lon_offset = 20 [default=0];
  // ...
}

message PrimitiveGroup {
  repeated Node nodes = 1;
  optional DenseNodes dense = 2;
  repeated Way ways = 3;
  repeated Relation relations = 4;
  // ...
}

message DenseNodes {
  repeated sint64 id = 1 [packed = true];
  optional DenseInfo denseinfo = 5;
  repeated sint64 lat = 8 [packed = true];
  repeated sint64 lon = 9 [packed = true];
  repeated int32 keys_vals = 10 [packed = true];
}
```

Entities refer to strings by their index in the block's `stringtable`.

A `PrimitiveGroup` holds one kind of entity. Nodes usually come as `DenseNodes`, stored as columns
with an element per node. The `id`, `lat` and `lon` columns are delta-coded. Each element holds the
difference from the element before it. In `keys_vals`, each node's tags appear as pairs of key and
value indexes, and a 0 ends the node's list. Because 0 is the end marker, entry 0 of the string
table is always left empty. `denseinfo` keeps the nodes' metadata, such as their versions, in more
columns.

Each way and each relation is a message of its own, with an `id`, packed `keys` and `vals` arrays
of string indexes for its tags, and its metadata in an `Info` sub-message. A `Way` lists its nodes'
ids in `refs`, and a `Relation` lists its members' ids in `memids`. Both lists are delta-coded. A
plain `Node` has the same `id`, tags and `Info`, plus a `lat` and `lon` that aren't delta-coded.

Coordinates are stored as integers. A latitude in nanodegrees is `lat_offset + granularity * lat`,
and a longitude works the same way with `lon_offset`. A block that leaves these fields out uses the
schema's defaults.

## The arena program

`osmstat-arena` starts its loop over the file's frames like this:

```cpp
std::string inflated;
std::vector<char> scratch(8u * 1024 * 1024);
rapidproto::Arena arena(scratch.data(), scratch.size());
bool failed = false;

std::size_t offset = 0;
while (const auto header_bytes = osmpbf_input::next_frame(*file, offset)) {
    arena.reset();
    rapidproto::ArenaDecodeError err{};

    const pbf::BlobHeader* header =
        pbf::BlobHeader::decode(rapidproto::ByteView(*header_bytes), arena, &err);
    if (header == nullptr) {
        // print an error and return 1
    }
    const auto blob_bytes = osmpbf_input::take_blob(*file, offset, header->datasize());
    if (!blob_bytes) {
        return 1;  // take_blob printed why
    }
    const pbf::Blob* blob = pbf::Blob::decode(rapidproto::ByteView(*blob_bytes), arena, &err);
    if (blob == nullptr) {
        // print an error and return 1
    }
    // ...
}
```

One arena serves the whole run. It starts out on an 8 MiB buffer the program allocates itself.
`arena.reset()` at the top of each frame lets the frame's decodes reuse its memory
([what a reset keeps](arena.md#the-arena)). The `Blob` is decoded into the same arena from the
`datasize` bytes after the header, which `take_blob` returns.

```cpp
std::string_view raw, deflated;
blob->data(
    [&](pbf::Blob::Data::raw, std::string_view v) { raw = v; },
    [&](pbf::Blob::Data::zlib_data, std::string_view v) { deflated = v; },
    // lzma_data and OBSOLETE_bzip2_data are refused the same way
    [&](pbf::Blob::Data::lz4_data, std::string_view) { failed = unsupported("lz4"); },
    [&](pbf::Blob::Data::zstd_data, std::string_view) { failed = unsupported("zstd"); },
    [&](std::monostate) {
        // print that the blob has no payload
        failed = true;
    });
if (failed) {
    return 1;  // the handler printed why
}
const auto payload =
    osmpbf_input::blob_payload(raw, deflated, blob->raw_size().value_or(0), inflated);
if (!payload) {
    return 1;  // blob_payload printed why
}
```

The oneof's method, `data()`, calls the handler whose
[member tag type](arena.md#what-each-field-kind-returns) names the member that's set, or the
`std::monostate` handler when none is. For any member besides `raw` and `zlib_data`,
`unsupported()` prints a message such as `osmstat: unsupported blob compression 'lz4'` and returns
`true`. The handler stores that in `failed`, and once `data()` returns, a set flag stops the
program. `blob_payload` passes raw bytes through and inflates zlib data into the one `inflated`
string the program reuses for every frame. It prints its own errors.

An `"OSMHeader"` payload is decoded as a `HeaderBlock` into the same arena. The program checks each
name in its `required_features()`. A name other than `OsmSchema-V0.6`, `DenseNodes` or
`HistoricalInformation` stops the run with `osmstat: file requires unsupported feature '<name>'`.
Blobs of any type other than `"OSMHeader"` and `"OSMData"` are skipped. A data block takes a single
decode:

```cpp
const pbf::PrimitiveBlock* block =
    pbf::PrimitiveBlock::decode(rapidproto::ByteView(*payload), arena, &err);
if (block == nullptr) {
    // print an error and return 1
}
walk_block(block, stats, key_counts);
```

`PrimitiveBlock::decode` builds the whole block in the arena before `walk_block` reads any of it.
The walk starts with the scaling fields, then loops over the groups:

```cpp
const std::int64_t granularity = block->granularity().value_or(100);
const std::int64_t lat_offset = block->lat_offset().value_or(0);
const std::int64_t lon_offset = block->lon_offset().value_or(0);
const rapidproto::StringArrayView strings = block->stringtable()->s();
key_counts.assign(strings.size(), 0);
// count_key(k) adds one to key_counts[k] if k is in range

for (const pbf::PrimitiveGroup& group : block->primitivegroup()) {
    if (const pbf::DenseNodes* dense = group.dense()) {
        std::uint64_t id = 0;
        for (const std::int64_t d : dense->id()) {
            id += static_cast<std::uint64_t>(d);
            stats.id_sum += id;
        }
        std::int64_t lat = 0, lon = 0;
        for (const std::int64_t d : dense->lat()) {
            lat = osmstat::wrap_add(lat, d);
            stats.see_lat(osmstat::coord_nano(lat_offset, granularity, lat));
        }
        // lon, the node count, keys_vals and denseinfo follow
    }
    // plain nodes follow
    for (const pbf::Way& way : group.ways()) {
        ++stats.ways;
        stats.id_sum += static_cast<std::uint64_t>(way.id());
        stats.way_refs += way.refs().size();
        // tags and Info follow
    }
    // relations follow
}
stats.blocks += 1;
stats.merge_block_keys(key_counts, [&](std::size_t i) { return strings[i]; });
```

`granularity()` returns a `std::optional<std::int32_t>` because the field is `optional`. RapidProto
doesn't apply the schema's `[default=100]` ([absent fields](semantics.md#absent-fields)), so the
walk does it with `value_or`. The `id`, `lat` and `lon` columns come back as
`rapidproto::ArrayView<std::int64_t>`. A running total in each loop undoes the delta coding. The
walk counts tag keys by their index into the string table, `strings`, and looks up the names only
at the end of the block.

The walk has to finish before the next frame starts, because that frame's `reset()` discards the
decoded block. The bytes of the strings in `strings` aren't copied into the arena. They stay in the
input. For a zlib block that's `inflated`, which the next inflate replaces.

## The streaming program

`osmstat-stream` uses the streaming decoder on the frames too. This is its `Blob` decode:

```cpp
// st holds the rapidproto::DecodeStatus of the BlobHeader decode
std::string_view raw, deflated;
std::int64_t raw_size = 0;
st = pbf::Blob{*blob_bytes}.decode(
    [&](pbf::Blob::raw_size, std::int32_t v) { raw_size = v; },
    [&](pbf::Blob::raw, std::string_view v) { raw = v; },
    [&](pbf::Blob::zlib_data, std::string_view v) { deflated = v; },
    // lzma_data and OBSOLETE_bzip2_data are refused the same way
    [&](pbf::Blob::lz4_data, std::string_view) { return unsupported("lz4"); },
    [&](pbf::Blob::zstd_data, std::string_view) { return unsupported("zstd"); });
if (st.aborted) {
    return 1;  // unsupported() printed why
}
if (!st.ok()) {
    // print an error and return 1
}
const auto payload = osmpbf_input::blob_payload(raw, deflated, raw_size, inflated);
```

To the streaming decoder the oneof's members are [ordinary fields](streaming.md#field-kinds). Each
has a handler of its own, which takes the member's
[field tag type](streaming.md#handlers), `pbf::Blob::zlib_data` for example, as its first
parameter. This program's `unsupported()` prints the same message as the arena program's and
returns `rapidproto::DecodeStatus::abort()`, which
[ends the decode](streaming.md#errors-and-stopping-early) with `st.aborted` set. Inflating waits
until `decode` returns, since `raw_size` may come after `zlib_data`.

A data block is decoded twice. The first pass reads the string table and the scaling fields:

```cpp
strings.clear();
std::int64_t granularity = 100, lat_offset = 0, lon_offset = 0;
rapidproto::DecodeStatus st = pbf::PrimitiveBlock{payload}.decode(
    [&](pbf::PrimitiveBlock::stringtable, pbf::StringTable t) {
        return t.decode([&](pbf::StringTable::s, std::string_view s) { strings.push_back(s); });
    },
    [&](pbf::PrimitiveBlock::granularity, std::int32_t v) { granularity = v; },
    [&](pbf::PrimitiveBlock::lat_offset, std::int64_t v) { lat_offset = v; },
    [&](pbf::PrimitiveBlock::lon_offset, std::int64_t v) { lon_offset = v; });
if (!st.ok()) {
    return st;
}
```

The locals begin at the schema's default values because a field the block leaves out never reaches
a handler.

The decoder calls handlers in the order it meets their fields. The walk converts each coordinate as
it arrives, so it needs the three scaling fields before it starts. It also sizes its key counters
by the string table. A writer may put all four fields after the groups. One that writes fields in
number order puts `granularity`, `lat_offset` and `lon_offset` (17, 19 and 20) after
`primitivegroup` (2), as the test file's last block does. So the first pass handles those four
fields and nothing else, and skips each group by jumping over its length. The second pass handles
only `primitivegroup` and jumps over the string table the same way. No sub-message is decoded
twice.

The second pass, trimmed to the dense nodes' coordinates:

```cpp
st = pbf::PrimitiveBlock{payload}.decode(
    [&](pbf::PrimitiveBlock::primitivegroup, pbf::PrimitiveGroup group) {
        std::int64_t dense_lat = 0, dense_lon = 0;
        return group.decode(
            // handlers for nodes, ways and relations
            [&](pbf::PrimitiveGroup::dense, pbf::DenseNodes dense) {
                return dense.decode(
                    // handlers for id, keys_vals and denseinfo
                    [&](pbf::DenseNodes::lat, std::int64_t d) {
                        dense_lat = osmstat::wrap_add(dense_lat, d);
                        stats.see_lat(osmstat::coord_nano(lat_offset, granularity, dense_lat));
                    },
                    [&](pbf::DenseNodes::lon, std::int64_t d) {
                        dense_lon = osmstat::wrap_add(dense_lon, d);
                        stats.see_lon(osmstat::coord_nano(lon_offset, granularity, dense_lon));
                    });
            });
    });
```

A handler that receives a sub-message returns that sub-message's `decode(...)`. A malformed node,
way or relation then fails the whole block ([sub-messages](streaming.md#sub-messages)). The
running totals live in the `primitivegroup` handler and restart at 0 with each group.

The decoder calls a packed column's handler once per element and finishes one column before it
starts the next. Pairing each latitude with its longitude would mean storing a column first. None
of the statistics needs pairs, though. The bounding box keeps a range for latitudes and a separate
one for longitudes.

## Building and running

The example needs zlib's development files. Without them CMake prints
`-- rapidproto: zlib not found, skipping the osm-pbf example` and leaves both programs out. From
the repository root:

```sh
cmake --preset release
cmake --build --preset release --target osmstat-arena osmstat-stream
ctest --test-dir build/release -R rapidproto_osmstat
```

The test needs Python 3. It runs both programs on the test file and compares their output with the
expected lines. For real data, download [Geofabrik](https://download.geofabrik.de/)'s extract of
Bremen:

```sh
curl -o build/bremen-latest.osm.pbf https://download.geofabrik.de/europe/germany/bremen-latest.osm.pbf
./build/release/examples/osm-pbf/osmstat-arena build/bremen-latest.osm.pbf
./build/release/examples/osm-pbf/osmstat-stream build/bremen-latest.osm.pbf
```

Statistics go to stdout and timings to stderr. `osmstat-arena` times `decode` and `walk` apart,
since it builds the message first and reads it afterwards. In `osmstat-stream` the handlers count
during the decode. One `decode+walk` line covers both. The
[OpenStreetMap benchmarks](benchmarks.md#openstreetmap-data) compare the two decoders on a January
2025 snapshot of this extract, with decode and walk code of their own. In those benchmarks,
splitting the file into frames and inflating them takes more of the whole-file time than decoding
the blocks.

When either program stops on bad input, it prints an `osmstat:` message on stderr, leaves stdout
empty and exits with status 1. The streaming program checks only the parts its handlers decode
([what a decode checks](streaming.md#what-a-decode-checks)), so some malformed files that the arena
program refuses get through it. Each program reads the whole file into memory first and doesn't
bound the memory a block needs after that. The arena program sets no
[capacity limit](arena.md#limiting-memory) on its arena, and the streaming program keeps a view of
every entry in a block's string table. A crafted file can run either one out of memory.

The [Rust version](https://github.com/VeaaC/rapidproto/tree/main/rust/examples/osm-pbf) of this
example is a single program, `osmstat`, which uses the streaming decoder when given `--stream`.
