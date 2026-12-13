#pragma once
struct HalDisplay {
  enum class Controller { Other, UC8279C };
  enum RefreshMode { FULL_REFRESH, HALF_REFRESH, FAST_REFRESH };
  Controller controller = Controller::Other;
  Controller getController() const { return controller; }
};
inline HalDisplay display;
