// On-disk schema keeps the legacy field names so existing cache files still load.
#pragma once

#include <string>

#include "core/infra/cache/cache.hpp"

namespace core::cachecodec {

// Text that is not valid UTF-8 is written as {"b64": "<base64>"} in place of the plain string.
std::string toJson(const ResponseRecord& rec);

// Throws on malformed input — callers already catch.
ResponseRecord fromJson(const std::string& text);

} // namespace core::cachecodec
