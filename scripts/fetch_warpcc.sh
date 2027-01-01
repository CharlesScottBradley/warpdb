#!/usr/bin/env bash
# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
#
# Download and SHA-256-verify pinned warpcc (MIT) or stock FTLC (MIT)
# compiler runtimes declared in deps.env (zero unverified downloads).
#
# Usage:
#   scripts/fetch_warpcc.sh [--mode <warpcc|warpcc-cuda|ftlc>]
#                           [--arch <darwin-arm64|linux-aarch64|linux-x86_64>]
#                           [--prefix <dir>] [--env-file <path/to/deps.env>]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ENV_FILE="${SCRIPT_DIR}/../deps.env"
MODE="warpcc"
OS_ARCH=""
PREFIX="${HOME}/.ftlc"

while [ $# -gt 0 ]; do
  case "$1" in
    --mode)     MODE="$2"; shift 2 ;;
    --arch)     OS_ARCH="$2"; shift 2 ;;
    --prefix)   PREFIX="$2"; shift 2 ;;
    --env-file) ENV_FILE="$2"; shift 2 ;;
    -h|--help)
      sed -n '1,14p' "$0"
      exit 0
      ;;
    *)
      echo "ERROR: unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

if [ -z "${OS_ARCH}" ]; then
  UNAME_S="$(uname -s)"
  UNAME_M="$(uname -m)"
  case "${UNAME_S}:${UNAME_M}" in
    Darwin:arm64)            OS_ARCH="darwin-arm64" ;;
    Linux:aarch64|Linux:arm64) OS_ARCH="linux-aarch64" ;;
    Linux:x86_64|Linux:amd64)  OS_ARCH="linux-x86_64" ;;
    *) echo "ERROR: unsupported platform ${UNAME_S}:${UNAME_M}" >&2; exit 1 ;;
  esac
fi

if [ ! -f "${ENV_FILE}" ]; then
  echo "ERROR: deps manifest not found: ${ENV_FILE}" >&2
  exit 1
fi

# shellcheck source=../deps.env
source "${ENV_FILE}"

case "${OS_ARCH}" in
  darwin-arm64)
    WARPCC_SHA="${WARPCC_SHA256_DARWIN_ARM64}"
    WARPCC_CUDA_SHA=""
    FTLC_SHA="${FTLC_SHA256_DARWIN_ARM64}"
    FTLC_TARGET="a64-macos"
    LIB_EXT="dylib"
    ;;
  linux-aarch64)
    WARPCC_SHA="${WARPCC_SHA256_LINUX_AARCH64}"
    WARPCC_CUDA_SHA="${WARPCC_CUDA_SHA256_LINUX_AARCH64:-}"
    FTLC_SHA="${FTLC_SHA256_LINUX_AARCH64}"
    FTLC_TARGET="a64-linux"
    LIB_EXT="so"
    ;;
  linux-x86_64)
    WARPCC_SHA="${WARPCC_SHA256_LINUX_X86_64}"
    WARPCC_CUDA_SHA="${WARPCC_CUDA_SHA256_LINUX_X86_64:-}"
    FTLC_SHA="${FTLC_SHA256_LINUX_X86_64}"
    FTLC_TARGET="x64-linux"
    LIB_EXT="so"
    ;;
  *)
    echo "ERROR: unsupported --arch '${OS_ARCH}'" >&2
    exit 2
    ;;
esac

verify_sha256() {
  local expected="$1"
  local file="$2"
  if ! [[ "${expected}" =~ ^[0-9a-fA-F]{64}$ ]]; then
    echo "ERROR: invalid SHA-256 pin '${expected}' for ${file}" >&2
    exit 1
  fi
  if command -v sha256sum >/dev/null 2>&1; then
    echo "${expected}  ${file}" | sha256sum -c -
  else
    echo "${expected}  ${file}" | shasum -a 256 -c -
  fi
}

TMPD="$(mktemp -d)"
trap 'rm -rf "${TMPD}"' EXIT

mkdir -p "${PREFIX}/bin" "${PREFIX}/lib" "${PREFIX}/include"

