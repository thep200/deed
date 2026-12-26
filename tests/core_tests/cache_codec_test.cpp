#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "infra/cache/cache_codec.hpp"

using namespace core;
using json = nlohmann::json;

static int cx_pass = 0, cx_fail = 0;
#define CX_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++cx_pass; }                                                                   \
        else { ++cx_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

// Byte for byte what the codec wrote before it could mark binary text: sorted keys, raw UTF-8, escaped controls.
const std::string kLegacyResponse =
    std::string(R"({"bytes":700,"errorKind":7,"errorMessage":"","isError":false,"receivedAt":1234567890123,)") +
    R"("requestRevision":"rev-9","response":{"body":"{\"text\":\"t)" + "\xC3\xAA" + R"(\"}\n\u0000)" +
    "\x7F \xF0\x9F\x98\x80" +
    R"(","cookies":[{"domain":"example.test","expires":"never","name":"sid","path":"/","value":"abc"}],)" +
    R"("elapsedMs":321,"headers":[{"key":"Content-Type","value":"application/json"},{"key":"X-Dup","value":"1"},)" +
    R"({"key":"X-Dup","value":"2"}],"statusCode":207}})";

const std::string kLegacyError =
    std::string(R"({"bytes":40,"errorKind":1,"errorMessage":"timed out","isError":true,"receivedAt":5,)") +
    R"("requestRevision":"","response":{"body":"","cookies":[],"elapsedMs":0,"headers":[],"statusCode":0}})";

ResponseRecord legacyResponse() {
    ResponseRecord r;
    r.response.statusCode = 207;
    r.response.headers = {{"Content-Type", "application/json"}, {"X-Dup", "1"}, {"X-Dup", "2"}};
    r.response.cookies = {{"sid", "abc", "example.test", "/", "never"}};
    r.response.body = std::string("{\"text\":\"t\xC3\xAA\"}\n") + std::string(1, '\0') + "\x7F \xF0\x9F\x98\x80";
    r.response.elapsed = std::chrono::milliseconds(321);
    r.receivedAt = 1234567890123;
    r.requestRevision = "rev-9";
    r.bytes = 700;
    return r;
}

ResponseRecord legacyError() {
    ResponseRecord r;
    r.isError = true;
    r.errorKind = domain::ErrorKind::Timeout;
    r.errorMessage = "timed out";
    r.receivedAt = 5;
    r.bytes = 40;
    return r;
}

bool same(const ResponseRecord& a, const ResponseRecord& b) {
    return a.isError == b.isError && a.errorKind == b.errorKind && a.errorMessage == b.errorMessage &&
           a.response == b.response && a.receivedAt == b.receivedAt && a.requestRevision == b.requestRevision &&
           a.bytes == b.bytes;
}

// False when either direction throws or the record comes back different.
bool roundtrips(const ResponseRecord& r) {
    try { return same(cachecodec::fromJson(cachecodec::toJson(r)), r); }
    catch (...) { return false; }
}

bool rejects(const std::string& text) {
    try { cachecodec::fromJson(text); }
    catch (...) { return true; }
    return false;
}

ResponseRecord withBody(const std::string& body) {
    ResponseRecord r;
    r.response.statusCode = 200;
    r.response.body = body;
    return r;
}

void testLegacyFormat() {
    std::printf("[cache_codec legacy format]\n");
    CX_CHECK(cachecodec::toJson(legacyResponse()) == kLegacyResponse, "a UTF-8 response keeps its on-disk bytes");
    CX_CHECK(cachecodec::toJson(legacyError()) == kLegacyError, "an error record keeps its on-disk bytes");
    bool loaded = false;
    try {
        loaded = same(cachecodec::fromJson(kLegacyResponse), legacyResponse()) &&
                 same(cachecodec::fromJson(kLegacyError), legacyError());
    } catch (...) {}
    CX_CHECK(loaded, "records written in the older format still load");
    bool lenient = false;
    try {
        const ResponseRecord sparse = cachecodec::fromJson(R"({"response":{"statusCode":204,"body":5}})");
        lenient = sparse.response.statusCode == 204 && sparse.response.body.empty() && !sparse.isError;
    } catch (...) {}
    CX_CHECK(lenient, "missing and mistyped fields still fall back to their defaults");
}

void testBinaryText() {
    std::printf("[cache_codec binary]\n");
    std::string all;
    for (int b = 0; b < 256; ++b) all.push_back(static_cast<char>(b));
    CX_CHECK(roundtrips(withBody(std::string("a\0b", 3))), "a body holding 0x00 round-trips");
    CX_CHECK(roundtrips(withBody("\xFF")), "a body holding 0xFF round-trips");
    CX_CHECK(roundtrips(withBody("caf\xC3")), "a body ending inside a multi-byte sequence round-trips");
    CX_CHECK(roundtrips(withBody(all)), "a body holding every byte value round-trips");
    bool anyLength = true;
    for (std::size_t n = 0; n <= 7; ++n) anyLength = anyLength && roundtrips(withBody(std::string(n, '\xFE')));
    CX_CHECK(anyLength, "binary bodies of every length modulo 3 round-trip");

    const std::string bin("\x00\xFF\xE2\x82", 4);
    ResponseRecord r;
    r.isError = true;
    r.errorKind = domain::ErrorKind::Protocol;
    r.errorMessage = bin + "error";
    r.requestRevision = bin + "revision";
    r.response.body = bin + "body";
    r.response.headers = {{bin + "name", bin + "value"}, {"X-Plain", "1"}};
    r.response.cookies = {{bin + "n", bin + "v", bin + "d", bin + "p", bin + "e"}};
    CX_CHECK(roundtrips(r), "every text field carries arbitrary bytes, not only the body");

    ResponseRecord mixed = legacyResponse();
    mixed.response.headers[1].value = "\xFF";
    bool onlyThatField = false;
    try {
        const json j = json::parse(cachecodec::toJson(mixed));
        const json& headers = j.at("response").at("headers");
        onlyThatField = headers.at(1).at("value").is_object() && headers.at(1).at("value").at("b64").is_string() &&
                        headers.at(1).at("key").is_string() && headers.at(0).at("value").is_string() &&
                        j.at("response").at("body").is_string() && j.at("requestRevision").is_string();
    } catch (...) {}
    CX_CHECK(onlyThatField && roundtrips(mixed), "only the field that is not UTF-8 is marked and encoded");
}

// Every lead byte, then the continuation values on either side of each UTF-8 range boundary.
std::vector<std::string> utf8Corpus() {
    const std::vector<int> second = {0x00, 0x41, 0x7F, 0x80, 0x8F, 0x90, 0x9F, 0xA0, 0xBF, 0xC0, 0xFF};
    const std::vector<int> later = {0x41, 0x80, 0xBF, 0xC0};
    std::vector<std::string> out;
    for (int lead = 0; lead < 256; ++lead) {
        const std::string one(1, static_cast<char>(lead));
        out.push_back(one);
        if (lead < 0x7F) continue;
        for (int b2 : second) {
            const std::string two = one + static_cast<char>(b2);
            out.push_back(two);
            if (lead < 0xE0 || lead > 0xF5) continue;
            for (int b3 : later) {
                const std::string three = two + static_cast<char>(b3);
                out.push_back(three);
                if (lead < 0xF0) continue;
                for (int b4 : later) out.push_back(three + static_cast<char>(b4));
            }
        }
    }
    return out;
}

// The JSON library is the reference: what it writes as a plain string must stay plain, the rest is marked.
void testUtf8Boundary() {
    std::printf("[cache_codec utf8 boundary]\n");
    int plain = 0, marked = 0, threw = 0, lossy = 0, changedPlain = 0, unmarked = 0;
    for (const std::string& s : utf8Corpus()) {
        std::string quoted;
        bool isText = true;
        try { quoted = json(s).dump(); }
        catch (const json::exception&) { isText = false; }
        std::string text;
        ResponseRecord back;
        try {
            text = cachecodec::toJson(withBody(s));
            back = cachecodec::fromJson(text);
        } catch (...) { ++threw; continue; }
        if (back.response.body != s) ++lossy;
        if (isText) {
            ++plain;
            if (text.find("\"body\":" + quoted + ",") == std::string::npos) ++changedPlain;
        } else {
            ++marked;
            if (text.find("\"body\":{\"b64\":\"") == std::string::npos) ++unmarked;
        }
    }
    CX_CHECK(plain > 100 && marked > 100, "the corpus holds both valid and invalid sequences");
    CX_CHECK(threw == 0 && lossy == 0, "no byte sequence throws or changes on the round trip");
    CX_CHECK(changedPlain == 0, "every sequence the JSON library accepts is written exactly as before");
    CX_CHECK(unmarked == 0, "every sequence the JSON library refuses is marked");
}

void testMalformed() {
    std::printf("[cache_codec malformed]\n");
    CX_CHECK(rejects("") && rejects("{\"isError\": tru"), "truncated text is rejected");
    CX_CHECK(rejects("[]") && rejects("null") && rejects("7"), "a root that is not an object is rejected");
    CX_CHECK(rejects(R"({"response":{"body":{"b64":"@@@@"}}})"), "a marker with characters outside base64 is rejected");
    CX_CHECK(rejects(R"({"response":{"body":{"b64":"QUJ"}}})"), "a marker with a cut-off base64 group is rejected");
    CX_CHECK(rejects(R"({"response":{"body":{"b64":"QQ==QQ=="}}})"), "padding before the last group is rejected");
    CX_CHECK(rejects(R"({"errorMessage":{"b64":7}})") && rejects(R"({"requestRevision":{}})"),
             "an object without a base64 string is rejected");
    bool decoded = false;
    try {
        decoded = cachecodec::fromJson(R"({"response":{"body":{"b64":"AP8="}}})").response.body == std::string("\x00\xFF", 2) &&
                  cachecodec::fromJson(R"({"response":{"body":{"b64":""}}})").response.body.empty();
    } catch (...) {}
    CX_CHECK(decoded, "a well-formed marker decodes to its bytes");
}

} // namespace

int run_cache_codec_tests() {
    testLegacyFormat();
    testBinaryText();
    testUtf8Boundary();
    testMalformed();
    std::printf("cache_codec: %d passed, %d failed\n", cx_pass, cx_fail);
    return cx_fail;
}
