#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "infra/platform/fs_util.hpp"
#include "test_fs.hpp"
#include "test_sync.hpp"

namespace fs = std::filesystem;
using core::fsutil::readFile;
using core::fsutil::writeFileAtomic;
using core::fsutil::writeFilePrivate;

static int fu_pass = 0, fu_fail = 0;
#define FU_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++fu_pass; }                                                                   \
        else { ++fu_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

std::string slurp(const fs::path& p) {
    std::string out;
    return readFile(p.string(), out) ? out : std::string("<unreadable>");
}

std::vector<std::string> namesIn(const fs::path& dir) {
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(dir)) names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

bool holdsOnly(const fs::path& dir, std::vector<std::string> names) {
    std::sort(names.begin(), names.end());
    return namesIn(dir) == names;
}

// Empty = no exception.
std::string failureOf(const fs::path& target, const std::string& content) {
    try { writeFileAtomic(target.string(), content); }
    catch (const std::exception& e) { return *e.what() ? e.what() : "<no message>"; }
    return std::string();
}

void testWrites() {
    std::printf("[fs_util write]\n");
    const fs::path dir = testfs::makeTempDir("fsutil_write");
    std::string binary;
    for (int i = 0; i < 1024; ++i) binary.push_back(static_cast<char>(i & 0xFF));
    const std::string big(3 * 1024 * 1024 + 17, 'q');

    writeFileAtomic((dir / "plain.json").string(), "{\"a\":1}");
    writeFileAtomic((dir / "binary.bin").string(), binary);
    writeFileAtomic((dir / "empty.txt").string(), "");
    writeFileAtomic((dir / "big.txt").string(), big);
    FU_CHECK(slurp(dir / "plain.json") == "{\"a\":1}", "writes text content");
    FU_CHECK(slurp(dir / "binary.bin") == binary, "writes every byte value, NUL included");
    FU_CHECK(fs::exists(dir / "empty.txt") && fs::file_size(dir / "empty.txt") == 0, "empty content makes an empty file");
    FU_CHECK(slurp(dir / "big.txt") == big, "writes multi-megabyte content whole");
    FU_CHECK(holdsOnly(dir, {"plain.json", "binary.bin", "empty.txt", "big.txt"}), "leaves no temp file beside new files");

    const fs::path nested = dir / "a" / "b" / "c" / "deep.json";
    writeFileAtomic(nested.string(), "deep");
    FU_CHECK(slurp(nested) == "deep", "creates missing parent directories");
    FU_CHECK(holdsOnly(nested.parent_path(), {"deep.json"}), "leaves no temp file in a created directory");

    std::string out = "untouched";
    FU_CHECK(!readFile((dir / "absent.txt").string(), out) && out == "untouched", "readFile reports a missing file");
    fs::remove_all(dir);
}

void testReplaces() {
    std::printf("[fs_util replace]\n");
    const fs::path dir = testfs::makeTempDir("fsutil_replace");
    const fs::path target = dir / "request.json";
    const std::string older(8000, 'o');
    writeFileAtomic(target.string(), older);

    std::ifstream heldOpen(target, std::ios::binary);
    writeFileAtomic(target.string(), "new");
    FU_CHECK(slurp(target) == "new", "replaces a longer file with exactly the new content");
    std::ostringstream stillOld;
    stillOld << heldOpen.rdbuf();
    FU_CHECK(stillOld.str() == older, "a reader that opened the old file still reads it whole");
    heldOpen.close();

    writeFileAtomic(target.string(), older + "+tail");
    FU_CHECK(slurp(target) == older + "+tail", "replaces a shorter file with longer content");
    for (int i = 0; i < 20; ++i) writeFileAtomic(target.string(), "round-" + std::to_string(i));
    FU_CHECK(slurp(target) == "round-19", "repeated replaces keep the last write");
    FU_CHECK(holdsOnly(dir, {"request.json"}), "replacing leaves no temp files behind");
    fs::remove_all(dir);
}

// Writer w always writes size 1000 + 300 * w of the letter 'a' + w, so any torn or mixed file is detectable.
bool isWholePayload(const std::string& s, int writers) {
    if (s.empty()) return false;
    const int w = s[0] - 'a';
    if (w < 0 || w >= writers || s.size() != static_cast<std::size_t>(1000 + 300 * w)) return false;
    return s.find_first_not_of(s[0]) == std::string::npos;
}

void testConcurrentWriters() {
    std::printf("[fs_util concurrent writers]\n");
    const int writers = 4, rounds = 40;
    const fs::path dir = testfs::makeTempDir("fsutil_race");
    const fs::path target = dir / "shared.json";
    writeFileAtomic(target.string(), std::string(1000, 'a'));

    std::atomic<bool> done{false};
    std::atomic<int> torn{0}, reads{0}, threw{0};
    testsync::Latch readerUp, go;
    std::thread reader([&] {
        readerUp.countDown();
        do {
            std::string seen;
            if (!readFile(target.string(), seen) || !isWholePayload(seen, writers)) ++torn;
            ++reads;
        } while (!done.load());
    });
    std::vector<std::thread> pool;
    for (int w = 0; w < writers; ++w)
        pool.emplace_back([&, w] {
            const std::string payload(static_cast<std::size_t>(1000 + 300 * w), static_cast<char>('a' + w));
            go.wait();
            for (int i = 0; i < rounds; ++i) {
                try { writeFileAtomic(target.string(), payload); }
                catch (const std::exception&) { ++threw; }
            }
        });
    readerUp.wait();
    go.countDown();
    for (auto& t : pool) t.join();
    done = true;
    reader.join();

    FU_CHECK(threw == 0, "concurrent writers to one path all succeed");
    FU_CHECK(reads > 0 && torn == 0, "a concurrent reader only ever sees one writer's whole content");
    FU_CHECK(isWholePayload(slurp(target), writers), "the final file is one writer's whole content");
    FU_CHECK(holdsOnly(dir, {"shared.json"}), "concurrent writers leave no temp files behind");
    fs::remove_all(dir);
}

void testFailuresKeepOriginal() {
    std::printf("[fs_util failure]\n");
    const fs::path dir = testfs::makeTempDir("fsutil_fail");
    const fs::path target = dir / "keep.json";
    const std::string original = "original-content";
    writeFileAtomic(target.string(), original);

    if (::geteuid() != 0) {   // root ignores directory permissions
        fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
        const std::string err = failureOf(target, "clobber");
        fs::permissions(dir, fs::perms::owner_all);
        FU_CHECK(!err.empty(), "unwritable directory -> throws");
        FU_CHECK(slurp(target) == original, "unwritable directory -> original untouched");
        FU_CHECK(holdsOnly(dir, {"keep.json"}), "unwritable directory -> no temp left");
    }

    // Stop every write at 4096 bytes so the temp file fails part-way.
    struct rlimit before {};
    ::getrlimit(RLIMIT_FSIZE, &before);
    struct rlimit capped = before;
    capped.rlim_cur = 4096;
    auto oldHandler = std::signal(SIGXFSZ, SIG_IGN);
    const bool limited = ::setrlimit(RLIMIT_FSIZE, &capped) == 0;
    const std::string midWrite = limited ? failureOf(target, std::string(64 * 1024, 'z')) : std::string();
    ::setrlimit(RLIMIT_FSIZE, &before);
    std::signal(SIGXFSZ, oldHandler);
    FU_CHECK(limited && !midWrite.empty(), "write failing part-way -> throws");
    FU_CHECK(slurp(target) == original, "write failing part-way -> original untouched, no partial file");
    FU_CHECK(holdsOnly(dir, {"keep.json"}), "write failing part-way -> temp removed");

    const fs::path asDir = dir / "occupied";
    fs::create_directories(asDir);
    writeFileAtomic((asDir / "child.json").string(), "child");
    FU_CHECK(!failureOf(asDir, "clobber").empty(), "target is a directory -> throws");
    FU_CHECK(fs::is_directory(asDir) && slurp(asDir / "child.json") == "child", "target is a directory -> left intact");
    FU_CHECK(holdsOnly(dir, {"keep.json", "occupied"}), "failed rename -> temp removed");

    FU_CHECK(!failureOf(target / "below.json", "x").empty(), "parent is a regular file -> throws");
    FU_CHECK(slurp(target) == original, "parent is a regular file -> that file untouched");

    writeFileAtomic(target.string(), "after-failures");
    FU_CHECK(slurp(target) == "after-failures", "the same path is writable again after failures");
    fs::remove_all(dir);
}

// Permission bits only; 01000 (never a valid result here) when the file cannot be examined.
mode_t modeOf(const fs::path& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 ? static_cast<mode_t>(st.st_mode & 0777) : static_cast<mode_t>(01000);
}

// The umask is process-wide: no other test thread writes files while this one runs.
void testModes() {
    std::printf("[fs_util modes]\n");
    const fs::path dir = testfs::makeTempDir("fsutil_modes");
    const fs::path target = dir / "kept.json";
    const mode_t callerMask = ::umask(022);

    writeFileAtomic(target.string(), "v0");
    FU_CHECK(modeOf(target) == 0644, "a brand-new file is 0644 under the usual umask");
    bool kept = true, content = true;
    for (const mode_t bits : {0600, 0640, 0664, 0666, 0400, 0644}) {
        ::chmod(target.c_str(), bits);
        const std::string next = "mode-" + std::to_string(bits);
        writeFileAtomic(target.string(), next);
        kept = kept && modeOf(target) == bits;
        content = content && slurp(target) == next;
    }
    FU_CHECK(kept, "replacing keeps the old file's permission bits, tighter or wider than the default");
    FU_CHECK(content, "replacing under a kept mode still writes the new content");

    ::umask(077);
    writeFileAtomic(target.string(), "under-077");
    FU_CHECK(modeOf(target) == 0644, "a strict umask does not tighten a replaced file");
    writeFileAtomic((dir / "born-077.json").string(), "x");
    FU_CHECK(modeOf(dir / "born-077.json") == 0600, "a brand-new file still follows the umask");

    ::umask(0);
    const fs::path secret = dir / "secret.json";
    writeFilePrivate(secret.string(), "s1");
    FU_CHECK(modeOf(secret) == 0600 && slurp(secret) == "s1", "a private file is created 0600 even with no umask");
    ::chmod(secret.c_str(), 0666);
    writeFilePrivate(secret.string(), "s2");
    FU_CHECK(modeOf(secret) == 0600 && slurp(secret) == "s2", "a private write tightens a file that was readable by all");
    ::chmod(target.c_str(), 0600);
    writeFileAtomic(target.string(), "still-tight");
    FU_CHECK(modeOf(target) == 0600, "a 0600 file stays 0600 even with no umask");

    ::umask(callerMask);
    FU_CHECK(holdsOnly(dir, {"kept.json", "born-077.json", "secret.json"}), "mode handling leaves no temp files behind");
    fs::remove_all(dir);
}

} // namespace

int run_fs_util_tests() {
    testWrites();
    testReplaces();
    testConcurrentWriters();
    testFailuresKeepOriginal();
    testModes();
    std::printf("fs_util: %d passed, %d failed\n", fu_pass, fu_fail);
    return fu_fail;
}
