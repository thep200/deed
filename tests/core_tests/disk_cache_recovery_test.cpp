#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

#include "infra/cache/disk_cache_driver.hpp"
#include "test_fs.hpp"

namespace fs = std::filesystem;
using namespace core;

static int dh_pass = 0, dh_fail = 0;
#define DH_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++dh_pass; }                                                                   \
        else { ++dh_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

const std::uint64_t kRoomy = 1024 * 1024;

ResponseRecord rec(int status) {
    ResponseRecord r;
    r.response.statusCode = status;
    r.response.body = "body";
    r.receivedAt = status;
    return r;
}

int statusOf(DiskCacheDriver& d, const std::string& id) {
    auto got = d.get(id);
    return got ? got->response.statusCode : -1;
}

bool hasFile(const fs::path& dir, const std::string& id) { return fs::exists(fs::symlink_status(dir / (id + ".json"))); }

void write(const fs::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

std::string slurp(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return "<unreadable>";
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> namesIn(const fs::path& dir) {
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(dir)) names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

// Everything a cache directory may hold that is not one of the driver's record files.
void plantBystanders(const fs::path& dir, const fs::path& outside) {
    write(outside, "outside");
    write(dir / "notes.txt", "mine");
    write(dir / "a.json.bak", "mine");
    write(dir / "_other.json", "mine");
    write(dir / "has space.json", "mine");
    fs::create_directories(dir / "sub.json");         // a directory squatting on a record name
    write(dir / "sub.json" / "inner.json", "mine");
    fs::create_directories(dir / "empty.json");
    fs::create_symlink(outside, dir / "link.json");   // a link out of the directory, named like a record
}

bool bystandersIntact(const fs::path& dir, const fs::path& outside) {
    bool ok = slurp(outside) == "outside" && fs::is_symlink(dir / "link.json") && fs::is_directory(dir / "empty.json");
    for (const char* name : {"notes.txt", "a.json.bak", "_other.json", "has space.json", "sub.json/inner.json"})
        ok = ok && slurp(dir / name) == "mine";
    return ok;
}

void testLostIndex(const fs::path& root) {
    std::printf("[disk_cache lost index]\n");
    for (const std::string how : {"corrupt", "missing"}) {
        const fs::path dir = root / ("lost_" + how) / "responses";
        const fs::path outside = dir.parent_path() / "outside.json";
        {
            DiskCacheDriver d(dir.string(), kRoomy);
            d.put("a", rec(1), 100);
            d.put("b", rec(2), 100);
        }
        plantBystanders(dir, outside);
        if (how == "missing") fs::remove(dir / "_index.json");
        else write(dir / "_index.json", "{\"tick\": 3, \"entr");
        DiskCacheDriver d(dir.string(), kRoomy);
        DH_CHECK(d.usedBytes() == 0 && !d.get("a") && !d.get("b"), "a lost index starts the driver empty");
        DH_CHECK(!hasFile(dir, "a") && !hasFile(dir, "b"), "a lost index leaves no uncounted record files");
        DH_CHECK(bystandersIntact(dir, outside), "the sweep deletes nothing but record files");
        DH_CHECK(d.put("c", rec(3), 100) && statusOf(d, "c") == 3 && d.usedBytes() == 100, "a swept directory stores again");
    }
}

void testIndexAndDirectoryDisagree(const fs::path& root) {
    std::printf("[disk_cache reconcile]\n");
    const fs::path dir = root / "reconcile";
    {
        DiskCacheDriver d(dir.string(), kRoomy);
        d.put("a", rec(1), 100);
        d.put("b", rec(2), 100);
    }
    fs::copy_file(dir / "a.json", dir / "orphan.json");   // a record no index entry knows
    fs::remove(dir / "b.json");                           // an index entry whose file is gone
    DiskCacheDriver d(dir.string(), kRoomy);
    DH_CHECK(!hasFile(dir, "orphan"), "a record file the index does not know is deleted at startup");
    DH_CHECK(d.usedBytes() == 100 && statusOf(d, "a") == 1, "an entry whose file is gone is not charged, the rest is served");
    DH_CHECK(slurp(dir / "_index.json").find("\"b\"") == std::string::npos, "the reconciled index is persisted");
}

void testCorruptRecord(const fs::path& root) {
    std::printf("[disk_cache corrupt record]\n");
    const fs::path dir = root / "corrupt_record";
    DiskCacheDriver d(dir.string(), kRoomy);
    for (const char* junk : {"{\"isError\": tru", "", "[]", "{\"response\":{\"body\":{\"b64\":\"@@@@\"}}}"}) {
        d.put("a", rec(1), 100);
        d.put("b", rec(2), 100);
        write(dir / "a.json", junk);
        bool missed = false;
        try { missed = !d.get("a").has_value(); }
        catch (...) {}
        DH_CHECK(missed && d.usedBytes() == 100 && statusOf(d, "b") == 2, "a record that fails to load is a miss and stops being charged");
        DH_CHECK(!hasFile(dir, "a"), "a record that fails to load has its file removed");
        DH_CHECK(slurp(dir / "_index.json").find("\"a\"") == std::string::npos, "the dropped record is gone from the index on disk");
    }
}

void testClear(const fs::path& root) {
    std::printf("[disk_cache clear]\n");
    const fs::path dir = root / "clear" / "responses";
    const fs::path outside = dir.parent_path() / "outside.json";
    DiskCacheDriver d(dir.string(), kRoomy);
    d.put("a", rec(1), 100);
    write(dir / "late.json", "{}");    // appeared after startup, so no index entry knows it
    DH_CHECK(!d.put("late", rec(2), kRoomy + 1) && !hasFile(dir, "late"), "a rejected put leaves no file under its id");
    write(dir / "stray.json", "{}");
    plantBystanders(dir, outside);
    d.clear();
    DH_CHECK(d.usedBytes() == 0 && !hasFile(dir, "a") && !hasFile(dir, "stray"), "clear leaves no record files behind");
    DH_CHECK(bystandersIntact(dir, outside), "clear deletes nothing but record files");
}

void testRecordNames(const fs::path& root) {
    std::printf("[disk_cache record names]\n");
    const fs::path dir = root / "names" / "responses";
    const fs::path outside = dir.parent_path() / "outside.json";
    const fs::path victim = dir.parent_path() / "victim.json";
    DiskCacheDriver d(dir.string(), kRoomy);
    d.put("a", rec(1), 100);
    plantBystanders(dir, outside);
    write(victim, "victim");
    const std::vector<std::string> before = namesIn(dir);
    bool refused = true;
    for (const std::string& id : {std::string("../victim"), std::string("../fresh"), std::string(".."), std::string(""),
                                  std::string("sub.json/inner"), std::string("_index"), std::string("_other"),
                                  std::string("has space"), std::string("a\0b", 3), std::string(300, 'x')}) {
        refused = refused && !d.put(id, rec(9), 10) && !d.get(id);
        d.remove(id);
    }
    DH_CHECK(refused && d.usedBytes() == 100, "an id that is not a plain record name is never stored or served");
    DH_CHECK(slurp(victim) == "victim" && !fs::exists(dir.parent_path() / "fresh.json") && namesIn(dir) == before &&
                 bystandersIntact(dir, outside),
             "an id that is not a plain record name never touches the filesystem");
    DH_CHECK(statusOf(d, "a") == 1 && DiskCacheDriver(dir.string(), kRoomy).usedBytes() == 100, "the index survives an id that names it");

    d.remove("empty");
    d.remove("sub");
    d.remove("link");
    DH_CHECK(bystandersIntact(dir, outside), "remove only deletes a regular file");
    DH_CHECK(d.put("link", rec(7), 100) && statusOf(d, "link") == 7 && slurp(outside) == "outside",
             "a record written over a link replaces the link, not its target");
}

void testSymlinkedDirectory(const fs::path& root) {
    std::printf("[disk_cache symlinked directory]\n");
    const fs::path target = root / "linked" / "elsewhere";
    const fs::path dir = root / "linked" / "responses";
    fs::create_directories(target);
    write(target / "package.json", "mine");
    fs::create_directory_symlink(target, dir);
    { DiskCacheDriver viaSlash(dir.string() + "/", kRoomy); }
    DiskCacheDriver d(dir.string(), kRoomy);
    DH_CHECK(slurp(target / "package.json") == "mine", "a symlinked cache directory is never swept at startup");
    DH_CHECK(d.put("a", rec(1), 100) && statusOf(d, "a") == 1, "records are still stored through the link");
    d.clear();
    DH_CHECK(slurp(target / "package.json") == "mine" && !fs::exists(target / "a.json"),
             "clear through a link deletes only the records it indexed");
}

void testIndexWriteRetry(const fs::path& root) {
    std::printf("[disk_cache index retry]\n");
    const fs::path dir = root / "retry";
    DiskCacheDriver d(dir.string(), kRoomy);
    d.put("a", rec(1), 100);
    fs::remove(dir / "_index.json");
    fs::create_directories(dir / "_index.json");   // a directory in its place: the index cannot be written
    // No read in between: a get would mark the index dirty by itself and hide a lost retry.
    DH_CHECK(d.put("b", rec(2), 100) && hasFile(dir, "b"), "a record is still stored while the index cannot be written");
    fs::remove(dir / "_index.json");
    d.flush();
    DiskCacheDriver other(dir.string(), kRoomy);   // d is never destroyed first, like an app terminate
    DH_CHECK(other.usedBytes() == 200 && statusOf(other, "b") == 2, "flush retries an index write that failed");
}

void testReadOnlyDirectory(const fs::path& root) {
    std::printf("[disk_cache read-only]\n");
    if (::geteuid() == 0) {   // root ignores directory permissions
        std::printf("  skipped: running as root\n");
        return;
    }
    const fs::path dir = root / "readonly";
    {
        DiskCacheDriver d(dir.string(), kRoomy);
        d.put("a", rec(1), 100);
        d.put("b", rec(2), 100);
    }
    write(dir / "orphan.json", "{}");
    struct Writable {
        fs::path dir;
        ~Writable() { std::error_code ec; fs::permissions(dir, fs::perms::owner_all, ec); }
    } restore{dir};
    fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
    const std::vector<std::string> before = namesIn(dir);
    bool threw = false;
    try {
        DiskCacheDriver d(dir.string(), kRoomy);
        DH_CHECK(d.usedBytes() == 200 && statusOf(d, "a") == 1 && statusOf(d, "b") == 2, "a read-only directory still serves what it holds");
        DH_CHECK(!d.put("c", rec(3), 100) && !d.get("c") && d.usedBytes() == 200, "a put that cannot be written is rejected and not claimed");
        DH_CHECK(!d.put("a", rec(11), 100) && !d.get("a") && !d.get("a") && d.usedBytes() == 100,
                 "a replacement that cannot be written never leaves the older record readable");
        d.remove("b");
        DH_CHECK(!d.get("b") && d.usedBytes() == 0, "remove stays consistent in memory");
        d.setCapBytes(10);
        d.flush();
        d.clear();
        DH_CHECK(d.usedBytes() == 0 && !d.get("a") && !d.get("orphan"), "clear stays consistent in memory");
    } catch (...) { threw = true; }
    DH_CHECK(!threw, "a read-only directory never throws out of the driver");
    DH_CHECK(namesIn(dir) == before, "nothing in a read-only directory changed");

    fs::permissions(dir, fs::perms::owner_all);
    DiskCacheDriver after(dir.string(), kRoomy);
    DH_CHECK(!hasFile(dir, "orphan") && after.put("c", rec(3), 100) && statusOf(after, "c") == 3,
             "once writable again the driver sweeps and stores");
}

} // namespace

int run_disk_cache_recovery_tests() {
    const fs::path root = testfs::makeTempDir("disk_cache_recovery");

    testLostIndex(root);
    testIndexAndDirectoryDisagree(root);
    testCorruptRecord(root);
    testClear(root);
    testRecordNames(root);
    testSymlinkedDirectory(root);
    testIndexWriteRetry(root);
    testReadOnlyDirectory(root);

    std::error_code ec;
    fs::remove_all(root, ec);
    std::printf("disk_cache_recovery: %d passed, %d failed\n", dh_pass, dh_fail);
    return dh_fail;
}
