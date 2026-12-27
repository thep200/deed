#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

// Standard alphabet (RFC 4648 section 4), '=' padded, no line breaks.
namespace core::base64 {

inline std::string encode(const void* data, std::size_t n) {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto* p = static_cast<const unsigned char*>(data);
    std::string out((n + 2) / 3 * 4, '=');
    std::size_t o = 0;
    for (std::size_t i = 0; i < n; i += 3, o += 4) {
        const std::size_t left = n - i;
        std::uint32_t v = static_cast<std::uint32_t>(p[i]) << 16;
        if (left > 1) v |= static_cast<std::uint32_t>(p[i + 1]) << 8;
        if (left > 2) v |= p[i + 2];
        out[o] = kAlphabet[(v >> 18) & 63];
        out[o + 1] = kAlphabet[(v >> 12) & 63];
        if (left > 1) out[o + 2] = kAlphabet[(v >> 6) & 63];
        if (left > 2) out[o + 3] = kAlphabet[v & 63];
    }
    return out;
}

inline std::string encode(const std::string& in) { return encode(in.data(), in.size()); }

inline int digitValue(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// Strict: whole groups of four, '=' only as padding of the last group, no whitespace; nullopt otherwise.
inline std::optional<std::string> decode(const std::string& in) {
    if (in.size() % 4 != 0) return std::nullopt;
    std::string out;
    out.reserve(in.size() / 4 * 3);
    for (std::size_t i = 0; i < in.size(); i += 4) {
        int pad = 0;
        if (i + 4 == in.size()) pad = in[i + 3] != '=' ? 0 : in[i + 2] != '=' ? 1 : 2;
        std::uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            const int digit = k < 4 - pad ? digitValue(in[i + k]) : 0;
            if (digit < 0) return std::nullopt;
            v = (v << 6) | static_cast<std::uint32_t>(digit);
        }
        out += static_cast<char>((v >> 16) & 0xFF);
        if (pad < 2) out += static_cast<char>((v >> 8) & 0xFF);
        if (pad < 1) out += static_cast<char>(v & 0xFF);
    }
    return out;
}

} // namespace core::base64
