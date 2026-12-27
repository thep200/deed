#include "infra/cache/disk_cache_driver.hpp"

#include <algorithm>
#include <filesystem>
#include <vector>

#include <nlohmann/json.hpp>

#include "infra/cache/cache_codec.hpp"
#include "infra/platform/fs_util.hpp"

namespace fs = std::filesystem;

namespace core {

namespace {
const char* kIndexFile = "_index.json";
constexpr char kRecordExt[] = ".json";
constexpr std::size_t kRecordExtLen = sizeof(kRecordExt) - 1;
constexpr std::size_t kMaxIdLen = 128;

// A record file is "<id>.json" with id in [A-Za-z0-9_-]; a leading '_' is kept for the driver's own files.
bool isRecordId(const std::string& id) {
    if (id.empty() || id.size() > kMaxIdLen || id[0] == '_') return false;
    for (const char c : id) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!plain) return false;
    }
    return true;
}

// Empty unless the name is exactly a record file name.
std::string recordIdOf(const std::string& filename) {
    if (filename.size() <= kRecordExtLen) return {};
    const std::size_t stem = filename.size() - kRecordExtLen;
    if (filename.compare(stem, kRecordExtLen, kRecordExt) != 0) return {};
    std::string id = filename.substr(0, stem);
    return isRecordId(id) ? id : std::string();
}
} // namespace

std::string DiskCacheDriver::fileFor(const std::string& id) const {
    // Only ever called with an isRecordId() id, so the filename IS the id — no sanitizing.
    return (fs::path(dir_) / (id + kRecordExt)).string();
}

DiskCacheDriver::DiskCacheDriver(std::string dir, std::uint64_t capBytes)
    : dir_(std::move(dir)), cap_(capBytes) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    loadIndex();
    reconcile();
    // A cap lowered since the last run applies now, not at the next put.
    const std::size_t before = index_.size();
    evictToFit();
    if (index_.size() != before) persistIndex();
}

DiskCacheDriver::~DiskCacheDriver() {
    std::lock_guard<std::mutex> lk(mu_);
    if (dirty_) persistIndex();     // flush latest atime (get only updates RAM)
}

void DiskCacheDriver::loadIndex() {
    std::string txt;
    if (!fsutil::readFile((fs::path(dir_) / kIndexFile).string(), txt)) return;
    try {
        auto j = nlohmann::json::parse(txt);
        tick_ = j.value("tick", (std::int64_t)0);
        used_ = 0;
        // Bind to a named variable: .items() on a temporary -> dangling iterator (nlohmann pitfall).
        nlohmann::json entries = j.value("entries", nlohmann::json::object());
        for (auto& [id, e] : entries.items()) {
            if (!isRecordId(id)) continue;
            IndexEntry ie;
            ie.bytes = e.value("bytes", (std::uint64_t)0);
            ie.receivedAt = e.value("receivedAt", (std::int64_t)0);
            ie.atime = e.value("atime", (std::int64_t)0);
            // Trust the index for sizes (no startup stat storm); reconcile() then matches it against one readdir.
            used_ += ie.bytes;
            index_[id] = ie;
        }
        // Rebuild the LRU list by atime (newest at front) -> O(1) eviction later.
        std::vector<std::pair<std::int64_t, std::string>> byAtime;
        byAtime.reserve(index_.size());
        for (const auto& [id, e] : index_) byAtime.emplace_back(e.atime, id);
        std::sort(byAtime.begin(), byAtime.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        for (const auto& [atime, id] : byAtime) {
            lru_.push_back(id);
            index_[id].lru = std::prev(lru_.end());
        }
    } catch (...) { index_.clear(); lru_.clear(); used_ = 0; tick_ = 0; }
}

void DiskCacheDriver::persistIndex() const {
    nlohmann::json entries = nlohmann::json::object();
    for (const auto& [id, e] : index_)
        entries[id] = {{"bytes", e.bytes}, {"receivedAt", e.receivedAt}, {"atime", e.atime}};
    nlohmann::json j{{"tick", tick_}, {"entries", entries}};
    try { fsutil::writeFileAtomic((fs::path(dir_) / kIndexFile).string(), j.dump()); dirty_ = false; }
    catch (...) { dirty_ = true; }   // index is a derived cache; write error -> stay quiet, flush() retries
}

bool DiskCacheDriver::listRecordIds(std::vector<std::string>& out) const {
    std::error_code ec;
    fs::path self(dir_);
    if (!self.has_filename()) self = self.parent_path();   // a trailing separator would make lstat resolve a link
    // A symlinked cache directory is somebody else's folder: its files are never enumerated for deletion.
    if (!fs::is_directory(fs::symlink_status(self, ec))) return false;
    fs::directory_iterator it(dir_, ec);
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code typeEc;
        if (it->is_symlink(typeEc) || !it->is_regular_file(typeEc)) continue;
        std::string id = recordIdOf(it->path().filename().string());
        if (!id.empty()) out.push_back(std::move(id));
    }
    return !ec;
}

