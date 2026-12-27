#!/usr/bin/env bash
# Verify warpcc (x64-linux) self-hosting and WarpDB x86_64 parity inside a linux/amd64 container.
# Uses -mno-xsaveopt on stage1/2/3 when running under Apple Rosetta 2 (which implements AVX2/FMA/BMI2
# but omits the supervisor XSAVEOPT CPUID bit).
# Usage: bash scripts/verify_x64_docker.sh [path-to-warpcc-repo]
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WARPCC_DIR="${1:-${WARPCC_REPO_DIR:-$(cd "$REPO_ROOT/.." && pwd)/warpcc}}"

if [ ! -x "$WARPCC_DIR/build/cross-x64-linux" ]; then
  echo "ERROR: missing $WARPCC_DIR/build/cross-x64-linux (run 'make all' in warpcc first)" >&2
  exit 1
fi

mkdir -p "${HOME}/.cache"
TMP_STAGE1="$(mktemp -d "${HOME}/.cache/warpcc_x64_rosetta.XXXXXX")"
trap 'rm -rf "$TMP_STAGE1"' EXIT

echo "=== 0. CROSS-BUILD x64-linux STAGE1 (-mno-xsaveopt for Rosetta AVX2) ==="
(
  cd "$WARPCC_DIR"
  ./build/cross-x64-linux -std=c++23 -O3 -Wall -Wextra -Wno-unused-parameter -Werror \
    -DFTLC_PLUGINS -Iplugins -DFTL_ARCH_X64 -DFTL_OS_LINUX -mno-xsaveopt \
    -Isrc -Ibuild/gen/x64-linux src/unity.cpp -o "$TMP_STAGE1/warpcc"
)

docker run --rm --platform linux/amd64 \
  -v "$REPO_ROOT:/src/warpdb:ro" \
  -v "$WARPCC_DIR:/src/warpcc:ro" \
  -v "$TMP_STAGE1:/stage1:ro" \
  python:3.12-slim bash -euo pipefail -c '
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends g++ make zlib1g-dev >/dev/null

    echo "=== 1. VERIFY WARPCC x64-linux BINARY (NATIVE ROSETTA AVX2) ==="
    cp -a /src/warpcc /tmp/warpcc
    cd /tmp/warpcc
    /stage1/warpcc --version
    /stage1/warpcc --plugins

    echo "=== 2. WARPCC x64-linux STAGE2 == STAGE3 SELF-HOST ==="
    mkdir -p /tmp/s_x64
    /stage1/warpcc -std=c++23 -O3 -Wall -Wextra -Wno-unused-parameter -Werror \
      -DFTLC_PLUGINS -Iplugins -DFTL_ARCH_X64 -DFTL_OS_LINUX -mno-xsaveopt \
      -Isrc -Ibuild/gen/x64-linux src/unity.cpp -o /tmp/s_x64/stage2
    /tmp/s_x64/stage2 -std=c++23 -O3 -Wall -Wextra -Wno-unused-parameter -Werror \
      -DFTLC_PLUGINS -Iplugins -DFTL_ARCH_X64 -DFTL_OS_LINUX -mno-xsaveopt \
      -Isrc -Ibuild/gen/x64-linux src/unity.cpp -o /tmp/s_x64/stage3
    cmp /tmp/s_x64/stage2 /tmp/s_x64/stage3
    echo "X64_LINUX STAGE2 == STAGE3 BIT-EXACT ($(stat -c%s /tmp/s_x64/stage2) bytes)"

    echo "=== 3. WARPCC x64-linux PLUGIN & REGEX TESTS ==="
    /tmp/s_x64/stage2 -std=c++23 -O3 -mno-xsaveopt tests_warpcc/test_warpdb_plugins.cpp -o /tmp/s_x64/test_plugins
    /tmp/s_x64/test_plugins /tmp/s_x64/stage2
    echo "X64_LINUX WARPCC PLUGINS PASSED"

    echo "=== 4. WARPDB x64-linux BUILD & PARITY ==="
    mkdir -p /tmp/warpdb
    cp -a /src/warpdb/Makefile /src/warpdb/pyproject.toml /src/warpdb/setup.py /src/warpdb/LICENSE \
          /src/warpdb/cpp /src/warpdb/src /src/warpdb/tests /tmp/warpdb/
    cd /tmp/warpdb
    make all FTLC=/tmp/s_x64/stage2 CXX_SHARED=g++
    ./build/warpdb --version
    ./build/warpdb --format csv -c "SELECT 20 + 22 AS ans"

    python3 -m pip install -q --no-cache-dir setuptools numpy pyarrow duckdb polars pytest
    python3 -m pip install -q --no-deps --no-build-isolation -e /tmp/warpdb
    WARPDB_WARPCC_BIN=/tmp/s_x64/stage2 WARPDB_FTLC_BIN=/tmp/s_x64/stage2 \
      pytest -q tests/test_m3_tpch_parity.py tests/test_v1_2_plugins.py tests/test_v1_2_regfreq_fma.py
    echo "X64_LINUX WARPDB VERIFICATION PASSED"
  '
