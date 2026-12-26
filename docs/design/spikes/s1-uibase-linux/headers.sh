#!/bin/bash
# which public headers compile on their own (what a plugin author includes)
cd "$(dirname "$0")"
check() {
  h=${1#uibase/include/}
  echo "#include <$h>" | g++-14 -std=c++23 -fsyntax-only -x c++ -fPIC -Iuibase/include \
    $(pkg-config --cflags Qt6Widgets Qt6Network Qt6Qml Qt6Quick Qt6QuickWidgets) - >/dev/null 2>&1 || echo "$h"
}
export -f check
find uibase/include -name '*.h' | xargs -P2 -I{} bash -c 'check {}' | sort > headers.txt
echo "total=$(find uibase/include -name '*.h' | wc -l) failing=$(wc -l < headers.txt)"; cat headers.txt
