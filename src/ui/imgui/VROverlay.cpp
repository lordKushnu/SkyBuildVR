#include "ui/imgui/VROverlay.h"
#include "rendering/OverlayBackend.h"
#include "rendering/RenderPass.h"
#include "rendering/SceneShader.h"
#include "rendering/WorldFrame.h"
#include "building/BuildingMode.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <wrl/client.h>

namespace SkyBuild::UI::VROverlay {
namespace {
using Microsoft::WRL::ComPtr;
constexpr float UnitsPerMeter = 70.F;
struct Config {
  unsigned width{1920}, height{1080};
  float meters{1.2F}, distance{1.1F}, lift{.45F}, tilt{};
  // Left-hand attachment: panel width and offset above/ahead of the wand.
  bool hand{true};
  float handMeters{.6F}, handUp{.12F}, handForward{.05F};
};
void Report(std::string_view message) {
  static std::set<std::string, std::less<>> seen;
  if (seen.emplace(message).second)
    spdlog::info("VR panel: {}", message);
}
Config Load(const std::string &ini) {
  Config c;
  const auto number = [&](const char *key, float fallback) {
    char text[32]{};
    GetPrivateProfileStringA("Overlay", key, "", text, sizeof(text), ini.c_str());
    char *end{};
    const float value = std::strtof(text, &end);
    return end != text && std::isfinite(value) ? value : fallback;
  };
  c.width = std::clamp(unsigned(number("PixelWidth", 1920)), 640U, 4096U);
  c.height = std::clamp(unsigned(number("PixelHeight", 1080)), 360U, 4096U);
  c.meters = std::clamp(number("WidthMeters", c.meters), .2F, 5.F);
  c.distance = std::clamp(number("DistanceMeters", c.distance), .3F, 5.F);
  c.lift = std::clamp(number("HeightOffsetMeters", c.lift), -2.F, 2.F);
  c.tilt = std::clamp(number("PointerTiltDegrees", c.tilt), -90.F, 90.F);
  char attach[32]{};
  GetPrivateProfileStringA("Overlay", "Attach", "LeftHand", attach,
                           sizeof(attach), ini.c_str());
  c.hand = _stricmp(attach, "Head") != 0;
  c.handMeters = std::clamp(number("HandWidthMeters", c.handMeters), .1F, 2.F);
  c.handUp = std::clamp(number("HandOffsetUpMeters", c.handUp), -1.F, 1.F);
  c.handForward =
      std::clamp(number("HandOffsetForwardMeters", c.handForward), -1.F, 1.F);
  spdlog::info("VR panel settings ({}): attached to {}; head {:.2f} m wide, "
               "{:.2f} m ahead, {:.2f} m lift; hand {:.2f} m wide, {:.2f} m up, "
               "{:.2f} m forward; pointer tilt {:.0f} degrees.",
               std::filesystem::exists(ini) ? "VR.ini" : "defaults",
               c.hand ? "left hand" : "head", c.meters, c.distance, c.lift,
               c.handMeters, c.handUp, c.handForward, c.tilt);
  return c;
}
Config config;
bool settingsChanged{};
// Read by the game thread when aiming placement; Settings() is render-thread.
std::atomic<float> pointerTilt{};
// VR.ini is re-read when it changes, so placement can be tuned in game.
const Config &Settings() {
  static const auto ini =
      (std::filesystem::current_path() / "Data/SkyBuild/VR.ini").string();
  static std::optional<std::filesystem::file_time_type> stamp;
  static std::chrono::steady_clock::time_point next{};
  static bool loaded{};
  const auto now = std::chrono::steady_clock::now();
  if (!loaded || now >= next) {
    next = now + std::chrono::seconds(1);
    std::error_code error;
    const auto current = std::filesystem::last_write_time(ini, error);
    const auto observed =
        error ? std::nullopt
              : std::optional<std::filesystem::file_time_type>(current);
    if (!loaded || observed != stamp) {
      const auto size = std::pair{config.width, config.height};
      config = Load(ini);
      pointerTilt.store(config.tilt);
      // Texture size only changes on restart.
      if (loaded)
        config.width = size.first, config.height = size.second;
      settingsChanged = loaded;
      stamp = observed;
      loaded = true;
    }
  }
  return config;
}

// Panel pose in game world units: centre plus half-extent axes.
struct Pose {
  RE::NiPoint3 center, right, up;
};
// Right-hand pointer ray, ending on the panel when it hits.
struct Beam {
  RE::NiPoint3 start, end;
  bool hit{};
};
std::optional<Beam> beam;
std::optional<Pose> pose, fixedPose;
std::optional<bool> placedInteractive;
bool visible{}, failed{}, interactiveNow{};
ComPtr<ID3D11Texture2D> texture;
ComPtr<ID3D11RenderTargetView> view;
ComPtr<ID3D11ShaderResourceView> resource;
ComPtr<ID3D11Device> owner;

RE::NiPoint3 Column(const RE::NiMatrix3 &m, int c) {
  return {m.entry[0][c], m.entry[1][c], m.entry[2][c]};
}
using NodeMember = RE::NiPointer<RE::NiNode> RE::VR_NODE_DATA::*;
RE::NiNode *Node(NodeMember member) {
  auto *player = RE::PlayerCharacter::GetSingleton();
  auto *nodes = player ? player->GetVRNodeData() : nullptr;
  return nodes ? (nodes->*member).get() : nullptr;
}
std::optional<Pose> PlaceOnHand() {
  const auto *wand = Node(&RE::VR_NODE_DATA::LeftWandNode);
  const auto *head = Node(&RE::VR_NODE_DATA::HmdNode);
  if (!wand || !head) {
    Report("left hand or headset node unavailable");
    return std::nullopt;
  }
  const auto &s = Settings();
  const float halfWidth = s.handMeters * UnitsPerMeter * .5F;
  const float halfHeight = halfWidth * float(s.height) / float(s.width);
  const RE::NiPoint3 worldUp{0, 0, 1};
  Pose result;
  result.center = wand->world.translate + worldUp * (s.handUp * UnitsPerMeter) +
                  Column(wand->world.rotate, 1) * (s.handForward * UnitsPerMeter);
  // Turn the panel to face the headset, keeping its edges level.
  auto toHead = head->world.translate - result.center;
  if (toHead.Length() < 1e-3F)
    return std::nullopt;
  toHead.Unitize();
  auto right = worldUp.Cross(toHead);
  if (right.Length() < 1e-3F)
    right = Column(head->world.rotate, 0);
  right.Unitize();
  auto up = toHead.Cross(right);
  up.Unitize();
  result.right = right * halfWidth;
  result.up = up * halfHeight;
  return result;
}
std::optional<Pose> Place(bool interactive) {
  if (Settings().hand)
    return PlaceOnHand();
  const auto *head = Node(&RE::VR_NODE_DATA::HmdNode);
  if (!head) {
    Report("headset node unavailable");
    return std::nullopt;
  }
  const auto &s = Settings();
  const float halfWidth = s.meters * UnitsPerMeter * .5F;
  const float halfHeight = halfWidth * float(s.height) / float(s.width);
  const auto &world = head->world;
  // NiNode axes: X right, Y forward, Z up.
  auto forward = Column(world.rotate, 1), up = Column(world.rotate, 2),
       right = Column(world.rotate, 0);
  if (interactive) {
    // Interactive menus stay level and fixed, so a hand can aim steadily.
    forward.z = 0;
    if (forward.Length() < 1e-3F)
      forward = {0, 1, 0};
    forward.Unitize();
    up = {0, 0, 1};
    right = forward.Cross(up);
  }
  Pose result;
  result.center = world.translate + forward * (s.distance * UnitsPerMeter) +
                  up * (s.lift * UnitsPerMeter);
  result.right = right * halfWidth;
  result.up = up * halfHeight;
  return result;
}

struct PanelPass {
  ComPtr<ID3D11Device> device;
  Rendering::Program program, beam;
  ComPtr<ID3D11Buffer> constants;
  ComPtr<ID3D11BlendState> blend;
  ComPtr<ID3D11SamplerState> sampler;
  bool initialized{}, failed{};
} pass;
const char *const panelShader = R"(
cbuffer Panel : register(b0) {
  float4 center;
  float4 axisX;
  float4 axisY;
};
Texture2D<float4> panel : register(t1);
SamplerState panelSampler : register(s1);
struct Fragment {
  float4 position : SV_POSITION;
  float2 uv : TEXCOORD0;
};
Fragment VS(uint id : SV_VertexID) {
  const float2 corners[6] = {float2(-1,1), float2(1,1), float2(-1,-1),
                             float2(-1,-1), float2(1,1), float2(1,-1)};
  float2 c = corners[id];
  float3 relative;
  float4 scene;
  Fragment o;
  ProjectWorld(center.xyz + axisX.xyz * c.x + axisY.xyz * c.y, relative,
               o.position, scene);
  o.uv = float2(c.x * 0.5 + 0.5, 0.5 - c.y * 0.5);
  return o;
}
float4 PS(Fragment i) : SV_TARGET {
  // ImGui output is premultiplied once composited over transparent black.
  return panel.Sample(panelSampler, i.uv);
}
// Pointer beam: center = start (w = half width), axisX = end, axisY = colour
// (w = opacity). A camera-facing strip between the two points.
Fragment BeamVS(uint id : SV_VertexID) {
  const float2 corners[6] = {float2(-1,1), float2(1,1), float2(-1,-1),
                             float2(-1,-1), float2(1,1), float2(1,-1)};
  float2 c = corners[id];
  float3 p = c.x < 0 ? center.xyz : axisX.xyz;
  float3 along = normalize(axisX.xyz - center.xyz);
  float3 side = normalize(cross(along, p - sceneCameraPosition.xyz)) * center.w;
  float3 relative;
  float4 scene;
  Fragment o;
  ProjectWorld(p + side * c.y, relative, o.position, scene);
  o.uv = float2(c.x * 0.5 + 0.5, c.y);
  return o;
}
float4 BeamPS(Fragment i) : SV_TARGET {
  float a = axisY.w * (1 - abs(i.uv.y)) * lerp(0.35, 1, i.uv.x);
  return float4(axisY.rgb * a, a);
}
)";
} // namespace

