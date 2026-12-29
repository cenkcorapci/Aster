# Aster code structure

Layered C++20 monorepo: the kernel has no mandatory OS dependencies;
platform backends plug in storage and clocks.

## Source tree

```
aster/
├── core/           types, Status/Result, hashing, feature profiles
├── storage/        WAL, memtable, SSTable, manifest, segment, storage_policy / page_cache
├── index/          distance kernels, bloom, exact index, packed encodings, HNSW (+ S3 upper-layer pin), IVF,
│                   columns, text analyzer, postings (inverted index)
├── query/          top-k merge across segments / replicas, fusion of several searches, refining by columns
├── cluster/        servers that keep copies of collections: records, coordinator, repair
├── distributed/    hash ring, gossip, replication, rebalancing (library code)
├── db/             hosted single-node Db (POSIX durable path)
├── server/         multi-collection catalog + HTTP JSON API
├── embedded/       Tiny in-memory Db (Arduino / bare metal)
├── rpc/            aster.thrift and the Thrift server (`aster serve-rpc`)
├── platform/       IStorageBackend: memory + POSIX + S3; MappedFile (mmap)
├── metrics/        counters / histograms (Prometheus)
├── cli/            the `aster` binary: serve, serve-rpc, demo
├── bench/          soak / load / ram_efficiency_bench / ram_stress_bench / ann_raw_bench
├── qa/             kill-9 fuzz, write and latency benches, recall gate
└── integration/    end-to-end tests
clients/            client libraries in eight languages
benchmarks/         performance lab harness (Python)
deploy/             Docker image, kind and MinIO harnesses, simulations
docs/               design, tutorials, formats, roadmap
tla/                TLC-checked specs
platforms/          Bazel platform constraints (CPU/OS/musl/baremetal)
```

## Dependency direction

```
cli / bench / embedded
        ↓
       db
        ↓
 storage ← index ← query
        ↓
      core
        ↑
   platform
```

In `distributed`, the ring and gossip do not depend on storage; replication sits
above `db`. Neither server uses this package. `cluster` replicates collections, on top of `server`, whose
`CollectionStore` interface it implements next to the `Catalog` of a single node. Above both,
`server/partitioned_store` splits a collection into virtual nodes, which are collections of
their own to the layers below, and merges the answers. See [cluster](cluster.md).

## Profiles (`aster/core/features.h`)

| Config | Intent |
| --- | --- |
| `--config=tiny` | MCU: exact search, no HNSW/gossip |
| `--config=edge` | SBC / Pi: smaller defaults |
| `--config=server` | Full feature set (default) |

Orthogonal to CPU/OS platforms (`--config=apple_silicon`, `linux_musl_arm64`,
`arduino`, zig cross configs — see `.bazelrc`). Edge on Pi-class aarch64:
`--config=raspberry_pi` (native Linux arm64 / CI `ubuntu-24.04-arm`); from
other hosts use `--config=raspberry_pi_cross` or `./scripts/build-matrix.sh --full`.

## Storage backends

| Backend | Status |
| --- | --- |
| `MemoryStorage` | Done |
| `PosixStorage` | Done (path traversal hardened) |
| `MappedFile` | Done — read-only mmap for sealed `.ast` / `.hnsw` |
| S3 | Done: multipart Put, Range GET, LRU block cache + non-evictable upper-layer pin; SigV4 deferred |

## Depending on the embedded library

For in-process / hosted embeds (`aster::Db`, durable WAL + SSTables), depend
on the single public target:

```python
cc_library(
    name = "my_app",
    srcs = ["my_app.cc"],
    deps = ["//aster:embedded_lib"],  # or @aster//aster:embedded_lib as a module
)
```

```cpp
#include "aster/db/db.h"
```

`//aster:embedded_lib` is a `cc_library` that re-exports `//aster/db` (and its
transitive engine deps). Prefer it over depending on `//aster/db` or leaf
packages directly. Alias `//aster:db` still works.

MCU / Tiny / Arduino builds use a separate target (no POSIX disk path):

```bash
bazel build --config=arduino //aster:embedded
# → bazel-bin/aster/embedded/libembedded.a  (aster::embedded::Db)
```

API contract and versioning: [versioning.md](versioning.md) § Embedded C++ API.
Hands-on: [tutorials/database-management.md](tutorials/database-management.md).

## Tests

```bash
bazel test //aster/...
```

CI runs the same target on every push/PR to `main`. Coverage gate:
`./scripts/run-coverage.sh` (≥90% on product libs).

