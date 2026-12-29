# Reproducing

Needs Python 3.12+, Bazel, and Docker with 8 CPUs for the service suites. The
first run downloads about 1.2 GB of datasets.

```bash
make bench-lab-test        # offline harness tests, seconds
make bench-smoke           # Aster vs Qdrant, 5k vectors, about a minute
make bench-engine          # in-process libraries
make bench-server          # services, 4 cores / 2 GiB
make bench-single-core     # services, 1 core / 1 GiB
```

The Cassandra comparison needs a download first; see [its page](cassandra.md#reproduce).

`python -m aster_lab run --dry-run <manifest>` prints the plan (set
`PYTHONPATH=benchmarks`). Each run writes `bench-results/<run-id>/`:
`results.json` (manifest, environment, image digests, all points), raw latency
samples, `run.log`, `report.md` and `chart.svg`. An existing run id is an error,
so old data is never mixed in. Containers, volumes and networks are labelled
`aster-lab` and removed afterwards; nothing else is touched.

## The versions measured

The service suite uses the published image, `ghcr.io/cenkcorapci/aster:1.9.1`. The engine
suite needs the benchmark program, built from the tag:

```bash
git worktree add ../aster-1.9.1 v1.9.1
(cd ../aster-1.9.1 && bazel build -c opt //aster/bench:ann_raw_bench)
mkdir -p bench-results/bin
cp ../aster-1.9.1/bazel-bin/aster/bench/ann_raw_bench \
  bench-results/bin/ann_raw_bench-1.9.1
```

## Publishing results

```bash
cp bench-results/<run-id>/results.json docs/benchmarks/results/service.json
make bench-docs            # rewrites marked tables and charts
make bench-verify-docs     # what CI runs
```

Text between `lab:begin` and `lab:end` markers is generated. Everything else is
written by hand and should cite only numbers from those tables.

## Adding a system

Add an adapter to
[`services.py`](../../benchmarks/aster_lab/services.py) (request builders and
response readers only; timing stays in the shared client) or a branch to
[`engine_bench.py`](../../benchmarks/aster_lab/engine_bench.py), then list it in
a manifest. Use the system's native bulk API. If it has none, report one row per
request.