bool Enabled() { return REL::Module::IsVR() && !failed; }
unsigned Width() { return Settings().width; }
unsigned Height() { return Settings().height; }

ID3D11RenderTargetView *Begin(ID3D11Device *device,
                              ID3D11DeviceContext *context) {
  if (!Enabled() || !device || !context)
    return nullptr;
  if (owner.Get() != device || !texture) {
    texture.Reset();
    view.Reset();
    resource.Reset();
    owner = device;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = Width();
    desc.Height = Height();
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) ||
        FAILED(device->CreateRenderTargetView(texture.Get(), nullptr, &view)) ||
        FAILED(device->CreateShaderResourceView(texture.Get(), nullptr,
                                                &resource))) {
      texture.Reset();
      view.Reset();
      resource.Reset();
      failed = true;
      spdlog::error("SkyBuild VR panel texture could not be created.");
      return nullptr;
    }
    spdlog::info("SkyBuild VR panel created ({}x{} px).", Width(), Height());
  }
  const float clear[4]{};
  context->ClearRenderTargetView(view.Get(), clear);
  return view.Get();
}

void Submit(bool interactive, bool shown) {
  if (!Enabled())
    return;
  Settings();
  if (std::exchange(settingsChanged, false))
    placedInteractive.reset();
  if (interactive && !Settings().hand) {
    if (placedInteractive != true)
      if ((fixedPose = Place(true)))
        placedInteractive = true;
    pose = fixedPose;
  } else {
    placedInteractive = false;
    pose = Place(false);
  }
  visible = shown && pose.has_value();
  interactiveNow = interactive;
  Rendering::WorldFrame::SetActive(Rendering::WorldFrame::Consumer::Interface,
                                   visible);
}

