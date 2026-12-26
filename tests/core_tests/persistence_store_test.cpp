#include <cstdio>
#include <filesystem>
#include <map>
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

namespace { // internal linkage: engine_import_test.cpp carries its own ts subset
namespace ts {
namespace d = core::domain;
const d::HttpRequest& http(const d::RequestModel& m) { return std::get<d::HttpRequest>(m.payload()); }
std::string bodyMode(const d::Body& b) {
    std::string mode = "none";
    b.match([&](auto&& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, d::BodyRaw>)
            mode = x.subtype == d::RawSubtype::Json ? "json" : x.subtype == d::RawSubtype::Xml ? "xml" : "text";
        else if constexpr (std::is_same_v<T, d::BodyFormUrlEncoded>) mode = "form-urlencoded";
        else if constexpr (std::is_same_v<T, d::BodyMultipart>) mode = "multipart";
        else if constexpr (std::is_same_v<T, d::BodyBinary>) mode = "binary";
    });
    return mode;
}
std::string rawText(const d::Body& b) {
    std::string t;
    b.match([&](auto&& x) { using T = std::decay_t<decltype(x)>; if constexpr (std::is_same_v<T, d::BodyRaw>) t = x.text; });
    return t;
}
// Rebuild the HTTP payload with a new method/url/body (keeps id/name/seq/config + pathVars/params/headers/auth).
d::RequestModel withHttp(const d::RequestModel& m, d::HttpMethod method, const std::string& url, d::Body body) {
    const auto& h = http(m);
    d::HttpRequest::Parts p{method, d::Url::create(url).take(), h.pathVariables(), h.params(), h.headers(),
                            std::move(body), h.auth()};
    return d::RequestModel::create(m.id(), m.name(), m.seq(), m.config(), d::HttpRequest::create(std::move(p)).take())
        .take();
}
} // namespace ts

// Request leaves under a folder, depth-first in display order.
void collectLeaves(const CollectionStore& store, const std::string& folderRel, std::vector<TreeNode>& out) {
    for (auto& c : store.scanLevel(folderRel)) {
        if (c.isFolder) collectLeaves(store, c.relPath, out);
        else out.push_back(c);
    }
}

// A copied folder keeps names, order and content, but every request in it gets its own id.
void test_folder_duplicate_rekeys(const CollectionStore& store, const std::string& folder) {
    std::string sub = store.createFolder(folder, "Sub");
    std::string deep = store.createRequest(sub, RequestType::Http, "Deep");
    auto deepModel = ts::withHttp(store.loadRequest(deep), core::domain::HttpMethod::Put, "{{baseUrl}}/deep",
                                  core::domain::Body::raw(core::domain::RawSubtype::Json, "{\"deep\":true}"));
    deep = store.saveRequest(deep, deepModel, {{"text", "draft kept"}});

    std::vector<TreeNode> before, source, copy;
    collectLeaves(store, folder, before);
    std::string copyRel = store.duplicate(folder);
    collectLeaves(store, folder, source);
    collectLeaves(store, copyRel, copy);
    CHECK_EQ(source.size(), before.size(), "folder duplicate leaves the source untouched");
    CHECK_EQ(copy.size(), source.size(), "folder duplicate copies every request");
    CHECK(source.size() >= 2, "folder duplicate test covers a nested request");

    bool sameShape = copy.size() == source.size(), freshIds = sameShape, idsMatchFiles = sameShape;
    for (size_t i = 0; sameShape && i < copy.size(); ++i) {
        auto s = store.loadRequest(source[i].relPath);
        auto c = store.loadRequest(copy[i].relPath);
        if (s.name() != c.name() || s.type() != c.type() || !(s.payload() == c.payload())) sameShape = false;
        if (s.id() == c.id()) freshIds = false;
        std::string fileId = core::parseRequestFilename(fs::path(copy[i].relPath).filename().string()).id;
        if (fileId != c.id().get()) idsMatchFiles = false;
        // The index must resolve each id to its own folder, whichever file the directory scan meets first.
        if (store.findRelPathById(s.id().get()) != source[i].relPath) freshIds = false;
        if (store.findRelPathById(c.id().get()) != copy[i].relPath) freshIds = false;
    }
    CHECK(sameShape, "folder duplicate keeps name, type, payload and order");
    CHECK(freshIds, "folder duplicate gives every copied request its own id");
    CHECK(idsMatchFiles, "copied request: filename id == content id");

    std::string deepCopy;
    for (const auto& c : copy) if (c.name == "Deep") deepCopy = c.relPath;
    CHECK_EQ(store.loadBodyDrafts(deepCopy)["text"], std::string("draft kept"), "folder duplicate keeps body drafts");
    store.remove(copyRel);
    store.remove(sub);
}
} // namespace

