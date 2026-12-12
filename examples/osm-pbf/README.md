# OSM PBF statistics

This example is one statistics tool for OpenStreetMap PBF files, written once for each decoder in
a file of its own.
[`osmstat_arena.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osmstat_arena.cpp)
uses the arena decoder and
[`osmstat_stream.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osmstat_stream.cpp)
the streaming decoder; they build into `osmstat-arena` and `osmstat-stream`. Both print the same
element counts, bounding box and most common tag keys. The manual's page
[Reading OpenStreetMap files](../../docs/osm-pbf.md) walks through the two programs and the format
and runs them on a real extract. In Rust, one
[`osmstat`](https://github.com/VeaaC/rapidproto/blob/main/rust/examples/osm-pbf/README.md) does
both jobs and picks the streaming decoder when given `--stream`.

The programs need zlib, though RapidProto itself doesn't. Without it, CMake skips the example with
a message. Inside the repository the example is built along with the tests, and those are on by
default:

```sh
cmake --preset release
cmake --build --preset release --target osmstat-arena osmstat-stream
ctest --test-dir build/release -R rapidproto_osmstat
```

The test runs both programs on
[`testdata/mini.osm.pbf`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/testdata/mini.osm.pbf),
a 377-byte file, and expects the totals worked out by hand from both. It also expects both to fail
on a truncated copy, and checks that
[`make_fixture.py`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/testdata/make_fixture.py)
still writes the same file. Without Python 3, CMake leaves the test out.

## Building against an installed RapidProto

After the build above, install RapidProto to a prefix and build the example on its own:

```sh
cmake --install build/release --prefix <prefix>
cmake -S examples/osm-pbf -B build/osm-installed -DCMAKE_PREFIX_PATH=<prefix>
cmake --build build/osm-installed && ctest --test-dir build/osm-installed
```

The example on the main branch can use functions that no release has yet. To build it against a
[release](../../docs/integration.md#getting-the-helper), take the example from that release's tag.

## Headers and schema

[`pbf_input.hpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/pbf_input.hpp)
reads the file's blobs and inflates the compressed ones with zlib.
[`osm_stats.hpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/osm_stats.hpp)
holds the counters both programs fill and prints them. The schema files,
[`proto/fileformat.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/proto/fileformat.proto)
and
[`proto/osmformat.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/osm-pbf/proto/osmformat.proto),
come unchanged from [OSM-binary](https://github.com/openstreetmap/OSM-binary) v1.7.0 and appear in
[THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md). Each file's header carries its MIT license
text and the copyright, 2010 Scott A. Crosby.