case "${MODE}" in
  warpcc)
    TAR_NAME="warpcc-${WARPCC_TAG}-${OS_ARCH}.tar.gz"
    URL="https://github.com/CharlesScottBradley/warpcc/releases/download/${WARPCC_TAG}/${TAR_NAME}"
    echo "Fetching ${URL}"
    curl -fsSL --retry 3 --retry-delay 2 "${URL}" -o "${TMPD}/${TAR_NAME}"
    verify_sha256 "${WARPCC_SHA}" "${TMPD}/${TAR_NAME}"
    mkdir -p "${TMPD}/unpack"
    tar -xzf "${TMPD}/${TAR_NAME}" -C "${TMPD}/unpack"
    WDIR="$(find "${TMPD}/unpack" -maxdepth 1 -mindepth 1 -type d | head -n 1)"
    if [ -z "${WDIR}" ]; then
      echo "ERROR: archive ${TAR_NAME} did not contain a top-level directory" >&2
      exit 1
    fi
    install -m 755 "${WDIR}/bin/warpcc" "${PREFIX}/bin/warpcc"
    install -m 755 "${WDIR}/lib/libwarpcc.${LIB_EXT}" "${PREFIX}/lib/libwarpcc.${LIB_EXT}"
    install -m 644 "${WDIR}/include/warpcc_jit.h" "${PREFIX}/include/warpcc_jit.h"
    echo "Installed warpcc ${WARPCC_TAG} (FTLC ${FTLC_BASE_VERSION} base) into ${PREFIX}"
    ;;
  warpcc-cuda)
    if [ -z "${WARPCC_CUDA_SHA}" ]; then
      echo "ERROR: warpcc-cuda is only published for Linux (linux-aarch64, linux-x86_64), not ${OS_ARCH}" >&2
      exit 1
    fi
    TAR_NAME="warpcc-cuda-${WARPCC_TAG}-${OS_ARCH}.tar.gz"
    URL="https://github.com/CharlesScottBradley/warpcc/releases/download/${WARPCC_TAG}/${TAR_NAME}"
    echo "Fetching ${URL}"
    curl -fsSL --retry 3 --retry-delay 2 "${URL}" -o "${TMPD}/${TAR_NAME}"
    verify_sha256 "${WARPCC_CUDA_SHA}" "${TMPD}/${TAR_NAME}"
    mkdir -p "${TMPD}/unpack"
    tar -xzf "${TMPD}/${TAR_NAME}" -C "${TMPD}/unpack"
    WDIR="$(find "${TMPD}/unpack" -maxdepth 1 -mindepth 1 -type d | head -n 1)"
    if [ -z "${WDIR}" ]; then
      echo "ERROR: archive ${TAR_NAME} did not contain a top-level directory" >&2
      exit 1
    fi
    install -m 755 "${WDIR}/bin/warpcc-ptx" "${PREFIX}/bin/warpcc-ptx"
    install -m 755 "${WDIR}/lib/libwarpcc_cuda.so" "${PREFIX}/lib/libwarpcc_cuda.so"
    install -m 644 "${WDIR}/include/warpcc_cuda.h" "${PREFIX}/include/warpcc_cuda.h"
    echo "Installed warpcc-cuda ${WARPCC_TAG} (FTLC ${FTLC_BASE_VERSION} base) into ${PREFIX}"
    ;;
  ftlc)
    BIN_NAME="ftlc-${FTLC_TARGET}"
    URL="https://github.com/rysana-os/ftlc/releases/download/${FTLC_BASE_VERSION}/${BIN_NAME}"
    echo "Fetching ${URL}"
    curl -fsSL --retry 3 --retry-delay 2 "${URL}" -o "${TMPD}/${BIN_NAME}"
    verify_sha256 "${FTLC_SHA}" "${TMPD}/${BIN_NAME}"
    install -m 755 "${TMPD}/${BIN_NAME}" "${PREFIX}/bin/ftlc"
    echo "Installed stock FTLC ${FTLC_BASE_VERSION} (${BIN_NAME}) into ${PREFIX}/bin/ftlc"
    ;;
  *)
    echo "ERROR: unsupported --mode '${MODE}' (expected warpcc or ftlc)" >&2
    exit 2
    ;;
esac
