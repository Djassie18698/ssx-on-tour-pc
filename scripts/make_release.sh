#!/usr/bin/env bash
# Makes the release download from your own disc image:
#   bash scripts/make_release.sh v0.97.0 /path/to/disc.iso  ->  dist/SSX-on-Tour-v0.1.0-Windows-x64.zip
# It translates the game again with the recompiler of this commit, builds SSXOnTour.exe with the translated code in it, and packs it with
# recomplauncher.json, a short README and the licenses. Nothing that is a file of the disc goes in: the player's own image is the rest.
# Runs on Windows in Git Bash (the build tools are downloaded into tools/ when they are not on PATH). It is made here and not by GitHub
# Actions, which has no disc image.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
version="${1:-}"; iso="${2:-}"
[[ "$version" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] && [ -f "$iso" ] || { echo "usage: bash scripts/make_release.sh v<major>.<minor>.<patch> <disc image>" >&2; exit 2; }
[ -z "$(git status --porcelain)" ] || { echo "commit your changes first: the release names the commit it was built from" >&2; exit 1; }
commit=$(git rev-parse HEAD)
repo=$(sed -n 's/^ *"repo": "\(.*\)",$/\1/p' recomplauncher.json)
root=$(cygpath -m "$PWD")
name=ssxtour

rm -rf "generated/$name"
# the vector unit programs recorded while playing (games/ssxtour/vu1, vu0) are translated with the game; without them they are interpreted
PS2_PORT_BUILD=0 bash scripts/port.sh "$name" "$iso" --native-only --no-explore --widescreen --pnach assets/ssxtour/60fps.pnach --pnach-section "60 FPS"

portable="$PWD/tools/portable"
[ ! -d "$portable/llvm-mingw" ] || PATH="$PATH:$portable/llvm-mingw/bin:$portable/cmake/bin:$portable/ninja:$portable/python"
# No folder of this PC in the program, and one processor for all: AVX2, never "what this PC has"
compiler=$(cygpath -m "$(dirname "$(dirname "$(command -v clang++)")")")
export CXXFLAGS="-ffile-prefix-map=$root/= -ffile-prefix-map=$compiler/=llvm-mingw/" PS2_AVX2=1
. scripts/cxx.sh
build="build/release-$name"
rm -rf "$build"
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release "${cxx_flags[@]}" -DPS2_GENERATED="$root/generated/$name" -DPS2_PORT_DIR="$root/port/$name" \
  -DPS2_REQUIRE_SDL2=ON -DPS2_GS_PCSX2=ON -DPS2_RELEASE=ON -DPS2_RELEASE_NAME=SSXOnTour > "$build.log" || { tail -30 "$build.log"; exit 1; }
ninja -C "$build" ${PS2_JOBS:+-j$PS2_JOBS} ps2run ps2run_dlls > "$build/ninja.log" || { tail -30 "$build/ninja.log"; exit 1; }

# Microsoft's shader compiler, for Wine and Proton only (runtime/src/gs/shader_compiler.hpp): the redistributable file of the Windows SDK
d3dcompiler="${PS2_D3DCOMPILER:-/c/Program Files (x86)/Windows Kits/10/Redist/D3D/x64/d3dcompiler_47.dll}"
[ -f "$d3dcompiler" ] || { echo "no $d3dcompiler: install the Windows SDK, or name the file in PS2_D3DCOMPILER" >&2; exit 1; }

out="dist/SSXOnTour"
rm -rf "$out"; mkdir -p "$out/licenses" "$out/wine"
cp "$d3dcompiler" "$out/wine/"
cp licenses/d3dcompiler.txt "$out/wine/README.txt"
cp "$build/SSXOnTour.exe" "$build/SDL2.dll" recomplauncher.json "$out/"
cp LICENSE "$out/LICENSE.txt"
cp NOTICE.txt LICENSE-MIT.txt "$out/licenses/"
cp licenses/*.txt "$out/licenses/"
cp runtime/src/ipu/NOTICE "$out/licenses/ipu-tables.txt"
sed -n '/^ *Simple DirectMedia Layer/,/^\*\//p' third_party/sdl2/include/SDL2/SDL.h | sed '$d' > "$out/licenses/SDL2.txt"
cp "$compiler/LICENSE.TXT" "$out/licenses/llvm-mingw.txt"
for f in "$compiler"/x86_64-w64-mingw32/share/mingw32/COPYING*; do cp "$f" "$out/licenses/mingw-w64-$(basename "$f" .txt).txt"; done
for f in pcsx2-gs/3rdparty/*/LICENSE* pcsx2-gs/3rdparty/*/NOTICES* pcsx2-gs/shaderc/LICENSE; do
  cp "$f" "$out/licenses/pcsx2-gs-$(basename "$(dirname "$f")")-$(basename "$f" .txt).txt"
done
sed -e "s|@VERSION@|$version|g" -e "s|@COMMIT@|$commit|g" -e "s|@REPO@|https://github.com/$repo|g" scripts/release_readme.txt | sed 's/$/\r/' > "$out/README.txt"

# Only what is listed above, and no trace of the PC it was built on
files=$(cd "$out" && find . -type f | sed 's|^\./||' | sort)
if bad=$(grep -v -E '^(SSXOnTour\.exe|SDL2\.dll|recomplauncher\.json|README\.txt|LICENSE\.txt|wine/d3dcompiler_47\.dll|wine/README\.txt|licenses/[^/]+\.txt)$' <<< "$files"); then echo "not for a release: $bad" >&2; exit 1; fi
here=$(cygpath -w "$PWD")
for word in "$root" "$here" "${compiler%/}" "${USERNAME:-$(id -un)}" "$(hostname)"; do
  if bad=$(grep -r -l -a -i -F -e "$word" "$out"); then echo "a folder or name of this PC is in: $bad" >&2; exit 1; fi
done
zip="dist/SSX-on-Tour-$version-Windows-x64.zip"
rm -f "$zip"
python=python; command -v python > /dev/null 2>&1 || python=python3
"$python" -I - "$out" "$zip" <<'PY'
import pathlib, sys, zipfile
folder, target = map(pathlib.Path, sys.argv[1:])
with zipfile.ZipFile(target, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for f in sorted(folder.rglob('*')):
        if f.is_file():
            z.write(f, f.relative_to(folder).as_posix())
PY
rm -rf "$out"
echo "$zip: $(wc -l <<< "$files") files, $(wc -c < "$zip") bytes, built from $commit"
