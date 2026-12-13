#include "PowerWakeCue.h"

#include <HalGPIO.h>

#include "UiCjkFont.h"

PowerWakeCue::Placement PowerWakeCue::devicePlacement() {
  if (gpio.deviceIsX3()) return Placement::TopBook;
  if (BoardConfig::isEegoA4()) return Placement::TopRightPower;
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4) return Placement::X4RightPower;
  if (BoardConfig::isX4Classic() || BoardConfig::isX4Pro() || BoardConfig::isSticky()) return Placement::RightPower;
  return Placement::CenteredPower;
}

void PowerWakeCue::drawOnDevice(GfxRenderer& renderer, const char* label, const bool opening) {
  const int font = UiCjkFont::fontForText(renderer, label, SMALL_FONT_ID, EpdFontFamily::BOLD,
                                          UiCjkFont::CoveragePolicy::RequireFull);
  draw(renderer, devicePlacement(), label, opening, font);
}
