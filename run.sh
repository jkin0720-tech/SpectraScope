#!/usr/bin/env bash
# 统一的运行环境包装。
#
# 为什么需要它：Qt 6.8 的 mingw 二进制是 msvcrt 运行时，而系统 PATH 里的 WinLibs GCC 是 UCRT。
# 两者堆不同，运行时若加载错了 libstdc++ / libgcc，任何跨 DLL 释放（QByteArray、std::string、
# QImage）都会 "Invalid address specified to RtlFreeHeap" 直接崩。所以：
#   1) 构建时用 Qt 自带的 MinGW 13.1（build_and_test.sh 已强制）
#   2) 运行时也必须让 C:/Qt/Tools/mingw1310_64/bin 排在 PATH 最前面
#
# 用法：
#   ./run.sh ./build/waterfall_ring.exe --seconds 10 --file testdata/iridium_demo.sigmf-meta
#   ./run.sh ./build/inspect.exe testdata/iridium_demo.sigmf-meta
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MINGW_BIN="${MINGW_BIN:-/c/Qt/Tools/mingw1310_64/bin}"
QT_BIN="${QT_BIN:-/c/Qt/6.8.3/mingw_64/bin}"

if [[ ! -d "$MINGW_BIN" ]]; then
  echo "找不到 Qt 配套的 MinGW：$MINGW_BIN（Git Bash 里 PATH 必须用 /c/... 形式，C:/... 会被忽略）" >&2
  echo "请先执行: python -m aqt install-tool windows desktop tools_mingw1310 -O C:/Qt" >&2
  exit 1
fi

export PATH="$MINGW_BIN:$PATH:$QT_BIN"
cd "$ROOT"
exec "$@"
