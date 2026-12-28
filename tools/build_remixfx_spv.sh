#!/bin/bash
# Compiles a RemixFx effect's passes to the .spv modules shipped beside its .slang, with the same slangc
# arguments the Remix runtime uses (rtx_external_effects.cpp, compileEffect).
#
# Players have no slangc.exe, so the runtime runs the shipped modules even when the .slang is newer, with the
# .slang's parameter list: a .slang change that moves a parameter MUST ship rebuilt modules (2026-12-15: the
# radial blur change shipped without them and the old shader read every later parameter one slot off).
#
# Usage: tools/build_remixfx_spv.sh rtx-remix/remix-shaders/fo4_imagespace.remixfx.slang [more.slang ...]
# Needs the Remix packman slangc (Windows build) and Wine; run outside the command sandbox (wineserver).
# SLANGC overrides the compiler path.
set -euo pipefail
export PATH=$HOME/toolchains/bin:$PATH WINEPREFIX=${WINEPREFIX:-$HOME/toolchains/wine-dxvk-remix}
SLANGC=${SLANGC:-$HOME/toolchains/packman-cache/chk/rtx-remix-slang/slang-2025.10.4-39-g496fab196-win64-remix/slangc.exe}
[ $# -ge 1 ] || { echo "usage: $0 effect.remixfx.slang ..." >&2; exit 2; }
[ -f "$SLANGC" ] || { echo "slangc not found: $SLANGC" >&2; exit 2; }

winpath() { echo "Z:$(realpath "$1" | sed 's|/|\\|g')"; }

for src in "$@"; do
    src=$(realpath "$src")
    dir=$(dirname "$src")
    id=$(basename "$src" .remixfx.slang)
    # Texture indices in declaration order (the manifest's order), as -DREMIXFX_TEX_<id>=<index>.
    mapfile -t textures < <(sed -n 's|^//! remixfx texture\.\([A-Za-z0-9_]*\)[ .=].*|\1|p' "$src" | awk '!seen[$0]++')
    defines=()
    for i in "${!textures[@]}"; do defines+=("-DREMIXFX_TEX_${textures[$i]}=$i"); done
    mapfile -t entries < <(sed -n 's|^//! remixfx pass\.[A-Za-z0-9_]* *= *entry \([A-Za-z0-9_]*\).*|\1|p' "$src")
    [ ${#entries[@]} -gt 0 ] || entries=(main)
    for entry in "${entries[@]}"; do
        out="$dir/$id.remixfx.$entry.spv"
        tmp="$out.tmp"
        rm -f "$tmp"
        timeout 300 wine "$SLANGC" -entry "$entry" -target spirv -zero-initialize -emit-spirv-directly \
            -matrix-layout-column-major -fvk-use-scalar-layout -D__SLANG__ "${defines[@]}" \
            -I "$(winpath "$dir")" -o "$(winpath "$dir")\\$id.remixfx.$entry.spv.tmp" "$(winpath "$src")" 2>&1 \
            | grep -v '^[0-9a-f]*:fixme:' || true
        [ -s "$tmp" ] || { echo "FAILED: $id $entry" >&2; exit 1; }
        mv -f "$tmp" "$out"
        echo "built $out ($(stat -c %s "$out") bytes)"
    done
done
