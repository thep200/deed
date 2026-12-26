#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/infra/persistence/request_naming.hpp"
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

static void test_collection_ordering(const std::string& parentRoot) {
    std::printf("[collection_ordering]\n");
    std::string root = (fs::path(parentRoot) / "ordering").string();
    fs::create_directories(root);
    CollectionStore store(root);

    // display order of one level
    auto names = [&](const std::string& folderRel) {
        std::vector<std::string> out;
        for (const auto& n : store.scanLevel(folderRel)) out.push_back(n.name);
        return out;
    };
    // on-disk filenames of one level (to count how many entries a single op renames)
    auto files = [&](const std::string& folderRel) {
        std::vector<std::string> out;
        for (const auto& e : fs::directory_iterator(fs::path(root) / folderRel))
            out.push_back(e.path().filename().string());
        std::sort(out.begin(), out.end());
        return out;
    };
    auto joined = [](const std::vector<std::string>& v) {
        std::string s;
        for (const auto& x : v) { if (!s.empty()) s += "|"; s += x; }
        return s;
    };

    store.createRequest("", RequestType::Http, "Charlie");
    store.createRequest("", RequestType::Http, "Alpha");
    store.createRequest("", RequestType::Http, "Bravo");
    CHECK_EQ(joined(names("")), std::string("Charlie|Alpha|Bravo"), "new requests append at the end");

    std::string bravoRel;
    for (const auto& n : store.scanLevel("")) if (n.name == "Bravo") bravoRel = n.relPath;
    std::vector<std::string> before = files("");
    std::string movedRel = store.reorder(bravoRel, "", 0);
    CHECK_EQ(joined(names("")), std::string("Bravo|Charlie|Alpha"), "reorder to index 0");
    std::vector<std::string> after = files("");
    int changed = 0;
    for (const auto& f : after)
        if (std::find(before.begin(), before.end(), f) == before.end()) ++changed;
    CHECK_EQ(changed, 1, "reorder renames exactly one file");
    CHECK(fs::exists(fs::path(root) / movedRel), "reorder returns the new relPath");

    for (const auto& n : store.scanLevel("")) if (n.name == "Alpha") bravoRel = n.relPath;
    store.reorder(bravoRel, "", 1);
    CHECK_EQ(joined(names("")), std::string("Bravo|Alpha|Charlie"), "reorder into the middle");

    // Drag-down index counts the list WITH the dragged row still in it, so the row does not land one slot too far.
    std::string downRel;
    for (const auto& n : store.scanLevel("")) if (n.name == "Bravo") downRel = n.relPath;
    store.reorder(downRel, "", 2);
    CHECK_EQ(joined(names("")), std::string("Alpha|Bravo|Charlie"), "drag down keeps the target slot");
    for (const auto& n : store.scanLevel("")) if (n.name == "Alpha") downRel = n.relPath;
    store.reorder(downRel, "", 3);
    CHECK_EQ(joined(names("")), std::string("Bravo|Charlie|Alpha"), "drag to the end");

    std::string fRel = store.createFolder("", "Zed");
    CHECK_EQ(joined(names("")), std::string("Bravo|Charlie|Alpha|zed"), "new folder appends at the end");
    fRel = store.reorder(fRel, "", 1);   // reorder renames the folder -> keep the new relPath
    CHECK_EQ(joined(names("")), std::string("Bravo|zed|Charlie|Alpha"), "folder can sit between requests");

    std::string alphaRel;
    for (const auto& n : store.scanLevel("")) if (n.name == "Alpha") alphaRel = n.relPath;
    store.rename(alphaRel, "Alpha Renamed");
    CHECK_EQ(joined(names("")), std::string("Bravo|zed|Charlie|Alpha renamed"), "rename keeps the slot");
    for (const auto& n : store.scanLevel("")) if (n.name == "Alpha renamed") alphaRel = n.relPath;
    std::string savedRel = store.saveRequest(alphaRel, store.loadRequest(alphaRel));
    CHECK_EQ(joined(names("")), std::string("Bravo|zed|Charlie|Alpha renamed"), "save keeps the slot");
    (void)savedRel;

    std::string charlieRel;
    for (const auto& n : store.scanLevel("")) if (n.name == "Charlie") charlieRel = n.relPath;
    store.reorder(charlieRel, "", 0);
    for (const auto& n : store.scanLevel("")) if (n.name == "Charlie") charlieRel = n.relPath;
    store.duplicate(charlieRel);
    CHECK_EQ(joined(names("")), std::string("Charlie|Charlie copy|Bravo|zed|Alpha renamed"),
             "duplicate sits under the original");
    // Cross-level drop uses the plain index (nothing to exclude) — no off-by-one there either.
    std::string intoFolder;
    for (const auto& n : store.scanLevel("")) if (n.name == "Bravo") intoFolder = n.relPath;
    store.reorder(intoFolder, fRel, 0);
    CHECK_EQ(joined(names(fRel)), std::string("Bravo"), "reorder into another level");
    CHECK_EQ(joined(names("")), std::string("Charlie|Charlie copy|zed|Alpha renamed"),
             "source level closes the gap");

    // move() (drop ONTO a folder, no slot) puts the entry at that folder's end, with a fresh key.
    std::string copyRel;
    for (const auto& n : store.scanLevel("")) if (n.name == "Charlie copy") copyRel = n.relPath;
    std::string inFolder = store.move(copyRel, fRel);
    CHECK(inFolder.rfind(fRel + "/", 0) == 0, "move into folder");
    CHECK(!splitOrderPrefix(fs::path(inFolder).filename().string()).order.empty(),
          "moved entry gets a key in its new level");

    // A file dropped in from outside the app carries no order key: it sorts first by name and must not break anything (no migration path exists).
    {
        std::ofstream f((fs::path(root) / "zz9foreignid0_http_get_foreign.json").string());
        f << "{\"id\":\"x\",\"name\":\"x\",\"type\":\"http\",\"http\":{\"method\":\"GET\",\"url\":\"\"}}";
    }
    CHECK_EQ(joined(names("")).rfind("Foreign|", 0), size_t(0), "unkeyed foreign file sorts first");
    std::string alphaAgain;
    for (const auto& n : store.scanLevel("")) if (n.name == "Alpha renamed") alphaAgain = n.relPath;
    bool threw = false;
    try { (void)store.reorder(alphaAgain, "", 0); } catch (...) { threw = true; }
    CHECK(!threw, "reorder still works next to an unkeyed entry");
    for (const auto& n : store.scanLevel("")) {
        if (n.isFolder) continue;
        bool loadOk = true;
        try { (void)store.loadRequest(n.relPath); } catch (...) { loadOk = false; }
        CHECK(loadOk, "every sibling still loadable after reorder");
    }
}

