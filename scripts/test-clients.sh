#!/usr/bin/env bash
# Runs the client tests against a real server, all languages in parallel.
#
# Usage: ./scripts/test-clients.sh [python go javascript rust jvm]
# Needs the toolchain of each language. ASTER_BIN overrides the server binary.
# The C++ client is covered by `bazel test //clients/cpp/...`.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

bin="${ASTER_BIN:-$PWD/bazel-bin/aster/cli/aster}"
[[ -x "$bin" ]] || { echo "error: no server binary; bazel build //aster/cli:aster" >&2; exit 1; }
langs=("$@")
[[ $# -gt 0 ]] || langs=(python go javascript rust jvm)

work="$(mktemp -d)"
"$bin" serve --data-dir "$work/data" --port "${PORT:-18999}" >"$work/server.log" 2>&1 &
server=$!
trap 'kill "$server" 2>/dev/null || true; rm -rf "$work"' EXIT
export ASTER_URL="http://127.0.0.1:${PORT:-18999}"
for _ in $(seq 50); do
  curl -fsS "$ASTER_URL/health" >/dev/null 2>&1 && break
  sleep 0.1
done
curl -fsS "$ASTER_URL/health" >/dev/null

run() {
  case "$1" in
    python) ASTER_BIN="$bin" python3 -m unittest discover -s clients/python/tests -t clients/python ;;
    go) cd clients/go && go vet ./... && go test -count=1 ./... ;;
    javascript) cd clients/javascript && npm install --no-package-lock --silent && npm run -s build && npm test ;;
    rust) cargo test --manifest-path clients/rust/Cargo.toml ;;
    jvm) mvn -q -B -f clients/pom.xml verify ;;
    *) echo "unknown client $1" >&2; return 2 ;;
  esac
}

pids=()
for l in "${langs[@]}"; do
  (set -e; run "$l") >"$work/$l.log" 2>&1 &
  pids+=("$!")
done
failed=0
for i in "${!langs[@]}"; do
  if wait "${pids[$i]}"; then
    echo "PASS ${langs[$i]}"
  else
    failed=1
    echo "FAIL ${langs[$i]}"
    tail -40 "$work/${langs[$i]}.log"
  fi
done
exit "$failed"
