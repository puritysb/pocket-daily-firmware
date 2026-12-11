#pragma once

#include <GfxRenderer.h>
#include <HalDisplay.h>

// Shows the frame as the retained black-and-white sleep image.
inline void displaySleepFrame(GfxRenderer& renderer, const HalDisplay::RefreshMode mode) {
  if (display.getController() == HalDisplay::Controller::UC8279C) {
    // The A4's GC waveform can leave an earlier page visible after one pass.
    // Paint the inverse first so every pixel transitions on the final pass.
    renderer.invertScreen();
    renderer.displayBuffer(HalDisplay::FULL_REFRESH);
    renderer.invertScreen();
  }
  renderer.displayBuffer(mode);
}
