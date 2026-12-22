#pragma once
// Geometry only: legacy X3/X4 reader bezel insets; no board IO.
namespace BoardConfig {
enum class Board { XteinkX4, XteinkX3, XteinkX3Uc8279, XteinkX4Pro, EegoA4 };
enum class InputStyle { Ladder, Direct, DigitalConfirmPowerHold };
struct ViewableInsets {
  int top = 9, right = 3, bottom = 3, left = 3;
};
struct HostBoard {
  Board board = Board::XteinkX4;
  InputStyle inputStyle = InputStyle::Ladder;
  ViewableInsets viewableInsets;
};
inline constexpr HostBoard ACTIVE{};
inline constexpr bool isX4Pro() { return false; }
inline constexpr bool isEegoA4() { return false; }
inline constexpr bool hasTouch() { return false; }
inline constexpr bool hasHomeKey() { return false; }
}  // namespace BoardConfig
