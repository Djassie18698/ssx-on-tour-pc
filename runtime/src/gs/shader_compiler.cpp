// The shader compiler of the Direct3D renderers: see shader_compiler.hpp.
#include "shader_compiler.hpp"

#ifdef _WIN32
#include "ps2/disc_bundle.hpp"
#include "ps2/os.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3dcompiler.h>

namespace ps2::gs::shader_compiler {

namespace {

const char *wine_version() {
    using Version = const char *(__cdecl *)();
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto version = ntdll ? reinterpret_cast<Version>(reinterpret_cast<void *>(GetProcAddress(ntdll, "wine_get_version"))) : nullptr;
    return version ? version() : nullptr;
}

// Wine marks the DLLs it was built with: this text stands behind the DOS header. It can hand out its own although a file was named.
bool wines_own(HMODULE module) { return std::memcmp(reinterpret_cast<const char *>(module) + sizeof(IMAGE_DOS_HEADER), "Wine builtin DLL", 16) == 0; }

struct Choice {
    decltype(&::D3DCompile) call = &::D3DCompile;
    bool shipped = false;
};

const Choice &choice() {
    static const Choice chosen = [] {
        Choice c;
        if (!under_wine()) return c;
        const std::filesystem::path file = os::path(disc::current_executable_path()).parent_path() / "wine" / "d3dcompiler_47.dll";
        std::error_code error;
        const char *problem = "is not beside the program";
        if (std::filesystem::exists(file, error)) {
            const HMODULE module = LoadLibraryExW(file.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            const auto call = module && !wines_own(module) ? reinterpret_cast<decltype(c.call)>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile"))) : nullptr;
            if (call) c.call = call, c.shipped = true;
            else problem = module ? "was passed over for Wine's own (WINEDLLOVERRIDES?)" : "did not load";
        }
        if (c.shipped) std::fprintf(stderr, "[gs] %s: shaders are compiled by Microsoft's compiler, wine\\d3dcompiler_47.dll\n", system_name().c_str());
        else std::fprintf(stderr, "[gs] %s: wine\\d3dcompiler_47.dll %s, so Wine's own compiler makes the shaders; parts of the picture can be missing\n", system_name().c_str(), problem);
        return c;
    }();
    return chosen;
}

}  // namespace

bool under_wine() {
    static const bool on = wine_version() || os::env("PS2_WINE") == "1";
    return on;
}

std::string system_name() {
    const char *version = wine_version();
    return version ? std::string("Wine ") + version : under_wine() ? "Wine (PS2_WINE=1)" : "Windows";
}

std::string cache_folder(const std::string &folder) {
    if (folder.empty() || !under_wine()) return folder;
    return folder + (choice().shipped ? "/wine-ms" : "/wine-own");
}

bool knows_conservative_depth() { return !under_wine() || choice().shipped; }

long compile(const void *source, std::size_t size, const char *name, const void *macros, const char *entry, const char *target, unsigned flags, void **code, void **errors) {
    const HRESULT result = choice().call(source, size, name, static_cast<const D3D_SHADER_MACRO *>(macros), nullptr, entry, target, flags, 0,
                                         reinterpret_cast<ID3DBlob **>(code), reinterpret_cast<ID3DBlob **>(errors));
    static std::atomic<unsigned> refused{0};
    if (FAILED(result) && refused.fetch_add(1) == 0)
        std::fprintf(stderr, "[gs] the shader compiler refused a shader (%s %s, %08lX): what it draws is missing, up to the whole picture\n", target, entry, static_cast<unsigned long>(result));
    return result;
}

}  // namespace ps2::gs::shader_compiler
#endif