// Domain Body is single-variant: only the ACTIVE mode persists — inactive mode content is dropped by design.
static void test_body_singlemode_roundtrip(const std::string& root) {
    std::printf("[body_singlemode]\n");
    CollectionStore store(root);
    std::string rel = store.createRequest("", RequestType::Http, "Body Mode");

    auto m = store.loadRequest(rel);
    m = ts::withHttp(m, core::domain::HttpMethod::Get, "",
                     core::domain::Body::raw(core::domain::RawSubtype::Json, "{\"k\":1}"));
    rel = store.saveRequest(rel, m);

    auto r = store.loadRequest(rel);
    CHECK_EQ(ts::bodyMode(ts::http(r).body()), std::string("json"), "active body mode round-trip");
    CHECK_EQ(ts::rawText(ts::http(r).body()), std::string("{\"k\":1}"), "active json kept");

    std::vector<core::domain::FormField> ff{{"f1", "v1", true}, {"f2", "v2", false}};
    auto f = ts::withHttp(store.loadRequest(rel), core::domain::HttpMethod::Get, "",
                          core::domain::Body::formUrlEncoded(ff));
    rel = store.saveRequest(rel, f);
    auto fr = store.loadRequest(rel);
    CHECK_EQ(ts::bodyMode(ts::http(fr).body()), std::string("form-urlencoded"), "active form mode round-trip");

    // Body drafts: active=json persists in the domain Body; the non-active form draft rides in "_uiBodyDrafts" so a mode switch after reload isn't empty.
    auto jm = ts::withHttp(store.loadRequest(rel), core::domain::HttpMethod::Get, "",
                           core::domain::Body::raw(core::domain::RawSubtype::Json, "{\"a\":1}"));
    std::map<std::string, std::string> drafts{{"json", "{\"a\":1}"},
                                              {"form-urlencoded", "[{\"key\":\"x\",\"value\":\"y\",\"enabled\":1}]"}};
    rel = store.saveRequest(rel, jm, drafts);
    auto back = store.loadBodyDrafts(rel);
    CHECK_EQ(back["form-urlencoded"], std::string("[{\"key\":\"x\",\"value\":\"y\",\"enabled\":1}]"),
             "non-active form draft persisted");
    CHECK_EQ(back["json"], std::string("{\"a\":1}"), "active json draft persisted");
    CHECK_EQ(ts::bodyMode(ts::http(store.loadRequest(rel)).body()), std::string("json"),
             "domain Body still single-mode (json active) — drafts don't affect the sent body");
    // 2-arg save (non-editor caller, e.g. rename/autosave w/o drafts) PRESERVES existing drafts.
    rel = store.saveRequest(rel, store.loadRequest(rel));
    CHECK_EQ(store.loadBodyDrafts(rel)["form-urlencoded"],
             std::string("[{\"key\":\"x\",\"value\":\"y\",\"enabled\":1}]"), "drafts preserved by 2-arg save");
}

