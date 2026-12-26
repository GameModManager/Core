#!/bin/bash
# usage: UIBASE=/path/to/ModOrganizer2/uibase ./fresh.sh [summary lines]
# Copies pristine upstream (tested at edc09d3), applies the port, builds.
set -e
here=$(cd "$(dirname "$0")" && pwd)
work=${WORK:-/var/tmp/uibase-s1}
rm -rf "$work" && mkdir -p "$work"
cp -r "${UIBASE:?set UIBASE to an upstream uibase checkout}" "$work/uibase"
cp -r "$here"/{CMakeLists.txt,build.sh,headers.sh,tests} "$work/"
(cd "$work/uibase" && python3 -I "$here/port/apply.py" && cp "$here"/port/*.cpp src/)
"$work/build.sh" "$@"
