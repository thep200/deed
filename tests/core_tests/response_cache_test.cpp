#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "core/infra/cache/cache.hpp"
#include "test_fs.hpp"

namespace fs = std::filesystem;
using namespace core;

static int rs_pass = 0, rs_fail = 0;
#define RS_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++rs_pass; }                                                                   \
        else { ++rs_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

const std::uint64_t kThreshold = 1000;

// Overrides only the const& put, so the facade's moving put goes through the port's default overload.
class FakeDriver : public ICacheDriver {
public:
    using ICacheDriver::put;
    std::optional<ResponseRecord> get(const std::string& id) override {
        ++gets;
        auto it = items.find(id);
        if (it == items.end()) return std::nullopt;
        return it->second;
    }
    bool put(const std::string& id, const ResponseRecord& r, std::uint64_t bytes) override {
        ++puts;
        lastBytes = bytes;
        items[id] = r;
        return true;
    }
    void remove(const std::string& id) override { ++removes; items.erase(id); }
    void clear() override { ++clears; items.clear(); }
    void setCapBytes(std::uint64_t c) override { cap = c; }
    void flush() override { ++flushes; }
    std::uint64_t usedBytes() const override { return items.size(); }
    const char* name() const override { return "fake"; }

    int gets = 0, puts = 0, removes = 0, clears = 0, flushes = 0;
    std::uint64_t cap = 0, lastBytes = 0;
    std::map<std::string, ResponseRecord> items;
};

struct Tiers {
    explicit Tiers(bool withDisk = true) {
        auto l1 = std::make_unique<FakeDriver>();
        std::unique_ptr<FakeDriver> l2;
        if (withDisk) l2 = std::make_unique<FakeDriver>();
        ram = l1.get();
        disk = l2.get();
        cache = std::make_unique<ResponseCache>(std::move(l1), std::move(l2), kThreshold);
    }
    FakeDriver* ram = nullptr;
    FakeDriver* disk = nullptr;
    std::unique_ptr<ResponseCache> cache;
};

ResponseRecord rec(int status, std::uint64_t bytes = 0, std::size_t bodyLen = 8) {
    ResponseRecord r;
    r.response.statusCode = status;
    r.response.body = std::string(bodyLen, 'x');
    r.bytes = bytes;
    return r;
}

int statusOf(ResponseCache& c, const std::string& id) {
    auto got = c.get(id);
    return got ? got->response.statusCode : -1;
}

void testEstimate() {
    std::printf("[response_cache estimate]\n");
    const std::uint64_t base = estimateBytes(ResponseRecord{});
    RS_CHECK(base > 0, "an empty record still has a size");
    RS_CHECK(estimateBytes(rec(200, 0, 5000)) == base + 5000, "the body counts byte for byte");
    RS_CHECK(estimateBytes(rec(200, 42, 5000)) == 42, "a size already on the record wins");
    ResponseRecord r;
    r.response.headers.push_back({"Content-Type", "application/json"});
    const std::uint64_t withHeader = estimateBytes(r);
    r.response.cookies.push_back({"sid", "abc", "example.test", "/", "never"});
    const std::uint64_t withCookie = estimateBytes(r);
    r.errorMessage = "boom";
    r.requestRevision = "rev-1";
    RS_CHECK(withHeader >= base + 28 && withCookie >= withHeader + 24 && estimateBytes(r) == withCookie + 9,
             "headers, cookies, error text and revision all add to the size");
}

void testPutTiering() {
    std::printf("[response_cache put]\n");
    Tiers t;
    t.cache->put("", rec(200));
    RS_CHECK(t.ram->puts == 0 && t.disk->puts == 0, "an empty id is never stored");

    const ResponseRecord unsized = rec(200, 0, 100);
    const std::uint64_t estimate = estimateBytes(unsized);
    t.cache->put("s", unsized);
    RS_CHECK(t.ram->puts == 1 && t.disk->puts == 1, "a small record is written to both tiers");
    RS_CHECK(t.ram->lastBytes == estimate && t.disk->lastBytes == estimate && t.ram->items["s"].bytes == estimate &&
                 t.disk->items["s"].bytes == estimate,
             "a record without a size is sized once and stored with it");
    RS_CHECK(t.ram->items["s"].response.body == unsized.response.body, "the moving put keeps the record intact");

    t.cache->put("edge", rec(200, kThreshold));
    RS_CHECK(t.ram->puts == 1 && t.disk->puts == 2, "a record at the threshold goes to disk only");
    t.cache->put("under", rec(200, kThreshold - 1));
    RS_CHECK(t.ram->puts == 2 && t.disk->puts == 3 && t.ram->lastBytes == kThreshold - 1,
             "a record just under the threshold also goes to RAM, at its own size");
}

void testGet() {
    std::printf("[response_cache get]\n");
    Tiers t;
    RS_CHECK(!t.cache->get("") && t.ram->gets == 0 && t.disk->gets == 0, "an empty id is never looked up");
    RS_CHECK(!t.cache->get("nope") && t.ram->gets == 1 && t.disk->gets == 1, "a miss asks RAM, then disk");

    t.cache->put("s", rec(201, 100));
    const int diskGets = t.disk->gets;
    RS_CHECK(statusOf(*t.cache, "s") == 201 && t.disk->gets == diskGets, "a RAM hit never touches disk");

    t.disk->items["p"] = rec(202, 200);
    RS_CHECK(statusOf(*t.cache, "p") == 202 && t.ram->items.count("p") == 1 && t.ram->lastBytes == 200,
             "a small disk hit is promoted to RAM");
    const int afterPromote = t.disk->gets;
    RS_CHECK(statusOf(*t.cache, "p") == 202 && t.disk->gets == afterPromote, "a promoted record is then served from RAM");

    t.disk->items["big"] = rec(203, kThreshold);
    RS_CHECK(statusOf(*t.cache, "big") == 203 && t.ram->items.count("big") == 0, "a large disk hit stays on disk");

    const ResponseRecord legacy = rec(204, 0, 64);
    t.disk->items["legacy"] = legacy;
    RS_CHECK(statusOf(*t.cache, "legacy") == 204 && t.ram->lastBytes == estimateBytes(legacy),
             "a disk record without a size is promoted at its estimate");
}

void testFanOut() {
    std::printf("[response_cache fan-out]\n");
    Tiers t;
    t.cache->put("a", rec(200, 100));
    t.cache->put("b", rec(200, 100));
    RS_CHECK(t.cache->l1UsedBytes() == 2 && t.cache->l2UsedBytes() == 2, "usage is read from each tier");
    t.cache->remove("a");
    RS_CHECK(t.ram->removes == 1 && t.disk->removes == 1 && !t.cache->get("a"), "remove reaches both tiers");
    t.cache->flush();
    RS_CHECK(t.ram->flushes == 1 && t.disk->flushes == 1, "flush reaches both tiers");
    t.cache->clear();
    RS_CHECK(t.ram->clears == 1 && t.disk->clears == 1 && !t.cache->get("b"), "clear reaches both tiers");

    CacheConfig cfg;
    cfg.ramEffBytes = 111;
    cfg.diskEffBytes = 222;
    cfg.thresholdBytes = 50;
    t.cache->onConfigChanged(cfg);
    RS_CHECK(t.ram->cap == 111 && t.disk->cap == 222, "a config change sets each tier's cap");
    const int ramPuts = t.ram->puts;
    t.cache->put("c", rec(200, 60));
    RS_CHECK(t.ram->puts == ramPuts && t.disk->items.count("c") == 1, "a config change moves the RAM threshold");
    t.cache->put("d", rec(200, 49));
    RS_CHECK(t.ram->puts == ramPuts + 1, "records under the new threshold still reach RAM");
}

void testRamOnly() {
    std::printf("[response_cache ram only]\n");
    Tiers t(false);
    t.cache->put("s", rec(201, 100));
    RS_CHECK(statusOf(*t.cache, "s") == 201 && t.cache->l2UsedBytes() == 0, "without a disk tier small records live in RAM");
    t.cache->put("big", rec(202, kThreshold));
    RS_CHECK(!t.cache->get("big") && t.ram->items.count("big") == 0, "without a disk tier a large record is not cached");
    t.cache->flush();
    t.cache->onConfigChanged(CacheConfig{});
    t.cache->remove("s");
    RS_CHECK(!t.cache->get("s") && t.ram->flushes == 1, "remove, flush and config changes work without a disk tier");
    t.cache->put("s", rec(201, 100));
    t.cache->clear();
    RS_CHECK(!t.cache->get("s") && t.ram->clears == 1, "clear works without a disk tier");
}

void testLargeReplacementIsNotStale(const fs::path& root) {
    std::printf("[response_cache replacement]\n");
    Tiers both;
    both.cache->put("a", rec(200, 100));
    both.cache->put("a", rec(201, kThreshold));
    RS_CHECK(statusOf(*both.cache, "a") == 201, "a large response replaces the small one cached before it");

    Tiers ramOnly(false);
    ramOnly.cache->put("a", rec(200, 100));
    ramOnly.cache->put("a", rec(201, kThreshold));
    RS_CHECK(statusOf(*ramOnly.cache, "a") != 200, "without a disk tier the replaced response is dropped, not replayed");

    CacheConfig cfg;
    cfg.thresholdBytes = kThreshold;
    auto real = ResponseCache::create(cfg, (root / "replace").string());
    real->put("a", rec(200, 0, 100));
    real->put("a", rec(201, 0, 5000));
    auto got = real->get("a");
    RS_CHECK(got && got->response.statusCode == 201 && got->response.body.size() == 5000,
             "the real tiers serve the newest response after a small-then-large send");
}

void testBinaryThroughRealTiers(const fs::path& root) {
    std::printf("[response_cache binary]\n");
    CacheConfig cfg;
    cfg.thresholdBytes = kThreshold;
    const fs::path session = root / "binary";
    ResponseRecord small = rec(200);
    small.response.body = std::string("\x89PNG\r\n\x1A\n\0\xFF", 10);
    ResponseRecord large = rec(201);
    large.response.body = small.response.body + std::string(5000, '\xFE');
    {
        auto cache = ResponseCache::create(cfg, session.string());
        cache->put("small", small);
        cache->put("large", large);
        auto got = cache->get("large");
        RS_CHECK(cache->l2UsedBytes() > 5000 && got && got->response.body == large.response.body,
                 "a binary response at or above the RAM threshold is cached");
    }
    auto reopened = ResponseCache::create(cfg, session.string());
    auto s = reopened->get("small");
    auto l = reopened->get("large");
    RS_CHECK(s && s->response.body == small.response.body && l && l->response.body == large.response.body,
             "binary responses survive a restart");
}

void testCreate(const fs::path& root) {
    std::printf("[response_cache create]\n");
    CacheConfig cfg;
    cfg.ramEffBytes = 64 * 1024;
    cfg.diskEffBytes = 64 * 1024;
    cfg.thresholdBytes = kThreshold;

    const fs::path persisted = root / "persist";
    auto cache = ResponseCache::create(cfg, persisted.string());
    cache->put("req1", rec(200, 0, 100));
    RS_CHECK(fs::exists(persisted / "responses" / "req1.json") && cache->l1UsedBytes() > 0 && cache->l2UsedBytes() > 0,
             "persist on: records land under <session>/responses and in RAM");

    CacheConfig shrunk = cfg;
    shrunk.ramEffBytes = 0;
    cache->onConfigChanged(shrunk);
    RS_CHECK(cache->l1UsedBytes() == 0 && statusOf(*cache, "req1") == 200, "a RAM cap of 0 leaves the record on disk");
    RS_CHECK(cache->l1UsedBytes() == 0, "a record over the RAM cap is not promoted");
    shrunk.diskEffBytes = 0;
    cache->onConfigChanged(shrunk);
    RS_CHECK(cache->l2UsedBytes() == 0 && !cache->get("req1") && !fs::exists(persisted / "responses" / "req1.json"),
             "a disk cap of 0 evicts the record and its file");

    cfg.persist = false;
    const fs::path ramOnly = root / "ram_only";
    auto volatileCache = ResponseCache::create(cfg, ramOnly.string());
    volatileCache->put("req1", rec(200, 0, 100));
    volatileCache->put("big", rec(200, 0, 5000));
    RS_CHECK(statusOf(*volatileCache, "req1") == 200 && !volatileCache->get("big"), "persist off: only small records are cached");
    RS_CHECK(volatileCache->l2UsedBytes() == 0 && !fs::exists(ramOnly), "persist off: nothing touches the disk");
    volatileCache->clear();
    RS_CHECK(volatileCache->l1UsedBytes() == 0 && !volatileCache->get("req1"), "clear empties a RAM-only cache");
}

} // namespace

int run_response_cache_tests() {
    const fs::path root = testfs::makeTempDir("response_cache");

    testEstimate();
    testPutTiering();
    testGet();
    testFanOut();
    testRamOnly();
    testLargeReplacementIsNotStale(root);
    testBinaryThroughRealTiers(root);
    testCreate(root);

    std::error_code ec;
    fs::remove_all(root, ec);
    std::printf("response_cache: %d passed, %d failed\n", rs_pass, rs_fail);
    return rs_fail;
}
