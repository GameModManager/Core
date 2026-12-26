#!/bin/bash
# usage: run.sh <S1 work dir> <MO2 plugin checkout> [file to preview]
set -e
here=$(cd "$(dirname "$0")" && pwd); s1=$(realpath "$1"); plugin=$(realpath "$2")
work=${WORK:-/var/tmp/uibase-s2}; mkdir -p "$work/ini"
printf '[General]\nsLanguage=ENGLISH\n' > "$work/ini/Skyrim.ini"
printf '[Display]\niSize W=2560\niSize H=1440\n' > "$work/ini/SkyrimPrefs.ini"
cmake -S "$here" -B "$work/b" -G Ninja -DCMAKE_CXX_COMPILER=g++-14 \
  -DUIBASE_INCLUDE="$s1/uibase/include" -DUIBASE_LIB="$s1/b/libuibase.so" \
  -DPLUGIN_SRC="$plugin/src" >"$work/cmake.log" || { tail -20 "$work/cmake.log"; exit 1; }
cmake --build "$work/b" >"$work/build.log" 2>&1 || { grep -E "error" "$work/build.log" | cut -c1-200 | head -20; exit 1; }
QT_QPA_PLATFORM=offscreen "$work/b/host" "$work/b/libplugin.so" "$work/ini" "$work/window.png" ${3:+"$(realpath "$3")"}
echo "screenshot: $work/window.png"
