#pragma once

#include "HomeButtonInput.h"

// Menu rows omit the light on an A4 Lite. Persisted indices stay identical on every board.
class HomeButtonOptions {
 public:
  explicit constexpr HomeButtonOptions(bool hasLight) : hasLight(hasLight) {}

  constexpr int count() const { return static_cast<int>(HomeButtonAction::Count) - (hasLight ? 0 : 1); }

  constexpr uint8_t availableAction(uint8_t stored) const {
    if (stored >= static_cast<uint8_t>(HomeButtonAction::Count)) return static_cast<uint8_t>(HomeButtonAction::Home);
    if (!hasLight && stored == LIGHT) return static_cast<uint8_t>(HomeButtonAction::Ignore);
    return stored;
  }

  constexpr int rowFor(uint8_t stored) const {
    const int action = availableAction(stored);
    return !hasLight && action > LIGHT ? action - 1 : action;
  }

  constexpr uint8_t actionAt(int row) const { return static_cast<uint8_t>(!hasLight && row >= LIGHT ? row + 1 : row); }

 private:
  static constexpr int LIGHT = static_cast<int>(HomeButtonAction::ToggleFrontlight);
  bool hasLight;
};
