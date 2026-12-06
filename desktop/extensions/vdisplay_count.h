// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string_view>

namespace lume {

inline constexpr int kMaxVirtualDisplays = 4;

inline bool IsMitVddSoleProvider() { return true; }

inline int ParseDisplayCount(std::string_view value) {
  if (value.size() != 1 || value.front() < '0' ||
      value.front() > '0' + kMaxVirtualDisplays) return -1;
  return value.front() - '0';
}

}  // namespace lume
