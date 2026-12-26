#pragma once

#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/domain/common/result.hpp"
#include "infra/serialization/json_codec.hpp"

namespace core::serial {

using nlohmann::json;

inline std::string gs(const json &j, const char *k, const std::string &dflt = "") {
  return core::codec::getStr(j, k, dflt);
}
inline bool gb(const json &j, const char *k, bool dflt) { return core::codec::getBool(j, k, dflt); }
inline int gi(const json &j, const char *k, int dflt) { return core::codec::getInt(j, k, dflt); }
inline json parseGuarded(const std::string &text, const char *fallback) {
  return core::codec::parseGuarded(text.empty() ? fallback : text); // depth-guarded
}
template <class T> core::domain::Result<T> parseErr(const std::string &what) {
  return core::domain::Result<T>::fail({core::domain::ErrorCode::Parse, what, ""});
}

// Flat key/value lists: {k: v}; a "//" key prefix marks a disabled line. Legacy [{key,value,enabled}] still reads.
inline constexpr const char *kKvDisabledPrefix = "//";
struct KvItem {
  std::string key, value;
  bool enabled = true;
};
// string as-is; null -> ""; anything else compact-dumped (5 -> "5", true -> "true")
inline std::string kvValueText(const json &v) {
  if (v.is_string()) return v.get<std::string>();
  if (v.is_null()) return "";
  return v.dump();
}
inline std::vector<KvItem> kvItemsFrom(const json &j, const char *what) {
  std::vector<KvItem> out;
  if (j.is_object()) {
    const std::string pre = kKvDisabledPrefix;
    for (auto it = j.begin(); it != j.end(); ++it) {
      KvItem kv{it.key(), kvValueText(it.value()), true};
      if (kv.key.compare(0, pre.size(), pre) == 0) {
        kv.key.erase(0, pre.size());
        kv.enabled = false;
      }
      out.push_back(std::move(kv));
    }
    return out;
  }
  if (j.is_array()) { // legacy shape
    for (const auto &e : j)
      if (e.is_object()) out.push_back({gs(e, "key"), gs(e, "value"), gb(e, "enabled", true)});
    return out;
  }
  throw std::runtime_error(std::string(what) + " must be a JSON object");
}
// Same key twice -> last wins (duplicates unsupported by design).
inline json kvObject(const std::vector<KvItem> &items) {
  json o = json::object();
  for (const auto &kv : items) o[kv.enabled ? kv.key : kKvDisabledPrefix + kv.key] = kv.value;
  return o;
}

} // namespace core::serial
