#include "infra/persistence/env_crypto.hpp"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstring>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace core::envcrypto {
namespace {

constexpr char kPrefixV1[] = "enc:v1:";
constexpr char kPrefixV2[] = "enc:v2:";
constexpr std::size_t kPrefixLen = sizeof(kPrefixV2) - 1;   // both prefixes share one length
constexpr int kSaltLen = 16;
constexpr int kNonceLen = 12;
constexpr int kTagLen = 16;
constexpr std::size_t kMaxCachedKeys = 32;
static_assert(kMaxUnprovenKeys < kMaxCachedKeys, "a full cache must always hold an evictable entry");
// EVP lengths are int, the base64 output's included.
constexpr std::size_t kMaxPlainLen = static_cast<std::size_t>(INT_MAX) / 4 * 3 - kSaltLen - kNonceLen - kTagLen;

using Key = std::array<unsigned char, 32>;
using Salt = std::array<unsigned char, kSaltLen>;

bool hasPrefix(const std::string& v, const char* prefix) { return v.rfind(prefix, 0) == 0; }

Key legacyKey(const std::string& passphrase) {
    Key k{};
    SHA256(reinterpret_cast<const unsigned char*>(passphrase.data()), passphrase.size(), k.data());
    return k;
}

struct CachedKey {
    std::string passphrase;
    Salt salt;
    Key key;
    bool proven;   // minted here or authenticated a value -> reusable for new encryptions
};

struct KeyCache {
    std::mutex mu;
    std::vector<CachedKey> entries;   // most recently used first
    std::size_t derivations = 0;
};

// Leaked on purpose: a worker thread may still decrypt while statics are destroyed at exit.
KeyCache& keyCache() {
    static KeyCache* c = new KeyCache;
    return *c;
}

bool unprovenBudgetSpentLocked(const KeyCache& c, const std::string& passphrase) {
    auto unproven = std::count_if(c.entries.begin(), c.entries.end(), [&](const CachedKey& e) {
        return !e.proven && e.passphrase == passphrase;
    });
    return static_cast<std::size_t>(unproven) >= kMaxUnprovenKeys;
}

// Never this passphrase's own unproven entries (evicting one would refund its budget), and unproven before proven.
void evictOneLocked(KeyCache& c, const std::string& passphrase) {
    auto lru = [&](bool proven) {
        return std::find_if(c.entries.rbegin(), c.entries.rend(), [&](const CachedKey& e) {
            return e.proven == proven && (proven || e.passphrase != passphrase);
        });
    };
    auto victim = lru(false);
    if (victim == c.entries.rend()) victim = lru(true);
    c.entries.erase(std::next(victim).base());
}

// Caller holds mu; deriving under the lock lets concurrent callers of one (passphrase, salt) share a single run.
CachedKey* cachedKeyLocked(KeyCache& c, const std::string& passphrase, const Salt& salt, bool minted) {
    auto it = std::find_if(c.entries.begin(), c.entries.end(), [&](const CachedKey& e) {
        return e.salt == salt && e.passphrase == passphrase;
    });
    if (it == c.entries.end()) {
        if (!minted && unprovenBudgetSpentLocked(c, passphrase)) return nullptr;
        CachedKey fresh{passphrase, salt, {}, minted};
        if (passphrase.size() > static_cast<std::size_t>(INT_MAX) ||
            PKCS5_PBKDF2_HMAC(passphrase.data(), static_cast<int>(passphrase.size()), salt.data(), kSaltLen,
                              kPbkdf2Iterations, EVP_sha256(), static_cast<int>(fresh.key.size()),
                              fresh.key.data()) != 1)
            return nullptr;
        ++c.derivations;
        if (c.entries.size() >= kMaxCachedKeys) evictOneLocked(c, passphrase);
        c.entries.push_back(std::move(fresh));
        it = c.entries.end() - 1;
    }
    std::rotate(c.entries.begin(), it, it + 1);
    return &c.entries.front();
}

bool keyForDecrypt(const std::string& passphrase, const Salt& salt, Key& key, bool& proven) {
    KeyCache& c = keyCache();
    std::lock_guard<std::mutex> lock(c.mu);
    const CachedKey* e = cachedKeyLocked(c, passphrase, salt, false);
    if (!e) return false;
    key = e->key;
    proven = e->proven;
    return true;
}

void markProven(const std::string& passphrase, const Salt& salt) {
    KeyCache& c = keyCache();
    std::lock_guard<std::mutex> lock(c.mu);
    for (auto& e : c.entries)
        if (e.salt == salt && e.passphrase == passphrase) e.proven = true;
}

// Reuses a proven salt so the values of one environment share a single derivation.
bool keyForEncrypt(const std::string& passphrase, Salt& salt, Key& key) {
    KeyCache& c = keyCache();
    std::lock_guard<std::mutex> lock(c.mu);
    auto it = std::find_if(c.entries.begin(), c.entries.end(), [&](const CachedKey& e) {
        return e.proven && e.passphrase == passphrase;
    });
    if (it != c.entries.end()) {
        std::rotate(c.entries.begin(), it, it + 1);
    } else {
        Salt fresh{};
        if (RAND_bytes(fresh.data(), kSaltLen) != 1) return false;
        CachedKey* e = cachedKeyLocked(c, passphrase, fresh, true);
        if (!e) return false;
        e->proven = true;
    }
    salt = c.entries.front().salt;
    key = c.entries.front().key;
    return true;
}

std::string b64encode(const unsigned char* data, std::size_t n) {
    std::string out(4 * ((n + 2) / 3), '\0');
    int w = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data, static_cast<int>(n));
    out.resize(w > 0 ? static_cast<std::size_t>(w) : 0);
    return out;
}

