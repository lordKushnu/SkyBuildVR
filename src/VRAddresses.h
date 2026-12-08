#pragma once

// Skyrim VR 1.4.15 offsets for engine code the VR Address Library does not
// map. Each function was matched instruction-for-instruction against its AE
// 1.7.104 Address Library entry in the running VR image, and the globals by
// identical use within the same native function (VR id 18380).
namespace SkyBuild::VRAddresses {
// Half-float conversions used by grass instance buffers.
inline constexpr REL::VariantID FloatToHalf{18405, 76217, 0x26F3B0};
inline constexpr REL::VariantID HalfToFloat{50149, 76218, 0x8845C0};
// Player landing correction that queries TES::GetLandHeight.
inline constexpr REL::VariantID LandingRecovery{36507, 37507, 0x5ECF20};
inline constexpr std::uintptr_t LandingRecoveryCall = 0xBE3;
// Havok and Skyrim collision construction.
inline constexpr REL::VariantID HavokArrayReserve{56641, 57048, 0xA022C0};
inline constexpr REL::VariantID WeldingSetup{59626, 60310, 0xA93F60};
inline constexpr REL::VariantID RigidBodyCtor{76315, 78147, 0xE0BE20};
inline constexpr REL::VariantID CollisionObjectCtor{76530, 78372, 0xE1A930};
inline constexpr REL::VariantID CompressedMeshWrapper{77559, 79434, 0xE55750};
inline constexpr REL::VariantID MoppWrapper{77768, 79636, 0xE5E580};
inline constexpr REL::VariantID MoppBuild{77775, 79643, 0xE5EA50};
inline constexpr REL::VariantID CompressedMeshCtor{78718, 80696, 0xE96960};
inline constexpr REL::VariantID MoppCompilerInit{78796, 80780, 0xE9D880};
inline constexpr REL::VariantID MoppCompile{78801, 80785, 0xE9D950};
// Grass instance group registration. VR call offsets match SE 1.5.97.
inline constexpr REL::VariantID GrassAddGroup{74595, 76323, 0xD8F080};
inline constexpr REL::VariantID GrassCachedGroup{74606, 76338, 0xD90410};
// Shared 17x17 landscape index buffer wrapper and its CPU index array.
inline constexpr REL::VariantID LandscapeSharedBuffer{514769, 400927, 0x2FC4288};
inline constexpr REL::VariantID LandscapeSharedIndices{514770, 400928, 0x2FC4290};
} // namespace SkyBuild::VRAddresses
