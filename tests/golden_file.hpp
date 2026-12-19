// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The golden-file protocol the golden suites share: read the pinned bytes, compare with a
// line-level diagnostic, and honor RAPIDPROTO_REGEN_GOLDEN. Two readers stay outside it:
// test_wire.cpp and test_integration.cpp return std::optional to tell a missing fixture from an
// empty one, which read_file's returns-empty contract can't.

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include "catch_amalgamated.hpp"

namespace rapidproto::test {

inline std::string read_file(const std::string& path) {
    const std::ifstream file(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

// The first differing line of two blobs, for a byte-compare's INFO: a failed golden CHECK on a
// large header is unreadable without it.
inline std::string first_difference(const std::string& expected, const std::string& actual) {
    std::istringstream exp(expected);
    std::istringstream act(actual);
    std::string exp_line;
    std::string act_line;
    int number = 1;
    while (true) {
        const bool exp_ok = static_cast<bool>(std::getline(exp, exp_line));
        const bool act_ok = static_cast<bool>(std::getline(act, act_line));
        if (!exp_ok && !act_ok) {
            return "(no line difference; trailing-newline mismatch?)";
        }
        if (exp_ok != act_ok || exp_line != act_line) {
            return "first diff at line " + std::to_string(number) +
                   ":\n  expected: " + (exp_ok ? exp_line : "<eof>") +
                   "\n  actual:   " + (act_ok ? act_line : "<eof>");
        }
        ++number;
    }
}

// Opt-in regeneration. check.sh unsets RAPIDPROTO_REGEN_GOLDEN above its mode branches, so a
// variable left over from a regen can't turn a gate run into a rewrite.
inline bool regen_goldens() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test binary, opt-in regeneration only
    return std::getenv("RAPIDPROTO_REGEN_GOLDEN") != nullptr;
}

// The compare half alone: byte-compare with the line diagnostic and no regen path. For goldens
// something else writes (rapidprotoc writes the coexistence set through regen_goldens.sh); a test
// that overwrote them would compare the library with itself instead of with the CLI.
inline void compare_golden(const std::string& golden_path, const std::string& label,
                           const std::string& actual) {
    const std::string expected = read_file(golden_path);
    INFO("golden: " << label);
    INFO(first_difference(expected, actual));
    CHECK(actual == expected);
}

// The regen-or-compare protocol: overwrite the golden under RAPIDPROTO_REGEN_GOLDEN (warning so a
// regen run is visibly not a verification), otherwise byte-compare with the line diagnostic.
// `label` names the case in both paths.
inline void check_golden(const std::string& golden_path, const std::string& label,
                         const std::string& actual) {
    if (regen_goldens()) {
        std::ofstream(golden_path, std::ios::binary) << actual;
        WARN("regenerated golden: " << label);
        return;
    }
    compare_golden(golden_path, label, actual);
}

}  // namespace rapidproto::test
