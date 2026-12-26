#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "infra/cache/ram_cache_driver.hpp"

using namespace core;

static int rc_pass = 0, rc_fail = 0;
#define RC_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++rc_pass; }                                                                   \
        else { ++rc_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

const std::uint64_t kPayload = 100;
const std::uint64_t kRoomy = 1024 * 1024;

ResponseRecord rec(int status, std::size_t bodyLen = 8) {
    ResponseRecord r;
    r.response.statusCode = status;
    r.response.body = std::string(bodyLen, 'x');
    r.receivedAt = status;
    return r;
}

int statusOf(RamCacheDriver& d, const std::string& id) {
    auto got = d.get(id);
    return got ? got->response.statusCode : -1;
}

// What one kPayload entry with a 2-char id costs; the driver adds its own per-entry overhead.
std::uint64_t entryCost() {
    RamCacheDriver probe(kRoomy);
    probe.put("k0", rec(1), kPayload);
    return probe.usedBytes();
}

void testRoundtrip() {
    std::printf("[ram_cache roundtrip]\n");
    RamCacheDriver d(kRoomy);
    RC_CHECK(std::string(d.name()) == "ram", "driver names itself ram");
    RC_CHECK(!d.get("missing") && d.usedBytes() == 0, "empty driver misses and uses nothing");

    ResponseRecord full;
    full.response.statusCode = 207;
    full.response.headers = {{"Content-Type", "application/json"}, {"X-Dup", "1"}, {"X-Dup", "2"}};
    full.response.cookies = {{"sid", "abc", "example.test", "/", "never"}};
    full.response.body = std::string("line1\n\0line2", 12);
    full.response.elapsed = std::chrono::milliseconds(321);
    full.receivedAt = 1234567890123;
    full.requestRevision = "rev-9";
    full.bytes = 77;
    RC_CHECK(d.put("full", full, 77), "put accepts a record under the cap");
    auto got = d.get("full");
    RC_CHECK(got && got->response == full.response && got->receivedAt == full.receivedAt &&
                 got->requestRevision == "rev-9" && got->bytes == 77 && !got->isError,
             "get returns the stored response unchanged");

    ResponseRecord failed;
    failed.isError = true;
    failed.errorKind = domain::ErrorKind::Timeout;
    failed.errorMessage = "timed out";
    ICacheDriver& asPort = d;
    RC_CHECK(asPort.put("err", std::move(failed), 16), "rvalue put through the port is accepted");
    auto err = d.get("err");
    RC_CHECK(err && err->isError && err->errorKind == domain::ErrorKind::Timeout && err->errorMessage == "timed out",
             "an error record survives the moving put");
    RC_CHECK(d.usedBytes() > 77 + 16, "usage charges more than the payload (per-entry overhead)");
}

void testAccounting() {
    std::printf("[ram_cache accounting]\n");
    const std::uint64_t cost = entryCost();
    RamCacheDriver d(kRoomy);
    d.put("k0", rec(1), kPayload);
    d.put("k1", rec(2), kPayload);
    RC_CHECK(d.usedBytes() == 2 * cost, "two equal entries cost twice one");
    d.put("k0", rec(3), kPayload);
    RC_CHECK(d.usedBytes() == 2 * cost && statusOf(d, "k0") == 3, "re-put replaces without double charging");
    d.put("k0", rec(4), kPayload + 50);
    RC_CHECK(d.usedBytes() == 2 * cost + 50, "a larger replacement charges only the difference");
    d.put("longer-id", rec(5), kPayload);
    RC_CHECK(d.usedBytes() > 3 * cost + 50, "a longer id costs more than a short one");
    d.remove("longer-id");
    d.remove("k0");
    d.remove("never-stored");
    RC_CHECK(d.usedBytes() == cost && !d.get("k0") && statusOf(d, "k1") == 2, "remove frees exactly that entry");
    d.clear();
    RC_CHECK(d.usedBytes() == 0 && !d.get("k1"), "clear empties the driver");
    RC_CHECK(d.put("k1", rec(6), kPayload) && d.usedBytes() == cost, "a cleared driver stores again");
}

void testEviction() {
    std::printf("[ram_cache eviction]\n");
    const std::uint64_t cost = entryCost();
    RamCacheDriver d(3 * cost);
    d.put("k0", rec(10), kPayload);
    d.put("k1", rec(11), kPayload);
    d.put("k2", rec(12), kPayload);
    RC_CHECK(d.usedBytes() == 3 * cost && statusOf(d, "k0") == 10, "a full cache keeps everything that fits");
    d.put("k3", rec(13), kPayload);   // k0 was just read, so k1 is now the least recently used
    RC_CHECK(!d.get("k1"), "the least recently used entry is evicted first");
    RC_CHECK(statusOf(d, "k0") == 10 && statusOf(d, "k2") == 12 && statusOf(d, "k3") == 13,
             "a read protects an entry from eviction");
    RC_CHECK(d.usedBytes() == 3 * cost, "eviction stops as soon as the cache fits");

    d.put("k2", rec(22), kPayload);   // order, oldest first: k0, k3, k2
    d.put("k4", rec(14), kPayload);
    RC_CHECK(!d.get("k0") && statusOf(d, "k2") == 22, "a re-put counts as a use");

    d.put("k5", rec(15), 2 * cost + kPayload);   // one entry worth three slots
    RC_CHECK(statusOf(d, "k5") == 15 && !d.get("k2") && !d.get("k3") && !d.get("k4"),
             "one big entry evicts as many old ones as it needs");
    RC_CHECK(d.usedBytes() == 3 * cost, "an entry that exactly fills the cap is kept");
}

void testLimits() {
    std::printf("[ram_cache limits]\n");
    const std::uint64_t cost = entryCost();
    RamCacheDriver d(2 * cost);
    d.put("k0", rec(1), kPayload);
    d.put("k1", rec(2), kPayload);
    RC_CHECK(!d.put("k9", rec(9), 2 * cost), "a record over the cap is rejected");
    RC_CHECK(!d.get("k9") && d.usedBytes() == 2 * cost && statusOf(d, "k0") == 1, "a rejected put evicts nothing");
    RC_CHECK(!d.put("k0", rec(8), 2 * cost), "an oversize replacement is rejected");
    RC_CHECK(!d.get("k0") && d.usedBytes() == cost, "the rejected replacement still drops the older record");

    d.put("k2", rec(3), kPayload);
    d.setCapBytes(4 * cost);
    d.put("k3", rec(4), kPayload);
    d.put("k4", rec(5), kPayload);
    RC_CHECK(d.usedBytes() == 4 * cost && statusOf(d, "k1") == 2, "a raised cap holds more");
    d.setCapBytes(2 * cost);          // order, oldest first: k2, k3, k4, k1
    RC_CHECK(d.usedBytes() == 2 * cost && !d.get("k2") && !d.get("k3"), "a lowered cap evicts the oldest entries");
    RC_CHECK(statusOf(d, "k4") == 5 && statusOf(d, "k1") == 2, "a lowered cap keeps the most recently used");
    d.setCapBytes(0);
    RC_CHECK(d.usedBytes() == 0 && !d.get("k4"), "cap 0 empties the driver");
    RC_CHECK(!d.put("k4", rec(5), 0), "cap 0 rejects even an empty record");
}

void testConcurrentUse() {
    std::printf("[ram_cache concurrency]\n");
    const std::uint64_t cost = entryCost();
    const int threads = 6, rounds = 400, ids = 16;
    RamCacheDriver d(8 * cost);
    std::vector<std::thread> pool;
    std::vector<char> wrong(threads, 0);
    for (int t = 0; t < threads; ++t)
        pool.emplace_back([&, t] {
            for (int i = 0; i < rounds; ++i) {
                const int n = (i * 7 + t) % ids;
                const std::string id = (n < 10 ? "k" : "") + std::to_string(n);
                if (i % 5 == 4) d.remove(id);
                else if (i % 2) d.put(id, rec(n), kPayload);
                else if (auto got = d.get(id); got && got->response.statusCode != n) wrong[t] = 1;
            }
        });
    for (auto& th : pool) th.join();
    bool clean = true;
    for (char w : wrong) clean = clean && !w;
    RC_CHECK(clean, "concurrent readers only ever see the record stored under their id");
    RC_CHECK(d.usedBytes() <= 8 * cost && d.usedBytes() % cost == 0, "usage stays a whole number of entries under the cap");
    for (int n = 0; n < ids; ++n) d.remove((n < 10 ? "k" : "") + std::to_string(n));
    RC_CHECK(d.usedBytes() == 0, "removing every id returns usage to zero");
}

} // namespace

int run_ram_cache_driver_tests() {
    testRoundtrip();
    testAccounting();
    testEviction();
    testLimits();
    testConcurrentUse();
    std::printf("ram_cache_driver: %d passed, %d failed\n", rc_pass, rc_fail);
    return rc_fail;
}
