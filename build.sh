#!/usr/bin/env bash
set -euo pipefail

# Put AFL++ and compiled binaries in /tmp so we don't thrash OneDrive/cloud sync
# (HW4 notes say fuzzing/building inside cloud-synced folders kills performance).
# You can override this by running: BUILD_DIR=/some/path ./build.sh
BUILD_DIR="${BUILD_DIR:-/tmp/hw4_build}"
AFL_DIR="${BUILD_DIR}/AFLplusplus"
HW_DIR="$(cd "$(dirname "$0")" && pwd)"

mkdir -p "${BUILD_DIR}"

# First clone and build AFL++
# Using --depth 1 so we don't wait forever downloading the full git history
if [ ! -d "${AFL_DIR}" ]; then
    git clone --depth 1 https://github.com/AFLplusplus/AFLplusplus.git "${AFL_DIR}"
fi

# On macOS, Homebrew LLVM sometimes looks for a missing CommandLineTools SDK path
# unless we explicitly pass -isysroot from xcrun. On Linux this block is skipped.
EXTRA_MAKE_ARGS=()
EXTRA_CFLAGS="-O2 -g -Wall -Wextra"
if [ "$(uname -s)" = "Darwin" ]; then
    SDK_PATH="$(xcrun --show-sdk-path)"
    LLVM_CFG="${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}"
    EXTRA_MAKE_ARGS+=(
        "LLVM_CONFIG=${LLVM_CFG}"
        "CFLAGS=-O3 -funroll-loops -fPIC -isysroot ${SDK_PATH}"
        "CXXFLAGS=-O3 -funroll-loops -fPIC -isysroot ${SDK_PATH}"
        "LDFLAGS=-isysroot ${SDK_PATH}"
    )
    EXTRA_CFLAGS="${EXTRA_CFLAGS} -isysroot ${SDK_PATH}"
fi

# Build core AFL++ tools (afl-fuzz, afl-showmap, etc.)
make -C "${AFL_DIR}" -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu)"

# On macOS, rebuild afl-cc with GNUmakefile.llvm so LLVM-PCGUARD mode works
# otherwise afl-cc complains "no compiler mode available".
# The || true is because make test_build at the end might fail in restricted sandboxes.
if [ "$(uname -s)" = "Darwin" ]; then
    rm -f "${AFL_DIR}/afl-cc"
    make -C "${AFL_DIR}" -f GNUmakefile.llvm "${EXTRA_MAKE_ARGS[@]}" -j"$(sysctl -n hw.ncpu)" || true
fi

AFL_CC="${AFL_DIR}/afl-cc"

# Now compile arith for Part A (coverage instrumentation only, no sanitizers)
make -C "${HW_DIR}" clean
make -C "${HW_DIR}" CC="${AFL_CC}" CFLAGS="${EXTRA_CFLAGS}"
cp "${HW_DIR}/arith" "${BUILD_DIR}/arith_partA"

# Now compile arith for Part B & Part C (coverage + ASAN + UBSAN)
# afl-cc picks up AFL_USE_ASAN and AFL_USE_UBSAN automatically and adds the right flags
make -C "${HW_DIR}" clean
AFL_USE_ASAN=1 AFL_USE_UBSAN=1 make -C "${HW_DIR}" CC="${AFL_CC}" CFLAGS="${EXTRA_CFLAGS}"
cp "${HW_DIR}/arith" "${BUILD_DIR}/arith_partB"

# Now build the Part C grammar-aware custom mutator as a shared library
if [ "$(uname -s)" = "Darwin" ]; then
    MUTATOR_EXT="dylib"
else
    MUTATOR_EXT="so"
fi

# Include AFL++'s include/ dir so custom_mutator.c can find afl-fuzz.h
clang -O2 -Wall -Wextra -fPIC -shared -I"${AFL_DIR}/include" \
    "${HW_DIR}/custom_mutator.c" -o "${BUILD_DIR}/custom_mutator.${MUTATOR_EXT}"

echo "Build complete! Artifacts in ${BUILD_DIR}:"
echo "  - ${AFL_DIR}/afl-fuzz"
echo "  - ${BUILD_DIR}/arith_partA"
echo "  - ${BUILD_DIR}/arith_partB"
echo "  - ${BUILD_DIR}/custom_mutator.${MUTATOR_EXT}"
