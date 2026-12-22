# Aster vector database comparisons (100M × 2048, MinIO)

Realistic head-to-head comparisons for **speed** and **result agreement** under
a shared workload. Aster runs **multi-shard** with MinIO synchronization;
Milvus runs **standalone** (rocksmq) with external MinIO, and Qdrant runs as
one container in the same kind cluster.

Measured laptop numbers: [docs/bench-vs-milvus.md](../../docs/bench-vs-milvus.md).
Qdrant methodology and commands: [docs/bench-vs-qdrant.md](../../docs/bench-vs-qdrant.md).

## What is compared

| Aspect | Aster | Milvus |
| --- | --- | --- |
| Topology | N StatefulSet shards + MinIO sync | Helm standalone + external MinIO |
| Search | Per-segment HNSW, client scatter-gather | HNSW ANN (one collection) |
| Metric | Cosine | Cosine (`IP` on L2-normalized vectors) |
| Corpus | Deterministic seed `42`, shared IDs `doc-{i}` | Same |

**Target profile:** `100_000_000` vectors × dim `2048`. Local machines auto-scale
`actual_vectors` (and Aster pod memory) to fit RAM; reports always include
`target` vs `actual`.

## Make targets

```bash
make bench-vs-milvus-smoke                    # ~2k vectors, 2 shards
TARGET_VECTORS=40000 make bench-vs-milvus     # laptop full (documented)
make bench-vs-milvus                          # 100M target, auto-scaled
make bench-vs-milvus-clean                    # delete kind cluster aster-vs-milvus
make bench-vs-qdrant-smoke                    # ~2k vectors, 2 shards
TARGET_VECTORS=40000 make bench-vs-qdrant     # laptop full corpus
make bench-vs-qdrant                          # 100M target, auto-scaled
make bench-vs-qdrant-clean                    # delete kind cluster aster-vs-qdrant
```

**Note:** `make` exports `NODES=50` for other benches; this suite **ignores**
`NODES` and uses `COMPARE_NODES` (default 4 full / 2 smoke) with a hard kind
cap of 4. Dedicated clusters: `aster-vs-milvus` and `aster-vs-qdrant`.

```bash
# Cap is automatic on laptops (≤4 shards). To force more:
make bench-vs-milvus FORCE_NODES=1 COMPARE_NODES=8

make bench-vs-milvus COMPARE_NODES=4 QUERIES=20 TARGET_VECTORS=100000000
```

## Measured (Apple M4, 32 GiB)

| Profile | Date | Vectors | Shards | Aster p50 | Milvus p50 | Jaccard@10 | Recall@10 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Smoke | 2026-12-22 | 2 000 | 2 | 40.8 ms | 10.0 ms | 0.91 | 0.95 |
| Smoke | 2026-09-03 | 2 000 | 2 | 17.8 ms | 4.5 ms | 0.91 | 0.95 |
| Laptop full | 2026-09-03 | 40 000 | 4 | 41.5 ms | 4.6 ms | 0.20 | 0.32 |

Milvus wins query latency on this topology (single process vs HTTP
scatter-gather). The December smoke was slower for both engines than the
September smoke; agreement at 2k matched. The 40 000-vector profile was
not re-run. Agreement is high at 2k and lower at 40k — both sides are
ANN; treat recall as comparative, not a hard gate. Details and load timings:
[docs/bench-vs-milvus.md](../../docs/bench-vs-milvus.md).

A Qdrant smoke on 2026-12-22, 2 000 × 2048 and 2 Aster shards, measured
Aster search p50 73.2 ms and Qdrant search p50 33.7 ms, with mean
Jaccard@10 0.96 and mean Qdrant recall@10 versus Aster 0.98. That run
reused the existing kind cluster because a new `aster-vs-qdrant` cluster
filled the Docker disk. Details:
[docs/bench-vs-qdrant.md](../../docs/bench-vs-qdrant.md).

## Methodology (accuracy)

1. Load the same vectors into Aster shards (`id % N → shard`) and one Milvus collection.
2. Run the same query vectors.
3. Aster: query every shard, merge global top-k (HNSW per shard).
4. Milvus: native search (HNSW).
5. Compare hit sets: Milvus recall@k vs Aster, Jaccard@k, rank disagreement,
   and score MAE on overlapping IDs.

## Outputs

`bench-results/vs-milvus-<stamp>/`

- `report.json` — full metrics
- `report.txt` — human CLI summary
- `aster/`, `milvus/` — raw load/search timings
- `scale.json` — host RAM scaling decision

## Dependencies

`docker`, `kind`, `kubectl`, `python3` (3.11–3.13), `bazel` (for Aster image).

`helm` is required for the Milvus cluster chart. If it is missing, `run.sh`
installs it via Homebrew (`brew install helm`) or the official get-helm-3
script.

Driver requirements pin `setuptools<82` because pymilvus 2.4 still imports
`pkg_resources`.

Qdrant is pinned to `qdrant/qdrant:v1.12.6` and uses the same cosine HNSW
settings as Aster and Milvus. It does not need Helm.
