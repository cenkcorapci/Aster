# Aster code structure

C++20, built with Bazel. The packages form layers: the lower ones need no operating system, and
`platform` supplies storage and files where there is one.

## Source tree

```
aster/
├── core/           types, Status/Result, hashing, CBOR, thread pool, CPU and memory limits, reading ahead from disk, version
├── vector/         distance kernels, encodings of vectors, scoring against encoded rows
├── columns/        typed columns, the text analyzer, inverted lists
├── index/          bloom filter, id lookup, tags, exact index, HNSW, IVF
├── query/          top-k merge, fusion of several searches, refining by columns
├── platform/       where bytes go: memory, POSIX files (with mmap), S3
├── storage/        WAL, memtable, SSTable, manifest, and the segment that joins a table with its index
├── db/             one database: writes, reads, flushes and merges
├── metrics/        counters and histograms, in the format of Prometheus
├── server/         catalog of collections, virtual nodes, HTTP API
├── cluster/        copies of collections on several servers: catalog, coordinator, repair
├── cli/            the `aster` binary: serve, serve-rpc, demo
├── rpc/            aster.thrift and the Thrift server (`aster serve-rpc`)
├── embedded/       in-memory Db for Arduino and bare metal
├── distributed/    gossip used by the cluster; hash ring and replication remain a library
├── bench/          benchmark programs
├── qa/             crash fuzzing, damaged files, recall and latency gates
└── integration/    end-to-end tests
clients/            client libraries in eight languages
benchmarks/         performance lab (Python), soak, multi-tenant and scale runs, comparison with Milvus and Qdrant
simulations/        Arduino under QEMU, a Kubernetes cluster with Grafana
deploy/             Docker image and Compose files
docs/               design, tutorials, file formats
tla/                specifications checked with TLC
platforms/          Bazel platforms (CPU, OS, musl, bare metal)
```

Tests are next to the code they test, as `<name>_test.cc`. Three of them make up their cases at
random and run longer on request, with a seed to repeat a failure:

| Test | What it does | Longer run |
| --- | --- | --- |
| `//aster/qa:kill9_fuzz_test` | Kills a process while it writes; every acknowledged row must be there | `ASTER_FUZZ_SECONDS=3600` |
| `//aster/qa:damaged_files_test` | Damages files and corrects their checksums; reading must end with an answer or an error | `ASTER_DAMAGE_ROUNDS=20000`, `ASTER_DAMAGE_SEED=7` |
| `//aster/integration:http_model_test` | Sends random requests, restarts the server in between, and compares it with a map | `ASTER_MODEL_STEPS=20000`, `ASTER_MODEL_SEED=7` |

## Dependency direction

Each package may only use those below it.

```
cli
rpc · cluster
server
db
storage
index · query · platform
columns
vector
core · metrics
```

`cluster` implements `CollectionStore`, the interface of `server` that the `Catalog` of a single
node implements too, so the HTTP API does not know which of them it serves. Above both,
`server/partitioned_store` splits a collection into virtual nodes, which are collections of their
own to the layers below, and merges the answers. See [cluster](cluster.md).

## Where to start reading

| To follow | Read, in this order |
| --- | --- |
| A write | `server/http_api.cc` → `server/catalog.cc` → `db/db_write.cc` → `storage/wal.cc`, `storage/concurrent_memtable.cc` |
| A flush or merge | `db/db_maintenance.cc` → `storage/segment.cc` → `storage/sstable.cc`, `index/hnsw_build.cc` |
| A search | `server/api_json.cc` → `db/db_read.cc` → `storage/segment.cc` → `index/hnsw_search.cc`, `columns/postings.cc` → `query/refine.cc` |
| A request in a cluster | `cluster/coordinator.cc` → `cluster/transport.cc` → `cluster/replica.cc` |
| A repair | `cluster/repair.cc`, with `tla/AsterTombstones.tla` |

## Rules for changes

- The comment at the top of a file says what it is for. A comment in the code says why something is
  done; what is done should be clear from the code.
- Changes to replication, repair, compaction or crash recovery start in the
  [TLA+ specifications](../tla/README.md) and have to pass TLC.
- Every approximate way to search is tested against the exact index, for its results and its recall.
- File formats are versioned. Files written by older releases stay readable, and tests open them.
- Code that several platforms share has no dependencies outside the standard library. What only a
  server needs is behind the feature macros of `aster/core/features.h`.
- `clang-format` with the `.clang-format` of this repository formats the C++ code.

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

