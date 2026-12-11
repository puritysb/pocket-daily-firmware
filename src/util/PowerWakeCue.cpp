#include "PowerWakeCue.h"

#include <HalGPIO.h>

PowerWakeCue::Placement PowerWakeCue::devicePlacement() {
  if (gpio.deviceIsX3()) return Placement::TopBook;
  if (BoardConfig::isEegoA4()) return Placement::TopRightPower;
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4 || BoardConfig::isX4Classic() ||
      BoardConfig::isX4Pro() || BoardConfig::isSticky())
    return Placement::RightPower;
  return Placement::CenteredPower;
}
