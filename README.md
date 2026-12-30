# Aster

**Vector search engineered for limited resources.**

[![CI](https://github.com/cenkcorapci/Aster/actions/workflows/ci.yml/badge.svg)](https://github.com/cenkcorapci/Aster/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/cenkcorapci/Aster)](https://github.com/cenkcorapci/Aster/releases/latest)
[![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue.svg)](LICENSE)

Aster is a CPU-first vector database built in C++ for embedded applications,
self-hosted services and resource-constrained infrastructure. It combines durable
LSM storage, segmented HNSW search, compact vector representations and
memory-mapped immutable segments.

[Quick start](#quick-start) · [Performance](#performance-at-a-glance) ·
[Architecture](#architecture) · [Status](#feature-status) ·
[Documentation](#documentation)

## Quick start

```bash
docker run -d --name aster -p 127.0.0.1:8080:8080 -v aster-data:/data \
  -e ASTER_DATA_DIR=/data ghcr.io/cenkcorapci/aster:1.10.2 \
  serve --host 0.0.0.0 --port 8080
```

Create a three-dimensional cosine collection, write one document, and search
it. In Python, after `pip install aster-client`:

```python
from aster import Client, Document

aster = Client.builder().url("http://127.0.0.1:8080").build()
products = aster.new_collection("products").dimension(3).metric("cosine").create()

products.upsert(Document.builder("sku-1").vector([0.1, 0.2, 0.3]).tags("sale").build())

for hit in products.query([0.1, 0.2, 0.3]).top_k(5).tags("sale"):
    print(hit.id, hit.score)
```

There are clients for Python, JavaScript/TypeScript, Rust, Go, Java, Kotlin, Scala
and C++,
without third-party
dependencies. HTTPS in Rust and C++, and the cats-effect and ZIO modules for Scala,
are opt-in and bring in the libraries they need. The
[client tutorial](docs/tutorials/client-libraries.md) shows each one. Every endpoint
is in the [HTTP API tutorial](docs/tutorials/http-api.md).

Other ways to run it: [install from source](#install), [embed it in C++](#embed-aster-in-c).

## Why Aster

- **Small footprint.** Sealed vectors, ids, metadata and search graphs are
  memory-mapped, not copied to the heap: 100,000 documents of 100 dimensions need
  about [7 MiB](docs/ram-efficiency.md#170-versus-160) besides page cache, which the
  system can take back. Vectors can be stored as float32, float16, int10, int8 or
  binary.
- **Several vectors per document.** Text, picture and more in one document, searched
  alone or [together](docs/tutorials/http-api.md#several-vectors-per-document), at no
  more memory than separate collections.
- **Durable.** With a data directory, writes go to a write-ahead log, then to immutable
  segments with compaction and crash recovery.
- **Searchable while indexing.** New segments answer exact scans until their index is
  built.
- **One engine, two shapes.** The same C++ core runs as an HTTP service or inside
  your process, on Linux and macOS, x86-64 and arm64.

- **Replication across nodes and data centers.** [Cluster nodes](docs/cluster.md) discover
  their peers from seed addresses and place each collection's replicas across racks and
  data centers. Change a collection's virtual-node count online as it grows.

The [status table](#feature-status) says what is missing.

## Performance at a glance

Aster 1.9.1 and Qdrant 1.16.3 on an Apple M4 laptop, each with 4 cores and 2 GiB, medians
of three runs, recall@10 against exact ground truth:

- **21,454 searches/s over HTTP** on 768 dimensions at recall 0.996 with 16 clients
  (synthetic, 30,000 vectors). Qdrant reached 12,378 at recall 0.994.
- **0.17 ms** for the median search there with one client, against 0.33.
- **106 MiB of memory** at the end of that run, page cache included. Qdrant held 350 MiB.

These are short runs on a laptop, so the
[full tables](docs/benchmarks/results.md) show the range next to every median.

## Benchmarks

| Question | Aster | Other |
| --- | --- | --- |
| HTTP, GloVe 100k, recall ≥ 0.95, 16 clients | 17,015/s | Qdrant 7,093/s |
| HTTP, GloVe 100k, recall ≥ 0.99, 16 clients | 4,965/s | Qdrant 2,107/s |
| HTTP, 768 dimensions, recall ≥ 0.99, 16 clients | 21,454/s | Qdrant 12,378/s |
| One core and 1 GiB, GloVe 100k, recall ≥ 0.95, 8 clients | 4,798/s | Qdrant 2,207/s |
| Time until 100k GloVe rows are indexed | 6.7 s | Qdrant 14.3 s |
| HTTP, GloVe 100k, 16 clients (Aster 1.7.0) | 4,826/s at recall 0.956 | Cassandra 5.0.9 522/s at 0.948 |
| In process, one thread, SIFT 100k, recall ≥ 0.99 | 16,912/s | Faiss HNSW 8,412/s |
| In process, one thread, GloVe 100k, recall ≥ 0.99 | 1,834/s | hnswlib 890/s |
| In process, one thread, Fashion-MNIST, recall ≥ 0.99 | 16,849/s | Faiss HNSW 14,365/s |

This is a selection. Datasets, limits and the points left out are in the
[methodology](docs/benchmarks/methodology.md) and the
[raw result files](docs/benchmarks/results).

Not measured yet: more than 100,000 vectors in this suite, data larger than RAM,
many collections, sustained load, and Milvus at equal recall. Aster alone, with columns and
up to 1,000,000 rows, is under [columns](docs/columns.md#how-it-works). The Cassandra rows were
measured on a rented x86 server, the others on an Apple M4 laptop.

[All results](docs/benchmarks/results.md) ·
[Cassandra comparison](docs/benchmarks/cassandra.md) ·
[Methodology](docs/benchmarks/methodology.md) ·
[Raw result files](docs/benchmarks/results) ·
[Reproduce them](docs/benchmarks/reproducing.md)

```bash
make bench-smoke      # Aster vs Qdrant, about a minute; needs Docker
```

<details>
<summary>Other benchmark harnesses</summary>

| Workflow | Command | Purpose |
| --- | --- | --- |
| Local kind soak | `make bench-local` | Mixed write/update/search on local disk |
| MinIO soak | `make bench-minio` | Same workload with MinIO object storage |
| Multi-tenant | `make bench-multitenant-smoke` | Catalog quotas across dimensions and sizes |
| Elastic scale | `make bench-scale` | Scale/rebalance workload with local and MinIO backends |
| Milvus comparison | `make bench-vs-milvus-smoke` | Aster vs Milvus, deterministic 2k smoke corpus |
| Qdrant comparison | `make bench-vs-qdrant-smoke` | Aster vs Qdrant, deterministic 2k smoke corpus |
| Full comparison target | `make bench-vs-qdrant` | 100M × 2048 target, automatically scaled to host RAM |

The two kind comparisons measure agreement between approximate indexes, not recall.
Exact-scan and memory measurements are in
[RAM efficiency](docs/ram-efficiency.md).

</details>

## Architecture

```mermaid
flowchart LR
  app["Your process (C++)"] --> db
  http["HTTP API"] --> cat["Catalog: collections, limits"]
  rpc["Thrift RPC"] --> cat
  cat --> db["aster::Db"]
  db --> wal["Write-ahead log"]
  db --> mem["Memtable, exact scan"]
  mem -- flush --> seg["Immutable segments, memory-mapped"]
  seg -- compaction --> seg
  seg --> hnsw["HNSW or IVF index per segment, built in background"]
  cat <-. "in a cluster" .-> nodes["Copies on other nodes"]
```

`aster serve` and `aster serve-rpc` run all of this. Read more in
[design](docs/design.md), [indexing](docs/indexing.md) and
[vector encodings](docs/vector-encoding.md).

## Use cases

- **Semantic search or retrieval on one small server**, where memory is the limit.
- **Vector search inside a C++ application**, without a separate service.
- **Edge devices**, with the edge and tiny build profiles.

Choose something else if you need GPU search, or to list every document whose fields
meet a condition. Aster finds documents by vectors and by
[words](docs/columns.md#full-text-search), filters by tags during a search, and by
[columns](docs/columns.md#refining) among its best candidates.

## Feature status

| Feature | Status |
| --- | --- |
| Write-ahead log, segments, compaction, recovery | Available |
| HNSW, IVF and exact search | Available |
| Metrics: cosine, dot, L2, L1, Hamming, Jaccard | Available |
| Several vectors per document, searched together | Available |
| Search by stored document, paging, score limit | Available |
| [Columns](docs/columns.md): typed, compressed values; filter, sort, group and sum up hits | Available |
| Full-text (BM25) and sparse vector search, alone or with vectors | Available |
| Expiry of documents, per document and per collection | Available |
| float32, float16, int10, int8, binary encodings | Available |
| Tag filters | Available |
| HTTP API: concurrent, keep-alive, batch writes, Prometheus metrics | Available |
| Clients in eight languages, over HTTP | Available |
| Thrift RPC server | Available (`aster serve-rpc`); generated stubs only, no client library |
| One API key per server | Available; no per-user keys or roles |
| TLS on HTTP | Not available; terminate it in a proxy |
| Object storage tiers | Engine code only, not reachable from `aster serve` |
| [Cluster](docs/cluster.md): gossip discovery, racks and data centers, replication and failover | Available since 1.8.0 |
| [Virtual nodes](docs/cluster.md#virtual-nodes): one collection over several nodes, resizable online | Available since 1.9.0 |

## Install

### One-line source install

The installer downloads a source snapshot, uses your installed Bazel or
bootstraps the pinned Bazel version through Bazelisk, builds an optimized CLI,
and installs it into `~/.local/bin`.

```bash
curl -fsSL https://raw.githubusercontent.com/cenkcorapci/Aster/main/scripts/install.sh | sh
```

It requires `curl`, `tar`, and a C++20 compiler. The script supports macOS
Apple Silicon/Intel and Linux x86_64/arm64. Add `~/.local/bin` to `PATH` if the
installer reports that it is absent:

```bash
export PATH="$HOME/.local/bin:$PATH"
aster --help
```

Set `PREFIX` to select another installation prefix or `ASTER_REF` to build a
different repository branch (this example installs to `$HOME/.aster/bin`):

```bash
curl -fsSL https://raw.githubusercontent.com/cenkcorapci/Aster/main/scripts/install.sh | \
  PREFIX="$HOME/.aster" ASTER_REF=main sh
```

### Build from source

For development, install [Bazelisk](https://github.com/bazelbuild/bazelisk)
(recommended) or the version recorded in `.bazelversion`, plus a C++20
compiler:

```bash
git clone https://github.com/cenkcorapci/Aster.git
cd Aster
bazel build -c opt //aster/cli:aster
./bazel-bin/aster/cli/aster --help
```

Use `-c opt` for production and benchmark runs. Debug builds intentionally
trade speed for diagnostics.

## Operate a server

### Durability and lifecycle

A collection accepts writes into a memtable, persists them to the WAL when a
data directory is configured, then flushes immutable SSTable segments with
their vector indexes. Compaction merges segments and removes obsolete
tombstones. The [database management tutorial](docs/tutorials/database-management.md)
explains the durability, flush, and compaction model.

Useful operational endpoints and commands:

| Goal | Command or endpoint |
| --- | --- |
| Check liveness | `GET /health` |
| Inspect collection size and backlog | `GET /v1/collections/<name>/stats` |
| Export Prometheus metrics | `GET /metrics` |
| Run with a configuration file | [server configuration](docs/server-config.md) |
| Start the Thrift server | `aster serve-rpc` |

### Security

Require authentication with `ASTER_API_KEY` or `--api-key`; clients then send
the corresponding API key with requests. Without a key everyone who can reach the server
can change its data. Keep Aster behind TLS termination and
limit network access to trusted clients. Details, and `serve-rpc` with client
certificates, are in the [server configuration](docs/server-config.md#security). The server does not make an insecure
deployment safe by itself.

## Embed Aster in C++

The stable in-process interface is `aster::Db` from `aster/db/db.h`. Downstream
Bazel projects depend on `//aster:embedded_lib`.

```cpp
#include "aster/db/db.h"

aster::Db::Options options;
options.dimension = 384;
options.metric = aster::Metric::kCosine;
options.data_dir = "/var/lib/my-app/aster";

auto opened = aster::Db::Open(options);
if (!opened.ok()) {
  // Handle opened.status().
}
std::unique_ptr<aster::Db> db = std::move(opened.value());
```

The [database management tutorial](docs/tutorials/database-management.md)
documents writes, reads, filters, flushes, compaction, error handling, and
thread-safety. The [versioning policy](docs/versioning.md) defines compatibility
rules for this public API.

## Develop and test

### Core engine

```bash
bazel test //aster/...             # unit and integration suite
./scripts/run-coverage.sh          # core library coverage gate (>=90%)
./scripts/build-matrix.sh --quick  # host, profiles, and Arduino smoke matrix
```

CI runs the core suite on every push and pull request, plus an ARM64 Edge
profile. Use `./scripts/build-matrix.sh --full` to add cross-platform builds
when the required toolchains are available.

### Comparison harness

The comparison driver is separately testable without Docker, kind, or a live
vector database. Create a Python environment, install its dependencies, then
run the offline suite:

```bash
python3 -m venv .venv
. .venv/bin/activate
pip install -r benchmarks/compare-milvus/driver/requirements.txt
make bench-vs-test
make install-test
```

`bench-vs-test` covers deterministic workloads, agreement metrics, Aster HTTP
request construction and shard routing, report rendering, the Milvus/Qdrant
driver paths, and Qdrant request mapping. `install-test` simulates the
one-line installer, including its Bazelisk fallback, without downloading or
building a real release.

### Repository layout

| Path | Contents |
| --- | --- |
| `aster/` | Core database, storage, index, RPC, CLI, and embedded targets |
| `clients/` | Client libraries and the Thrift conformance corpus |
| `benchmarks/` | Performance lab, soak and scale runs, comparisons |
| `simulations/` | Arduino under QEMU, a Kubernetes cluster with Grafana |
| `deploy/` | Docker image and Compose files |
| `docs/` | Guides, operation, architecture, and file formats |
| `tutorials/` | Complete example programs, tested against a server |
| `tla/` | TLA+ specifications |
| `scripts/` | Build, coverage, image, release, and installer tooling |

## Documentation

| Need | Start here |
| --- | --- |
| HTTP endpoints and examples | [HTTP API tutorial](docs/tutorials/http-api.md) |
| Values, full-text and sparse search, refining, expiry | [Columns](docs/columns.md) |
| Clients | [Client tutorial](docs/tutorials/client-libraries.md) |
| C++ embedding, durability, compaction | [Database management](docs/tutorials/database-management.md) |
| Server configuration | [Server configuration](docs/server-config.md) |
| Several servers: replication, consistency levels, operation | [Clusters](docs/cluster.md) |
| What reads, writes and crashes guarantee | [Consistency guarantees](docs/consistency.md) |
| Architecture and code | [Design](docs/design.md) · [Code structure](docs/code-structure.md) |
| Encodings, memory, indexing | [Vector encodings](docs/vector-encoding.md) · [RAM efficiency](docs/ram-efficiency.md) · [Indexing](docs/indexing.md) |
| Benchmarks | [Performance lab](docs/benchmarks/README.md) |
| Releases | [Versioning](docs/versioning.md) · [Publishing clients](docs/publishing.md) · [Changelog](CHANGELOG.md) |

Programs to start from, such as document search with a language model, are in
[tutorials](tutorials/README.md).

## Contributing and license

Start with the [code structure](docs/code-structure.md), keep changes covered by
the relevant test target, and run the narrowest applicable checks before
opening a pull request. Aster is licensed under [AGPL-3.0](LICENSE).
