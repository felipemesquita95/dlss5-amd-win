#!/usr/bin/env bash
# Build do pacote Windows no proprio Windows, via MSYS2 (sem Linux/WSL).
# Uso (de qualquer terminal):  S:\msys64\usr\bin\bash.exe -lc "bash /s/mods/src/DLSSNR-AMD/build_win.sh"
#
# O que este script resolve em relacao ao build original (feito para Ubuntu):
#   - idioma: o linker em portugues quebrava o vulkan_lazy.sh, que procura mensagens em ingles -> LC_ALL=C
#   - nomes do Ubuntu para o gcc 32 bits com threads posix (/usr/bin/i686-w64-mingw32-{gcc,g++}-posix):
#     apelidos para o gcc 32 bits do MSYS2 (/mingw32/bin), com o PATH que ele precisa para achar as DLLs dele
#   - dependencias: fetch_deps_win.sh (glslang e Slang em versao Windows, mesmas versoes)
# Pacotes MSYS2 necessarios:
#   mingw-w64-cross-gcc mingw-w64-cross-binutils mingw-w64-cross-crt mingw-w64-cross-headers
#   mingw-w64-cross-winpthreads mingw-w64-i686-gcc mingw-w64-x86_64-spirv-cross
#   gcc cmake ninja zip unzip p7zip python git curl diffutils
set -euo pipefail
cd -- "$(dirname -- "$0")"
export LC_ALL=C LANG=C
export PATH=/opt/bin:/mingw64/bin:$PATH

for t in gcc g++; do
    shim=/usr/bin/i686-w64-mingw32-$t-posix
    if [[ ! -x $shim ]]; then
        printf '#!/bin/sh\nPATH=/mingw32/bin:$PATH exec /mingw32/bin/%s "$@"\n' "$t" > "$shim"
        chmod +x "$shim"
    fi
done

[[ -d toolchain/glslang && -d artifacts/ref/dxvk-ge11-7 ]] || bash fetch_deps_win.sh --windows
bash windows/build/build_package.sh "$@"
