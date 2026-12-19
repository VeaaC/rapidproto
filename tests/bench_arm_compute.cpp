// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The compute Instance arm (see bench_arm_compute.hpp).
#include "bench_arm_compute.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "bench_harness.hpp"
#include "bench_payloads.hpp"
#include "google/cloud/compute/v1beta/compute.rp.hpp"
#include "rapidproto/arena_runtime.hpp"
#include "rapidproto/runtime.hpp"

// The generated types live under one root per model; this file uses the arena decoders only, so
// alias the package once.
namespace google = rp::arena::google;

namespace rpcompute {
namespace {

// Reads the repeated and map fields the payload populates, except `tags.items`, so no part of the
// decode can be optimized away and the checksum depends on the decoded message.
std::uint64_t checksum_compute(const google::cloud::compute::v1beta::Instance* inst) {
    if (inst == nullptr) {
        return 0;
    }
    std::uint64_t s = inst->name().value_or("").size() + inst->description().value_or("").size();
    for (const auto& disk : inst->disks()) {
        s += disk.device_name().value_or("").size() +
             static_cast<std::uint64_t>(disk.disk_size_gb().value_or(0)) +
             disk.type().value_or("").size();
    }
    for (const auto& nic : inst->network_interfaces()) {
        s += nic.name().value_or("").size() + nic.network().value_or("").size();
    }
    for (const auto& entry : inst->labels()) {
        s += entry.key().size() + entry.value().size();
    }
    // The rest of the populated fields. decode() builds the whole message either way; reading
    // them keeps the checksum sensitive to their decode, so a later profile or payload change
    // can't quietly stop measuring them.
    for (const auto& acct : inst->service_accounts()) {
        s += acct.email().value_or("").size() + acct.scopes().size();
    }
    for (const auto& acc : inst->guest_accelerators()) {
        s += static_cast<std::uint64_t>(acc.accelerator_count().value_or(0));
    }
    if (const auto* meta = inst->metadata()) {
        for (const auto& item : meta->items()) {
            s += item.key().value_or("").size() + item.value().value_or("").size();
        }
    }
    if (const auto* sched = inst->scheduling()) {
        s += static_cast<std::uint64_t>(sched->automatic_restart().value_or(false));
    }
    return s;
}

// Read the payload encoded at build time. A missing file is fatal rather than a skipped arm: the
// arm is compiled in only when CMake found the corpus, so a missing payload means a broken build.
std::string read_compute_payload() {
    errno = 0;
    std::FILE* file = std::fopen(RAPIDPROTO_COMPUTE_PAYLOAD, "rb");
    if (file == nullptr) {
        std::fprintf(stderr, "bench: cannot read '%s'%s\n", RAPIDPROTO_COMPUTE_PAYLOAD,
                     rpbench::errno_reason(errno).c_str());
        std::abort();
    }
    std::string out;
    char chunk[8192];
    std::size_t got = 0;
    while ((got = std::fread(chunk, 1, sizeof chunk, file)) > 0) {
        out.append(chunk, got);
    }
    const bool bad = std::ferror(file) != 0;
    const int error = errno;  // fclose may change it
    std::fclose(file);
    if (bad) {
        std::fprintf(stderr, "bench: cannot read '%s'%s\n", RAPIDPROTO_COMPUTE_PAYLOAD,
                     rpbench::errno_reason(error).c_str());
        std::abort();
    }
    return out;
}

}  // namespace

bool run_arm() {
    // One compute.proto Instance. No protoc arm: protoc's C++ for a 103k-line schema is
    // impractical to build, and the question here is RapidProto against itself. Does the
    // flattened decoder cost throughput? This file's code is about 4 times the size it is when
    // built with -DRP_FLATTEN=, which empties the flatten attribute the generated decoders
    // carry. Compare this arm between the two builds; that experiment is still open. Every
    // RapidProto arm shares this translation unit, so a delta under about 6.5% here is layout
    // noise (docs/benchmark-method.md#code-placement).
    {
        const std::string cbuf = read_compute_payload();
        const rapidproto::ByteView cview(cbuf);
        rapidproto::Arena setup;
        const std::uint64_t expect =
            checksum_compute(google::cloud::compute::v1beta::Instance::decode(cview, setup));
        // A payload that decodes to nothing fails the arm (see run_arm() in the header).
        if (expect == 0) {
            std::fprintf(stderr,
                         "bench: '%s' decodes to a zero checksum; the compute Instance payload "
                         "may be empty or stale\n",
                         RAPIDPROTO_COMPUTE_PAYLOAD);
            return false;
        }
        rapidproto::Arena cwarm;
        std::vector<rpbench::Arm> carms = {
            {"arena-cold",
             [&]() {
                 rapidproto::Arena a;
                 return checksum_compute(
                     google::cloud::compute::v1beta::Instance::decode(cview, a));
             }},
            {"arena-warm",
             [&]() {
                 cwarm.reset();
                 return checksum_compute(
                     google::cloud::compute::v1beta::Instance::decode(cview, cwarm));
             }},
        };
        // With no protoc arm, the cross-check is cold against warm (plus the zero-checksum check
        // above); a disagreement must still reach the exit code.
        if (rpbench::run("compute Instance", static_cast<double>(cbuf.size()), carms) != 0) {
            return false;
        }
    }

    return true;
}

bool dump(const char* dir) {
    const std::string payload = read_compute_payload();
    rapidproto::Arena arena;
    const std::uint64_t sum = checksum_compute(
        google::cloud::compute::v1beta::Instance::decode(rapidproto::ByteView(payload), arena));
    const std::filesystem::path out = std::filesystem::path(dir) / "external";
    return rpbench::write_payload(out / "compute_instance.bin", payload) &&
           rpbench::write_sum(out / "compute_instance.sum", sum);
}

}  // namespace rpcompute
