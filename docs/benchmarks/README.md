# Aster performance lab

Reproducible benchmarks with exact ground truth, equal resource limits and
published losses. The harness lives in [`benchmarks/`](../../benchmarks).

- [Results](results.md): current tables and charts, generated from result files
- [Aster and Apache Cassandra](cassandra.md): vector search in 1.7.0 and Cassandra 5.0.9
- [Methodology](methodology.md): what is measured, how, and what it cannot show
- [Datasets](datasets.md): sources, checksums, splits and ground truth
- [Reproducing](reproducing.md): commands, run time, adding a system

## Status

Levels are never combined into one ranking.

| Level | Scope | Status |
| --- | --- | --- |
| L0 | Distance kernels | Not implemented as a separate suite |
| L1 | In-process ANN: Aster, hnswlib, Faiss, USearch | **Measured** |
| L2 | Durable embedded engines, LanceDB | Pending |
| L3 | Standalone service: Aster, Qdrant, [Cassandra](cassandra.md) | **Measured**; Milvus pending |
| L4 | Distributed, matched replication | Pending; Aster has no production cluster |
| L5 | Multi-tenant economics and edge | Pending |

| Challenge | Status |
| --- | --- |
| A. 1 GiB capacity | Pending: needs 10-minute steady-state runs on a growing corpus |
| B. Single core | **Measured** at one corpus size, short runs (not a sustained-load claim) |
| C. Beyond RAM | Pending: needs a dedicated VM for honest cold-cache runs |
| D. Thousand collections | Pending |
| E. Zero to searchable | Partly measured: ingest, index wait and peak memory; restart and crash recovery pending |
| F. €10 VPS | Pending: needs rented hardware, which nobody has approved |

Pending means not run. It is not a prediction.

## Older comparisons

[Aster vs Milvus](../bench-vs-milvus.md) and
[Aster vs Qdrant](../bench-vs-qdrant.md) are historical smoke runs. They
compare a client-side sharded Aster against one competitor process, load Aster
one row per request over a new connection each time, and report agreement
between two approximate indexes, not recall. Do not read them as engine
comparisons.