// A level written before fractional indexing carries no order keys, and keyless entries sort FIRST —
// so a freshly keyed entry could only ever land below them: dragging up was a silent no-op and
// dragging down always jumped to the bottom. The first drop has to key the whole level.
static void test_collection_ordering_legacy_level(const std::string& parentRoot) {
    std::printf("[collection_ordering_legacy]\n");
    std::string root = (fs::path(parentRoot) / "legacy-ordering").string();
    fs::create_directories(root);
    CollectionStore store(root);

    auto joined = [&](const std::string& folderRel) {
        std::string s;
        for (const auto& n : store.scanLevel(folderRel)) { if (!s.empty()) s += "|"; s += n.name; }
        return s;
    };
    auto files = [&] {
        std::vector<std::string> out;
        for (const auto& e : fs::directory_iterator(root)) out.push_back(e.path().filename().string());
        std::sort(out.begin(), out.end());
        return out;
    };
    auto relOf = [&](const std::string& name) {
        for (const auto& n : store.scanLevel("")) if (n.name == name) return n.relPath;
        return std::string();
    };
    auto keyless = [&] {
        int n = 0;
        for (const auto& e : store.scanLevel(""))
            if (splitOrderPrefix(fs::path(e.relPath).filename().string()).order.empty()) ++n;
        return n;
    };
    auto renameCount = [](const std::vector<std::string>& before, const std::vector<std::string>& after) {
        int n = 0;
        for (const auto& f : after)
            if (std::find(before.begin(), before.end(), f) == before.end()) ++n;
        return n;
    };

    const char* slugs[] = {"alpha", "bravo", "charlie", "delta", "echo"};
    for (int i = 0; i < 5; ++i) {
        std::string name = "legacyid000" + std::string(1, char('a' + i)) + "_http_get_" + slugs[i] + ".json";
        std::ofstream f((fs::path(root) / name).string());
        f << "{\"id\":\"legacyid000" << char('a' + i)
          << "\",\"name\":\"" << slugs[i] << "\",\"type\":\"http\",\"http\":{\"method\":\"GET\",\"url\":\"\"}}";
    }
    fs::create_directories(fs::path(root) / "legacy-folder");
    CHECK_EQ(joined(""), std::string("Alpha|Bravo|Charlie|Delta|Echo|legacy-folder"),
             "legacy level sorts by display name");
    CHECK_EQ(keyless(), 6, "legacy level starts with no order keys");

    std::vector<std::string> before = files();
    store.reorder(relOf("Echo"), "", 0);   // drag UP — used to be a silent no-op
    CHECK_EQ(joined(""), std::string("Echo|Alpha|Bravo|Charlie|Delta|legacy-folder"), "drag to the top");
    CHECK_EQ(keyless(), 0, "the first drop keys the whole level");
    CHECK_EQ(renameCount(before, files()), 6, "backfill renames every entry of that level, once");

    before = files();
    store.reorder(relOf("Alpha"), "", 3);
    CHECK_EQ(joined(""), std::string("Echo|Bravo|Alpha|Charlie|Delta|legacy-folder"), "drag down into the middle");
    CHECK_EQ(renameCount(before, files()), 1, "a keyed level is back to one rename per drop");

    store.reorder(relOf("legacy-folder"), "", 0);
    CHECK_EQ(joined(""), std::string("legacy-folder|Echo|Bravo|Alpha|Charlie|Delta"),
             "folders share the same key sequence");

    for (const auto& n : store.scanLevel("")) {
        if (n.isFolder) continue;
        bool loadOk = true;
        try { (void)store.loadRequest(n.relPath); } catch (...) { loadOk = false; }
        CHECK(loadOk, "backfill only touches the key prefix");
    }
}

int run_collection_ordering_tests() {
    std::string root = testfs::makeTempRoot("collection_ordering");

    test_collection_ordering(root);
    test_collection_ordering_legacy_level(root);

    fs::remove_all(root);
    std::printf("  collection_ordering: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail;
}
