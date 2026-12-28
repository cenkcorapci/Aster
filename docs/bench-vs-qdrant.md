# Aster vs Qdrant (kind + MinIO)

> **Historical.** These are smoke runs of older versions. They compare a
> client-side sharded Aster with one competitor process, load Aster one row per
> request, and report agreement between two approximate indexes, not recall. For
> comparisons at equal recall and equal resources see the
> [performance lab](benchmarks/README.md).

The Qdrant comparison reuses the Aster benchmark corpus and query workload so
that both engines receive the same deterministic, L2-normalized vectors and
queries. Aster runs as multiple shards with MinIO synchronization; Qdrant runs
as one container in the same kind cluster. Both use cosine HNSW with `M=16`,
`efConstruction=200`, and `ef=128`.

## Run

```bash
make bench-vs-qdrant-smoke                    # 2k × 2048, 2 Aster shards
TARGET_VECTORS=40000 make bench-vs-qdrant     # fixed laptop corpus
make bench-vs-qdrant                          # 100M target, auto-scaled
make bench-vs-qdrant-clean
```

The full profile targets 100M × 2048 but automatically reduces the actual
corpus and Aster shard count to fit host and pod memory. Set
`FORCE_NODES=1 COMPARE_NODES=<count>` to bypass the shard cap.

## Methodology

1. Generate a deterministic corpus with seed `42`; Aster and Qdrant use the
   same IDs and vectors.
2. Upsert into Aster by shard and bulk-upload the same vectors to Qdrant.
3. Flush Aster, then query both engines with the same vectors.
4. Report load throughput, query latency, Jaccard@k, Qdrant recall@k relative
   to Aster, top-1 agreement, score MAE, and rank differences.

Results are written to `bench-results/vs-qdrant-<profile>-<stamp>/`.
`report.json` retains the generic `competitor_*` fields; the legacy
`milvus_*` fields remain in Milvus reports for compatibility.

## Requirements

The harness needs Docker, kind, kubectl, Python 3.11–3.13, and Bazel.
Qdrant is deployed from the pinned `qdrant/qdrant:v1.12.6` image. Unlike the
Milvus benchmark, this target does not require Helm. The harness loads that
image into the kind nodes before the Qdrant deployment starts.

## Measured (Apple M4, 32 GiB)

### Smoke — 2,000 × 2048, 2 shards, 10 queries, 2026-12-22

Aster 1.1.0 against Qdrant `v1.12.6`, HNSW `M=16`,
`efConstruction=200`, `ef=128`, metric IP. Ten queries are too few for a
tail-latency claim. The driver installed `qdrant-client` 1.21.0 and printed a
compatibility warning against server 1.12.6; the run still completed.

`make bench-vs-qdrant-smoke` creates kind cluster `aster-vs-qdrant`. That
create failed on this host because the Docker disk filled while the new
nodes loaded images. The numbers below reused the existing
`aster-vs-milvus` cluster, with the Milvus standalone and etcd replicas
scaled to 0 for the run and restored afterward. The 40,000-vector profile
was not run.

| Metric | Aster | Qdrant |
| --- | ---: | ---: |
| Load | 27.7 s (72 vps) | insert 10.8 s (186 vps) |
| Flush + index | flush 2.9 s, index 2.6 s | — |
| Search p50 | 73.2 ms | 33.7 ms |
| Search p95 | 106.6 ms | 58.2 ms |
| Search avg | 77.3 ms | 37.3 ms |
| Mean Jaccard@10 | — | 0.96 |
| Mean Qdrant recall@10 vs Aster | — | 0.98 |
| Top-1 agreement | — | 1.00 |

Qdrant had the lower query latency on this topology. Aster search is
client-side scatter-gather across shards over HTTP; Qdrant answers from one
process.

Artifacts: `bench-results/vs-qdrant-smoke-20261222T133107Z/`.
