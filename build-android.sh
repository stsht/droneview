#!/usr/bin/env bash
#
# Android arm64-v8a build (Termux host-clang or standard Linux NDK toolchain).
#
#   ./build-android.sh            configure + build
#   ./build-android.sh --clean    wipe the build directory first
#   ./build-android.sh -j 4       override parallelism (default 2)
#
# Environment:
#   ANDROID_NDK   NDK root (default: ~/android-ndk-r28c)

set -euo pipefail
cd "$(dirname "$0")"

BUILD_DIR="${BUILD_DIR:-build-android}"
JOBS="${JOBS:-2}"
CLEAN=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        -j|--jobs) JOBS="${2:?missing value for $1}"; shift 2 ;;
        -j*) JOBS="${1#-j}"; shift ;;
        --clean) CLEAN=1; shift ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

NDK="${ANDROID_NDK:-${ANDROID_NDK_HOME:-$HOME/android-ndk-r28c}}"
if [[ ! -f "$NDK/source.properties" ]]; then
    echo "error: Android NDK not found at '$NDK'" >&2
    echo "Set ANDROID_NDK or ANDROID_NDK_HOME to the NDK directory." >&2
    exit 1
fi

# Termux cannot execute the NDK's x86_64 host compiler, so keep the existing
# host-clang toolchain there. GitHub-hosted Linux runners use the official
# Android NDK CMake toolchain.
if [[ "${DRONEVIEW_USE_HOSTCLANG:-0}" == "1" ]] || [[ "$(uname -o 2>/dev/null || true)" == "Android" ]]; then
    TOOLCHAIN_FILE="cmake/toolchain-android-hostclang.cmake"
    EXTRA_CMAKE_ARGS=()
else
    TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake"
    EXTRA_CMAKE_ARGS=(-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-23)
fi

if [[ ! -f "$TOOLCHAIN_FILE" ]]; then
    echo "error: Android toolchain file not found: '$TOOLCHAIN_FILE'" >&2
    exit 1
fi

if [[ "$CLEAN" == 1 ]]; then
    rm -rf "$BUILD_DIR"
fi

cmake -B "$BUILD_DIR" -S . \
    -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_FILE" \
    -DANDROID_NDK="$NDK" \
    -DAPP_TARGET_ANDROID=TRUE \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    "${EXTRA_CMAKE_ARGS[@]}"

cmake --build "$BUILD_DIR" --target droneview -j"$JOBS"

if command -v patchelf >/dev/null 2>&1; then
    [[ -f "$BUILD_DIR/libcstatic.so" ]] && \
        patchelf --set-rpath '$ORIGIN' "$BUILD_DIR/libcstatic.so"
fi

# Strip debug metadata so the deployed .so stays small. This only removes
# .debug_*, .symtab and .strtab; code, data, .dynsym and exported symbols are
# untouched. An unstripped copy is kept for crash/symbol analysis.
if [[ -f "$BUILD_DIR/libcstatic.so" ]]; then
    STRIP_BIN="$(command -v llvm-strip || command -v strip || true)"
    if [[ -n "$STRIP_BIN" ]]; then
        cp -f "$BUILD_DIR/libcstatic.so" "$BUILD_DIR/libcstatic.unstripped.so"
        before="$(stat -c %s "$BUILD_DIR/libcstatic.so")"
        "$STRIP_BIN" --strip-unneeded "$BUILD_DIR/libcstatic.so"
        after="$(stat -c %s "$BUILD_DIR/libcstatic.so")"
        printf '==> stripped: %s -> %s bytes\n' "$before" "$after"
    else
        echo "warning: llvm-strip/strip not found; library left unstripped" >&2
    fi
fi

echo "==> artifact"
printf '    %-55s %s\n' "$BUILD_DIR/libcstatic.so" "$(du -h "$BUILD_DIR/libcstatic.so" | cut -f1)"
echo "==> deploy libcstatic.so into lib/arm64-v8a/ (no libc++_shared.so needed)"
