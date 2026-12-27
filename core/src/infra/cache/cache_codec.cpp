#include "infra/cache/cache_codec.hpp"

#include <cstdint>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

#include "infra/serialization/base64.hpp"
#include "infra/serialization/json_codec.hpp"

namespace core::cachecodec {

namespace {
using json = nlohmann::json;
namespace d = core::domain;

using core::codec::getBool;
using core::codec::getInt;
using core::codec::getStr;

const char kB64[] = "b64";

// Continuation bytes after lead byte c (>= 0x80); 0 for a byte that cannot start a sequence.
int utf8TailCount(unsigned char c) {
    if (c >= 0xC2 && c <= 0xDF) return 1;
    if (c >= 0xE0 && c <= 0xEF) return 2;
    if (c >= 0xF0 && c <= 0xF4) return 3;
    return 0;
}

// Second-byte range for lead c: rules out overlongs, surrogates and > U+10FFFF.
bool utf8SecondByteOk(unsigned char c, unsigned char second) {
    const unsigned char lo = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80;
    const unsigned char hi = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
    return second >= lo && second <= hi;
}

// Well-formed UTF-8 per RFC 3629: exactly the strings a strict dump() writes without throwing.
bool isUtf8(const std::string& s) {
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const unsigned char* const end = p + s.size();
    while (p < end) {
        const unsigned char c = *p;
        if (c < 0x80) { ++p; continue; }
        const int tail = utf8TailCount(c);
        if (tail == 0 || end - p <= tail || !utf8SecondByteOk(c, p[1])) return false;
        for (int i = 2; i <= tail; ++i)
            if ((p[i] & 0xC0) != 0x80) return false;
        p += tail + 1;
    }
    return true;
}

// Strict (padded, no whitespace): a damaged value throws so the whole record counts as corrupt.
std::string base64Decode(const std::string& in) {
    if (in.size() % 4 != 0) throw std::runtime_error("cache record: bad base64 length");
    auto out = core::base64::decode(in);
    if (!out) throw std::runtime_error("cache record: bad base64 character");
    return std::move(*out);
}

// UTF-8 text stays a plain JSON string (the format older files use); any other bytes become {"b64": "..."}.
json textToJson(const std::string& s) {
    if (isUtf8(s)) return s;
    json marked = json::object();
    marked[kB64] = core::base64::encode(s);
    return marked;
}
std::string textFrom(const json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_object()) return getStr(j, key);
    auto b64 = it->find(kB64);
    if (b64 == it->end() || !b64->is_string()) throw std::runtime_error("cache record: text field without b64");
    return base64Decode(b64->get_ref<const std::string&>());
}

json headersToJson(const std::vector<d::ResponseHeader>& v) {
    json a = json::array();
    for (const auto& h : v) a.push_back({{"key", textToJson(h.name)}, {"value", textToJson(h.value)}});
    return a;
}
std::vector<d::ResponseHeader> headersFrom(const json& j) {
    std::vector<d::ResponseHeader> out;
    if (!j.is_array()) return out;
    for (const auto& e : j)
        if (e.is_object()) out.push_back({textFrom(e, "key"), textFrom(e, "value")});
    return out;
}
json cookiesToJson(const std::vector<d::Cookie>& v) {
    json a = json::array();
    for (const auto& c : v)
        a.push_back({{"name", textToJson(c.name)}, {"value", textToJson(c.value)}, {"domain", textToJson(c.domain)},
                     {"path", textToJson(c.path)}, {"expires", textToJson(c.expires)}});
    return a;
}
std::vector<d::Cookie> cookiesFrom(const json& j) {
    std::vector<d::Cookie> out;
    if (!j.is_array()) return out;
    for (const auto& e : j)
        if (e.is_object())
            out.push_back({textFrom(e, "name"), textFrom(e, "value"), textFrom(e, "domain"),
                           textFrom(e, "path"), textFrom(e, "expires")});
    return out;
}

json apiResponseToJson(const d::ApiResponse& r) {
    return json{{"statusCode", r.statusCode},
                {"headers", headersToJson(r.headers)},
                {"cookies", cookiesToJson(r.cookies)},
                {"body", textToJson(r.body)},
                {"elapsedMs", static_cast<long long>(r.elapsed.count())}};
}
d::ApiResponse apiResponseFrom(const json& j) {
    d::ApiResponse r;
    if (!j.is_object()) return r;
    r.statusCode = getInt(j, "statusCode", 0);
    if (auto it = j.find("headers"); it != j.end()) r.headers = headersFrom(*it);
    if (auto it = j.find("cookies"); it != j.end()) r.cookies = cookiesFrom(*it);
    r.body = textFrom(j, "body");
    if (auto it = j.find("elapsedMs"); it != j.end() && it->is_number())
        r.elapsed = std::chrono::milliseconds(it->get<long long>());
    return r;
}

d::ErrorKind errorKindFrom(int v) {
    // domain ErrorKind: Network..Internal (0..7). Clamp unknown to Internal.
    if (v < 0 || v > static_cast<int>(d::ErrorKind::Internal)) return d::ErrorKind::Internal;
    return static_cast<d::ErrorKind>(v);
}

} // namespace

std::string toJson(const ResponseRecord& rec) {
    json j{{"isError", rec.isError},
           {"errorKind", static_cast<int>(rec.errorKind)},
           {"errorMessage", textToJson(rec.errorMessage)},
           {"response", apiResponseToJson(rec.response)},
           {"receivedAt", static_cast<long long>(rec.receivedAt)},
           {"requestRevision", textToJson(rec.requestRevision)},
           {"bytes", static_cast<long long>(rec.bytes)}};
    return j.dump();
}

ResponseRecord fromJson(const std::string& text) {
    json j = core::codec::parseGuarded(text); // depth-guarded — cache files are on-disk/tamperable
    if (!j.is_object()) throw std::runtime_error("cache record: root is not an object");
    ResponseRecord rec;
    rec.isError = getBool(j, "isError", false);
    rec.errorKind = errorKindFrom(getInt(j, "errorKind", static_cast<int>(core::domain::ErrorKind::Internal)));
    rec.errorMessage = textFrom(j, "errorMessage");
    if (auto it = j.find("response"); it != j.end()) rec.response = apiResponseFrom(*it);
    if (auto it = j.find("receivedAt"); it != j.end() && it->is_number())
        rec.receivedAt = it->get<std::int64_t>();
    rec.requestRevision = textFrom(j, "requestRevision");
    if (auto it = j.find("bytes"); it != j.end() && it->is_number())
        rec.bytes = it->get<std::uint64_t>();
    return rec;
}

} // namespace core::cachecodec
