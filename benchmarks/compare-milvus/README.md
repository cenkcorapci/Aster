# Aster vector database comparisons (100M × 2048, MinIO)

Realistic head-to-head comparisons for **speed** and **result agreement** under
a shared workload. Aster runs **multi-shard** with MinIO synchronization;
Milvus runs **standalone** (rocksmq) with external MinIO, and Qdrant runs as
one container in the same kind cluster.

Comparisons at equal recall are in the [performance lab](../../docs/benchmarks/README.md).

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