std::optional<std::pair<RE::NiPoint3, RE::NiPoint3>> HandRay() {
  if (!REL::Module::IsVR())
    return std::nullopt;
  const auto *wand = Node(&RE::VR_NODE_DATA::RightWandNode);
  if (!wand)
    return std::nullopt;
  const float radians = pointerTilt.load() * .0174533F;
  const auto &world = wand->world;
  // Wand nodes point along +Y; tilt lowers the ray toward -Z.
  auto direction = Column(world.rotate, 1) * std::cos(radians) -
                   Column(world.rotate, 2) * std::sin(radians);
  if (direction.Length() < 1e-6F)
    return std::nullopt;
  direction.Unitize();
  return std::pair{world.translate, direction};
}

std::optional<PointerState> ReadPointer() {
  beam.reset();
  if (!Enabled() || !pose || !BuildingMode::IsHammerReady())
    return std::nullopt;
  const auto &panel = *pose;
  const auto normal = panel.right.Cross(panel.up);
  const float radians = Settings().tilt * .0174533F;
  bool tracked{};
  // The left hand holds an attached panel; only the right hand points at it.
  std::vector<NodeMember> hands{&RE::VR_NODE_DATA::RightWandNode};
  if (!Settings().hand)
    hands.push_back(&RE::VR_NODE_DATA::LeftWandNode);
  for (const NodeMember member : hands) {
    const auto *wand = Node(member);
    if (!wand)
      continue;
    tracked = true;
    const auto &world = wand->world;
    // Wand nodes point along +Y; tilt lowers the ray toward -Z.
    const auto direction = Column(world.rotate, 1) * std::cos(radians) -
                           Column(world.rotate, 2) * std::sin(radians);
    if (member == &RE::VR_NODE_DATA::RightWandNode)
      beam = Beam{world.translate,
                  world.translate + direction * (4.F * UnitsPerMeter), false};
    const float facing = direction.Dot(normal);
    if (std::abs(facing) < 1e-6F)
      continue;
    const float t = (panel.center - world.translate).Dot(normal) / facing;
    if (t <= 0)
      continue;
    const auto hit = world.translate + direction * t;
    const auto offset = hit - panel.center;
    const float x = offset.Dot(panel.right) / panel.right.SqrLength();
    const float y = offset.Dot(panel.up) / panel.up.SqrLength();
    if (std::abs(x) > 1 || std::abs(y) > 1)
      continue;
    if (member == &RE::VR_NODE_DATA::RightWandNode)
      beam = Beam{world.translate, hit, true};
    Report(member == &RE::VR_NODE_DATA::RightWandNode
               ? "right controller points at the panel"
               : "left controller points at the panel");
    return PointerState{(x * .5F + .5F) * float(Width()),
                        (.5F - y * .5F) * float(Height())};
  }
  Report(tracked ? "controllers not pointing at the panel"
                 : "controller nodes unavailable");
  return std::nullopt;
}

