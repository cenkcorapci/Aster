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
# Three nodes of a cluster. The client key and the cluster key differ.
export ASTER_CLUSTER_URL="http://127.0.0.1:$((port + 2))"
export ASTER_CLUSTER_KEY=integration-cluster
seed="127.0.0.1:$((port + 5))"
for n in 1 2 3; do
  datacenter=west
  [[ $n != 3 ]] || datacenter=east
  "$bin" serve --data-dir "$work/n$n" --port "$((port + 1 + n))" --api-key "$ASTER_AUTH_KEY" \
    --cluster-key "$ASTER_CLUSTER_KEY" \
    --node-id "n$n" --cluster-address "127.0.0.1:$((port + 4 + n))" --cluster-seeds "$seed" \
    --datacenter "$datacenter" --rack "rack$n" >"$work/n$n.log" 2>&1 &
  servers+=("$!")
done
trap 'kill "${servers[@]}" 2>/dev/null || true; wait "${servers[@]}" 2>/dev/null || true; rm -rf "$work"' EXIT
# All nodes: one that still joins cannot answer, and the tests use all three.
for url in "$ASTER_URL" "$ASTER_AUTH_URL" "$ASTER_CLUSTER_URL" \
  "http://127.0.0.1:$((port + 3))" "http://127.0.0.1:$((port + 4))"; do
  for _ in $(seq 300); do
    curl -fs "$url/ready" >/dev/null && continue 2
    sleep 0.1
  done
  echo "error: no server at $url; is the port taken? (PORT=...)" >&2
  exit 1
done

# Readiness can open before all nodes have learned the full topology. Each
# peer must report the same three ready voters before the clients make changes.
cluster_ready() {
  local url topology
  local node='"state":"normal","voter":true,"up":true,"ready":true'
  for url in "$ASTER_CLUSTER_URL" "http://127.0.0.1:$((port + 3))" "http://127.0.0.1:$((port + 4))"; do
    topology="$(curl -fs -H "Authorization: Bearer $ASTER_AUTH_KEY" "$url/v1/cluster")" || return 1
    [[ $topology == *'"settled":true'* &&
       $topology == *'"id":"n1"'*"$node"*'"id":"n2"'*"$node"*'"id":"n3"'*"$node"* ]] || return 1
  done
}

for attempt in $(seq 300); do
  cluster_ready && break
  if [[ $attempt == 300 ]]; then
    echo "error: cluster membership did not settle at $ASTER_CLUSTER_URL" >&2
    tail -30 "$work"/n{1,2,3}.log >&2
    exit 1
  fi
  sleep 0.1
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
