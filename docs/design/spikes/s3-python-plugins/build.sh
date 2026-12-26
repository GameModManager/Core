#!/bin/bash
# usage: build.sh <S1 work dir> <modorganizer-plugin_python checkout>
set -e
here=$(cd "$(dirname "$0")" && pwd); s1=$(realpath "$1"); src=$(realpath "$2")
work=${WORK:-/var/tmp/uibase-s3}; mkdir -p "$work"
# must be the interpreter PyQt6 was built for
py=$(command -v "${PYTHON:-python3}")
rm -rf "$work/pyplug" && cp -r "$src" "$work/pyplug"
(cd "$work/pyplug" && python3 -I "$here/apply.py")
cmake -S "$here" -B "$work/b" -G Ninja -DCMAKE_CXX_COMPILER=g++-14 -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DPython_EXECUTABLE="$py" \
  -DPYPLUG="$work/pyplug" -DUIBASE_INCLUDE="$s1/uibase/include" -DUIBASE_LIB="$s1/b/libuibase.so" >"$work/cmake.log" \
  || { tail -15 "$work/cmake.log"; exit 1; }
rc=0; timeout 540 cmake --build "$work/b" -- -k 0 -j2 >"$work/build.log" 2>&1 || rc=$?
echo "rc=$rc"; grep -E "error:|undefined reference" "$work/build.log" | sed "s#$work/##g" | sort -u \
  | awk -F'error: ' '{c[$1]++; if(c[$1]<=2) print substr($0,1,190)}' | head -20
exit $rc
