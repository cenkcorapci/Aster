# Aster vs Milvus (kind + MinIO)

> **Historical.** These are smoke runs of older versions. They compare a
> client-side sharded Aster with one competitor process, load Aster one row per
> request, and report agreement between two approximate indexes, not recall. For
> comparisons at equal recall and equal resources see the
> [performance lab](benchmarks/README.md).

Head-to-head on a laptop kind cluster: Aster multi-shard `serve` + MinIO sync
vs Milvus standalone (rocksmq) on the same external MinIO. Shared deterministic
corpus (seed `42`), cosine / IP on L2-normalized vectors, HNSW `M=16`,
`efConstruction=200`, `ef=128`.

Harness: [`deploy/compare-milvus/`](../deploy/compare-milvus/README.md).

## Targets

```bash
make bench-vs-milvus-smoke             # 2k × 2048, 2 Aster shards
make bench-vs-milvus                   # 100M×2048 target (auto-scaled to RAM)
TARGET_VECTORS=40000 make bench-vs-milvus   # fixed laptop corpus (documented below)
make bench-vs-milvus-clean
```

Default full profile still *targets* 100M×2048; on a 32 GiB host the scaler
shrinks `actual_vectors` and caps Aster pod memory so shards do not OOM next
to Milvus + etcd + MinIO.

## Measured (Apple M4, 32 GiB)

Kind cluster `aster-vs-milvus`, image `aster:local`, Milvus `v2.4.15`.

### Smoke — 2 000 × 2048, 2 shards, 10 queries, 2026-12-22

Aster 1.1.0 against Helm chart `milvus-5.0.38`. The September run
used chart `milvus-5.0.27`. Ten queries are too few for a tail-latency
claim. Both engines were slower on this re-run than on 2026-09-03; the
agreement figures matched that earlier smoke.

| Metric | Aster | Milvus |
| --- | ---: | ---: |
| Load | 21.3 s (94 vps) | insert 1.5 s (1 328 vps) |
| Flush + index | flush 3.1 s, index 3.0 s | flush 3.1 s, index 6.7 s, load 1.5 s |
| Search p50 | 40.8 ms | 10.0 ms |
| Search p95 | 62.2 ms | 24.3 ms |
| Search avg | 41.2 ms | 12.3 ms |
| Mean Jaccard@10 | — | 0.91 |
| Mean Milvus recall@10 vs Aster | — | 0.95 |
| Top-1 agreement | — | 0.90 |

Artifacts: `bench-results/vs-milvus-smoke-20261222T131501Z/`.

### Smoke — 2 000 × 2048, 2 shards, 10 queries, 2026-09-03

| Metric | Aster | Milvus |
| --- | ---: | ---: |
| Load throughput | 358 vps | 7 018 vps |
| Search p50 | 17.8 ms | 4.5 ms |
| Search avg | 22.4 ms | 5.3 ms |
| Mean Jaccard@10 | — | 0.91 |
| Mean Milvus recall@10 vs Aster | — | 0.95 |
| Top-1 agreement | — | 0.90 |

Artifacts: `bench-results/vs-milvus-smoke-20260903T095207Z/`.

### Laptop full — 40 000 × 2048, 4 shards, 50 queries, 2026-09-03

| Metric | Aster | Milvus |
| --- | ---: | ---: |
| Load | 142 s (281 vps) | insert 5.4 s (7 372 vps) |
| Flush + index | 372 s | index 44 s + load 1.5 s |
| Search p50 | 41.5 ms | 4.6 ms |
| Search p95 | 54.8 ms | 5.1 ms |
| Search avg | 43.8 ms | 4.7 ms |
| Mean Jaccard@10 | — | 0.20 |
| Mean Milvus recall@10 vs Aster | — | 0.32 |
| Top-1 agreement | — | 0.34 |

Artifacts: `bench-results/vs-milvus-full-20260903T095601Z/`.

### Results

- **Latency:** Aster search is client-side scatter-gather across shards over
  HTTP; Milvus answers from one standalone process. Expect Milvus to win raw
  query latency on this topology.
- **Agreement:** both sides use HNSW ANN (not Aster exact). At 2k the top-10
  sets mostly overlap; at 40k they diverge more (different graphs / sharding).
  Raise `ef` / align segment layout before treating recall as a regression gate.
- **Load:** Aster upserts one HTTP doc at a time into memtables then builds
  per-segment HNSW on flush; Milvus batch-inserts then builds one collection
  index — insert vps is not an apples-to-apples engine microbench.

## Performance notes

The 2026-12-22 smoke re-measured the HTTP scatter-gather path. It did not
re-run the 40 000-vector laptop profile. The same-day Qdrant smoke is in
[Aster vs Qdrant](bench-vs-qdrant.md).
In-process exact-scan and HNSW numbers against 1.0.3 are in
[RAM efficiency](ram-efficiency.md). Later kernel work, already in 1.0.1,
unrolled AVX-512/AVX2/NEON dot and L2 and scores float32 packed vectors in
place. Opt-in SPANN-style query-aware pruning
([NeurIPS 2021](https://proceedings.neurips.cc/paper/2021/hash/299dc35e747eb77177d9cea10a802da2-Abstract.html)):
`Db::Options::segment_prune_epsilon > 0` skips segments whose centroid is
farther from the query than `(1 + ε)` × the nearest centroid (L2/cosine,
unfiltered searches). Default `0` (off); only use when segments are spatially
clustered, otherwise recall drops.

## Re-run notes

- Needs Docker, kind, kubectl, helm, Python 3.11–3.13, Bazel.
- Driver pins `setuptools<82` (pymilvus 2.4 still imports `pkg_resources`).
- Corpus size is limited by **pod memory**, not only host RAM — see
  `scale-plan.json` in each result dir.
- Docker Hub no longer serves `minio/minio:RELEASE.2024-12-18T13-15-44Z`
  or `minio/mc:RELEASE.2024-11-17T19-35-25Z`. The 2026-12-22 smoke reused
  those images from the local Docker cache and the existing kind nodes.
  A machine without that cache cannot pull the pins.
- A kept Milvus PVC from an older chart is adopted under Helm field
  ownership before install, so a chart or app-version label change does
  not fail the reinstall. The standalone PVC is left in place.