static void test_collection_store(const std::string& root) {
    std::printf("[collection_store]\n");
    CollectionStore store(root);

    std::string rel = store.createRequest("", RequestType::Http, "Get Users");
    CHECK(!rel.empty(), "create request returns relPath");
    CHECK(fs::exists(fs::path(root) / rel), "request file exists");

    auto m = store.loadRequest(rel);
    CHECK_EQ(m.name(), std::string("Get Users"), "name preserved");
    CHECK(m.type() == core::domain::RequestType::Http, "type = http");
    CHECK(!m.id().get().empty(), "has id");
    // unique ids + findRelPathById (regression: duplicate ids once deleted the wrong file).
    std::string r2 = store.createRequest("", RequestType::Http, "Another");
    auto ma = store.loadRequest(r2);
    CHECK(!ma.id().get().empty() && ma.id() != m.id(), "2 requests have different ids");
    CHECK_EQ(store.findRelPathById(m.id().get()), rel, "findRelPathById returns correct path");
    CHECK(store.findRelPathById("req_nope").empty(), "missing id -> empty");
    {
        // A second store on the same root stands in for a file added outside the app (git pull, Finder).
        CollectionStore outside(root);
        std::string extRel = outside.createRequest("", RequestType::Http, "External");
        std::string extId = outside.loadRequest(extRel).id().get();
        CHECK_EQ(store.findRelPathById(extId), extRel, "findRelPathById sees a file added after the index was built");
        outside.remove(extRel);
        CHECK(store.findRelPathById(extId).empty(), "findRelPathById drops a file removed outside the app");
    }
    store.remove(r2);

    CHECK(ts::http(m).headers().size() >= 5, "new HTTP request has default headers");
    bool hasContentType = false;
    for (const auto& h : ts::http(m).headers().items()) if (h.name() == "Content-Type") hasContentType = true;
    CHECK(hasContentType, "has default Content-Type");
    bool uaOk = false, ctEnabled = false;
    for (const auto& h : ts::http(m).headers().items()) {
        if (h.name() == "User-Agent") uaOk = (h.value() == "deed" && h.enabled());
        if (h.name() == "Content-Type") ctEnabled = h.enabled();
    }
    CHECK(uaOk, "User-Agent=deed enabled on new request");
    CHECK(!ctEnabled, "other hint headers remain disabled");

    m = ts::withHttp(m, core::domain::HttpMethod::Post, "{{baseUrl}}/users",
                     core::domain::Body::raw(core::domain::RawSubtype::Json, "{\"a\":1}"));
    std::string relAfterSave = store.saveRequest(rel, m);
    CHECK(!fs::exists(fs::path(root) / rel), "change method -> old filename gone");
    CHECK(fs::exists(fs::path(root) / relAfterSave), "new filename exists after save");
    {
        std::string fn = fs::path(relAfterSave).filename().string();
        CHECK(fn.find("_http_post_") != std::string::npos, "filename reflects new method (http_post)");
        core::ParsedRequestName pr = core::parseRequestFilename(fn);
        CHECK(pr.ok && core::isValidFileId(pr.id), "new filename has valid id at front");
    }
    rel = relAfterSave;
    auto m2 = store.loadRequest(rel);
    CHECK_EQ(core::domain::toString(ts::http(m2).method()), std::string("POST"), "method round-trip");
    CHECK_EQ(ts::http(m2).url().raw(), std::string("{{baseUrl}}/users"), "url round-trip");
    CHECK_EQ(ts::rawText(ts::http(m2).body()), std::string("{\"a\":1}"), "body json round-trip");

    std::string folder = store.createFolder("", "Folder A");
    CHECK(fs::is_directory(fs::path(root) / folder), "folder created");
    std::string nested = store.createRequest(folder, RequestType::Grpc, "Get User");
    auto gm = store.loadRequest(nested);
    CHECK(gm.type() == core::domain::RequestType::Grpc, "nested = grpc");

    TreeNode tree = store.scanTree();
    CHECK(tree.isFolder, "root is a folder");
    bool foundFolder = false;
    for (const auto& c : tree.children) if (c.isFolder && c.name == "folder-a") foundFolder = true;
    CHECK(foundFolder, "tree has child folder");

    std::vector<TreeNode> rootLevel = store.scanLevel("");
    bool folderLazy = false, reqLabelOk = false;
    for (const auto& c : rootLevel) {
        if (c.isFolder && c.name == "folder-a") {
            folderLazy = c.children.empty();
        } else if (!c.isFolder) {
            if (c.name == "Get users") { reqLabelOk = (c.methodOrType == "POST"); }
        }
    }
    CHECK(folderLazy, "scanLevel: child folder not loaded (lazy)");
    CHECK(reqLabelOk, "scanLevel: leaf name = de-slug, badge = method from filename");

    std::vector<TreeNode> inFolder = store.scanLevel(folder);
    bool grpcLeafOk = false;
    for (const auto& c : inFolder)
        if (!c.isFolder && c.requestType == RequestType::Grpc && c.name == "Get user") grpcLeafOk = true;
    CHECK(grpcLeafOk, "scanLevel folder: grpc leaf name = 'Get user' (no grpc_ prefix)");

    std::string toMove = store.createRequest("", RequestType::Http, "Movable");
    std::string moved = store.move(toMove, folder);
    CHECK(!fs::exists(fs::path(root) / toMove), "old file gone after move");
    CHECK(fs::exists(fs::path(root) / moved), "new file exists in folder");
    // relPath keeps the on-disk folder name, which now carries an order prefix ("<key>+folder-a").
    CHECK(moved.rfind(folder + "/", 0) == 0, "move places file into target folder");

    test_folder_duplicate_rekeys(store, folder);

    std::string dup = store.duplicate(rel);
    CHECK(fs::exists(fs::path(root) / dup), "duplicate creates file");
    std::string renamed = store.rename(dup, "Renamed Req");
    CHECK(fs::exists(fs::path(root) / renamed), "rename creates new file");
    store.remove(renamed);
    CHECK(!fs::exists(fs::path(root) / renamed), "remove deletes file");

    store.ensureGitignore();
    std::string gi;
    fs::path gip = fs::path(root) / ".gitignore";
    CHECK(fs::exists(gip), ".gitignore created");
}

int run_persistence_store_tests() {
    std::string root = testfs::makeTempRoot("persistence_store");

    test_collection_store(root);
    test_body_singlemode_roundtrip(root);

    fs::remove_all(root);
    std::printf("  persistence_store: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail;
}
