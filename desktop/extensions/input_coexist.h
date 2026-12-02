#pragma once

#include <string_view>

namespace lume {

enum class InputMode { Native, ViewOnly, CoexistYield };

inline InputMode ParseInputMode(std::string_view mode) {
  if (mode == "native") return InputMode::Native;
  if (mode == "coexist_yield") return InputMode::CoexistYield;
  // A typo in a deliberate opt-out must not re-enable global hooks.
  return InputMode::ViewOnly;
}

inline const char* InputModeName(InputMode mode) {
  switch (mode) {
    case InputMode::Native: return "native";
    case InputMode::CoexistYield: return "coexist_yield";
    case InputMode::ViewOnly: return "view_only";
  }
  return "view_only";
}

}  // namespace lume
