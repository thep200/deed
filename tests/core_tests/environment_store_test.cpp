#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

#include <unistd.h>

#include "core/app/core_api_client.hpp" // domain stack facade (replaces Engine in these tests)
#include "core/app/persistence_repositories.hpp"
#include "core/infra/persistence/stores.hpp"
#include "test_fs.hpp"

namespace fs = std::filesystem;
using namespace core;

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (cond) { ++g_pass; }                                            \
        else { ++g_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

#define CHECK_EQ(a, b, msg)                                                \
    do {                                                                   \
        auto _va = (a); auto _vb = (b);                                    \
        if (_va == _vb) { ++g_pass; }                                      \
        else { ++g_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

namespace { // internal linkage: persistence_store_test.cpp carries its own ts
namespace ts {
namespace d = core::domain;
const d::HttpRequest& http(const d::RequestModel& m) { return std::get<d::HttpRequest>(m.payload()); }
} // namespace ts
} // namespace

static void test_session_store(const std::string& root) {
    std::printf("[session_store]\n");
    {
        SessionStore s(root);
        CHECK_EQ(s.getActiveEnv(), std::string(""), "active env defaults to none (no special base)");
        s.saveLastOpened("folderA/get.json");
        s.setActiveEnv("Dev");
    }
    {
        SessionStore s2(root); // reload from disk
        CHECK_EQ(s2.loadLastOpened(), std::string("folderA/get.json"), "lastOpened persists");
        CHECK_EQ(s2.getActiveEnv(), std::string("Dev"), "activeEnv persists");
    }
}

static void test_env_and_secret(const std::string& root) {
    std::printf("[environment]\n");
    EnvironmentStore env(root);

    Environment dev;
    dev.name = "Dev";
    dev.keys.push_back({"baseUrl", "http://dev", true});
    dev.keys.push_back({"token", "s3cr3t", true});
    env.save(dev);

    auto names = env.list();
    bool hasDev = false;
    for (auto& n : names) if (n == "Dev") hasDev = true;
    CHECK(hasDev, "list() has Dev");

    Environment loaded = env.load("Dev");
    CHECK_EQ(loaded.keys.size(), size_t(2), "2 keys");
    std::string tokVal;
    for (auto& k : loaded.keys) if (k.key == "token") tokVal = k.value;
    CHECK_EQ(tokVal, std::string("s3cr3t"), "value read directly from env file");

    std::string envFileTxt;
    fs::path ef = fs::path(root) / "environments" / "Dev.json";
    std::FILE* f = std::fopen(ef.string().c_str(), "rb");
    if (f) { char buf[4096]; size_t n = std::fread(buf, 1, sizeof(buf), f); envFileTxt.assign(buf, n); std::fclose(f); }
    CHECK(envFileTxt.find("s3cr3t") != std::string::npos, "value written plaintext to env file");
    CHECK(!fs::exists(fs::path(root) / ".secrets"), "no .secrets/ created");
    // (env/alias rename = UI view-model save-new + delete-old)
}

static void test_global_env(const std::string& parentRoot) {
    std::printf("[global_env]\n");
    // isolated sub-root — earlier env files must not leak into the merge.
    std::string root = (fs::path(parentRoot) / "globalenv").string();
    fs::create_directories(root);

    {
        EnvironmentStore store(root);
        Environment g; g.name = "Global";
        g.keys.push_back({"baseUrl", "http://global", true});
        g.keys.push_back({"gOnly", "http://gonly", true});
        g.keys.push_back({"gOff", "nope", false});
        store.save(g);
        Environment d; d.name = "Dev";
        d.keys.push_back({"baseUrl", "http://dev", true});
        d.keys.push_back({"gOnly", "", true}); // blank cell — must NOT shadow Global
        d.keys.push_back({"dOnly", "http://donly", true});
        d.keys.push_back({"dEmpty", "", true});
        store.save(d);

        auto names = store.list();
        CHECK(std::find(names.begin(), names.end(), "Global") == names.end(), "list() hides reserved Global");
        CHECK(std::find(names.begin(), names.end(), "Dev") != names.end(), "list() still has ordinary envs");
        CHECK_EQ(store.load("Global").keys.size(), size_t(3), "load(Global) still works");
        std::uint64_t e0 = store.epoch();
        (void)store.list();
        CHECK_EQ(store.epoch(), e0, "list() does not bump epoch");
        store.save(g);
        CHECK(store.epoch() > e0, "save() bumps epoch");
    }

    auto client = core::app::CoreApiClient::create(
        core::app::CoreApiClient::Config{root, (fs::path(root) / "appconfig.json").string()});

    CHECK_EQ(client->session().getActiveEnv(), std::string(""), "no active env by default");
    CHECK_EQ(client->resolvePreview("{{baseUrl}}/x"), std::string("http://global/x"),
             "Global applies with no active env");

    client->session().setActiveEnv("Global");
    CHECK_EQ(client->session().getActiveEnv(), std::string(""), "setActiveEnv(Global) is a no-op");

    client->session().setActiveEnv("Dev");
    CHECK_EQ(client->resolvePreview("{{baseUrl}}"), std::string("http://dev"), "active env overrides Global");
    CHECK_EQ(client->resolvePreview("{{gOnly}}"), std::string("http://gonly"),
             "blank active cell does not shadow Global");
    CHECK_EQ(client->resolvePreview("{{dOnly}}"), std::string("http://donly"), "active-only key resolves");
    CHECK_EQ(client->resolvePreview("a{{dEmpty}}b"), std::string("ab"), "active-only empty key -> \"\"");
    CHECK_EQ(client->resolvePreview("{{gOff}}"), std::string("{{gOff}}"), "disabled Global key ignored");

    Environment g2 = client->environments().load("Global");
    for (auto& k : g2.keys) if (k.key == "gOnly") k.value = "http://gonly2";
    client->environments().save(g2);
    CHECK_EQ(client->resolvePreview("{{gOnly}}"), std::string("http://gonly2"),
             "env edit invalidates the vars cache");

    namespace d2 = core::domain;
    const d2::RequestConfig cfg{d2::Timeout::fromMillis(1800000).take(), true};
    auto mkHttp = [&](const std::string& url) {
        d2::HttpRequest::Parts hp{d2::HttpMethod::Get, d2::Url::create(url).take(), d2::PathVariableList{},
                                  d2::QueryParamList{}, d2::HeaderList{}, d2::Body::none(), d2::Auth::none()};
        return d2::RequestModel::create(d2::RequestId(""), "t", 0, cfg,
                                        d2::HttpRequest::create(std::move(hp)).take())
            .take();
    };
    auto shadowed = client->aliasifyModel(mkHttp("http://global/u"));
    CHECK_EQ(ts::http(shadowed).url().raw(), std::string("http://global/u"),
             "shadowed Global value not aliasified");
    auto activeWin = client->aliasifyModel(mkHttp("http://dev/u"));
    CHECK_EQ(ts::http(activeWin).url().raw(), std::string("{{baseUrl}}/u"), "active value aliasified");
    auto globalWin = client->aliasifyModel(mkHttp("http://gonly2/u"));
    CHECK_EQ(ts::http(globalWin).url().raw(), std::string("{{gOnly}}/u"), "Global-only value aliasified");

}

static void test_env_encryption(const std::string& parentRoot) {
    std::printf("[env_encryption]\n");
    std::string root = (fs::path(parentRoot) / "enc").string();
    fs::create_directories(root);

    AppConfigStore cfgStore((fs::path(root) / "config.json").string());
    AppConfig ac;
    ac.encryptionKey = "k1";
    cfgStore.save(ac);

    EnvironmentStore store(root);
    store.attachAppConfig(&cfgStore);

    auto rawFile = [&](const std::string& name) {
        std::string txt;
        fs::path p = fs::path(root) / "environments" / (name + ".json");
        std::FILE* f = std::fopen(p.string().c_str(), "rb");
        if (f) { char buf[8192]; size_t n = std::fread(buf, 1, sizeof(buf), f); txt.assign(buf, n); std::fclose(f); }
        return txt;
    };
    auto valOf = [](const Environment& e, const char* key) {
        for (const auto& k : e.keys) if (k.key == key) return k.value;
        return std::string();
    };

    Environment prod; prod.name = "Prod";
    prod.keys.push_back({"TOKEN", "hello-secret", true, true});   // Enc on
    prod.keys.push_back({"PLAIN", "world", true, false});
    store.save(prod);
    std::string raw = rawFile("Prod");
    CHECK(raw.find("hello-secret") == std::string::npos, "Enc value not plaintext on disk");
    CHECK(raw.find("enc:v2:") != std::string::npos, "Enc value carries enc:v2 marker");
    CHECK(raw.find("world") != std::string::npos, "non-Enc value stays plaintext");
    CHECK_EQ(valOf(store.load("Prod"), "TOKEN"), std::string("hello-secret"), "decrypt round-trip");

    Environment loc; loc.name = "Local";
    loc.keys.push_back({"TOKEN", "local-secret", true, true});
    store.save(loc);
    CHECK(rawFile("Local").find("local-secret") == std::string::npos, "Local env encrypts too");
    CHECK(rawFile("Local").find("enc:v2:") != std::string::npos, "Local env carries enc:v2 marker");

    cfgStore.save(AppConfig{});
    Environment nk; nk.name = "NoKey";
    nk.keys.push_back({"TOKEN", "nokey-secret", true, true});
    store.save(nk);
    CHECK(rawFile("NoKey").find("nokey-secret") != std::string::npos, "no key -> plaintext");

    AppConfig wrong; wrong.encryptionKey = "k2"; cfgStore.save(wrong);
    CHECK(EnvironmentStore::isEncryptedValue(valOf(store.load("Prod"), "TOKEN")), "wrong key -> ciphertext kept");

    cfgStore.save(ac);
    CHECK_EQ(valOf(store.load("Prod"), "TOKEN"), std::string("hello-secret"), "right key decrypts again");

    std::string before = rawFile("Prod");
    store.save(store.load("Prod"));
    CHECK_EQ(rawFile("Prod"), before, "unchanged save keeps ciphertext bytes");

    store.save(store.load("NoKey"));
    CHECK(rawFile("NoKey").find("nokey-secret") == std::string::npos, "targeted save encrypts old plaintext");
    CHECK(rawFile("NoKey").find("enc:v2:") != std::string::npos, "targeted save adds marker");
    CHECK_EQ(valOf(store.load("NoKey"), "TOKEN"), std::string("nokey-secret"), "and it decrypts back");

    // Key change needs no migration pass: GCM makes a wrong key a hard failure, so undecryptable values carry through verbatim.
    cfgStore.save(ac);
    store.save(store.load("Prod"));          // -> encrypted under k1
    AppConfig k3 = ac; k3.encryptionKey = "k3";
    cfgStore.save(k3);
    Environment stale = store.load("Prod");
    CHECK(EnvironmentStore::isEncryptedValue(valOf(stale, "TOKEN")), "wrong key -> ciphertext, never garbage");
    for (auto& k : stale.keys) if (k.key == "TOKEN") k.secret = false;   // Enc toggled OFF under wrong key
    store.save(stale);
    cfgStore.save(ac);
    CHECK_EQ(valOf(store.load("Prod"), "TOKEN"), std::string("hello-secret"), "original key still recovers");
}

// A never-saved Global is normal; a Global whose file is there but will not load is damage. Both fail load().
static void test_missing_vs_unreadable(const std::string& parentRoot) {
    std::printf("[env missing vs unreadable]\n");
    std::string root = (fs::path(parentRoot) / "envstate").string();
    fs::create_directories(root);
    EnvironmentStore store(root);
    core::app::EnvironmentRepository repo(store);
    const fs::path globalFile = fs::path(root) / "environments" / "Global.json";
    const std::string cut = "{\"schemaVersion\":1,\"keys\":[{\"key\":\"A\",\"value\":\"kept";
    auto loadError = [&](const std::string& name) -> std::string {   // empty = loaded
        try { (void)repo.load(name); }
        catch (const std::exception& e) { return *e.what() ? e.what() : "<no message>"; }
        return std::string();
    };
    auto bytesOf = [](const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    };

    CHECK(!store.exists("Global") && !repo.exists("Global"), "no environments dir -> Global does not exist");
    CHECK(!loadError("Global").empty(), "a missing Global does not load");

    Environment dev; dev.name = "Dev";
    dev.keys.push_back({"baseUrl", "http://dev", true});
    store.save(dev);
    CHECK(repo.exists("Dev") && loadError("Dev").empty(), "a saved env exists and loads");
    CHECK(!repo.exists("Global") && !loadError("Global").empty(), "Global still missing beside other envs");

    { std::ofstream f(globalFile, std::ios::binary); f << cut; }
    CHECK(repo.exists("Global") && !loadError("Global").empty(), "an unparseable Global fails to load yet exists");
    CHECK(loadError("Global").find("not valid JSON (line 1, column ") != std::string::npos &&
              loadError("Global").find("kept") == std::string::npos,
          "the load error gives the position, never the value the parser stopped on");
    CHECK_EQ(bytesOf(globalFile), cut, "asking and loading leave the unparseable file untouched");
    for (const char* bytes : {"", "not json"}) {
        { std::ofstream f(globalFile, std::ios::binary | std::ios::trunc); f << bytes; }
        CHECK(repo.exists("Global") && !loadError("Global").empty(), "an empty or garbage Global exists and fails to load");
    }

    if (::geteuid() != 0) {   // root reads through file permissions
        { std::ofstream f(globalFile, std::ios::binary | std::ios::trunc); f << "{\"keys\":[]}"; }
        fs::permissions(globalFile, fs::perms::none);
        const std::string err = loadError("Global");
        const bool there = repo.exists("Global");
        fs::permissions(globalFile, fs::perms::owner_read | fs::perms::owner_write);
        CHECK(there && err.find("unreadable") != std::string::npos, "a Global that cannot be opened is unreadable, not missing");
    }

    Environment g; g.name = "Global";
    g.keys.push_back({"A", "fixed", true});
    store.save(g);
    CHECK(repo.exists("Global") && loadError("Global").empty(), "a rewritten Global exists and loads");
    store.remove("Global");
    CHECK(!repo.exists("Global") && loadError("Global").find("not found") != std::string::npos,
          "a removed Global is missing again");
}

// A remove the filesystem refuses is reported; removing what is not there is not a failure.
static void test_remove_failure_is_reported(const std::string& parentRoot) {
    std::printf("[env remove failure]\n");
    std::string root = (fs::path(parentRoot) / "envremove").string();
    fs::create_directories(root);
    EnvironmentStore store(root);
    const fs::path envDir = fs::path(root) / "environments";
    auto removeError = [&](const std::string& name) -> std::string {   // empty = no throw
        try { store.remove(name); }
        catch (const std::runtime_error& e) { return *e.what() ? e.what() : "<no message>"; }
        catch (...) { return "<not a runtime_error>"; }
        return std::string();
    };

    CHECK(removeError("Never").empty(), "removing with no environments directory is a silent no-op");
    Environment dev; dev.name = "Dev";
    dev.keys.push_back({"baseUrl", "http://dev", true});
    store.save(dev);
    CHECK(removeError("Never").empty() && store.exists("Dev"), "removing a missing environment is a silent no-op");

    // A non-empty directory under the environment's file name cannot be unlinked, whoever runs the test.
    fs::create_directories(envDir / "Stuck.json" / "inner");
    const auto e0 = store.epoch();
    const std::string stuck = removeError("Stuck");
    const std::string prefix = "cannot remove environment 'Stuck': ";
    CHECK(stuck.rfind(prefix, 0) == 0 && stuck.size() > prefix.size(),
          "a failed remove throws runtime_error with the name and the reason");
    CHECK(fs::exists(envDir / "Stuck.json") && store.epoch() == e0, "a failed remove changes nothing");

    if (::geteuid() != 0) {   // root unlinks through directory permissions
        fs::permissions(envDir, fs::perms::owner_read | fs::perms::owner_exec);
        const std::string denied = removeError("Dev");
        fs::permissions(envDir, fs::perms::owner_all);
        CHECK(denied.find("cannot remove environment 'Dev': ") == 0 && store.exists("Dev"),
              "a remove the directory refuses throws and leaves the file");
    }

    const auto e1 = store.epoch();
    CHECK(removeError("Dev").empty() && !store.exists("Dev") && store.epoch() > e1, "a remove that works still removes and bumps epoch");
}

int run_environment_store_tests() {
    std::string root = testfs::makeTempRoot("environment_store");

    test_session_store(root);
    test_env_and_secret(root);
    test_global_env(root);
    test_missing_vs_unreadable(root);
    test_remove_failure_is_reported(root);
    test_env_encryption(root);

    fs::remove_all(root);
    std::printf("  environment_store: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail;
}
