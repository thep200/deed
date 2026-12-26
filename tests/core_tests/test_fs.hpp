// Scratch directories for tests: created empty, unique per process and per call. The caller removes them.
#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>

#include <unistd.h>

namespace testfs {

inline std::filesystem::path makeTempDir(const std::string& tag) {
    static std::atomic<unsigned> seq{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                ("deed_" + tag + "_" + std::to_string(::getpid()) + "_" + std::to_string(stamp) +
                                 "_" + std::to_string(seq++));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

inline std::string makeTempRoot(const std::string& tag) { return makeTempDir(tag).string(); }

} // namespace testfs
