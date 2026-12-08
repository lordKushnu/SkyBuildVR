#pragma once
#include <d3d11.h>
#include <optional>
#include <utility>

namespace SkyBuild::Rendering {
class OverlayBackend;
}
namespace SkyBuild::UI::VROverlay {
struct PointerState {
  float x{}, y{}; // Panel pixels, top-left origin.
};
// Skyrim VR composites its interface texture as separate HUD pieces, and
// OpenVR overlays are not portable across runtimes (e.g. OpenComposite). In VR
// SkyBuild renders its ImGui layer to a private texture and draws it as a
// world-space panel into each submitted eye texture.
[[nodiscard]] bool Enabled();
[[nodiscard]] unsigned Width();
[[nodiscard]] unsigned Height();
// Returns the panel render target, cleared to transparent, or null.
ID3D11RenderTargetView *Begin(ID3D11Device *device, ID3D11DeviceContext *context);
// Finishes the frame's panel: interactive menus stay fixed in front of the
// player where they opened; HUD-only content follows the headset.
void Submit(bool interactive, bool visible);
// Controller ray intersecting the panel, if any.
[[nodiscard]] std::optional<PointerState> ReadPointer();
// VR: right controller ray (origin, unit direction) in game world units.
[[nodiscard]] std::optional<std::pair<RE::NiPoint3, RE::NiPoint3>> HandRay();
// Draws the panel into the current stereo eye pass.
void Render(Rendering::OverlayBackend &backend);
} // namespace SkyBuild::UI::VROverlay
