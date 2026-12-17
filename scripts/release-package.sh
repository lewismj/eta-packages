#!/usr/bin/env bash
# release-package.sh <duckdb|lightgbm|http|mongodb|highs> <x.y.z> [eta-prefix] [build-dir]
#
# Prepare one package release on Linux (or WSL): set its version, build and
# test it against the Eta SDK, and put its sidecar in dist/. See
# scripts/release-package.cmake. Commit, tag and upload are left to you.
set -euo pipefail
if [ $# -lt 2 ]; then
    echo "usage: $0 <duckdb|lightgbm|http|mongodb|highs> <x.y.z> [eta-prefix] [build-dir]" >&2
    exit 2
fi
script_dir="$(cd "$(dirname "$0")" && pwd)"
args=(-DPACKAGE="$1" -DVERSION="$2")
[ $# -ge 3 ] && args+=(-DETA_PREFIX="$3")
[ $# -ge 4 ] && args+=(-DBUILD_DIR="$4")
exec cmake "${args[@]}" -P "${script_dir}/release-package.cmake"
