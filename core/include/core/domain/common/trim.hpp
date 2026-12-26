#pragma once

#include <algorithm>
#include <cctype>
#include <string>

namespace core::domain::detail {

// Strips leading and trailing std::isspace characters.
inline std::string trim(std::string s) {
  auto notSpace = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
  s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
  return s;
}

} // namespace core::domain::detail
