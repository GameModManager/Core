#!/bin/bash
# Fetch pinned upstream sources, build every spike and run its tests.
# usage: run_all.sh [work dir]     PYTHON must be the interpreter PyQt6 was built for.
# Ubuntu 24.04 packages: g++-14 ninja-build ccache qt6-base-dev qt6-declarative-dev
#   libspdlog-dev pybind11-dev python3-dev python3-pyqt6 python3-pyqt6.sip
#   sip-tools pyqt6-dev-tools python3-psutil python3-vdf
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
work=$(mkdir -p "${1:-/var/tmp/uibase-spikes}" && cd "${1:-/var/tmp/uibase-spikes}" && pwd)
export PYTHON=${PYTHON:-python3.12}

fetch() {  # name repo commit
  [ -d "$work/src/$1" ] && return
  git init -q "$work/src/$1"
  git -C "$work/src/$1" fetch -q --depth 1 "https://github.com/ModOrganizer2/$2" "$3"
  git -C "$work/src/$1" checkout -q FETCH_HEAD
}
step() { echo; echo "== $*"; }

step "upstream sources"
while read -r name repo commit; do fetch "$name" "$repo" "$commit"; done <<'PINS'
plugin_python modorganizer-plugin_python baf09209f51566a39c6247ed93999ae54a6046df
basic_games modorganizer-basic_games f1207d6398fbb4adda281f2bd5c563105391baaf
preview_base modorganizer-preview_base a8b2c5137d6b011275ea6f113a930b3481331cde
PINS
if [ ! -d "$work/src/separator" ]; then
  git init -q "$work/src/separator"
  git -C "$work/src/separator" fetch -q --depth 1 https://github.com/wowvain-dev/mo2-separator-overhaul 7fddb80328abfdbe7ebe743110b6242a84c88e3a
  git -C "$work/src/separator" checkout -q FETCH_HEAD
fi

step "S1: uibase (now external/uibase)"
printf 'cmake_minimum_required(VERSION 3.22)\nproject(u CXX)\nset(GMM_BUILD_TESTS ON)\nenable_testing()\nadd_subdirectory(%s u)\n' \
  "$here/../../../external/uibase" >"$work/CMakeLists.txt"
cmake -S "$work" -B "$work/u" -G Ninja -DCMAKE_CXX_COMPILER=g++-14 >"$work/uibase-cmake.log"
cmake --build "$work/u" >"$work/uibase-build.log" || { grep error "$work/uibase-build.log" | head; exit 1; }
QT_QPA_PLATFORM=offscreen "$work/u/u/uibase_port_test" | tail -2
# S2 and S3 take the include dir and library from here
mkdir -p "$work/s1/uibase" "$work/s1/b"
ln -sfn "$(realpath "$here/../../../external/uibase/include")" "$work/s1/uibase/include"
ln -sfn "$work/u/u/libuibase.so" "$work/s1/b/libuibase.so"

step "S2: MO2 preview plugin"
echo "preview test" >"$work/sample.txt"
WORK="$work/s2" "$here/s2-mo2-tool-plugin/run.sh" "$work/s1" "$work/src/preview_base" "$work/sample.txt"

step "S3: Python plugins"
WORK="$work/s3" "$here/s3-python-plugins/build.sh" "$work/s1" "$work/src/plugin_python"
"$here/s3-python-plugins/test.sh" "$work/s3" "$work/src/basic_games"

step "S4: separator overhaul"
QT_QPA_PLATFORM=offscreen PYTHONDONTWRITEBYTECODE=1 PYTHONPATH="$work/s3/b" \
  "$PYTHON" "$here/s4-separator-overhaul/harness.py" "$work/src/separator" "$work/s4.png"
