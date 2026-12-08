#!/usr/bin/env bash
# Summary-style build + test driver.
#
# Why this exists: a raw `cmake --build` dumps thousands of lines of output, and
# every line that reaches the agent costs context. This script writes the full log
# to build/last_build.log and prints at most ~15 lines: status, warning count,
# elapsed time, and (only on failure) the first error lines.
#
# Usage:
#   ./build_and_test.sh            # configure + build + ctest
#   ./build_and_test.sh --bench    # ... and run the FFT benchmark afterwards
#   ./build_and_test.sh --clean    # wipe build dir first
#   ./build_and_test.sh --errors   # on failure, print more error context (60 lines)

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="$ROOT/build"
LOG="$BUILD/last_build.log"
JOBS="${JOBS:-8}"
ERROR_LINES=15
RUN_BENCH=0
DO_CLEAN=0

for arg in "$@"; do
  case "$arg" in
    --bench) RUN_BENCH=1 ;;
    --clean) DO_CLEAN=1 ;;
    --errors) ERROR_LINES=60 ;;
    *) echo "unknown option: $arg" >&2; exit 64 ;;
  esac
done

if [[ $DO_CLEAN -eq 1 ]]; then rm -rf "$BUILD"; fi
mkdir -p "$BUILD"
: > "$LOG"

# --- pick generator ----------------------------------------------------------
if command -v ninja >/dev/null 2>&1; then
  GEN="Ninja"
  BUILD_CMD=(cmake --build "$BUILD" --parallel "$JOBS")
else
  GEN="MinGW Makefiles"
  BUILD_CMD=(cmake --build "$BUILD" --parallel "$JOBS")
fi

# --- locate Qt (optional; without it the Qt spike is skipped) ----------------
QT_DIR="${QT_DIR:-}"
if [[ -z "$QT_DIR" ]]; then
  for c in /c/Qt/6.8.3/mingw_64 /c/Qt/6.8.3/msvc2022_64 /c/Qt/6.8*/mingw_64; do
    if [[ -d "$c" ]]; then QT_DIR="$c"; break; fi
  done
fi
CONFIGURE_ARGS=()
if [[ -n "$QT_DIR" ]]; then
  CONFIGURE_ARGS+=("-DCMAKE_PREFIX_PATH=$QT_DIR")
fi

# --- toolchain: MUST match the one Qt was built with -------------------------
# Qt 6.8 的 mingw 包是 msvcrt 运行时；系统里的 WinLibs GCC 是 UCRT。
# 两者堆不同 → 跨 DLL 释放 QByteArray/std::string/QImage 会非法释放。
# 因此只要有 Qt 自带的 MinGW，就强制用它。
MINGW_DIR="${MINGW_DIR:-}"
if [[ -z "$MINGW_DIR" ]]; then
  for c in /c/Qt/Tools/mingw1310_64 /c/Qt/Tools/mingw*_64; do
    if [[ -x "$c/bin/g++.exe" ]]; then MINGW_DIR="$c"; break; fi
  done
fi
STAMP="$BUILD/.toolchain"
WANT_STAMP="qt=${QT_DIR:-none}|mingw=${MINGW_DIR:-system}"
if [[ -f "$STAMP" ]] && [[ "$(cat "$STAMP")" != "$WANT_STAMP" ]] && [[ $DO_CLEAN -eq 0 ]]; then
  echo "toolchain 变了（$(cat "$STAMP") -> $WANT_STAMP），自动清空 build/ 重新配置"
  rm -rf "$BUILD"
  mkdir -p "$BUILD"
  : > "$LOG"
fi

if [[ -n "$MINGW_DIR" ]]; then
  export PATH="$MINGW_DIR/bin:$PATH"
  CONFIGURE_ARGS+=("-DCMAKE_C_COMPILER=$MINGW_DIR/bin/gcc.exe")
  CONFIGURE_ARGS+=("-DCMAKE_CXX_COMPILER=$MINGW_DIR/bin/g++.exe")
fi
# Qt 的 bin 放在 PATH 末尾补运行库（前面已有我们自己的 MinGW）
if [[ -n "$QT_DIR" ]]; then
  export PATH="$PATH:$QT_DIR/bin"
fi

t_start=$SECONDS

if ! cmake -G "$GEN" -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release "${CONFIGURE_ARGS[@]}" >>"$LOG" 2>&1; then
  echo "CONFIGURE FAILED  (see build/last_build.log)"
  grep -m "$ERROR_LINES" -E "CMake Error|error:" "$LOG" | sed 's/^/  /'
  exit 1
fi

if ! "${BUILD_CMD[@]}" >>"$LOG" 2>&1; then
  echo "BUILD FAILED  (see build/last_build.log)"
  grep -m "$ERROR_LINES" -E "error:|Error [0-9]+|undefined reference" "$LOG" | sed 's/^/  /'
  exit 1
fi

WARNS=$(grep -c -E "warning:" "$LOG" || true)
t_build=$((SECONDS - t_start))
printf '%s\n' "$WANT_STAMP" > "$STAMP"

# --- tests -------------------------------------------------------------------
TEST_OUT="$BUILD/last_test.log"
if ctest --test-dir "$BUILD" --output-on-failure >"$TEST_OUT" 2>&1; then
  TESTS=$(grep -E "^100% tests passed|tests passed" "$TEST_OUT" | head -1 | tr -d '\n')
  echo "BUILD OK   warnings=$WARNS  build=${t_build}s  ${TESTS:-tests: ok}"
else
  echo "TESTS FAILED  (see build/last_test.log)"
  grep -E "Failed|\*\*\*|error" "$TEST_OUT" | head -"$ERROR_LINES" | sed 's/^/  /'
  exit 2
fi

# --- optional benchmark ------------------------------------------------------
if [[ $RUN_BENCH -eq 1 && -x "$BUILD/fft_bench.exe" ]]; then
  echo "--- fft_bench ---"
  "$BUILD/fft_bench.exe" 20
elif [[ $RUN_BENCH -eq 1 && -x "$BUILD/fft_bench" ]]; then
  echo "--- fft_bench ---"
  "$BUILD/fft_bench" 20
fi

exit 0
