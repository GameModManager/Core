#!/bin/bash
# usage: test.sh <S3 work dir> <modorganizer-basic_games checkout>
set -e
here=$(cd "$(dirname "$0")" && pwd); work=$(realpath "$1")
mkdir -p "$work/run" && rm -rf "$work/run/basic_games" && cp -r "$(realpath "$2")" "$work/run/basic_games"
cd "$work/run"
PYTHONDONTWRITEBYTECODE=1 QT_QPA_PLATFORM=offscreen \
  PYTHONPATH="$work/b:$here/linux_shims:$work/run" \
  "${PYTHON:-python3}" -c 'from PyQt6.QtWidgets import QApplication; app = QApplication([])
import sys, unittest; sys.path.insert(0, "'"$here"'/tests")
unittest.main(module="test_prefix", argv=["test"])'
