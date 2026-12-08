#pragma once

namespace SkyBuild::UI {
// CommonLib's cross-runtime IMenu has the 0x30-byte flat layout. Skyrim VR's
// IMenu is 0x40 bytes and its interface renderer reads that tail to choose a
// render surface, so custom menus must reserve and initialize it.
class NativeMenu : public RE::IMenu {
  REX::EnumSet<RE::UI_MENU_Unk09, std::uint32_t> vrSurface{RE::UI_MENU_Unk09::kNone};
  std::byte vrUnk34{1};
  RE::BSFixedString vrMenuName{"N/A"};
};
static_assert(sizeof(NativeMenu) == 0x40);
} // namespace SkyBuild::UI
