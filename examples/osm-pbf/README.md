# OSM PBF statistics

The two programs here print the same element counts, bounding box and most common tag keys for an
OpenStreetMap PBF file.
[`osmstat_arena.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osmstat_arena.cpp)
reads the file with the arena decoder and
[`osmstat_stream.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osmstat_stream.cpp)
with the streaming decoder; they build into `osmstat-arena` and `osmstat-stream`. The manual's
page [Reading OpenStreetMap files](../../docs/osm-pbf.md) walks through the format and the two
programs, then
[runs them on a real extract](../../docs/osm-pbf.md#building-and-running).

The programs need zlib, though RapidProto itself doesn't. Without it, CMake skips the example with
a message. Inside the repository the example is built along with the tests, and those are on by
default. Build both programs, run the test, then point the programs at a file:

```sh
cmake --preset release
cmake --build --preset release --target osmstat-arena osmstat-stream
ctest --test-dir build/release -R rapidproto_osmstat
build/release/examples/osm-pbf/osmstat-arena examples/osm-pbf/testdata/mini.osm.pbf
build/release/examples/osm-pbf/osmstat-stream examples/osm-pbf/testdata/mini.osm.pbf
```

On the fixture, both programs print this to standard output, with their timings on standard
error:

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

The test checks both programs against these totals, worked out by hand for
[`testdata/mini.osm.pbf`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/testdata/mini.osm.pbf),
a 377-byte file. It also expects both programs to fail on a truncated copy, and checks that
[`make_fixture.py`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/testdata/make_fixture.py)
still writes the same file. Without Python 3, CMake leaves the test out.

## Building against an installed RapidProto

To build the example on its own, install RapidProto from the build above into a prefix, then
configure this directory against it:

```sh
cmake --install build/release --prefix <prefix>
cmake -S examples/osm-pbf -B build/osm-installed -DCMAKE_PREFIX_PATH=<prefix>
cmake --build build/osm-installed && ctest --test-dir build/osm-installed
```

If you [install a release](../../docs/integration.md#getting-the-helper) instead, build this
directory as it is at that release's tag, because the programs here may call functions the release
doesn't have.

## Headers and schema

[`pbf_input.hpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/pbf_input.hpp)
reads the file's blobs and inflates the compressed ones with zlib.
[`osm_stats.hpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osm_stats.hpp)
holds the counters both programs fill and prints them. The schema files,
[`proto/fileformat.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/proto/fileformat.proto)
and
[`proto/osmformat.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/proto/osmformat.proto),
are copied unchanged from [OSM-binary](https://github.com/openstreetmap/OSM-binary) v1.7.0 and
listed in [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md). Each file's header carries its
MIT license text and the copyright, 2010 Scott A. Crosby.

## The Rust version

In Rust, a single `osmstat` in
[`rust/examples/osm-pbf`](https://github.com/VeaaC/rapidproto/blob/main/rust/examples/osm-pbf/README.md)
does both jobs. It reads with the arena decoder unless you pass `--stream`.
