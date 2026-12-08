#pragma once

namespace SkyBuild::RuntimeSupport {
// The VR Address Library does not map the native navmesh functions this
// feature binds. Resolving one aborts the game, so every entry point must check
// before touching native code.
[[nodiscard]] inline bool NativeNavmesh() { return !REL::Module::IsVR(); }
} // namespace SkyBuild::RuntimeSupport
