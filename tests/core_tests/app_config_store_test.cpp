// config.json holds the encryption passphrase: its mode, and what happens to a file that does not parse, are pinned here.
#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "core/app/persistence_repositories.hpp"
#include "core/infra/persistence/stores.hpp"
#include "test_fs.hpp"

namespace fs = std::filesystem;
using namespace core;

static int ac_pass = 0, ac_fail = 0;
#define AC_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++ac_pass; }                                                                   \
        else { ++ac_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

const std::string kBroken = "{\n  \"encryption_key\": \"old-passphrase\",\n  \"font_size\": 1";   // cut short

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return "<unreadable>";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void spit(const fs::path& p, const std::string& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << bytes;
}

// Permission bits only; 01000 (never a valid result here) when the file cannot be examined.
mode_t modeOf(const fs::path& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 ? static_cast<mode_t>(st.st_mode & 0777) : static_cast<mode_t>(01000);
}

bool holdsOnly(const fs::path& dir, std::vector<std::string> names) {
    std::vector<std::string> found;
    for (const auto& e : fs::directory_iterator(dir)) found.push_back(e.path().filename().string());
    std::sort(found.begin(), found.end());
    std::sort(names.begin(), names.end());
    return found == names;
}

AppConfig withKey(const std::string& key) {
    AppConfig c;
    c.encryptionKey = key;
    return c;
}

AppConfig fallbacks() {
    AppConfig d;
    d.fontName = "Fallback";
    d.fontSize = 17;
    return d;
}

bool isFallback(const AppConfig& c) {
    return c.fontName == "Fallback" && c.fontSize == 17 && c.encryptionKey.empty() && c.lastCollectionRoot.empty();
}

// Empty = no exception.
std::string saveFailure(const AppConfigStore& store, const AppConfig& c) {
    try { store.save(c); }
    catch (const std::exception& e) { return *e.what() ? e.what() : "<no message>"; }
    return std::string();
}

void testOwnerOnly(const fs::path& root) {
    std::printf("[app_config mode]\n");
    const fs::path file = root / "mode" / "config.json";
    AppConfigStore store(file.string());
    const mode_t callerMask = ::umask(0);   // process-wide: no other test thread writes files meanwhile
    store.save(withKey("k1"));
    AC_CHECK(modeOf(file) == 0600, "a new config file is owner-only even with no umask");
    ::chmod(file.c_str(), 0644);
    store.save(withKey("k2"));
    ::umask(callerMask);
    AC_CHECK(modeOf(file) == 0600, "a config that was world-readable is owner-only after the next save");
    AC_CHECK(store.load().encryptionKey == "k2" && !store.unreadable(), "the tightened file still round-trips");
    AC_CHECK(holdsOnly(file.parent_path(), {"config.json"}), "saving leaves neither a temp file nor a set-aside copy");
}

void testMissingIsFirstRun(const fs::path& root) {
    std::printf("[app_config missing]\n");
    const fs::path file = root / "first-run" / "config.json";
    AppConfigStore store(file.string());
    store.setDefaults(fallbacks());
    app::AppConfigRepository repo(store);
    AC_CHECK(!store.unreadable() && !repo.unreadable(), "a missing file is not reported as unreadable");
    AC_CHECK(isFallback(store.load()), "a missing file loads the defaults");
    store.save(withKey("k"));
    AC_CHECK(!store.unreadable() && store.load().encryptionKey == "k", "first save creates a readable file");
    AC_CHECK(!fs::exists(store.unreadableCopyPath()), "first run sets nothing aside");
}

void testUnreadableShapes(const fs::path& root) {
    std::printf("[app_config unreadable shapes]\n");
    const fs::path file = root / "shapes" / "config.json";
    AppConfigStore store(file.string());
    store.setDefaults(fallbacks());
    bool flagged = true, defaulted = true, untouched = true;
    const std::string deep = std::string(5000, '[') + std::string(5000, ']');
    for (const std::string& bytes : {std::string(), std::string("   \n"), std::string("{"), std::string("not json"),
                                     std::string("[]"), std::string("null"), std::string("42"),
                                     std::string("\"text\""), kBroken, deep}) {
        spit(file, bytes);
        flagged = flagged && store.unreadable();
        defaulted = defaulted && isFallback(store.load());
        untouched = untouched && slurp(file) == bytes;
    }
    AC_CHECK(flagged, "a file that is not a JSON object is reported as unreadable");
    AC_CHECK(defaulted, "an unreadable file loads the defaults");
    AC_CHECK(untouched, "loading and asking never modify an unreadable file");
    AC_CHECK(holdsOnly(file.parent_path(), {"config.json"}), "nothing is set aside before a save");

    bool readable = true;
    for (const char* bytes : {"{}", "{\"font_size\": 20}", "{\"unknown\": [1, 2]}"}) {
        spit(file, bytes);
        readable = readable && !store.unreadable();
    }
    AC_CHECK(readable, "any JSON object counts as readable");
}

void testSetAside(const fs::path& root) {
    std::printf("[app_config set aside]\n");
    const fs::path dir = root / "aside";
    const fs::path file = dir / "config.json";
    spit(file, kBroken);
    ::chmod(file.c_str(), 0644);
    AppConfigStore store(file.string());
    store.setDefaults(fallbacks());
    app::AppConfigRepository repo(store);
    const fs::path copy = store.unreadableCopyPath();
    AC_CHECK(copy == dir / "config.json.corrupt", "the set-aside copy has one fixed name next to the config");
    AC_CHECK(repo.unreadable(), "the repository reports the unreadable file");

    AppConfig next = repo.load();
    next.lastCollectionRoot = "/some/collection";
    repo.save(next);
    AC_CHECK(slurp(copy) == kBroken, "the bytes a save replaces are kept, byte for byte");
    AC_CHECK(modeOf(copy) == 0600 && modeOf(file) == 0600, "the copy and the new config are both owner-only");
    AC_CHECK(!repo.unreadable() && repo.load().lastCollectionRoot == "/some/collection", "the save itself went through");

    next.fontSize = 21;
    store.save(next);
    AC_CHECK(slurp(copy) == kBroken && store.load().fontSize == 21, "saving over a readable config leaves the copy alone");

    spit(file, "second garbage");
    AC_CHECK(store.unreadable(), "a config damaged again is reported again");
    AC_CHECK(saveFailure(store, next).empty() && !store.unreadable(), "and can be saved over");
    AC_CHECK(slurp(copy) == kBroken, "an earlier set-aside copy is never overwritten by a later unreadable file");
    AC_CHECK(holdsOnly(dir, {"config.json", "config.json.corrupt"}), "one copy, no temp files");

    const fs::path emptied = root / "emptied" / "config.json";
    spit(emptied, "");
    AppConfigStore blank(emptied.string());
    blank.save(next);
    AC_CHECK(!blank.unreadable() && holdsOnly(emptied.parent_path(), {"config.json"}),
             "an empty file holds nothing to keep: no copy takes the name");
}

void testCannotSetAside(const fs::path& root) {
    if (::geteuid() == 0) return;   // root ignores directory permissions
    std::printf("[app_config cannot set aside]\n");
    const fs::path dir = root / "locked";
    const fs::path file = dir / "config.json";
    spit(file, kBroken);
    AppConfigStore store(file.string());
    fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
    const std::string err = saveFailure(store, withKey("new"));
    fs::permissions(dir, fs::perms::owner_all);
    AC_CHECK(err.find("set aside") != std::string::npos, "a save that cannot keep the old bytes fails for that reason");
    AC_CHECK(slurp(file) == kBroken && holdsOnly(dir, {"config.json"}), "and leaves the unreadable file as it was");
}

} // namespace

int run_app_config_store_tests() {
    const fs::path root = testfs::makeTempDir("app_config_store");
    testOwnerOnly(root);
    testMissingIsFirstRun(root);
    testUnreadableShapes(root);
    testSetAside(root);
    testCannotSetAside(root);
    fs::remove_all(root);
    std::printf("app_config_store: %d passed, %d failed\n", ac_pass, ac_fail);
    return ac_fail;
}
