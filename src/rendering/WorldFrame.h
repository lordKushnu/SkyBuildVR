#pragma once
#include <cstdint>
#include <vector>
#include <d3d11.h>
#include <wrl/client.h>

namespace SkyBuild::Rendering::WorldFrame {
// One stereo eye: its camera constants and span of the target (fractions).
struct Eye {
  Microsoft::WRL::ComPtr<ID3D11Buffer> camera;
  float left{}, width{1}, top{}, height{1};
};
struct Frame {
  Microsoft::WRL::ComPtr<ID3D11Buffer> camera;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depth;
  // VR draws each eye into an explicit side-by-side target.
  std::vector<Eye> eyes;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
  std::uint32_t number{};
};
bool Install();
enum class Consumer : unsigned { ObjectPreview = 1, TerrainBrush = 2, Interface = 4 };
void SetActive(Consumer consumer, bool active);
const Frame *Current();
void EndFrame();
// VR: called by the native UI hook immediately before UI::DrawInterface.
void BeforeInterface();
}
