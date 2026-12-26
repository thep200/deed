#include "infra/cache/cache_codec.hpp"

#include <cstdint>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "infra/serialization/json_codec.hpp"

namespace core::cachecodec {

namespace {
using json = nlohmann::json;
namespace d = core::domain;

using core::codec::getBool;
using core::codec::getInt;
using core::codec::getStr;

const char kB64[] = "b64";
const char kB64Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Well-formed UTF-8 per RFC 3629: exactly the strings a strict dump() writes without throwing.
bool isUtf8(const std::string& s) {
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const unsigned char* const end = p + s.size();
    while (p < end) {
        const unsigned char c = *p;
        if (c < 0x80) { ++p; continue; }
        int tail = 0;
        unsigned char lo = 0x80, hi = 0xBF;   // bounds of the second byte: no overlongs, surrogates or > U+10FFFF
        if (c >= 0xC2 && c <= 0xDF) tail = 1;
        else if (c >= 0xE0 && c <= 0xEF) { tail = 2; if (c == 0xE0) lo = 0xA0; else if (c == 0xED) hi = 0x9F; }
        else if (c >= 0xF0 && c <= 0xF4) { tail = 3; if (c == 0xF0) lo = 0x90; else if (c == 0xF4) hi = 0x8F; }
        else return false;
        if (end - p <= tail || p[1] < lo || p[1] > hi) return false;
        for (int i = 2; i <= tail; ++i)
            if ((p[i] & 0xC0) != 0x80) return false;
        p += tail + 1;
    }
    return true;
}

std::string base64Encode(const std::string& in) {
    const auto byteAt = [&in](std::size_t k) { return static_cast<std::uint32_t>(static_cast<unsigned char>(in[k])); };
    std::string out((in.size() + 2) / 3 * 4, '=');
    std::size_t o = 0;
    for (std::size_t i = 0; i < in.size(); i += 3, o += 4) {
        const std::size_t n = in.size() - i < 3 ? in.size() - i : 3;
        std::uint32_t v = byteAt(i) << 16;
        if (n > 1) v |= byteAt(i + 1) << 8;
        if (n > 2) v |= byteAt(i + 2);
        out[o] = kB64Alphabet[(v >> 18) & 63];
        out[o + 1] = kB64Alphabet[(v >> 12) & 63];
        if (n > 1) out[o + 2] = kB64Alphabet[(v >> 6) & 63];
        if (n > 2) out[o + 3] = kB64Alphabet[v & 63];
    }
    return out;
}

int base64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// Strict (padded, no whitespace): a damaged value throws so the whole record counts as corrupt.
std::string base64Decode(const std::string& in) {
    if (in.size() % 4 != 0) throw std::runtime_error("cache record: bad base64 length");
    std::string out;
    out.reserve(in.size() / 4 * 3);
    for (std::size_t i = 0; i < in.size(); i += 4) {
        int pad = 0;
        if (i + 4 == in.size()) pad = in[i + 3] != '=' ? 0 : in[i + 2] != '=' ? 1 : 2;
        std::uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            const int digit = k < 4 - pad ? base64Value(in[i + k]) : 0;
            if (digit < 0) throw std::runtime_error("cache record: bad base64 character");
            v = (v << 6) | static_cast<std::uint32_t>(digit);
        }
        out += static_cast<char>((v >> 16) & 0xFF);
        if (pad < 2) out += static_cast<char>((v >> 8) & 0xFF);
        if (pad < 1) out += static_cast<char>(v & 0xFF);
    }
    return out;
}

// UTF-8 text stays a plain JSON string (the format older files use); any other bytes become {"b64": "..."}.
json textToJson(const std::string& s) {
    if (isUtf8(s)) return s;
    json marked = json::object();
    marked[kB64] = base64Encode(s);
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
