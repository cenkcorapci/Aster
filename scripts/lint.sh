#!/usr/bin/env bash
# Checks the sources: formatting (scripts/format.sh --check), ruff for Python,
# and shellcheck for the scripts if it is installed. Run it before every commit.
#
# Usage:
#   ./scripts/lint.sh         report
#   ./scripts/lint.sh --fix   also apply what ruff can fix safely
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

RUFF_VERSION=0.15.12

FIX=()
if [[ "${1:-}" == "--fix" ]]; then
  FIX=(--fix)
elif [[ $# -gt 0 ]]; then
  echo "usage: lint.sh [--fix]" >&2
  exit 2
fi

failed=0
echo "==> format"
./scripts/format.sh --check || failed=1

echo "==> ruff"
pipx run --spec "ruff==${RUFF_VERSION}" ruff check ${FIX[@]+"${FIX[@]}"} . ||
  failed=1

if command -v shellcheck >/dev/null 2>&1; then
  echo "==> shellcheck"
  git ls-files -- '*.sh' | xargs shellcheck --severity=error || failed=1
fi

if [[ $failed -ne 0 ]]; then
  echo "lint failed: run ./scripts/format.sh and fix what is reported" >&2
fi
exit $failed
