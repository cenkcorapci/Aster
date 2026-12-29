#!/usr/bin/env bash
# Runs the tutorials against a server binary, with this repository's clients.
#   ASTER_BIN=path/to/aster ./tutorials/test.sh        without rag
#   VLLM_URL=http://127.0.0.1:8000 ./tutorials/test.sh all
set -euo pipefail
cd "$(dirname "$0")"
repo=$(cd .. && pwd)
bin=${ASTER_BIN:-$repo/bazel-bin/aster/cli/aster}
port=${PORT:-18690}
export ASTER_URL=http://127.0.0.1:$port
work=$(mktemp -d)
"$bin" serve --data-dir "$work/data" --port "$port" >"$work/log" 2>&1 &
server=$!
trap 'kill $server; wait $server 2>/dev/null || true; rm -rf "$work"' EXIT

python3 -m venv "$work/env"
# shellcheck disable=SC1091
source "$work/env/bin/activate"
# The published client may be older than this checkout, so install that one.
grep -hv '^aster-client' fastembed/requirements.txt langchain/requirements.txt rag/requirements.txt |
  sort -u >"$work/requirements.txt"
pip install -q -r "$work/requirements.txt" "$repo/clients/python"

curl -fsS --retry 10 --retry-connrefused --retry-delay 1 "$ASTER_URL/health" >/dev/null

echo "== local-setup"
python local-setup/first_search.py | tee "$work/out"
grep -q "3  Oak floor lamp" "$work/out"
grep -q "Black desk lamp, 19" "$work/out"

echo "== ann-cpp"
c++ -std=c++20 -O2 -Wall -I"$repo/clients/cpp" ann-cpp/ann.cc -o "$work/ann"
"$work/ann" 5000 64

echo "== fastembed"
python fastembed/quickstart.py | tee "$work/out"
[ "$(grep -c "Error E-4013" "$work/out")" -ge 3 ]

echo "== langchain"
(cd langchain && python -m pytest -q -p no:cacheprovider && python example.py)

if [ "${1:-}" = all ]; then
  echo "== rag"
  python rag/ingest.py "$repo/docs/tutorials"
  python rag/ask.py "How do I drop a collection over HTTP?"
fi
echo "all tutorials passed"
