#include <cstdio>
#include <string>

#include "infra/serialization/base64.hpp"

using namespace core;

static int b64_pass = 0, b64_fail = 0;
#define B64_CHECK(cond, msg)                                                                       \
    do {                                                                                           \
        if (cond) { ++b64_pass; }                                                                  \
        else { ++b64_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }        \
    } while (0)

namespace {

bool decodesTo(const std::string& text, const std::string& bytes) {
    auto out = base64::decode(text);
    return out && *out == bytes;
}

void testVectors() {
    std::printf("[base64 vectors]\n");
    B64_CHECK(base64::encode("") == "" && decodesTo("", ""), "empty input maps to empty output both ways");
    B64_CHECK(base64::encode("f") == "Zg==" && decodesTo("Zg==", "f"), "one byte takes two padding characters");
    B64_CHECK(base64::encode("fo") == "Zm8=" && decodesTo("Zm8=", "fo"), "two bytes take one padding character");
    B64_CHECK(base64::encode("foo") == "Zm9v" && decodesTo("Zm9v", "foo"), "three bytes take no padding");
    B64_CHECK(base64::encode("foobar") == "Zm9vYmFy" && base64::encode("fooba") == "Zm9vYmE=" &&
                  base64::encode("foob") == "Zm9vYg==",
              "longer inputs pad only the last group");
    B64_CHECK(base64::encode(std::string("\xFB\xFF\xBE", 3)) == "+/++", "the alphabet is the standard one, not URL-safe");
    const std::string withNul("a\0b", 3);
    B64_CHECK(base64::encode(withNul) == "YQBi" && base64::encode(withNul.data(), withNul.size()) == "YQBi",
              "both overloads agree and a zero byte is data");
}

void testRoundTrip() {
    std::printf("[base64 round trip]\n");
    std::string bytes;
    int broken = 0;
    for (int n = 0; n < 300; ++n) {
        const std::string text = base64::encode(bytes);
        if (text.size() != (bytes.size() + 2) / 3 * 4 || !decodesTo(text, bytes)) ++broken;
        bytes += static_cast<char>((n * 151 + 7) & 0xFF);
    }
    B64_CHECK(broken == 0, "every length and byte value survives encode then decode");
}

void testInvalid() {
    std::printf("[base64 invalid]\n");
    B64_CHECK(!base64::decode("Zg=") && !base64::decode("Z") && !base64::decode("Zm9vY"),
              "a length that is not a multiple of four is refused");
    B64_CHECK(!base64::decode("Zm9-") && !base64::decode("Zm9_") && !base64::decode("@@@@"),
              "a character outside the standard alphabet is refused");
    B64_CHECK(!base64::decode("Zm9v\nZg==") && !base64::decode("Zm 9vZg=") && !base64::decode("Zg==    "),
              "whitespace is refused");
    B64_CHECK(!base64::decode("Zg==Zm9v") && !base64::decode("Z===") && !base64::decode("=m9v") &&
                  !base64::decode("Zg=v") && !base64::decode("===="),
              "padding anywhere but the end of the last group is refused");
}

} // namespace

int run_base64_tests() {
    testVectors();
    testRoundTrip();
    testInvalid();
    std::printf("base64: %d passed, %d failed\n", b64_pass, b64_fail);
    return b64_fail;
}
