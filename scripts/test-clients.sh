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
port="${PORT:-17997}"
# The second server asks for a key.
export ASTER_URL="http://127.0.0.1:$port"
export ASTER_AUTH_URL="http://127.0.0.1:$((port + 1))"
export ASTER_AUTH_KEY=integration-test
"$bin" serve --data-dir "$work/data" --port "$port" >"$work/server.log" 2>&1 &
servers=("$!")
"$bin" serve --data-dir "$work/auth" --port "$((port + 1))" --api-key "$ASTER_AUTH_KEY" \
  >"$work/auth.log" 2>&1 &
servers+=("$!")
# Three nodes of a cluster, with the same key.
export ASTER_CLUSTER_URL="http://127.0.0.1:$((port + 2))"
nodes="n1=127.0.0.1:$((port + 5)),n2=127.0.0.1:$((port + 6)),n3=127.0.0.1:$((port + 7))"
for n in 1 2 3; do
  "$bin" serve --data-dir "$work/n$n" --port "$((port + 1 + n))" --api-key "$ASTER_AUTH_KEY" \
    --node-id "n$n" --cluster-nodes "$nodes" >"$work/n$n.log" 2>&1 &
  servers+=("$!")
done
trap 'kill "${servers[@]}" 2>/dev/null || true; wait "${servers[@]}" 2>/dev/null || true; rm -rf "$work"' EXIT
# All nodes: one that still joins cannot answer, and the tests use all three.
for url in "$ASTER_URL" "$ASTER_AUTH_URL" "$ASTER_CLUSTER_URL" \
  "http://127.0.0.1:$((port + 3))" "http://127.0.0.1:$((port + 4))"; do
  for _ in $(seq 100); do
    curl -fs "$url/ready" >/dev/null && continue 2
    sleep 0.1
  done
  echo "error: no server at $url; is the port taken? (PORT=...)" >&2
  exit 1
done

run() {
  case "$1" in
    python) ASTER_BIN="$bin" python3 -m unittest discover -s clients/python/tests -t clients/python ;;
    go) cd clients/go && go vet ./... && go test -count=1 ./... ;;
    javascript) cd clients/javascript && npm install --no-package-lock --silent && npm run -s build && npm test ;;
    rust)
      cargo test --manifest-path clients/rust/Cargo.toml
      cargo test --manifest-path clients/rust/Cargo.toml --features tls ;;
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
