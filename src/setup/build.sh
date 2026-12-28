#!/bin/bash
# build.sh <parts.txt> <output folder>: cross-builds FO4RTX-Setup.exe with the given list of parts in it (docs/setup-program.md). Takes a few seconds.
set -euo pipefail
S=$(cd "$(dirname "$0")" && pwd); L=$(realpath "${1:?parts.txt}"); mkdir -p "${2:?output folder}"; O=$(realpath "$2")
X=${XWIN_WRAPPERS:-$HOME/Projects/Fallout_4_RTX/dxvk-remix/scripts-common/xwin}; export DXVK_XWIN_ROOT=${DXVK_XWIN_ROOT:-$HOME/toolchains/xwin} PATH=$HOME/toolchains/bin:$PATH
W=$O/work; mkdir -p "$W"; cp "$S/setup.rc" "$S/resource.h" "$S/version.h" "$S/setup.manifest" "$W/"; cp "$L" "$W/parts.txt"
(cd "$W" && "$X/llvm-rc" /nologo /fo setup.res setup.rc)
"$X/clang-cl" /nologo /c /std:c++20 /O2 /MT /EHsc /W4 /WX /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x0A00 "/Fo$W/setup.obj" "$S/setup.cpp"
"$X/lld-link" /nologo /subsystem:windows /manifest:no "/out:$O/FO4RTX-Setup.exe" "$W/setup.obj" "$W/setup.res" \
  kernel32.lib user32.lib gdi32.lib shell32.lib ole32.lib comdlg32.lib uuid.lib comctl32.lib winhttp.lib bcrypt.lib advapi32.lib
ls -la "$O/FO4RTX-Setup.exe"
