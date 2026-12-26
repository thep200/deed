// The enc:v1 fixtures came from the pre-v2 implementation and pin back-compat: never regenerate them.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/infra/persistence/stores.hpp"
#include "infra/persistence/env_crypto.hpp"
#include "test_fs.hpp"

namespace fs = std::filesystem;
using namespace core;

static int ec_pass = 0, ec_fail = 0;
#define EC_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++ec_pass; }                                                                   \
        else { ++ec_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

const std::string kPass = "deed-fixture-passphrase";
const std::string kV1 = "enc:v1:f+1qhXVxs04GFySfXW0ncWrIpExm561P4mIe9tAUEpqQFWZ0h8MPcCHfU2JvCjMtzHsd";
const std::string kV1Plain = "v1-fixture-secret-value";
const std::string kV1Empty = "enc:v1:MCWuwzjJW+lSd2PRcU19KReVDeA0CKj0KN6nIQ==";
const std::string kV2 =
    "enc:v2:1RPkfd6Rcu61vcZvWwlugS0Qf4YDIMYF44T8tTfi/ksTxKLdZYa1oxMc4wE2KvRgqLRH2gWHx9UNqyxD";
const std::string kV2Plain = "v2-fixture-value";
const std::size_t kPrefixLen = 7;
const std::size_t kSaltChars = 22;   // base64 chars that carry any of the 16 salt bytes

bool opens(const std::string& stored, const std::string& plain, const std::string& pass = kPass) {
    auto p = envcrypto::decrypt(stored, pass);
    return p && *p == plain;
}

bool rejects(const std::string& stored, const std::string& pass = kPass) {
    return !envcrypto::decrypt(stored, pass).has_value();
}

bool sameSalt(const std::string& a, const std::string& b) {
    return a.compare(kPrefixLen, kSaltChars - 1, b, kPrefixLen, kSaltChars - 1) == 0;
}

// Both fixtures are unpadded base64, so every flipped char changes decoded bytes.
std::string flipped(std::string s, std::size_t i) {
    s[i] = s[i] == 'A' ? 'B' : 'A';
    return s;
}

std::size_t countOf(const std::string& hay, const std::string& needle) {
    std::size_t n = 0;
    for (auto at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) ++n;
    return n;
}

void testKeyCache() {
    std::printf("[env_crypto key cache]\n");
    std::size_t before = envcrypto::derivationCount();
    EC_CHECK(opens(kV2, kV2Plain), "v2 fixture decrypts");
    bool allV2 = true, allOpen = true, oneSalt = true;
    for (int i = 0; i < 40; ++i) {
        std::string plain = "value-" + std::to_string(i);
        std::string c = envcrypto::encrypt(plain, kPass);
        allV2 = allV2 && c.rfind("enc:v2:", 0) == 0;
        oneSalt = oneSalt && sameSalt(c, kV2);
        allOpen = allOpen && opens(c, plain);
    }
    EC_CHECK(allV2, "new encryptions are v2");
    EC_CHECK(allOpen, "every cached-key value decrypts");
    EC_CHECK(oneSalt, "new encryptions reuse the salt a decrypt already proved");
    EC_CHECK(envcrypto::derivationCount() - before == 1, "41 values under one salt cost one derivation");

    before = envcrypto::derivationCount();
    const std::string fresh = "never-seen-passphrase";
    std::vector<std::string> out(8);
    std::vector<std::thread> pool;
    for (auto& slot : out) pool.emplace_back([&slot, &fresh] { slot = envcrypto::encrypt("same", fresh); });
    for (auto& t : pool) t.join();
    bool shared = true;
    for (const auto& c : out) shared = shared && sameSalt(c, out[0]) && opens(c, "same", fresh);
    EC_CHECK(shared && !sameSalt(out[0], kV2), "a new passphrase mints one salt, shared across threads");
    EC_CHECK(out[0] != out[1], "two encryptions of one plaintext differ yet both decrypt");
    EC_CHECK(envcrypto::derivationCount() - before == 1, "concurrent first use costs one derivation");
}

void testRoundtrip() {
    std::printf("[env_crypto roundtrip]\n");
    std::string binary;
    for (int i = 0; i < 4096; ++i) binary.push_back(static_cast<char>(i & 0xFF));
    for (const std::string& plain : {std::string(), std::string("x"), std::string("hello-secret"),
                                     std::string("m\xE1\xBA\xADt kh\xE1\xBA\xA9u"), binary}) {
        std::string c = envcrypto::encrypt(plain, kPass);
        EC_CHECK(envcrypto::isEncrypted(c) && c.rfind("enc:v2:", 0) == 0, "encrypt emits enc:v2");
        EC_CHECK(opens(c, plain), "v2 roundtrip");
    }
    EC_CHECK(envcrypto::encrypt("hello-secret", kPass).find("hello-secret") == std::string::npos,
             "ciphertext hides the plaintext");
}

void testV1BackCompat() {
    std::printf("[env_crypto v1 back-compat]\n");
    std::size_t before = envcrypto::derivationCount();
    EC_CHECK(envcrypto::isEncrypted(kV1) && envcrypto::isEncrypted(kV2), "v1 and v2 both count as encrypted");
    EC_CHECK(opens(kV1, kV1Plain), "v1 fixture still decrypts");
    EC_CHECK(opens(kV1Empty, ""), "v1 empty-plaintext fixture still decrypts");
    EC_CHECK(rejects(kV1, "wrong"), "v1 wrong passphrase -> nullopt");
    EC_CHECK(envcrypto::derivationCount() == before, "v1 never runs the KDF");
}

void testRejects() {
    std::printf("[env_crypto rejects]\n");
    for (const char* v : {"", "plain", "enc:", "enc:v", "ENC:V2:AAAA", "enc:v3:AAAA"})
        EC_CHECK(!envcrypto::isEncrypted(v) && rejects(v), "foreign value is neither encrypted nor decryptable");
    for (const char* v : {"enc:v1:", "enc:v2:", "enc:v2:!!!!", "enc:v2:====", "enc:v1:A", "enc:v2:AAAA"})
        EC_CHECK(rejects(v), "malformed body -> nullopt");
    EC_CHECK(rejects("enc:v2:" + std::string(56, 'A')), "v2 body shorter than salt+nonce+tag -> nullopt");
    EC_CHECK(rejects("enc:v1:" + kV2.substr(kPrefixLen)), "v2 body under a v1 prefix -> nullopt");
    EC_CHECK(rejects(kV2, "wrong"), "v2 wrong passphrase -> nullopt");
    EC_CHECK(rejects(flipped(kV2, kPrefixLen + 3)), "v2 tampered salt -> nullopt");

    std::size_t before = envcrypto::derivationCount();
    bool truncated = true, tampered = true;
    for (const std::string& fixture : {kV1, kV2}) {
        for (std::size_t n = 0; n < fixture.size(); ++n) truncated = truncated && rejects(fixture.substr(0, n));
        std::size_t from = kPrefixLen + (fixture == kV2 ? kSaltChars : 0);
        for (std::size_t i = from; i < fixture.size(); ++i) tampered = tampered && rejects(flipped(fixture, i));
    }
    EC_CHECK(truncated, "every truncation -> nullopt");
    EC_CHECK(tampered, "every tampered nonce/ciphertext/tag char -> nullopt");
    EC_CHECK(envcrypto::derivationCount() == before, "damage outside the salt never re-runs the KDF");
}

// 60 decoded bytes: the first char picks the salt, and an all-zero ciphertext and tag never authenticate.
std::string bogus(int i) {
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    return "enc:v2:" + std::string(1, kB64[i]) + std::string(79, 'A');
}

void testUnprovenBudget() {
    std::printf("[env_crypto unproven budget]\n");
    const std::string pass = "budget-passphrase";
    const int kFlood = 40;   // more distinct salts than the whole key cache holds
    std::size_t before = envcrypto::derivationCount();
    bool rejected = true;
    for (int i = 0; i < kFlood; ++i) rejected = rejected && rejects(bogus(i), pass);
    EC_CHECK(envcrypto::derivationCount() - before == envcrypto::kMaxUnprovenKeys,
             "unknown salts stop costing a derivation at the cap");

    const std::string own = envcrypto::encrypt("mine", pass);
    EC_CHECK(own.rfind("enc:v2:", 0) == 0 && opens(own, "mine", pass),
             "a spent budget never makes encrypt fall back to plaintext");

    before = envcrypto::derivationCount();
    for (int i = 0; i < kFlood; ++i) rejected = rejected && rejects(bogus(i), pass);
    EC_CHECK(rejected, "values under unauthenticated salts never decrypt");
    const std::string next = envcrypto::encrypt("again", pass);
    EC_CHECK(sameSalt(next, own) && opens(next, "again", pass), "a flood of unknown salts never evicts the proven one");
    EC_CHECK(envcrypto::derivationCount() == before, "a second load and the next encrypt cost no derivation");
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string valueOf(const Environment& e, const char* key) {
    for (const auto& k : e.keys) if (k.key == key) return k.value;
    return std::string();
}

void testStore() {
    std::printf("[env_crypto store]\n");
    fs::path root = testfs::makeTempDir("env_crypto");
    fs::create_directories(root / "environments");
    AppConfigStore cfgStore((root / "config.json").string());
    AppConfig ac;
    ac.encryptionKey = kPass;
    cfgStore.save(ac);
    EnvironmentStore store(root.string());
    store.attachAppConfig(&cfgStore);

    const fs::path file = root / "environments" / "Legacy.json";
    {
        std::ofstream f(file, std::ios::binary);
        f << "{\"schemaVersion\":1,\"keys\":["
          << "{\"key\":\"KEEP\",\"value\":\"" << kV1 << "\",\"enabled\":1,\"secret\":1},"
          << "{\"key\":\"EDIT\",\"value\":\"" << kV1 << "\",\"enabled\":1,\"secret\":1}]}";
    }
    Environment loaded = store.load("Legacy");
    EC_CHECK(valueOf(loaded, "KEEP") == kV1Plain && valueOf(loaded, "EDIT") == kV1Plain,
             "stored v1 values load as plaintext");
    store.save(loaded);
    std::string allV1 = slurp(file);
    EC_CHECK(countOf(allV1, kV1) == 2, "unchanged v1 values keep their stored bytes");
    EC_CHECK(allV1.find("enc:v2:") == std::string::npos, "saving does not migrate v1 values");
    store.save(store.load("Legacy"));
    EC_CHECK(slurp(file) == allV1, "repeated unchanged save is byte-identical");

    Environment edited = store.load("Legacy");
    for (auto& k : edited.keys) if (k.key == "EDIT") k.value = "rotated-value";
    edited.keys.push_back({"NEW", "fresh-secret", true, true});
    store.save(edited);
    std::string mixed = slurp(file);
    EC_CHECK(countOf(mixed, kV1) == 1, "untouched v1 value survives a neighbour's edit");
    EC_CHECK(countOf(mixed, "enc:v2:") == 2, "changed and newly encrypted values become v2");
    EC_CHECK(mixed.find("rotated-value") == std::string::npos && mixed.find("fresh-secret") == std::string::npos,
             "no plaintext on disk");
    Environment back = store.load("Legacy");
    EC_CHECK(valueOf(back, "KEEP") == kV1Plain && valueOf(back, "EDIT") == "rotated-value" &&
                 valueOf(back, "NEW") == "fresh-secret",
             "mixed v1/v2 file loads as plaintext");

    std::size_t before = envcrypto::derivationCount();
    for (int i = 0; i < 5; ++i) store.save(store.load("Legacy"));
    EC_CHECK(slurp(file) == mixed, "unchanged v2 values keep their stored bytes too");
    EC_CHECK(envcrypto::derivationCount() == before, "repeated loads and saves never re-run the KDF");
    EC_CHECK(EnvironmentStore::isEncryptedValue(kV1) && EnvironmentStore::isEncryptedValue(kV2) &&
                 !EnvironmentStore::isEncryptedValue(kV1Plain),
             "store-level encrypted check covers both versions");

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Scoped, so a failing check cannot leave the hook on for the suites that follow.
struct FailingEncrypt {
    FailingEncrypt() { envcrypto::failEncryptForTest(true); }
    ~FailingEncrypt() { envcrypto::failEncryptForTest(false); }
};

template <class F>
bool throws(F&& f) {
    try { f(); }
    catch (const std::exception&) { return true; }
    return false;
}

bool anyFileHolds(const fs::path& dir, const std::vector<std::string>& needles) {
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string text = slurp(e.path());
        for (const auto& n : needles) if (text.find(n) != std::string::npos) return true;
    }
    return false;
}

void testEncryptFailure() {
    std::printf("[env_crypto encrypt failure]\n");
    fs::path root = testfs::makeTempDir("env_crypto_fail");
    const fs::path envDir = root / "environments";
    AppConfigStore cfgStore((root / "config.json").string());
    AppConfig ac;
    ac.encryptionKey = kPass;
    cfgStore.save(ac);
    EnvironmentStore store(root.string());
    store.attachAppConfig(&cfgStore);

    Environment prod;
    prod.name = "Prod";
    prod.keys.push_back({"TOKEN", "first-secret", true, true});
    prod.keys.push_back({"HOST", "plain-host", true, false});
    store.save(prod);
    const std::string sealed = slurp(envDir / "Prod.json");
    EC_CHECK(countOf(sealed, "enc:v2:") == 1 && sealed.find("first-secret") == std::string::npos, "baseline file is sealed");

    Environment edited = store.load("Prod");
    {
        FailingEncrypt failing;
        std::string out = "nothing";
        EC_CHECK(throws([&] { out = envcrypto::encrypt("leak-me", kPass); }) && out == "nothing",
                 "a failed encryption throws instead of handing the plaintext back");
        EC_CHECK(opens(kV1, kV1Plain) && opens(kV2, kV2Plain), "reading v1 and v2 does not depend on encryption");

        EC_CHECK(!throws([&] { store.save(edited); }) && slurp(envDir / "Prod.json") == sealed,
                 "an unchanged secret needs no encryption: the save succeeds byte for byte");

        for (auto& k : edited.keys) if (k.key == "TOKEN") k.value = "rotated-secret";
        edited.keys.push_back({"NEW", "brand-new-secret", true, true});
        EC_CHECK(throws([&] { store.save(edited); }), "a secret that cannot be encrypted fails the save");
        EC_CHECK(slurp(envDir / "Prod.json") == sealed, "the failed save leaves the stored file byte for byte");

        Environment fresh;
        fresh.name = "Fresh";
        fresh.keys.push_back({"TOKEN", "fresh-secret", true, true});
        EC_CHECK(throws([&] { store.save(fresh); }) && !fs::exists(envDir / "Fresh.json"),
                 "a new environment is not created around a plaintext secret");

        Environment open;
        open.name = "Open";
        open.keys.push_back({"HOST", "no-secret-here", true, false});
        EC_CHECK(!throws([&] { store.save(open); }), "an environment without secrets still saves");
        EC_CHECK(!anyFileHolds(envDir, {"rotated-secret", "brand-new-secret", "fresh-secret", "first-secret"}),
                 "no secret reached the disk in the clear, temp files included");
    }

    EC_CHECK(!throws([&] { store.save(edited); }), "the same save goes through once encryption works again");
    const std::string resealed = slurp(envDir / "Prod.json");
    EC_CHECK(countOf(resealed, "enc:v2:") == 2 && !anyFileHolds(envDir, {"rotated-secret", "brand-new-secret"}),
             "and it is stored encrypted");
    Environment back = store.load("Prod");
    EC_CHECK(valueOf(back, "TOKEN") == "rotated-secret" && valueOf(back, "NEW") == "brand-new-secret",
             "and it loads back as plaintext");

    std::error_code ec;
    fs::remove_all(root, ec);
}

} // namespace

int run_env_crypto_tests() {
    testKeyCache();   // first: counts the fixture salt's one and only derivation
    testRoundtrip();
    testV1BackCompat();
    testRejects();
    testStore();
    testEncryptFailure();
    testUnprovenBudget();
    std::printf("env_crypto: %d passed, %d failed\n", ec_pass, ec_fail);
    return ec_fail;
}
