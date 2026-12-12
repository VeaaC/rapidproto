# OSM PBF statistics

This example is one statistics tool for OpenStreetMap PBF files, written once for each decoder in
a file of its own.
[`osmstat_arena.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osmstat_arena.cpp)
uses the arena decoder and
[`osmstat_stream.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osmstat_stream.cpp)
the streaming decoder; they build into `osmstat-arena` and `osmstat-stream`. Both print the same
element counts, bounding box and most common tag keys.
[Reading OpenStreetMap files](../../docs/osm-pbf.md) walks through the two programs and the
format. The
[Rust version](https://github.com/VeaaC/rapidproto/blob/main/rust/examples/osm-pbf/README.md)
is a single `osmstat` that switches decoders with `--stream`.

The programs need zlib, though RapidProto itself doesn't. Without it, CMake skips the example with
a message. Inside the repository the example is built along with the tests, and those are on by
default:

```sh
cmake --preset release
cmake --build --preset release --target osmstat-arena osmstat-stream
ctest --test-dir build/release -R rapidproto_osmstat
```

The test runs both programs on the 377-byte fixture in `testdata/`, compares their output with
totals worked out by hand and expects both to fail on a truncated copy. It also checks the fixture
against the script that generates it. Without Python 3, CMake leaves the test out. For a run on a
real extract, see [Building and running](../../docs/osm-pbf.md#building-and-running) in the manual.

## Building outside the repository

With RapidProto [installed to a prefix](../../docs/integration.md#getting-the-helper), the example
builds on its own:

```sh
cmake -S examples/osm-pbf -B osm-build -DCMAKE_PREFIX_PATH=<prefix>
cmake --build osm-build && ctest --test-dir osm-build
```

## Headers and schema

[`pbf_input.hpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/pbf_input.hpp)
splits the file into blocks and inflates them with zlib.
[`osm_stats.hpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osm_stats.hpp)
holds the counters both programs fill and prints them. The schema files,
[`proto/fileformat.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/proto/fileformat.proto)
and
[`proto/osmformat.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/proto/osmformat.proto),
are unmodified copies from [OSM-binary](https://github.com/openstreetmap/OSM-binary) v1.7.0. They're
under the MIT license, copyright 2010 Scott A. Crosby, with the full text in each file's header.
[THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md) lists both.
