#include <filesystem>
#include <stdexcept>
#include <system_error>

#include <nlohmann/json.hpp>

#include "core/infra/persistence/stores.hpp"
#include "infra/platform/fs_util.hpp"
#include "infra/serialization/json_codec.hpp"

namespace fs = std::filesystem;

namespace core {

namespace {

enum class FileState { Missing, Readable, Unreadable };

// Readable = a JSON object, and only then is `out` written; anything else on disk would load as silent defaults.
FileState readConfig(const std::string& path, const AppConfig& defaults, AppConfig& out) {
    std::string txt;
    if (!fsutil::readFile(path, txt)) {
        std::error_code ec;
        return fs::status(path, ec).type() == fs::file_type::not_found ? FileState::Missing : FileState::Unreadable;
    }
    try {
        const auto j = codec::parseGuarded(txt);
        if (!j.is_object()) return FileState::Unreadable;
        out = codec::appConfigFromJson(j, defaults);
        return FileState::Readable;
    } catch (...) {
        return FileState::Unreadable;
    }
}

// The unreadable bytes may still hold the passphrase; a copy set aside earlier is never overwritten by a later one.
void setAsideUnreadable(const std::string& path, const std::string& copy) {
    std::error_code ec;
    if (fs::is_empty(path, ec)) return;
    fs::create_hard_link(path, copy, ec);   // unlike rename, fails when the copy is already there
    if (ec == std::errc::file_exists) return;
    if (ec) fs::rename(path, copy, ec);     // filesystem without hard links
    if (ec) throw std::runtime_error("cannot set aside unreadable config: " + ec.message());
    fs::permissions(copy, fs::perms::owner_read | fs::perms::owner_write, ec);
}

} // namespace

AppConfigStore::AppConfigStore()
    : path_(fsutil::join(fsutil::appSupportDir("deed"), "config.json")) {}

AppConfigStore::AppConfigStore(std::string path) : path_(std::move(path)) {}

AppConfig AppConfigStore::load() const {
    AppConfig c = defaults_;   // no file yet or unreadable -> defaults (.env)
    readConfig(path_, defaults_, c);
    return c;
}

bool AppConfigStore::unreadable() const {
    AppConfig ignored;
    return readConfig(path_, defaults_, ignored) == FileState::Unreadable;
}

void AppConfigStore::save(const AppConfig& c) const {
    const std::string text = codec::toJson(c).dump(2);
    if (unreadable()) setAsideUnreadable(path_, unreadableCopyPath());
    fsutil::writeFilePrivate(path_, text);
}

} // namespace core
