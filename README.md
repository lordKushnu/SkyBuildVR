

# SkyBuild

An SKSE plugin for building and terrain editing in Skyrim Special Edition.

SkyBuild includes grid snapping, free placement, terrain sculpting, runtime navmesh generation, custom map markers, and connections between usable objects. Building packs define the available pieces, placement rules, and material costs.

## Building

Requires Visual Studio 2022 with the C++ workload, CMake, Git, and vcpkg.
Set `VCPKG_ROOT` to your vcpkg installation.

```powershell
git clone --recurse-submodules https://github.com/Sokco/SkyBuild.git
cd SkyBuild
cmake --preset build-release-msvc -DDEPLOY_TO_MODS=OFF
cmake --build --preset release-msvc
```

The DLL is written to `build/msvc/Release/SkyBuild.dll`.
Install it to `Data/SKSE/Plugins` alongside the assets from the SkyBuild release.
The ESP, compiled Papyrus scripts, models, and building packs are distributed with the mod; building this repository alone does not produce a complete install.

## Runtime dependencies

- SKSE64 and Address Library for the installed Skyrim runtime.
- Skyrim VR 1.4.15: SKSEVR and VR Address Library for SKSEVR instead.
- Microsoft Visual C++ x64 Redistributable.
- The SkyBuild release assets.

### Skyrim VR

Engine functions missing from the VR Address Library are mapped in `src/VRAddresses.h`. Navmesh generation remains unavailable in VR; its saved data is kept but not applied. Placement and terrain brush previews draw onto each eye texture submitted to SteamVR. `Data/SkyBuild/VR.ini` can override this for troubleshooting; `[Overlay]` values reload while the game runs:

```ini
[Preview]
RenderTarget=114 ; renderer target slot (114 = VR framebuffer)
Stage=2          ; 0 = after the VR framebuffer blit, 1 = before the interface draws, 2 = onto submitted eye textures
Eyes=2           ; 1 = left eye only
DepthTest=1      ; 0 = diagnostics: never hide previews behind scenery

[Overlay]
Attach=LeftHand  ; LeftHand (panel above the left controller) or Head
HandWidthMeters=0.6
HandOffsetUpMeters=0.12
HandOffsetForwardMeters=0.05
WidthMeters=1.2  ; Head mode
DistanceMeters=1.1
HeightOffsetMeters=0.45
PointerTiltDegrees=0 ; tilt the controller pointer ray downward
PixelWidth=1920
PixelHeight=1080
```

In VR the SkyBuild interface is a panel drawn into each eye (it does not use SteamVR overlays, so it also works through OpenComposite). By default it floats above the left controller, facing you; aim the right controller at it (a beam shows where) and pull the trigger to click, including packs, categories, piece cards and the CONTROLS rows (snapping, rotation, fine adjustments, undo/redo and other toggles). The laser and VR cursor are available only while the Construction Hammer is equipped. Placement aims along the right controller's beam, and the right trigger places when the beam is not on the panel. Hold the right grip and move the hand left or right to rotate the piece; the right A button opens fine adjustments (press again to confirm), and its entries can also be clicked with the beam, as can the pack editor's buttons. In the terrain editor, click the Raise or Lower row (Remove/Restore grass for the grass brush) to choose what the right trigger does; the active one is marked "(trigger)". With `Attach=Head`, menus are fixed in front of you where they open and HUD elements follow the headset.

## Source layout

- `src/building`: placement, snapping, previews, and material costs.
- `src/terrain`: density editing, meshing, collision, grass, and brush rendering.
- `src/navmesh`: Recast generation and native navigation updates.
- `src/ui`: menus, pack editing, HUD, and thumbnails.
- `src/activators`, `src/containers`, `src/map-markers`: object interactions.
- `scripts/Source`: Papyrus interfaces and the container weapon rack script.

The main dependencies are CommonLibSSE-NG, Dear ImGui, ImAnim, MC33++, Recast, and Nifly. 

## Licenses

GNU General Public License 3.0 (LICENSE.txt)

SkyBuild - Building and terrain editing for Skyrim Special Edition.
Copyright (C) 2026 sokco816

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program. If not, see <https://www.gnu.org/licenses/>.



Third-party licenses are retained with their sources or copied into the build's `SkyBuild-licenses` directory.
