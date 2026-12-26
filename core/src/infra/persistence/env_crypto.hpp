// "enc:v2:"+b64(salt16||nonce12||ct||tag16), AES-256-GCM, key=PBKDF2-HMAC-SHA256; "enc:v1:" (no salt, key=SHA-256) is read-only.
#pragma once

#include <cstddef>
#include <optional>
#include <string>

namespace core::envcrypto {

// Part of the v2 format: changing it makes every stored v2 value unreadable.
constexpr int kPbkdf2Iterations = 600000;
// Per passphrase: salts that may cost a derivation without ever authenticating a value; past it unknown salts are refused.
constexpr std::size_t kMaxUnprovenKeys = 8;

bool isEncrypted(const std::string& value);
// Emits v2. Throws std::runtime_error when the RNG, the KDF or the cipher fails: the plaintext is never handed back.
std::string encrypt(const std::string& plain, const std::string& passphrase);
// Reads v1 and v2. nullopt: not our format / bad base64 / wrong key / tampered / salt refused (kMaxUnprovenKeys).
std::optional<std::string> decrypt(const std::string& stored, const std::string& passphrase);
// Test hook: PBKDF2 runs in this process so far.
std::size_t derivationCount();
// Test hook: while on, encrypt() fails the way a dead RNG, KDF or cipher makes it fail.
void failEncryptForTest(bool on);

} // namespace core::envcrypto
