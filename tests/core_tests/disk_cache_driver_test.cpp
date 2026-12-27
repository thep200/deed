#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "infra/cache/disk_cache_driver.hpp"
#include "test_fs.hpp"

namespace fs = std::filesystem;
using namespace core;

static int dc_pass = 0, dc_fail = 0;
#define DC_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++dc_pass; }                                                                   \
        else { ++dc_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

const std::uint64_t kRoomy = 1024 * 1024;

ResponseRecord rec(int status, std::size_t bodyLen = 8) {
    ResponseRecord r;
    r.response.statusCode = status;
    r.response.body = std::string(bodyLen, 'x');
    r.receivedAt = status;
    return r;
}

int statusOf(DiskCacheDriver& d, const std::string& id) {
    auto got = d.get(id);
    return got ? got->response.statusCode : -1;
}

bool hasFile(const fs::path& dir, const std::string& id) { return fs::exists(dir / (id + ".json")); }

void overwrite(const fs::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

// True only for a clean miss: a throw out of the driver is a failure too.
bool missesQuietly(DiskCacheDriver& d, const std::string& id) {
    try { return !d.get(id).has_value(); }
    catch (...) { return false; }
}

void testRoundtrip(const fs::path& root) {
    std::printf("[disk_cache roundtrip]\n");
    const fs::path dir = root / "roundtrip" / "nested" / "responses";
    ResponseRecord full;
    full.response.statusCode = 207;
    full.response.headers = {{"Content-Type", "application/json"}, {"X-Dup", "1"}, {"X-Dup", "2"}};
    full.response.cookies = {{"sid", "abc", "example.test", "/", "never"}};
    full.response.body = "{\"text\":\"t\xC3\xAA\\n\"}\n";
    full.response.elapsed = std::chrono::milliseconds(321);
    full.receivedAt = 1234567890123;
    full.requestRevision = "rev-9";
    full.bytes = 700;
    ResponseRecord failed;
    failed.isError = true;
    failed.errorKind = domain::ErrorKind::Timeout;
    failed.errorMessage = "timed out";
    {
        DiskCacheDriver d(dir.string(), kRoomy);
        DC_CHECK(fs::is_directory(dir), "creates its directory, parents included");
        DC_CHECK(std::string(d.name()) == "disk", "driver names itself disk");
        DC_CHECK(!d.get("missing") && d.usedBytes() == 0, "empty driver misses and uses nothing");
        DC_CHECK(d.put("full", full, 700) && d.put("err", failed, 40), "put accepts records under the cap");
        DC_CHECK(hasFile(dir, "full") && hasFile(dir, "err") && fs::exists(dir / "_index.json"),
                 "each record is <id>.json beside the index");
        DC_CHECK(d.usedBytes() == 740, "usage is the sum of the sizes it was given");
    }
    DiskCacheDriver again(dir.string(), kRoomy);
    DC_CHECK(again.usedBytes() == 740, "a new driver on the same directory restores usage");
    auto got = again.get("full");
    DC_CHECK(got && got->response == full.response && got->receivedAt == full.receivedAt &&
                 got->requestRevision == "rev-9" && got->bytes == 700 && !got->isError,
             "a response survives the disk round trip unchanged");
    auto err = again.get("err");
    DC_CHECK(err && err->isError && err->errorKind == domain::ErrorKind::Timeout && err->errorMessage == "timed out",
             "an error record survives the disk round trip");
}

void testEvictionAndLru(const fs::path& root) {
    std::printf("[disk_cache eviction]\n");
    const fs::path dir = root / "evict";
    DiskCacheDriver d(dir.string(), 300);
    d.put("a", rec(1), 100);
    d.put("b", rec(2), 100);
    d.put("c", rec(3), 100);
    DC_CHECK(d.usedBytes() == 300 && statusOf(d, "a") == 1, "a full cache keeps everything that fits");
    d.put("d", rec(4), 100);   // a was just read, so b is now the least recently used
    DC_CHECK(!d.get("b") && !hasFile(dir, "b"), "the least recently used record is evicted with its file");
    DC_CHECK(statusOf(d, "a") == 1 && statusOf(d, "c") == 3 && statusOf(d, "d") == 4 && d.usedBytes() == 300,
             "a read protects a record from eviction");
    d.put("e", rec(5), 300);
    DC_CHECK(statusOf(d, "e") == 5 && d.usedBytes() == 300 && !hasFile(dir, "a") && !hasFile(dir, "c") &&
                 !hasFile(dir, "d"),
             "a record that exactly fills the cap evicts the rest");

    const fs::path viaDtor = root / "lru_dtor";
    {
        DiskCacheDriver first(viaDtor.string(), 300);
        first.put("a", rec(1), 100);
        first.put("b", rec(2), 100);
        first.put("c", rec(3), 100);
        first.get("a");
    }
    DiskCacheDriver reopened(viaDtor.string(), 300);
    reopened.setCapBytes(200);
    DC_CHECK(hasFile(viaDtor, "a") && !hasFile(viaDtor, "b") && hasFile(viaDtor, "c"),
             "read order survives a restart when the destructor runs");

    const fs::path viaFlush = root / "lru_flush";
    DiskCacheDriver live(viaFlush.string(), 300);
    live.put("a", rec(1), 100);
    live.put("b", rec(2), 100);
    live.put("c", rec(3), 100);
    live.get("a");
    live.flush();
    DiskCacheDriver second(viaFlush.string(), 300);   // live is never destroyed first, like an app terminate
    second.setCapBytes(200);
    DC_CHECK(hasFile(viaFlush, "a") && !hasFile(viaFlush, "b") && hasFile(viaFlush, "c"),
             "flush alone persists read order");
}

void testLimits(const fs::path& root) {
    std::printf("[disk_cache limits]\n");
    const fs::path dir = root / "limits";
    DiskCacheDriver d(dir.string(), 300);
    d.put("a", rec(1), 100);
    d.put("b", rec(2), 100);
    DC_CHECK(!d.put("big", rec(9), 301), "a record over the cap is rejected");
    DC_CHECK(!hasFile(dir, "big") && d.usedBytes() == 200 && statusOf(d, "a") == 1, "a rejected put writes and evicts nothing");
    DC_CHECK(!d.put("a", rec(8), 301), "an oversize replacement is rejected");
    DC_CHECK(!d.get("a") && !hasFile(dir, "a") && d.usedBytes() == 100, "the rejected replacement still drops the older record");

    d.put("c", rec(3), 100);
    d.put("b", rec(22), 150);
    DC_CHECK(d.usedBytes() == 250 && statusOf(d, "b") == 22, "re-put replaces without double charging");
    d.put("d", rec(4), 50);    // order, oldest first: c, b, d
    d.setCapBytes(200);
    DC_CHECK(!hasFile(dir, "c") && hasFile(dir, "b") && hasFile(dir, "d") && d.usedBytes() == 200,
             "a lowered cap evicts the oldest records and their files");
    d.setCapBytes(0);
    DC_CHECK(d.usedBytes() == 0 && !hasFile(dir, "b") && !hasFile(dir, "d"), "cap 0 empties the directory");
    DC_CHECK(!d.put("x", rec(7), 1) && !hasFile(dir, "x"), "cap 0 rejects every sized record");
    DiskCacheDriver reopened(dir.string(), 300);
    DC_CHECK(reopened.usedBytes() == 0 && !reopened.get("b") && !reopened.get("d"),
             "evictions are already in the index a new driver reads");
}

void testRemoveAndClear(const fs::path& root) {
    std::printf("[disk_cache remove/clear]\n");
    const fs::path dir = root / "remove";
    DiskCacheDriver d(dir.string(), kRoomy);
    d.put("a", rec(1), 100);
    d.put("b", rec(2), 100);
    d.put("c", rec(3), 100);
    d.remove("b");
    d.remove("ghost");
    DC_CHECK(!d.get("b") && !hasFile(dir, "b") && d.usedBytes() == 200, "remove deletes the record and its file");
    DC_CHECK(statusOf(d, "a") == 1 && statusOf(d, "c") == 3, "remove leaves the other records alone");
    {
        DiskCacheDriver reopened(dir.string(), kRoomy);
        DC_CHECK(reopened.usedBytes() == 200 && !reopened.get("b"), "a removal is already persisted");
    }
    d.clear();
    DC_CHECK(d.usedBytes() == 0 && !d.get("a") && !hasFile(dir, "a") && !hasFile(dir, "c"), "clear deletes every record");
    DiskCacheDriver reopened(dir.string(), kRoomy);
    DC_CHECK(reopened.usedBytes() == 0 && !reopened.get("c"), "a clear is already persisted");
    DC_CHECK(d.put("a", rec(6), 100) && statusOf(d, "a") == 6, "a cleared driver stores again");
}

void testTolerance(const fs::path& root) {
    std::printf("[disk_cache tolerance]\n");
    const fs::path dir = root / "tolerance";
    {
        DiskCacheDriver d(dir.string(), kRoomy);
        d.put("a", rec(1), 100);
        d.put("b", rec(2), 100);
        fs::remove(dir / "a.json");
        DC_CHECK(missesQuietly(d, "a") && d.usedBytes() == 100, "a vanished record file is a miss and stops being charged");
        DC_CHECK(statusOf(d, "b") == 2, "the other record is still served");
        DC_CHECK(DiskCacheDriver(dir.string(), kRoomy).usedBytes() == 100, "the dropped entry is gone from the index too");

        overwrite(dir / "b.json", "{\"isError\": tru");
        DC_CHECK(missesQuietly(d, "b"), "a truncated record file is a miss, not a throw");
        overwrite(dir / "b.json", "");
        DC_CHECK(missesQuietly(d, "b"), "an empty record file is a miss, not a throw");
        DC_CHECK(d.put("b", rec(22), 100) && statusOf(d, "b") == 22, "a fresh put repairs a corrupt record");
    }

    for (const char* junk : {"{\"tick\": 3, \"entr", "", "[]", "{\"tick\":\"x\"}", "{\"tick\":1,\"entries\":{\"b\":5}}"}) {
        overwrite(dir / "_index.json", junk);
        bool threw = false;
        std::unique_ptr<DiskCacheDriver> d;
        try { d = std::make_unique<DiskCacheDriver>(dir.string(), kRoomy); }
        catch (...) { threw = true; }
        DC_CHECK(!threw && d && d->usedBytes() == 0 && missesQuietly(*d, "b"), "an unreadable index starts the driver empty");
        DC_CHECK(d && d->put("c", rec(3), 100) && statusOf(*d, "c") == 3, "a driver with an unreadable index still stores");
        DC_CHECK(DiskCacheDriver(dir.string(), kRoomy).usedBytes() == 100, "the next put rewrites a readable index");
    }

    const fs::path blocker = root / "blocker";
    overwrite(blocker, "a regular file");
    bool threw = false;
    try {
        DiskCacheDriver d((blocker / "responses").string(), kRoomy);
        DC_CHECK(!d.put("a", rec(1), 100) && missesQuietly(d, "a") && d.usedBytes() == 0,
                 "a directory that cannot exist rejects puts and misses");
        d.remove("a");
        d.setCapBytes(10);
        d.flush();
        d.clear();
    } catch (...) { threw = true; }
    DC_CHECK(!threw, "an unusable directory never throws out of the driver");
}

void testRejectedPutIsNotStale(const fs::path& root) {
    std::printf("[disk_cache rejected put]\n");
    const fs::path dir = root / "stale";
    DiskCacheDriver d(dir.string(), kRoomy);
    d.put("a", rec(200), 100);
    ResponseRecord latin1 = rec(201);
    latin1.response.body = "caf\xE9 \xFF\xFE";   // not UTF-8: whether it can be stored is the codec's call
    const bool stored = d.put("a", latin1, 100);
    const int after = statusOf(d, "a");
    DC_CHECK(after != 200, "a put the driver could not store never leaves the older record readable");
    DC_CHECK(stored ? after == 201 && d.usedBytes() == 100 : after == -1 && d.usedBytes() == 0 && !hasFile(dir, "a"),
             "put's result matches what the driver then holds");
}

void testBinaryBodies(const fs::path& root) {
    std::printf("[disk_cache binary]\n");
    const fs::path dir = root / "binary";
    std::string everyByte;
    for (int b = 0; b < 256; ++b) everyByte.push_back(static_cast<char>(b));
    const std::vector<std::pair<std::string, std::string>> bodies = {
        {"nul", std::string("a\0b", 3)}, {"ff", "\xFF"}, {"cut", "caf\xC3"}, {"every", everyByte}};
    {
        DiskCacheDriver d(dir.string(), kRoomy);
        bool stored = true;
        for (const auto& [id, body] : bodies) {
            ResponseRecord r = rec(200);
            r.response.body = body;
            r.response.headers = {{"X-Raw", body}};
            stored = d.put(id, r, 300) && stored;
        }
        DC_CHECK(stored && d.usedBytes() == 1200, "responses that are not UTF-8 are stored");
    }
    DiskCacheDriver again(dir.string(), kRoomy);
    bool same = true;
    for (const auto& [id, body] : bodies) {
        auto got = again.get(id);
        same = same && got && got->response.body == body && got->response.headers.size() == 1 &&
               got->response.headers[0].value == body;
    }
    DC_CHECK(same, "binary bodies and headers survive a restart byte for byte");
}

void testOlderFormatDirectory(const fs::path& root) {
    std::printf("[disk_cache older format]\n");
    const fs::path dir = root / "older";
    fs::create_directories(dir);
    overwrite(dir / "abc123.json",
              R"({"bytes":700,"errorKind":7,"errorMessage":"","isError":false,"receivedAt":1234567890123,)"
              R"("requestRevision":"rev-9","response":{"body":"line1\nline2\u0000","cookies":[],"elapsedMs":321,)"
              R"("headers":[{"key":"X-A","value":"1"}],"statusCode":207}})");
    overwrite(dir / "_index.json", R"({"entries":{"abc123":{"atime":4,"bytes":700,"receivedAt":1234567890123}},"tick":4})");
    DiskCacheDriver d(dir.string(), kRoomy);
    auto got = d.get("abc123");
    DC_CHECK(d.usedBytes() == 700 && got && got->response.statusCode == 207 &&
                 got->response.body == std::string("line1\nline2\0", 12) && got->response.headers.size() == 1 &&
                 got->response.headers[0].name == "X-A" && got->requestRevision == "rev-9" && got->bytes == 700 &&
                 got->response.elapsed == std::chrono::milliseconds(321),
             "a directory written before binary markers existed still loads");
}

// The cap a driver is opened with holds before any put: least recently used first, like a put.
void testCapLoweredBetweenRuns(const fs::path& root) {
    std::printf("[disk_cache cap lowered between runs]\n");
    const fs::path dir = root / "cap_restart";
    {
        DiskCacheDriver first(dir.string(), 300);
        first.put("a", rec(1), 100);
        first.put("b", rec(2), 100);
        first.put("c", rec(3), 100);
        first.get("a");   // order, oldest first: b, c, a
    }
    {
        DiskCacheDriver lowered(dir.string(), 200);
        DC_CHECK(lowered.usedBytes() == 200 && !hasFile(dir, "b") && hasFile(dir, "a") && hasFile(dir, "c"),
                 "opening with a lower cap evicts the least recently used record and its file");
        DC_CHECK(statusOf(lowered, "b") == -1 && statusOf(lowered, "c") == 3 && statusOf(lowered, "a") == 1,
                 "the records that fit are still served");
    }
    DiskCacheDriver roomy(dir.string(), kRoomy);
    DC_CHECK(roomy.usedBytes() == 200 && !roomy.get("b"), "the startup eviction is in the index the next driver reads");

    const fs::path same = root / "cap_same";
    { DiskCacheDriver first(same.string(), 300); first.put("a", rec(1), 100); first.put("b", rec(2), 200); }
    DiskCacheDriver again(same.string(), 300);
    DC_CHECK(again.usedBytes() == 300 && hasFile(same, "a") && hasFile(same, "b"), "an unchanged cap evicts nothing at startup");
}

} // namespace

int run_disk_cache_driver_tests() {
    const fs::path root = testfs::makeTempDir("disk_cache");

    testRoundtrip(root);
    testEvictionAndLru(root);
    testLimits(root);
    testCapLoweredBetweenRuns(root);
    testRemoveAndClear(root);
    testTolerance(root);
    testRejectedPutIsNotStale(root);
    testBinaryBodies(root);
    testOlderFormatDirectory(root);

    std::error_code ec;
    fs::remove_all(root, ec);
    std::printf("disk_cache_driver: %d passed, %d failed\n", dc_pass, dc_fail);
    return dc_fail;
}
