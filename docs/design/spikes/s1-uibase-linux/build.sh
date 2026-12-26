#!/bin/bash
# usage: ./build.sh [lines]  -- incremental build (keep going), prints a short error summary
export CCACHE_SLOPPINESS=pch_defines,time_macros
cd "$(dirname "$0")"
[ -f b/build.ninja ] || cmake -S . -B b -G Ninja -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER=g++-14 >cmake.log 2>&1 || { tail -15 cmake.log; exit 1; }
timeout 540 cmake --build b -- -k 0 -j3 >build.log 2>&1; rc=$?
echo "rc=$rc failed_units=$(grep -c '^FAILED' build.log) (124 = timed out, run again)"
grep -E "error:|fatal error:|undefined reference" build.log | sed "s#$PWD/##g; s/:[0-9]\+:[0-9]\+:/:/" | sort -u \
 | awk -F': (fatal )?error: ' '{c[$1]++; if(c[$1]<=3) print $1": "substr($2,1,110)}' | head -${1:-40}
echo "--- first error per failed unit"
awk '/^FAILED:/{u=$2; seen=0} /error:/ && u && !seen {print u": "$0; seen=1}' build.log | sed "s#$PWD/##g; s#CMakeFiles/uibase.dir/##; s#uibase_autogen/[A-Z0-9]*/../../../##" | cut -c1-200
