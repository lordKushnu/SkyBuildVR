#pragma once
namespace SkyBuild::ControlBindings {
struct Binding;
}
namespace SkyBuild::Hooks {
class InputHook final {
public:
  static void Install();
  // Runs a control as if its binding were pressed and released (game thread).
  static void Activate(const ControlBindings::Binding *binding);
  // VR: rotate the placement while the right grip is held and the hand moves
  // sideways. Call once per game update.
  static void UpdateVRGrip();
};
} // namespace SkyBuild::Hooks