std::vector<unsigned char> b64decode(const std::string& s) {
    if (s.empty() || s.size() % 4 != 0 || s.size() > static_cast<std::size_t>(INT_MAX)) return {};
    std::vector<unsigned char> out(3 * (s.size() / 4));
    int w = EVP_DecodeBlock(out.data(), reinterpret_cast<const unsigned char*>(s.data()),
                            static_cast<int>(s.size()));
    std::size_t pad = s.back() == '=' ? (s[s.size() - 2] == '=' ? 2 : 1) : 0; // '=' kept in w
    if (w < 0 || static_cast<std::size_t>(w) < pad) return {};
    out.resize(static_cast<std::size_t>(w) - pad);
    return out;
}

// raw = head || nonce12 || ciphertext || tag16; the caller has checked the minimum length.
std::optional<std::string> openGcm(const Key& key, std::vector<unsigned char>& raw, std::size_t head) {
    unsigned char* nonce = raw.data() + head;
    std::size_t ctLen = raw.size() - head - kNonceLen - kTagLen;
    std::string out(ctLen, '\0');
    auto* dst = reinterpret_cast<unsigned char*>(out.data());
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return std::nullopt;
    int len = 0, fin = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kNonceLen, nullptr) == 1 &&
              EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(), nonce) == 1 &&
              (ctLen == 0 ||
               EVP_DecryptUpdate(ctx, dst, &len, nonce + kNonceLen, static_cast<int>(ctLen)) == 1) &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagLen, nonce + kNonceLen + ctLen) == 1 &&
              EVP_DecryptFinal_ex(ctx, dst + len, &fin) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return std::nullopt;
    out.resize(static_cast<std::size_t>(len + fin));
    return out;
}

std::atomic<bool> failEncryptOn{false};

// A caller that got the plaintext back would store it as if it were ciphertext.
[[noreturn]] void encryptFailed() { throw std::runtime_error("secret value could not be encrypted"); }

} // namespace

bool isEncrypted(const std::string& v) { return hasPrefix(v, kPrefixV2) || hasPrefix(v, kPrefixV1); }

std::string encrypt(const std::string& plain, const std::string& passphrase) {
    Salt salt{};
    Key key{};
    if (plain.size() > kMaxPlainLen || failEncryptOn.load() || !keyForEncrypt(passphrase, salt, key)) encryptFailed();
    std::vector<unsigned char> buf(kSaltLen + kNonceLen + plain.size() + kTagLen);
    unsigned char* nonce = buf.data() + kSaltLen;
    unsigned char* ct = nonce + kNonceLen;
    std::memcpy(buf.data(), salt.data(), kSaltLen);
    if (RAND_bytes(nonce, kNonceLen) != 1) encryptFailed();
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) encryptFailed();
    int len = 0, fin = 0;
    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kNonceLen, nullptr) == 1 &&
              EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(), nonce) == 1 &&
              (plain.empty() ||
               EVP_EncryptUpdate(ctx, ct, &len, reinterpret_cast<const unsigned char*>(plain.data()),
                                 static_cast<int>(plain.size())) == 1) &&
              EVP_EncryptFinal_ex(ctx, ct + len, &fin) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kTagLen, ct + len + fin) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) encryptFailed();
    return kPrefixV2 + b64encode(buf.data(), kSaltLen + kNonceLen + static_cast<std::size_t>(len + fin) + kTagLen);
}

std::optional<std::string> decrypt(const std::string& stored, const std::string& passphrase) {
    const bool v2 = hasPrefix(stored, kPrefixV2);
    if (!v2 && !hasPrefix(stored, kPrefixV1)) return std::nullopt;
    auto raw = b64decode(stored.substr(kPrefixLen));
    const std::size_t head = v2 ? kSaltLen : 0;
    if (raw.size() < head + kNonceLen + kTagLen) return std::nullopt;
    if (!v2) return openGcm(legacyKey(passphrase), raw, head);
    Salt salt{};
    Key key{};
    bool proven = false;
    std::memcpy(salt.data(), raw.data(), kSaltLen);
    if (!keyForDecrypt(passphrase, salt, key, proven)) return std::nullopt;
    auto plain = openGcm(key, raw, head);
    if (plain && !proven) markProven(passphrase, salt);
    return plain;
}

std::size_t derivationCount() {
    KeyCache& c = keyCache();
    std::lock_guard<std::mutex> lock(c.mu);
    return c.derivations;
}

void failEncryptForTest(bool on) { failEncryptOn.store(on); }

} // namespace core::envcrypto
