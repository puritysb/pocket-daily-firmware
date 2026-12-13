#pragma once

#include <GfxRenderer.h>
#include <HalDisplay.h>

// Shows the frame as the retained black-and-white sleep image.
inline void displaySleepFrame(const GfxRenderer& renderer, const HalDisplay::RefreshMode mode) {
  if (display.getController() == HalDisplay::Controller::UC8279C) {
    // The A4's GC waveform can leave an earlier page visible after one pass.
    // Paint the inverse first so every pixel transitions on the final pass.
    renderer.invertScreen();
    renderer.displayBuffer(HalDisplay::FULL_REFRESH);
    renderer.invertScreen();
  }
  renderer.displayBuffer(mode);
}

// The UC8279C fast waveform is differential. Reuse the sleep cleanup when
// replacing dense artwork, but keep minute ticks and other panels fast.
inline void displaySceneTransition(const GfxRenderer& renderer, bool changed) {
  if (changed && display.getController() == HalDisplay::Controller::UC8279C) {
    displaySleepFrame(renderer, HalDisplay::FULL_REFRESH);
    return;
  }
  renderer.displayBuffer();
}
