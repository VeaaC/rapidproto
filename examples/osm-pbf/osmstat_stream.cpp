// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// osmstat, STREAMING model: decode an OpenStreetMap .osm.pbf file and print statistics about
// it. Nothing is materialized: every field's value is handed to a callback as it is decoded,
// and delta accumulators live in locals. The sibling osmstat_arena.cpp computes the same
// statistics with the arena model; the two print identical stdout.
//
// One structural difference: tag keys reference the block's stringtable by index, and wire
// order does not guarantee the stringtable arrives before the groups that use it. So each
// block is decoded TWICE -- a cheap pass collecting only the stringtable and the coordinate
// scaling fields, then the walk. Skipping unwanted fields is what streaming decoders are
// good at.
//
// Timing goes to stderr; decode and walk are one fused number here -- nothing is
// materialized, so there is nothing to re-walk.

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "fileformat.rp.stream.hpp"  // OSMPBF::BlobHeader / OSMPBF::Blob (streaming)
#include "osm_stats.hpp"
#include "osmformat.rp.stream.hpp"  // OSMPBF::HeaderBlock / OSMPBF::PrimitiveBlock (streaming)
#include "pbf_input.hpp"
#include "rapidproto/runtime.hpp"

namespace pbf = rp::stream::OSMPBF;
using osmstat::Stats;

namespace {

// Prints the refusal and returns abort(), which ends the decode.
rapidproto::DecodeStatus unsupported(const char* scheme) {
    std::fprintf(stderr, "osmstat: unsupported blob compression '%s'\n", scheme);
    return rapidproto::DecodeStatus::abort();
}

// Walk one PrimitiveBlock payload (both passes). On a malformed block, returns the status of the
// pass that failed.
rapidproto::DecodeStatus walk_block(std::string_view payload, Stats& stats,
                                    std::vector<std::string_view>& strings,
                                    std::vector<std::uint64_t>& key_counts) {
    // Pass 1: the stringtable and the coordinate scaling fields, everything else skipped.
    // An absent field fires no callback, so the schema's defaults are the initial values.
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

    key_counts.assign(strings.size(), 0);
    const auto count_key = [&](std::uint64_t k) {
        if (k < key_counts.size()) {
            ++key_counts[static_cast<std::size_t>(k)];
        }
    };
    // Every entity kind carries the same optional Info sub-message; count it, skip its fields.
    const auto count_info = [&](pbf::Info info) {
        ++stats.info_rows;
        return info.decode();
    };

    // Pass 2: the groups. Per-entity state lives in the enclosing lambdas' locals; every
    // packed array fires its callback once per element, in wire order.
    st = pbf::PrimitiveBlock{payload}.decode(
        [&](pbf::PrimitiveBlock::primitivegroup, pbf::PrimitiveGroup group) {
            std::uint64_t dense_id = 0;  // uint64: hostile deltas wrap, defined behavior
            std::int64_t dense_lat = 0, dense_lon = 0;
            std::optional<std::uint32_t> pending_key;  // keys_vals: a key awaiting its value
            return group.decode(
                [&](pbf::PrimitiveGroup::dense, pbf::DenseNodes dense) {
                    return dense.decode(
                        [&](pbf::DenseNodes::id, std::int64_t d) {
                            dense_id += static_cast<std::uint64_t>(d);
                            stats.id_sum += dense_id;
                            ++stats.dense_nodes;
                        },
                        [&](pbf::DenseNodes::lat, std::int64_t d) {
                            dense_lat = osmstat::wrap_add(dense_lat, d);
                            stats.see_lat(osmstat::coord_nano(lat_offset, granularity, dense_lat));
                        },
                        [&](pbf::DenseNodes::lon, std::int64_t d) {
                            dense_lon = osmstat::wrap_add(dense_lon, d);
                            stats.see_lon(osmstat::coord_nano(lon_offset, granularity, dense_lon));
                        },
                        [&](pbf::DenseNodes::keys_vals, std::int32_t v) {
                            // (key value)* pairs per node, 0-terminated.
                            if (pending_key) {  // v is the value of the pending key
                                ++stats.node_tags;
                                count_key(*pending_key);
                                pending_key.reset();
                            } else if (v != 0) {  // v is a key (0 is the node terminator)
                                pending_key = static_cast<std::uint32_t>(v);
                            }
                        },
                        [&](pbf::DenseNodes::denseinfo, pbf::DenseInfo info) {
                            return info.decode(
                                [&](pbf::DenseInfo::version, std::int32_t) { ++stats.info_rows; });
                        });
                },
                [&](pbf::PrimitiveGroup::nodes, pbf::Node node) {
                    return node.decode(
                        [&](pbf::Node::id, std::int64_t id) {
                            ++stats.plain_nodes;
                            stats.id_sum += static_cast<std::uint64_t>(id);
                        },
                        [&](pbf::Node::lat, std::int64_t lat) {
                            stats.see_lat(osmstat::coord_nano(lat_offset, granularity, lat));
                        },
                        [&](pbf::Node::lon, std::int64_t lon) {
                            stats.see_lon(osmstat::coord_nano(lon_offset, granularity, lon));
                        },
                        [&](pbf::Node::keys, std::uint32_t k) {
                            ++stats.node_tags;
                            count_key(k);
                        },
                        [&](pbf::Node::info, pbf::Info i) { return count_info(i); });
                },
                [&](pbf::PrimitiveGroup::ways, pbf::Way way) {
                    ++stats.ways;
                    return way.decode(
                        [&](pbf::Way::id, std::int64_t id) {
                            stats.id_sum += static_cast<std::uint64_t>(id);
                        },
                        [&](pbf::Way::refs, std::int64_t) { ++stats.way_refs; },
                        [&](pbf::Way::keys, std::uint32_t k) {
                            ++stats.way_tags;
                            count_key(k);
                        },
                        [&](pbf::Way::info, pbf::Info i) { return count_info(i); });
                },
                [&](pbf::PrimitiveGroup::relations, pbf::Relation rel) {
                    ++stats.relations;
                    return rel.decode(
                        [&](pbf::Relation::id, std::int64_t id) {
                            stats.id_sum += static_cast<std::uint64_t>(id);
                        },
                        [&](pbf::Relation::memids, std::int64_t) { ++stats.relation_members; },
                        [&](pbf::Relation::keys, std::uint32_t k) {
                            ++stats.relation_tags;
                            count_key(k);
                        },
                        [&](pbf::Relation::info, pbf::Info i) { return count_info(i); });
                });
        });
    if (!st.ok()) {
        return st;
    }

    stats.blocks += 1;
    stats.merge_block_keys(key_counts, [&](std::size_t i) { return strings[i]; });
    return st;
}

}  // namespace

