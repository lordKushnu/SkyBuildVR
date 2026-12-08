#include "rendering/WorldFrame.h"
#include "rendering/OverlayBackend.h"
#include "terrain/brush-overlay/BrushOverlayMath.h"
#include "rendering/WorldFrameMath.h"
#include "terrain/brush-overlay/BrushOverlayTrace.h"
#include <MinHook.h>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <openvr.h>
#include <optional>
#include <set>
#include <unordered_map>

namespace SkyBuild::Rendering::WorldFrame {
namespace {
using Microsoft::WRL::ComPtr;
// CameraStateData's runtime accessor starts eight bytes before its aligned view.
struct alignas(16) CameraEntry {
  RE::NiCamera *camera{};
  std::byte cameraPadding[8]{};
  alignas(16) RE::BSGraphics::ViewData view;
  RE::NiPoint3 adjust, currentAdjust, previousAdjust;
  bool jitter{};
  std::byte tailPadding[11]{};
};
static_assert(offsetof(CameraEntry, view) == 0x10);
static_assert(offsetof(CameraEntry, jitter) == 0x284);
static_assert(sizeof(CameraEntry) == 0x290);

std::atomic_uint active{};
Frame frame;
OverlayBackend backend;
ComPtr<ID3D11Texture2D> depthCopy;
ComPtr<ID3D11Device> device;
DWORD owner{};
bool valid{};
REL::Relocation<void (*)(std::uint64_t, std::uint32_t)> original;

bool Finite(const Matrix &matrix) {
  for (const auto &row : matrix.m)
    for (float x : row)
      if (!std::isfinite(x))
        return false;
  return true;
}
bool Camera(RE::BSGraphics::State &state, CameraConstants &out,
            float width, float height) {
  auto *player = RE::PlayerCamera::GetSingleton();
  if (!player || !player->cameraRoot)
    return false;
  const auto &entries = state.GetRuntimeData().cameraDataCacheA;
  CameraEntry selected{};
  RE::NiPointer<RE::NiCamera> selectedCamera;
  bool ambiguous = false;
  auto visit = [&](auto &&self, RE::NiAVObject *object, unsigned depth) -> void {
    if (!object || depth > 8 || ambiguous)
      return;
    if (auto *node = object->AsNode()) {
      for (const auto &child : node->GetChildren())
        self(self, child.get(), depth + 1);
      return;
    }
    auto *camera = netimmerse_cast<RE::NiCamera *>(object);
    if (!camera)
      return;
    const auto *bytes = reinterpret_cast<const std::byte *>(entries.data());
    for (std::size_t i = 0; i < entries.size(); ++i) {
      CameraEntry entry;
      std::memcpy(&entry, bytes + i * sizeof(entry), sizeof(entry));
      if (entry.camera != camera)
        continue;
      // Prefer the jittered world view; accept an unjittered-only cache.
      if (selectedCamera && selected.jitter && !entry.jitter)
        continue;
      if (selectedCamera && selected.jitter == entry.jitter) {
        ambiguous = true;
        return;
      }
      selected = entry;
      selectedCamera.reset(camera);
    }
  };
  visit(visit, player->cameraRoot.get(), 0);
  if (!selectedCamera || ambiguous)
    return false;
  Matrix view, projection, unjittered;
  std::memcpy(&view, &selected.view.viewMat, sizeof(view));
  std::memcpy(&projection, &selected.view.projMat, sizeof(projection));
  std::memcpy(&unjittered, &selected.view.projMatrixUnjittered, sizeof(unjittered));
  if (!Finite(view) || !Finite(projection) || !Finite(unjittered) ||
      projection._11 <= 0 ||
      std::abs(projection._22 / projection._11 - width / height) > .03F)
    return false;
  const auto &frustum = selectedCamera->GetRuntimeData2().viewFrustum;
  if (!Terrain::BrushOverlay::ReversedDepth(projection.m, frustum.fNear, frustum.fFar))
    return false;
  const auto position = selectedCamera->world.translate;
  if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
    return false;
  BuildCameraMatrices(view, projection, unjittered, position.x, position.y, position.z, out);
  return true;
}
bool Depth(ID3D11Device *current, ID3D11Texture2D *source,
           D3D11_TEXTURE2D_DESC &desc, DXGI_FORMAT &viewFormat) {
  if (!source)
    return false;
  source->GetDesc(&desc);
  if (!desc.Width || !desc.Height || desc.ArraySize != 1 || desc.MipLevels != 1 ||
      desc.SampleDesc.Count != 1 || !(desc.BindFlags & D3D11_BIND_DEPTH_STENCIL))
    return false;
  ComPtr<ID3D11Device> sourceDevice;
  source->GetDevice(&sourceDevice);
  if (sourceDevice.Get() != current)
    return false;
  switch (desc.Format) {
  case DXGI_FORMAT_R24G8_TYPELESS:
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
    viewFormat = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    return true;
  case DXGI_FORMAT_R32G8X24_TYPELESS:
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    viewFormat = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    return true;
  case DXGI_FORMAT_R32_TYPELESS:
  case DXGI_FORMAT_D32_FLOAT:
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    viewFormat = DXGI_FORMAT_R32_FLOAT;
    return true;
  default:
    return false;
  }
}
void Capture() {
  valid = false;
  if (!active.load(std::memory_order_relaxed))
    return;
  auto *graphics = RE::BSGraphics::Renderer::GetSingleton();
  auto *state = RE::BSGraphics::State::GetSingleton();
  if (!graphics || !state)
    return;
  auto *context = reinterpret_cast<ID3D11DeviceContext *>(graphics->GetRuntimeData().context);
  if (!context)
    return;
  ComPtr<ID3D11Device> current;
  context->GetDevice(&current);
  if (current != device) {
    frame = {};
    depthCopy.Reset();
    device = current;
  }
  auto &depths = graphics->GetDepthStencilData().depthStencils;
  // ENB can leave the post-prepass copy empty. Snapshot the world depth itself
  // here, before later passes can reuse it.
  auto *source = reinterpret_cast<ID3D11Texture2D *>(
      depths[RE::RENDER_TARGET_DEPTHSTENCIL::kMAIN].texture);
  D3D11_TEXTURE2D_DESC desc{};
  DXGI_FORMAT format{};
  if (!Depth(device.Get(), source, desc, format)) {
    return;
  }
  const auto &runtime = state->GetRuntimeData();
  CameraConstants constants{};
  constants.scale[0] = runtime.dynamicResolutionWidthRatio;
  constants.scale[1] = runtime.dynamicResolutionHeightRatio;
  for (unsigned i = 0; i < 2; ++i)
    if (!std::isfinite(constants.scale[i]) || constants.scale[i] <= 0 || constants.scale[i] > 1) {
      return;
    }
  if (!Camera(*state, constants, desc.Width * constants.scale[0], desc.Height * constants.scale[1])) {
    return;
  }
  D3D11_TEXTURE2D_DESC previous{};
  if (depthCopy)
    depthCopy->GetDesc(&previous);
  if (!depthCopy || previous.Width != desc.Width || previous.Height != desc.Height ||
      previous.Format != desc.Format) {
    depthCopy.Reset();
    frame.depth.Reset();
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.CPUAccessFlags = desc.MiscFlags = 0;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &depthCopy))) {
      return;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateShaderResourceView(depthCopy.Get(), &srv, &frame.depth))) {
      depthCopy.Reset();
      return;
    }
  }
  if (!frame.camera) {
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(constants);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device->CreateBuffer(&buffer, nullptr, &frame.camera))) {
      return;
    }
  }
  context->CopyResource(depthCopy.Get(), source);
  context->UpdateSubresource(frame.camera.Get(), 0, nullptr, &constants, 0, 0);
  frame.number = state->GetFrameCount();
  owner = GetCurrentThreadId();
  valid = true;

}
// ---------------------------------------------------------------------------
// Skyrim VR. The camera cache keeps per-eye ViewData/position arrays; view
// matrices are rotation-only and each eye renders relative to its own
// posAdjust. Both eyes share one side-by-side colour and depth target.
struct VRConfig {
  int target{114}; // RENDER_TARGET::kVR_FRAMEBUFFER
  int stage{2};    // 0: after the VR framebuffer blit, 1: before DrawInterface,
                   // 2: onto each eye texture submitted to SteamVR
  int eyes{2};
  bool depthTest{true};
};
const VRConfig &Config() {
  static const VRConfig config = [] {
    VRConfig c;
    const auto ini = (std::filesystem::current_path() / "Data/SkyBuild/VR.ini").string();
    c.target = int(GetPrivateProfileIntA("Preview", "RenderTarget", c.target, ini.c_str()));
    c.stage = int(GetPrivateProfileIntA("Preview", "Stage", c.stage, ini.c_str()));
    c.eyes = std::clamp(int(GetPrivateProfileIntA("Preview", "Eyes", c.eyes, ini.c_str())), 1, 2);
    c.depthTest = GetPrivateProfileIntA("Preview", "DepthTest", 1, ini.c_str()) != 0;
    spdlog::info("VR previews: render target {}, stage {}, {} eye(s), depth test {}.",
                 c.target, c.stage, c.eyes, c.depthTest);
    return c;
  }();
  return config;
}
void Report(std::string_view reason) {
  static std::mutex gate;
  static std::set<std::string, std::less<>> seen;
  std::scoped_lock lock(gate);
  if (seen.emplace(reason).second)
    spdlog::warn("VR preview capture: {}", reason);
}
std::string Describe(ID3D11Texture2D *texture) {
  if (!texture)
    return "none";
  D3D11_TEXTURE2D_DESC d{};
  texture->GetDesc(&d);
  return std::format("{}x{} format {} array {} samples {}", d.Width, d.Height,
                     int(d.Format), d.ArraySize, d.SampleDesc.Count);
}
struct VREntry {
  RE::NiCamera *camera;
  const RE::BSGraphics::ViewData *views;
  std::uint32_t viewCount;
  const RE::NiPoint3 *positions;
  std::uint32_t positionCount;
  bool jitter;
};
VREntry ReadVREntry(const std::byte *entry) {
  // CameraStateData (VR, 0x70): camera, BSTArray<ViewData> at 08,
  // BSTArray<NiPoint3> posAdjust at 20, useJitter at 68. Verified in 1.4.15.
  const auto read = [&](std::size_t offset, auto value) {
    std::memcpy(&value, entry + offset, sizeof(value));
    return value;
  };
  return {read(0x00, static_cast<RE::NiCamera *>(nullptr)),
          read(0x08, static_cast<const RE::BSGraphics::ViewData *>(nullptr)),
          read(0x18, std::uint32_t{}),
          read(0x20, static_cast<const RE::NiPoint3 *>(nullptr)),
          read(0x30, std::uint32_t{}),
          read(0x68, bool{})};
}
std::optional<VREntry> SelectVRCamera(RE::BSGraphics::State &state) {
  auto *player = RE::PlayerCamera::GetSingleton();
  if (!player || !player->cameraRoot)
    return std::nullopt;
  std::set<RE::NiCamera *> cameras;
  auto visit = [&](auto &&self, RE::NiAVObject *object, unsigned depth) -> void {
    if (!object || depth > 8)
      return;
    if (auto *node = object->AsNode()) {
      for (const auto &child : node->GetChildren())
        self(self, child.get(), depth + 1);
      return;
    }
    if (auto *camera = netimmerse_cast<RE::NiCamera *>(object))
      cameras.insert(camera);
  };
  visit(visit, player->cameraRoot.get(), 0);
  const auto &entries = state.GetRuntimeData().cameraDataCacheA;
  const auto *bytes = reinterpret_cast<const std::byte *>(entries.data());
  std::optional<VREntry> selected;
  const auto root = player->cameraRoot->world.translate;
  float bestDistance = std::numeric_limits<float>::max();
  for (std::uint32_t i = 0; i < entries.size(); ++i) {
    const auto entry = ReadVREntry(bytes + i * 0x70);
    if (!entry.camera || !entry.views || entry.viewCount < 2 ||
        !entry.positions || entry.positionCount < 2)
      continue;
    // The eye camera may be parented elsewhere in VR; also accept the cache
    // entry rendering from the player camera's position.
    const auto distance = entry.positions[0].GetDistance(root);
    const bool owned = cameras.contains(entry.camera);
    if (!owned && distance > 256)
      continue;
    const float score = (owned ? 0.F : 1000.F) + (entry.jitter ? 0.F : 1.F) + distance * .001F;
    if (score < bestDistance) {
      bestDistance = score;
      selected = entry;
    }
  }
  return selected;
}
bool CaptureVR(ID3D11DeviceContext *context) {
  valid = false;
  frame.eyes.clear();
  if (!active.load(std::memory_order_relaxed))
    return false;
  auto *graphics = RE::BSGraphics::Renderer::GetSingleton();
  auto *state = RE::BSGraphics::State::GetSingleton();
  if (!graphics || !state || !context)
    return false;
  ComPtr<ID3D11Device> current;
  context->GetDevice(&current);
  if (current != device) {
    frame = {};
    depthCopy.Reset();
    device = current;
  }
  const auto &config = Config();
  if (config.target < 0 || config.target >= RE::RENDER_TARGET::kVRTOTAL) {
    Report("configured render target is out of range");
    return false;
  }
  const auto *target =
      &graphics->GetRuntimeData().renderTargets[0] + config.target;
  auto *rtv = reinterpret_cast<ID3D11RenderTargetView *>(target->RTV);
  auto *colour = reinterpret_cast<ID3D11Texture2D *>(target->texture);
  if (!rtv || !colour) {
    Report(std::format("render target {} has no view", config.target));
    return false;
  }
  D3D11_TEXTURE2D_DESC colourDesc{};
  colour->GetDesc(&colourDesc);
  auto *source = reinterpret_cast<ID3D11Texture2D *>(
      graphics->GetDepthStencilData()
          .depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kMAIN]
          .texture);
  D3D11_TEXTURE2D_DESC desc{};
  DXGI_FORMAT format{};
  if (!Depth(device.Get(), source, desc, format)) {
    Report(std::format("unsupported main depth ({})", Describe(source)));
    return false;
  }
  const auto entry = SelectVRCamera(*state);
  if (!entry) {
    Report("no stereo camera matches the player camera");
    return false;
  }
  static bool described{};
  if (!described) {
    described = true;
    spdlog::info("VR preview target {}: {}; depth: {}; eye 0 position ({:.1f}, "
                 "{:.1f}, {:.1f}), jitter {}.",
                 config.target, Describe(colour), Describe(source),
                 entry->positions[0].x, entry->positions[0].y,
                 entry->positions[0].z, entry->jitter);
  }
  const auto &runtime = state->GetRuntimeData();
  float scale[2]{runtime.dynamicResolutionWidthRatio,
                 runtime.dynamicResolutionHeightRatio};
  for (auto &value : scale)
    if (!std::isfinite(value) || value <= 0 || value > 1)
      value = 1;
  const auto &frustum = entry->camera->GetRuntimeData2().viewFrustum;
  // Depth and colour are side-by-side when twice an eye's aspect fits them.
  const auto eyeAspect = [](const Matrix &projection) {
    return projection._22 / projection._11;
  };
  const auto sideBySide = [&](float width, float height, float aspect) {
    return std::abs(width / (2 * height) - aspect) <
           std::abs(width / height - aspect);
  };
  if (desc.ArraySize != 1) {
    Report("stereo depth is a texture array");
    return false;
  }
  const unsigned eyeCount = unsigned(config.eyes);
  std::vector<CameraConstants> constants(eyeCount);
  std::vector<Eye> eyes(eyeCount);
  for (unsigned eye = 0; eye < eyeCount; ++eye) {
    const auto &view = entry->views[eye];
    Matrix viewMatrix, projection, unjittered;
    std::memcpy(&viewMatrix, &view.viewMat, sizeof(viewMatrix));
    std::memcpy(&projection, &view.projMat, sizeof(projection));
    std::memcpy(&unjittered, &view.projMatrixUnjittered, sizeof(unjittered));
    if (!Finite(viewMatrix) || !Finite(projection) || !Finite(unjittered) ||
        projection._11 <= 0 || projection._22 <= 0) {
      Report("eye matrices are invalid");
      return false;
    }
    if (!Terrain::BrushOverlay::ReversedDepth(projection.m, frustum.fNear,
                                              frustum.fFar)) {
      Report(std::format("eye projection rejected (near {}, far {})",
                         frustum.fNear, frustum.fFar));
      return false;
    }
    const auto aspect = eyeAspect(projection);
    const bool colourSplit = sideBySide(float(colourDesc.Width),
                                        float(colourDesc.Height), aspect);
    const bool depthSplit =
        sideBySide(float(desc.Width), float(desc.Height), aspect);
    const auto &p = entry->positions[eye];
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
      Report("eye position is invalid");
      return false;
    }
    auto &c = constants[eye];
    c.scale[0] = scale[0];
    c.scale[1] = scale[1];
    BuildCameraMatrices(viewMatrix, projection, unjittered, p.x, p.y, p.z, c);
    c.eye[0] = depthSplit ? .5F * float(eye) : 0.F;
    c.eye[1] = depthSplit ? .5F : 1.F;
    c.eye[2] = config.depthTest ? 0.F : 1.F;
    eyes[eye].left = colourSplit ? .5F * float(eye) : 0.F;
    eyes[eye].width = colourSplit ? .5F : 1.F;
  }
  D3D11_TEXTURE2D_DESC previous{};
  if (depthCopy)
    depthCopy->GetDesc(&previous);
  if (!depthCopy || previous.Width != desc.Width ||
      previous.Height != desc.Height || previous.Format != desc.Format) {
    depthCopy.Reset();
    frame.depth.Reset();
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.CPUAccessFlags = desc.MiscFlags = 0;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &depthCopy)))
      return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateShaderResourceView(depthCopy.Get(), &srv,
                                                &frame.depth))) {
      depthCopy.Reset();
      return false;
    }
  }
  static std::array<ComPtr<ID3D11Buffer>, 2> buffers;
  for (unsigned eye = 0; eye < eyeCount; ++eye) {
    ComPtr<ID3D11Device> bufferDevice;
    if (buffers[eye])
      buffers[eye]->GetDevice(&bufferDevice);
    if (!buffers[eye] || bufferDevice != device) {
      buffers[eye].Reset();
      D3D11_BUFFER_DESC buffer{};
      buffer.ByteWidth = sizeof(CameraConstants);
      buffer.Usage = D3D11_USAGE_DEFAULT;
      buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      if (FAILED(device->CreateBuffer(&buffer, nullptr, &buffers[eye])))
        return false;
    }
    context->UpdateSubresource(buffers[eye].Get(), 0, nullptr,
                               &constants[eye], 0, 0);
    eyes[eye].camera = buffers[eye];
  }
  context->CopyResource(depthCopy.Get(), source);
  frame.eyes = std::move(eyes);
  frame.target = rtv;
  frame.number = state->GetFrameCount();
  owner = GetCurrentThreadId();
  valid = true;
  return true;
}
void DrawVR() {
  auto &runtime = RE::BSGraphics::Renderer::GetSingleton()->GetRuntimeData();
  auto *context = reinterpret_cast<ID3D11DeviceContext *>(runtime.context);
  if (CaptureVR(context))
    if (const auto *snapshot = Current()) {
      backend.Draw(context, *snapshot);
      static bool reported{};
      if (!reported) {
        reported = true;
        spdlog::info("VR previews: first stereo draw submitted.");
      }
    }
  Terrain::BrushOverlay::Trace::FrameBoundary();
  EndFrame();
}
REL::Relocation<void (*)(void *)> originalBlit;
// Stage 2: capture at the blit, then draw onto the exact eye textures the game
// submits to the SteamVR compositor.
using SubmitFn = vr::EVRCompositorError (*)(vr::IVRCompositor *, vr::EVREye,
                                            const vr::Texture_t *,
                                            const vr::VRTextureBounds_t *,
                                            vr::EVRSubmitFlags);
