#!/usr/bin/env bash
set -euo pipefail

# Single-command reproducible WarpDB benchmark and verification runner.
# Usage: bash bench/reproduce_all.sh [--scales 1,10] [--out-dir results_local]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${REPO_ROOT}"

SCALES="1,10"
OUT_DIR="results_repro"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --scales) SCALES="$2"; shift 2 ;;
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    *) echo "Unknown argument: $1" >&2; exit 2 ;;
  esac
done

PYTHON_BIN="${PYTHON_BIN:-}"
if [[ -z "${PYTHON_BIN}" ]]; then
  if [[ -x "${REPO_ROOT}/.venv/bin/python" ]]; then
    PYTHON_BIN="${REPO_ROOT}/.venv/bin/python"
  else
    PYTHON_BIN="$(command -v python3)"
  fi
fi

UNAME_S="$(uname -s | tr '[:upper:]' '[:lower:]')"
UNAME_M="$(uname -m)"
TAG="${UNAME_S}_${UNAME_M}"
mkdir -p "${OUT_DIR}"

echo "=== [1/4] Building WarpDB native C++23 CLI and libwarpdb ==="
make clean
make all
./build/warpdb --version

echo "=== [2/4] Running full pytest suite ==="
"${PYTHON_BIN}" -m pytest -q

echo "=== [3/4] Running official 22-query TPC-H shootout (scales=${SCALES}) ==="
"${PYTHON_BIN}" bench/run_tpch_shootout.py --scales "${SCALES}" --out "${OUT_DIR}/tpch_${TAG}.json"

echo "=== [4/4] Running ecosystem shootout (httpfs/S3, pgwire, 20M UDAF, SHM IPC) ==="
"${PYTHON_BIN}" bench/run_m8_ecosystem_bench.py --out "${OUT_DIR}/ecosystem_${TAG}.json"

echo "=== Complete: results saved under ${OUT_DIR}/ ==="
