#!/bin/bash
# Full build with tests and plugin API v3 on a machine with Qt 6.4 (agent
# containers). Patches a throwaway copy only. Usage: build-container.sh [workdir]
repo=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
work=${1:-/tmp/gmm-build}
mkdir -p "$work" && rsync -a --delete --exclude .git --exclude build "$repo/" "$work/src/"
cd "$work/src" || exit 1
sed -i 's/\.assign(\([^,]*\), \([^)]*\))/.fill(\2, \1)/' src/ui/widgets/mod_list_sort_proxy.cpp
sed -i 's/QTimeZone::UTC)/QTimeZone::utc())/g' src/ui/modinfo/source_panels/loverslab_source_panel.cpp
sed -i 's/Qt6 6\.7/Qt6 6.4/' CMakeLists.txt
rm -f ../b/CMakeCache.txt
launcher=$(command -v ccache)
# the interpreter the distribution's PyQt6 was built for
python=$(for p in /usr/bin/python3.*[0-9] /usr/bin/python3; do
  "$p" -c "import PyQt6.sip" 2>/dev/null && echo "$p" && break; done)
cmake -S . -B ../b -G Ninja -DGMM_BUILD_TESTS=ON -DGMM_PLUGIN_API_V3=ON \
  -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14 \
  -DCMAKE_CXX_COMPILER_LAUNCHER="$launcher" \
  ${python:+-DPython3_EXECUTABLE="$python"} >../cmake.log 2>&1 ||
  { echo cmake failed; tail -15 ../cmake.log; exit 1; }
cmake --build ../b -- -k 0 -j2 >../build.log 2>&1
rc=$?
echo "rc=$rc failed=$(grep -c '^FAILED' ../build.log)"
grep -E "error:" ../build.log | sort -u | cut -c1-220 | head -20
exit $rc
