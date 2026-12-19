#pragma once

// Test support: a scratch directory under a per-(PID, tag, counter) path, removed with its tree on
// destruction, for the tests that drive the on-disk resolve() and pipeline entry points. The PID
// matters because check.sh runs the gcc and clang test binaries in parallel; without it, one
// binary's remove_all could wipe the other's files mid-test.

#ifdef _WIN32
#include <process.h>  // _getpid
#else
#include <unistd.h>  // getpid
#endif

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace rapidproto::test {

// The current process id, for the per-process scratch path: getpid on POSIX, _getpid on Windows.
inline long test_pid() {
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(::getpid());
#endif
}

class TempDir {
public:
    explicit TempDir(const std::string& tag) {
        static int counter = 0;
        m_dir = std::filesystem::temp_directory_path() /
                ("rapidproto_" + tag + "_" + std::to_string(test_pid()) + "_" +
                 std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
        std::filesystem::create_directories(m_dir);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): rel vs content, distinct roles
    void write(const std::string& rel, const std::string& content) const {
        const std::filesystem::path full = m_dir / rel;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream(full) << content;
    }
    [[nodiscard]] std::string path(const std::string& rel) const { return (m_dir / rel).string(); }
    [[nodiscard]] std::string root() const { return m_dir.string(); }

private:
    std::filesystem::path m_dir;
};

}  // namespace rapidproto::test