void Render(Rendering::OverlayBackend &backend) {
  if (!Enabled() || !visible || !pose || !resource || pass.failed)
    return;
  auto *device = backend.Device();
  if (pass.device.Get() != device) {
    pass = {};
    pass.device = device;
  }
  if (!pass.initialized) {
    const auto source = std::string(Rendering::sceneShader) + panelShader;
    D3D11_BLEND_DESC blend{};
    auto &target = blend.RenderTarget[0];
    target.BlendEnable = true;
    target.SrcBlend = D3D11_BLEND_ONE;
    target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    target.BlendOp = D3D11_BLEND_OP_ADD;
    target.SrcBlendAlpha = D3D11_BLEND_ZERO;
    target.DestBlendAlpha = D3D11_BLEND_ONE;
    target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW =
        D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(backend.CreateProgram(source, "SkyBuildVRPanel", pass.program)) ||
        FAILED(backend.CreateProgram(source, "SkyBuildVRBeam", pass.beam,
                                     "BeamVS", "BeamPS")) ||
        FAILED(backend.CreateConstants(sizeof(float) * 12, &pass.constants)) ||
        FAILED(device->CreateBlendState(&blend, &pass.blend)) ||
        FAILED(device->CreateSamplerState(&sampler, &pass.sampler))) {
      pass.failed = true;
      spdlog::error("SkyBuild VR panel renderer could not be created.");
      return;
    }
    pass.initialized = true;
  }
  auto *context = backend.Context();
  const float data[12]{pose->center.x, pose->center.y, pose->center.z, 0,
                       pose->right.x,  pose->right.y,  pose->right.z,  0,
                       pose->up.x,     pose->up.y,     pose->up.z,     0};
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context->Map(pass.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                          &mapped)))
    return;
  std::memcpy(mapped.pData, data, sizeof(data));
  context->Unmap(pass.constants.Get(), 0);
  auto *target = backend.Target();
  context->OMSetRenderTargets(1, &target, nullptr);
  context->OMSetBlendState(pass.blend.Get(), nullptr, 0xFFFFFFFF);
  context->OMSetDepthStencilState(backend.states.noDepth.Get(), 0);
  context->RSSetState(backend.states.twoSided.Get());
  context->IASetInputLayout(nullptr);
  context->VSSetShader(pass.program.vertex.Get(), nullptr, 0);
  context->PSSetShader(pass.program.pixel.Get(), nullptr, 0);
  auto *cb = pass.constants.Get();
  context->VSSetConstantBuffers(0, 1, &cb);
  auto *srv = resource.Get();
  context->PSSetShaderResources(1, 1, &srv);
  auto *sampler = pass.sampler.Get();
  context->PSSetSamplers(1, 1, &sampler);
  context->Draw(6, 0);
  ID3D11ShaderResourceView *none{};
  context->PSSetShaderResources(1, 1, &none);
  if (!beam)
    return;
  const float strength = beam->hit ? .9F : .45F;
  const float ray[12]{beam->start.x, beam->start.y, beam->start.z, .25F,
                      beam->end.x,   beam->end.y,   beam->end.z,   0,
                      .55F,          .82F,          1.F,           strength};
  if (FAILED(context->Map(pass.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                          &mapped)))
    return;
  std::memcpy(mapped.pData, ray, sizeof(ray));
  context->Unmap(pass.constants.Get(), 0);
  context->VSSetShader(pass.beam.vertex.Get(), nullptr, 0);
  context->PSSetShader(pass.beam.pixel.Get(), nullptr, 0);
  context->PSSetConstantBuffers(0, 1, &cb);
  context->Draw(6, 0);
}
} // namespace SkyBuild::UI::VROverlay