void DiskCacheDriver::removeFile(const std::string& id) const {
    std::error_code ec;
    const fs::path file = fileFor(id);
    // lstat first: a directory or a symlink squatting on the name is not ours to delete.
    if (fs::is_regular_file(fs::symlink_status(file, ec))) fs::remove(file, ec);
}

void DiskCacheDriver::forget(std::map<std::string, IndexEntry>::iterator it) {
    used_ -= it->second.bytes;
    lru_.erase(it->second.lru);
    index_.erase(it);
}

void DiskCacheDriver::reconcile() {
    std::vector<std::string> onDisk;
    if (!listRecordIds(onDisk)) return;   // unlistable directory -> keep trusting the index
    std::sort(onDisk.begin(), onDisk.end());
    for (const auto& id : onDisk)
        if (index_.find(id) == index_.end()) removeFile(id);
    bool dropped = false;
    for (auto it = index_.begin(); it != index_.end();) {
        auto cur = it++;
        if (std::binary_search(onDisk.begin(), onDisk.end(), cur->first)) continue;
        forget(cur);
        dropped = true;
    }
    if (dropped) persistIndex();
}

// Called on shutdown (dtors may not run on app terminate) so LRU order survives restart.
void DiskCacheDriver::flush() {
    std::lock_guard<std::mutex> lk(mu_);
    if (dirty_) persistIndex();
}

void DiskCacheDriver::touch(IndexEntry& e, const std::string& id) {
    lru_.erase(e.lru);
    lru_.push_front(id);
    e.lru = lru_.begin();
}

void DiskCacheDriver::evictToFit() {
    while (used_ > cap_ && !lru_.empty()) {
        const std::string victim = lru_.back();     // back = least recently accessed
        auto it = index_.find(victim);
        removeFile(victim);
        if (it != index_.end()) { used_ -= it->second.bytes; index_.erase(it); }
        lru_.pop_back();
    }
}

std::optional<ResponseRecord> DiskCacheDriver::get(const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;
    std::optional<ResponseRecord> rec;
    std::string txt;
    if (fsutil::readFile(fileFor(id), txt)) {
        try { rec = cachecodec::fromJson(txt); }
        catch (...) {}
    }
    if (!rec) {                                       // gone or unparseable -> stop charging it, leave no file
        removeFile(id);
        forget(it);
        persistIndex();                               // structural change -> persist now
        return std::nullopt;
    }
    it->second.atime = ++tick_;                       // last-access -> LRU (RAM only)
    touch(it->second, id);
    dirty_ = true;                                    // no index write on every read; flush later
    return rec;
}

bool DiskCacheDriver::put(const std::string& id, const ResponseRecord& r, std::uint64_t bytes) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!isRecordId(id)) return false;
    bool stored = bytes <= cap_;                      // body > cap -> skip cache
    if (stored) {
        try { fsutil::writeFileAtomic(fileFor(id), cachecodec::toJson(r)); }
        catch (...) { stored = false; }
    }
    if (!stored) {                                    // rejected -> the older record must not stay readable
        removeFile(id);
        auto old = index_.find(id);
        if (old != index_.end()) {
            forget(old);
            persistIndex();
        }
        return false;
    }
    auto it = index_.find(id);
    if (it != index_.end()) forget(it);
    lru_.push_front(id);
    IndexEntry ie;
    ie.bytes = bytes;
    ie.receivedAt = r.receivedAt;
    ie.atime = ++tick_;
    ie.lru = lru_.begin();
    used_ += bytes;
    index_[id] = ie;
    evictToFit();
    persistIndex();                                   // structural change -> persist now (a new entry must not stay unflushed)
    return true;
}

void DiskCacheDriver::remove(const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!isRecordId(id)) return;
    auto it = index_.find(id);
    removeFile(id);
    if (it != index_.end()) {
        forget(it);
        persistIndex();              // structural change -> persist now
    }
}

void DiskCacheDriver::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> ids;
    listRecordIds(ids);              // also the record files no index entry knows
    for (const auto& [id, e] : index_) ids.push_back(id);
    for (const auto& id : ids) removeFile(id);
    index_.clear();
    lru_.clear();
    used_ = 0;
    persistIndex();                  // write the empty index now; don't rely on a dtor that may not run
}

void DiskCacheDriver::setCapBytes(std::uint64_t cap) {
    std::lock_guard<std::mutex> lk(mu_);
    cap_ = cap;
    evictToFit();
    persistIndex();                  // keep on-disk index in sync with the eviction
}

std::uint64_t DiskCacheDriver::usedBytes() const {
    std::lock_guard<std::mutex> lk(mu_);
    return used_;
}

} // namespace core
