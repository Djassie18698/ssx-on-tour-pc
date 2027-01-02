// Which shader compiler the Direct3D renderers use (shader_compiler.cpp). Windows only.
//
// Both renderers compile their shaders while the game runs, with D3DCompile of d3dcompiler_47.dll. On Windows that is Microsoft's. Wine and
// Proton bring a replacement of their own, which does not take every shader. A refused shader only means that what it draws is left out, so the
// game goes on, with sound, and the picture stays black. A release therefore carries Microsoft's redistributable DLL in the folder "wine"
// beside the program; it is loaded under Wine and Proton only, and Windows keeps using its own. Should that DLL not load, PCSX2's renderer does
// with Wine's own: its shaders keep clear of what that one lacks (GE-Proton11-20: Load of a StructuredBuffer; SV_DepthLessEqual, see below).
#pragma once

#ifdef _WIN32
#include <cstddef>
#include <string>

namespace ps2::gs::shader_compiler {

bool under_wine();  // Wine or Proton (PS2_WINE=1 on Windows, for tests: as if)
std::string system_name();  // "Windows" or "Wine 11.0"
std::string cache_folder(const std::string &folder);  // where its shaders are kept: what another compiler made under Wine is never read back

// Whether the compiler knows SV_DepthLessEqual, a hint that lets the card skip hidden pixels earlier. Wine's own does not: plain SV_Depth then.
bool knows_conservative_depth();

// D3DCompile, its flags and results, for <d3dcompiler.h>'s types.
long compile(const void *source, std::size_t size, const char *name, const void *macros, const char *entry, const char *target, unsigned flags, void **code, void **errors);

}  // namespace ps2::gs::shader_compiler
#endif