SubmitFn originalSubmit{};
bool submitHookAttempted{};
std::atomic_bool submitPending{};
std::unordered_map<ID3D11Texture2D *, ComPtr<ID3D11RenderTargetView>> submitViews;
DXGI_FORMAT ViewFormat(DXGI_FORMAT format) {
  switch (format) {
  case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    return DXGI_FORMAT_R8G8B8A8_UNORM;
  case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    return DXGI_FORMAT_B8G8R8A8_UNORM;
  case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    return DXGI_FORMAT_R10G10B10A2_UNORM;
  case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    return DXGI_FORMAT_R16G16B16A16_FLOAT;
  default:
    return format;
  }
}
void DrawSubmitted(vr::EVREye eye, const vr::Texture_t &submitted,
                   const vr::VRTextureBounds_t *bounds) {
  if (submitted.eType != vr::TextureType_DirectX || !submitted.handle) {
    Report(std::format("submitted eye texture type {} is not Direct3D 11",
                       int(submitted.eType)));
    return;
  }
  if (GetCurrentThreadId() != owner) {
    Report("eye textures are submitted from another thread");
    return;
  }
  if (std::size_t(eye) >= frame.eyes.size())
    return;
  auto *texture = static_cast<ID3D11Texture2D *>(submitted.handle);
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  if (static bool described{}; !described) {
    described = true;
    spdlog::info("VR previews: submitted eye texture {}, bounds {}.",
                 Describe(texture),
                 bounds ? std::format("u {:.2f}-{:.2f} v {:.2f}-{:.2f}",
                                      bounds->uMin, bounds->uMax,
                                      bounds->vMin, bounds->vMax)
                        : "full");
  }
  if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1 ||
      !(desc.BindFlags & D3D11_BIND_RENDER_TARGET)) {
    Report(std::format("submitted eye texture is not drawable ({})",
                       Describe(texture)));
    return;
  }
  auto &view = submitViews[texture];
  if (!view) {
    D3D11_RENDER_TARGET_VIEW_DESC rtv{};
    rtv.Format = ViewFormat(desc.Format);
    rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device->CreateRenderTargetView(texture, &rtv, &view))) {
      submitViews.erase(texture);
      Report("could not create a view of the submitted eye texture");
      return;
    }
  }
  Frame target;
  target.depth = frame.depth;
  target.number = frame.number;
  target.target = view;
  auto span = frame.eyes[std::size_t(eye)];
  span.left = bounds ? std::min(bounds->uMin, bounds->uMax) : 0.F;
  span.width = bounds ? std::abs(bounds->uMax - bounds->uMin) : 1.F;
  span.top = bounds ? std::min(bounds->vMin, bounds->vMax) : 0.F;
  span.height = bounds ? std::abs(bounds->vMax - bounds->vMin) : 1.F;
  target.eyes = {span};
  auto &runtime = RE::BSGraphics::Renderer::GetSingleton()->GetRuntimeData();
  backend.Draw(reinterpret_cast<ID3D11DeviceContext *>(runtime.context), target);
  if (static bool reported{}; !reported) {
    reported = true;
    spdlog::info("VR previews: first draw onto a submitted eye texture.");
  }
}
vr::EVRCompositorError Submit(vr::IVRCompositor *compositor, vr::EVREye eye,
                              const vr::Texture_t *texture,
                              const vr::VRTextureBounds_t *bounds,
                              vr::EVRSubmitFlags flags) {
  if (submitPending.load() && texture && valid)
    DrawSubmitted(eye, *texture, bounds);
  const auto result = originalSubmit(compositor, eye, texture, bounds, flags);
  if (eye == vr::Eye_Right && submitPending.exchange(false))
    EndFrame();
  return result;
}
void InstallSubmitHook() {
  if (submitHookAttempted)
    return;
  auto *compositor = RE::BSOpenVR::GetIVRCompositor();
  if (!compositor)
    return;
  submitHookAttempted = true;
  auto *target = (*reinterpret_cast<void ***>(compositor))[5];
  const auto status = MH_Initialize();
  if ((status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) ||
      MH_CreateHook(target, reinterpret_cast<void *>(&Submit),
                    reinterpret_cast<void **>(&originalSubmit)) != MH_OK ||
      MH_EnableHook(target) != MH_OK) {
    spdlog::error("VR previews: could not hook compositor submission.");
    return;
  }
  spdlog::info("VR previews: hooked compositor eye submission.");
}
void CompleteVRBlit(void *manager) {
  originalBlit(manager);
  const auto stage = Config().stage;
  if (stage == 0) {
    DrawVR();
  } else if (stage == 2) {
    InstallSubmitHook();
    auto &runtime = RE::BSGraphics::Renderer::GetSingleton()->GetRuntimeData();
    submitPending.store(
        originalSubmit &&
        CaptureVR(reinterpret_cast<ID3D11DeviceContext *>(runtime.context)));
    Terrain::BrushOverlay::Trace::FrameBoundary();
  }
}
// ---------------------------------------------------------------------------
void Complete(std::uint64_t a1, std::uint32_t a2) {
  original(a1, a2);
  Capture();
  // The interface target is bound here, before Scaleform draws its menus.
  if (const auto *snapshot = Current()) {
    auto &runtime = RE::BSGraphics::Renderer::GetSingleton()->GetRuntimeData();
    backend.Draw(reinterpret_cast<ID3D11DeviceContext *>(runtime.context),
                 *snapshot);
  }
  Terrain::BrushOverlay::Trace::FrameBoundary();
  EndFrame();
}
}
bool Install() {
  if (REL::Module::IsVR()) {
    if (REL::Module::get().version() != REL::Version(1, 4, 15, 0))
      return false;
    // 35556 (main render) calls the VR framebuffer blit right after
    // UI::DrawInterface and before menus are composited into each eye.
    const auto site = REL::RelocationID(35556, 36555).address() + 0x389;
    const auto blit = REL::Module::get().base() + 0x5BE6D0;
    std::int32_t displacement{};
    std::memcpy(&displacement, reinterpret_cast<void *>(site + 1),
                sizeof(displacement));
    if (*reinterpret_cast<const std::uint8_t *>(site) != 0xE8 ||
        site + 5 + displacement != blit) {
      spdlog::error("Preview world capture: unexpected VR framebuffer blit call");
      return false;
    }
    originalBlit = SKSE::GetTrampoline().write_call<5>(site, CompleteVRBlit);
    // Paused menus render through 38085, which calls the same blit.
    const auto menuSite = REL::RelocationID(38085, 39039).address() + 0x205;
    std::memcpy(&displacement, reinterpret_cast<void *>(menuSite + 1),
                sizeof(displacement));
    if (*reinterpret_cast<const std::uint8_t *>(menuSite) == 0xE8 &&
        menuSite + 5 + displacement == blit)
      SKSE::GetTrampoline().write_call<5>(menuSite, CompleteVRBlit);
    else
      spdlog::warn("Preview world capture: paused-menu blit call differs");
    Config();
    return true;
  }
  const auto version = REL::Module::get().version();
  if (version != REL::Version(1, 5, 97, 0) &&
      version != REL::Version(1, 6, 640, 0) &&
      version != REL::Version(1, 6, 1170, 0) &&
      version != REL::Version(1, 7, 104, 0)) {
    spdlog::error("Preview world capture: unsupported runtime");
    return false;
  }
  const auto address = REL::RelocationID(79947, 82084).address() +
                       (REL::Module::IsSE() ? 0x16F : 0x17A);
  if (*reinterpret_cast<const std::uint8_t *>(address) != 0xE8) {
    spdlog::error("Preview world capture: unexpected completion call");
    return false;
  }
  original = SKSE::GetTrampoline().write_call<5>(address, Complete);
  return true;
}
void SetActive(Consumer consumer, bool enabled) {
  const auto bit = static_cast<unsigned>(consumer);
  if (enabled)
    active.fetch_or(bit, std::memory_order_relaxed);
  else
    active.fetch_and(~bit, std::memory_order_relaxed);
}
const Frame *Current() {
  auto *state = RE::BSGraphics::State::GetSingleton();
  return valid && owner == GetCurrentThreadId() && state &&
                 frame.number == state->GetFrameCount() ? &frame : nullptr;
}
void EndFrame() { valid = false; }
void BeforeInterface() {
  if (REL::Module::IsVR() && Config().stage == 1)
    DrawVR();
}

}