int main(int argc, char** argv) {
    // No flags: an argument such as --help gets the usage line.
    if (argc != 2 || argv[1][0] == '-') {
        std::fprintf(stderr, "usage: osmstat-stream <file.osm.pbf>\n");
        return 2;
    }

    osmpbf_input::Stopwatch clock;
    const auto file = osmpbf_input::read_file(argv[1]);
    if (!file) {
        return 1;  // read_file printed why
    }
    const double t_read = clock.take();

    Stats stats;
    std::vector<std::string_view> strings;
    std::vector<std::uint64_t> key_counts;
    std::string inflated;  // reused across blocks
    double t_inflate = 0, t_walk = 0;
    std::uint64_t payload_bytes = 0;
    bool header_seen = false;

    std::size_t offset = 0;
    while (const auto header_bytes = osmpbf_input::next_frame(*file, offset)) {
        // Where the BlobHeader and the Blob start in the file, for the error messages.
        const std::size_t header_offset = offset - header_bytes->size();
        const std::size_t blob_offset = offset;
        clock.take();
        // BlobHeader: two fields wanted, the rest skipped.
        std::string_view blob_type;
        std::optional<std::int32_t> datasize;
        rapidproto::DecodeStatus st = pbf::BlobHeader{*header_bytes}.decode(
            [&](pbf::BlobHeader::type, std::string_view v) { blob_type = v; },
            [&](pbf::BlobHeader::datasize, std::int32_t v) { datasize = v; });
        if (!st.ok()) {
            std::fprintf(stderr, "osmstat: bad BlobHeader at offset %zu (%s)\n", header_offset,
                         rapidproto::to_string(st).c_str());
            return 1;
        }
        // A streaming decode doesn't check required fields, and without a datasize there's no
        // Blob to read.
        if (!datasize) {
            std::fprintf(stderr,
                         "osmstat: bad BlobHeader at offset %zu (missing required field %u)\n",
                         header_offset, static_cast<unsigned>(pbf::BlobHeader::datasize::kNumber));
            return 1;
        }
        const auto blob_bytes = osmpbf_input::take_blob(*file, offset, *datasize);
        if (!blob_bytes) {
            return 1;  // take_blob printed why
        }

        // Blob: the payload oneof's members are plain fields to a streaming decoder. Wire
        // order applies here too -- raw_size usually precedes zlib_data but nothing
        // guarantees it, so the deflated view is only remembered and inflated after decode()
        // returns, when both fields have been seen.
        std::string_view raw, deflated;
        std::int64_t raw_size = 0;
        st = pbf::Blob{*blob_bytes}.decode(
            [&](pbf::Blob::raw_size, std::int32_t v) { raw_size = v; },
            [&](pbf::Blob::raw, std::string_view v) { raw = v; },
            [&](pbf::Blob::zlib_data, std::string_view v) { deflated = v; },
            [&](pbf::Blob::lzma_data, std::string_view) { return unsupported("lzma"); },
            [&](pbf::Blob::OBSOLETE_bzip2_data, std::string_view) { return unsupported("bzip2"); },
            [&](pbf::Blob::lz4_data, std::string_view) { return unsupported("lz4"); },
            [&](pbf::Blob::zstd_data, std::string_view) { return unsupported("zstd"); });
        if (st.aborted) {
            return 1;  // unsupported() printed why
        }
        if (!st.ok()) {
            std::fprintf(stderr, "osmstat: bad Blob at offset %zu (%s)\n", blob_offset,
                         rapidproto::to_string(st).c_str());
            return 1;
        }
        clock.take();
        const auto payload = osmpbf_input::blob_payload(raw, deflated, raw_size, inflated);
        if (!payload) {
            return 1;  // blob_payload printed why
        }
        t_inflate += clock.take();
        payload_bytes += payload->size();

        if (blob_type == "OSMHeader") {
            st = pbf::HeaderBlock{*payload}.decode(
                [&](pbf::HeaderBlock::required_features, std::string_view f) {
                    if (osmstat::feature_supported(f)) {
                        return rapidproto::DecodeStatus::success();
                    }
                    std::fprintf(stderr, "osmstat: file requires unsupported feature '%s'\n",
                                 std::string(f).c_str());
                    return rapidproto::DecodeStatus::abort();
                });
            if (st.aborted) {
                return 1;  // the handler printed why
            }
            if (!st.ok()) {
                std::fprintf(stderr,
                             "osmstat: bad OSMHeader block in the Blob at offset %zu (%s)\n",
                             blob_offset, rapidproto::to_string(st).c_str());
                return 1;
            }
            header_seen = true;
        } else if (blob_type == "OSMData") {
            st = walk_block(*payload, stats, strings, key_counts);
            if (!st.ok()) {
                std::fprintf(stderr, "osmstat: bad PrimitiveBlock in the Blob at offset %zu (%s)\n",
                             blob_offset, rapidproto::to_string(st).c_str());
                return 1;
            }
        }
        t_walk += clock.take();
    }
    if (offset != file->size()) {
        return 1;  // next_frame already reported the framing error
    }
    if (!header_seen) {
        std::fprintf(stderr, "osmstat: no OSMHeader block; is this an .osm.pbf file?\n");
        return 1;
    }

    stats.print(stdout);
    std::fprintf(stderr, "model            stream\n");
    std::fprintf(stderr, "read             %.3fs (%.1f MiB/s, %zu bytes)\n", t_read,
                 osmstat::mib_per_s(file->size(), t_read), file->size());
    std::fprintf(stderr, "inflate          %.3fs (%.1f MiB/s of payload)\n", t_inflate,
                 osmstat::mib_per_s(payload_bytes, t_inflate));
    std::fprintf(stderr, "decode+walk      %.3fs (%.1f MiB/s of payload)\n", t_walk,
                 osmstat::mib_per_s(payload_bytes, t_walk));
    return 0;
}
