#!/usr/bin/env bash
# Formats the C++ and Python sources, or with --check only says what is not
# formatted. clang-format and ruff come from PyPI at fixed versions, so that
# everybody gets the same result.
#
# Usage:
#   ./scripts/format.sh           rewrite files
#   ./scripts/format.sh --check   exit 1 if a file would change
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

CLANG_FORMAT_VERSION=19.1.7
RUFF_VERSION=0.15.12

CHECK=0
if [[ "${1:-}" == "--check" ]]; then
  CHECK=1
elif [[ $# -gt 0 ]]; then
  echo "usage: format.sh [--check]" >&2
  exit 2
fi

if ! command -v pipx >/dev/null 2>&1; then
  echo "error: pipx is required (https://pipx.pypa.io)" >&2
  exit 1
fi

clang_format() {
  pipx run --spec "clang-format==${CLANG_FORMAT_VERSION}" clang-format "$@"
}
ruff() {
  pipx run --spec "ruff==${RUFF_VERSION}" ruff "$@"
}

# Generated Thrift code is listed in .clang-format-ignore.
cpp_files() {
  git ls-files -- '*.cc' '*.h' '*.cpp' '*.ino' | grep -v '^third_party/'
}

failed=0
if [[ $CHECK -eq 1 ]]; then
  cpp_files | xargs pipx run --spec "clang-format==${CLANG_FORMAT_VERSION}" \
    clang-format --dry-run --Werror || failed=1
  ruff format --check . || failed=1
else
  cpp_files | xargs pipx run --spec "clang-format==${CLANG_FORMAT_VERSION}" \
    clang-format -i
  ruff format .
fi
exit $failed
