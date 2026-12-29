# RAM-efficiency design choices

Why Aster optimises sealed-segment memory the way it does. Normative packing
and wire formats: [vector-encoding.md](vector-encoding.md). Engine overview:
[design.md](design.md). Indexing / HNSW memory layout: [indexing.md](indexing.md)
§10.

## Problem

Compression alone does not make a vector database low-RAM. If sealed
`CompactVectorStore` payloads (or a second float32 copy for HNSW) stay
heap-resident after flush/reopen, **corpus size still tracks anonymous RSS**.
Aster already had the right primitives for a different model: LSM + immutable
SSTables, compact encodings, per-segment indexes, POSIX/S3 backends, and a
hot/cold distinction for HNSW upper-layer pins.

The goal is: **a sealed collection must not require RAM proportional to the
full vector payload.** Latency, recall, and page-cache budget then become
trade-offs — not a hard “fits in DRAM” gate.

## Guiding principles

1. **Mutability boundary.** WAL and memtable stay float32 and heap-backed.
   Aggressive residency and packing apply when a segment is sealed or
   compacted — never by mutating mapped pages in place.
2. **Encoding ≠ residency.** `VectorEncoding` chooses on-disk / logical bytes
   per vector. `StoragePolicy::Residency` chooses whether those bytes are
   pinned, prefaulted/cached, or cold-mapped. Users can pick
   `float16 + cold`, `int8_sq + cached`, etc. independently.
3. **File-backed before algorithm churn.** mmap (or equivalent range reads)
   for immutable vector blocks is higher leverage than inventing a new ANN
   first. Aster already ships int8 (~4×) and 1-bit (~32× asymptotic) encodings;
   mmap removes the requirement that even those bytes stay resident.
4. **Measure anonymous vs file-backed separately.** mmap virtual size ≠ RAM.
   Report `VectorHeapBytesUsed()` / anonymous RSS apart from resident
   file-backed pages and logical `VectorBytesUsed()`.
5. **Pin only navigation state.** Upper HNSW layers / entry points stay small
   and local; bulk layer-0 adjacency and full vectors are the reclaimable
   plane.

## Chosen architecture (three planes)

```text
Query
  → Resident navigation   (HNSW upper layers / centroids — tens of MB)
  → Traversal plane       (mmap/SSD: layer-0 graph + SQ/RaBitQ/PQ codes)
  → Full-fidelity vectors (mmap/SSD: float16/float32 or compact SSTable block)
       ↑ only for Get / optional exact rerank of a small candidate set
```

This matches the shape used by DiskANN (graph + compact codes vs full
vectors on SSD), Faiss mmap IVF lists, Annoy’s immutable mmap indexes, and
Qdrant’s cold/cached/pinned placement — adapted to Aster’s per-segment LSM
lifecycle (new file → fsync → atomic manifest publish; old mappings live until
readers drop their segment ref).

## Decision log

| Choice | Decision | Why |
| --- | --- | --- |
| First milestone | mmap sealed vector blocks | Dominant RAM was packed payload + reopen `DecodeAll`; immutable segments make mmap natural |
| Default residency | `Residency::kCold` | Lowest steady-state anonymous heap; OS may reclaim untouched pages |
| `kCached` / `kPinned` | Explicit opt-in | Prefault or heap-copy when latency matters more than cold RSS |
| Reopen path | No `DecodeAll` on open | Bit-compatible search via packed/`Get`; avoid float32 spike |
| Durable flush | Write SSTable then remap | Sealed in-memory segment matches disk residency immediately |
| HNSW READY search | Score from packed/mmap store | Avoid a second full float32 corpus beside the segment |
| Distance hot path | Direct int8 / binary kernels (L2/Dot) | mmap fixes residency; decode-to-float would burn CPU instead |
| Cosine on packed | Score int8 and binary codes directly | No decoding on the hot path |
| PQ / OPQ | Deferred | Encoding already compresses; PQ helps when the *traversal* working set itself must be tiny — after mmap |
| Columns and inverted indexes | Read in place from the mapped file, one stream per column | A filter touches the values of the candidates only; nothing is on the heap but a few bytes per stream |
| Words and sparse vectors | Bit-packed blocks with their highest score, instead of a map in RAM | 1.94 bytes per word and 3.25 per sparse value on disk, and most blocks are never read |
| Whole-segment compression | Not for vector/graph pages | Random ANN access; Zstd/LZ4 belong on metadata / cold blobs |
| Row ids, versions, metadata | Read in place from the mapped file | One heap object per row outweighed everything else once vectors were mapped |
| Graph layer-0 mmap | Default since 1.7.0; `graph_base = kPinned` keeps it on the heap | With enough memory it is as fast as the heap; short of memory the system can drop its pages instead of killing the process |
| Clustered disk index (SPANN/HFresh-style) | Later optional index type | Predictable I/O at huge scale; not required to break RAM∝N |
| `O_DIRECT` / io_uring | Later | Correct mmap + measurable page cache first |
| Public API | Additive `storage_policy` | Existing `vector_encoding` unchanged |

## What shipped vs deferred

**Shipped**

- `MappedFile` for sealed `.ast` reads
- `RowTable`: ids, versions and metadata viewed in the mapped `.ast` file. A row takes
  4 heap bytes, plus 8 per tag
- HNSW layer 0 viewed in the mapped `.hnsw` file, upper layers on the heap
- Row lists for rare tags ([sstable-format.md](sstable-format.md) §7.6)
- Freed memory goes back to the system after flushes and graph builds
- `CompactVectorStore` file-backed views (`HeapBytesUsed() == 0` when mapped)
- `StoragePolicy` / `Residency` (`cold` / `cached` / `pinned`)
- Bounded `PageCache` helper for hot-page promotion
- Flush/Open handoff without heap-proportional vector payload
- Packed HNSW scoring; int8 and binary codes are scored directly for all metrics
- `//aster/bench:ram_efficiency_bench` (asserts anonymous vector heap = 0 under cold)

**Deferred (ordered)**

1. Locality-aware order of nodes, so that a graph larger than memory needs fewer
   page faults per search
2. Approximate traversal + exact batch rerank over-fetch
3. PQ64/PQ96 (then OPQ if recall warrants)
4. Async NVMe / record cache when page faults dominate
5. Clustered disk index with centroids chosen across segments; the IVF index of 1.7.0
   clusters each segment on its own

## Operational knobs

```cpp
options.vector_encoding = aster::VectorEncoding::kInt8Sq;   // size on disk
options.storage_policy.vectors = aster::Residency::kCold;   // default
options.storage_policy.cache_budget_bytes = 256ull << 20;   // hot-page budget
```

| Goal | Prefer |
| --- | --- |
| Minimum anonymous RSS | `kCold` + `int8_sq` or `binary_rabitq` |
| Lower cold-query latency | `kCached` (prefault) or `kPinned` |
| Highest fidelity | `float16`/`float32` still with `kCold` if RAM-bound |

Object-store HOT/WARM/COLD (`StorageMode`) is orthogonal: it controls
mirroring and S3 block-cache behaviour, not SSTable mmap residency.

## Measured stress results (2026-10-30)

Host: **Apple M4**, macOS 26.6.2, cold mmap
(`StoragePolicy::vectors = kCold`), `vector_encoding=int8_sq`, WAL
`SyncPolicy::kNever`, **HNSW background build off** (exact scan — latency is
a correctness/throughput floor, not an HNSW claim). Anonymous vector heap is
read from sealed `.ast` packed stores after reopen (`0` ⇒ file-backed).

Harness: `//aster/bench:ram_stress_bench` (single durable `Db` + in-process
3×`Db` with `Coordinator` RF=3, quorum writes/reads).

### Single-node durable (cold mmap)

| Metric | Value |
| --- | ---: |
| Vectors | 50 000 |
| Dimension | 384 |
| Encoding | `int8_sq` |
| Raw float32 payload | 73.24 MiB |
| Logical packed payload | 7.46 MiB |
| Anonymous vector heap | **0 B (file-backed)** |
| Load + flush | 2.83 s (≈17.7k upserts/s) |
| Reopen | 0.121 s |
| Search QPS (warm, exact) | 21.3 |
| Search p50 / p95 / p99 | 45.6 / 56.3 / 68.9 ms |
| Write p95 (ingest) | 0.019 ms |
| Process RSS max | 135.8 MiB |
| Searches / errors | 500 / 0 |

### 3-node RF=3 Coordinator (cold mmap per replica)

In-process three durable replicas + coordinator (not a kind/K8s cluster).
With RF=3 on three nodes every key is stored on every replica; anonymous
heap below is the **sum** across the three sealed stores after reopen.

| Metric | Value |
| --- | ---: |
| Vectors | 30 000 |
| Dimension | 384 |
| Encoding | `int8_sq` |
| Raw float32 payload | 43.95 MiB |
| Logical packed (per replica) | 3.64 MiB |
| Anonymous vector heap (3 replicas) | **0 B (file-backed)** |
| Quorum load + flush | 3.52 s (≈8.5k writes/s) |
| Reopen (3 nodes) | 0.379 s |
| Mixed quorum-read + ANN QPS | 33.8 |
| Combined op p50 / p95 / p99 | 28.6 / 34.4 / 39.4 ms |
| Quorum write p95 | 0.090 ms |
| Process RSS max | 337.3 MiB |
| Searches / errors | 500 / 0 |

### Gate check (`ram_efficiency_bench`)

Same host, 50k × 384 `int8_sq` flush+reopen:

```text
anonymous_vector_heap_bytes=0
file_backed=yes
reduction_vs_raw=100.0%   # vs float32 payload for the sealed vector heap
```

### How to reproduce

```bash
# Anonymous-heap gate
bazel run //aster/bench:ram_efficiency_bench -- --n 50000 --dim 384 --encoding int8_sq

# Single-node + 3-node RF=3 stress (writes Markdown tables to stdout)
bazel run //aster/bench:ram_stress_bench -- \
  --single-n 50000 --cluster-n 30000 --dim 384 --encoding int8_sq --searches 500
```

## Large exact-scan benchmark (2026-11-20)

The `ram_stress_bench` single-node workload was run on an Apple M4 with
32 GiB RAM and macOS 26.6.2, using optimized (`-c opt`) builds before and
after the 1.0.2 changes. Each run loaded 10 million synthetic normalized
384-dimensional vectors, `int8_sq`, L2, cold mmap, WAL sync disabled, and
HNSW background build disabled. The deterministic harness performed 20
sequential top-10 searches after reopen, including the first query.

| Metric | 1.0.1 | 1.0.2 |
| --- | ---: | ---: |
| Search p50 | 2100.474 ms | 256.051 ms |
| Search QPS | 0.5 | 3.9 |
| Peak process RSS | 5790.0 MiB | 6073.7 MiB |
| Search errors | 0 | 0 |

This is about 8.2× lower median latency in this workload, not an ANN
benchmark or a general production capacity claim. Twenty queries are too few
to characterize tail latency, and the shared machine was not isolated.
The benchmark does not measure recall. The optimized path keeps exhaustive
scanning, uses ARM64 NEON for packed int8 L2 scoring, and uses up to four
threads for large unfiltered server-profile searches over multiple exact
int8 segments. That trades CPU concurrency for latency; HNSW, filtered
queries, other encodings and small scans do not use the parallel fan-out.
The NEON reduction uses double-precision accumulation in a different order
than the scalar loop, so scores at floating-point ties can differ slightly.
As in [Faiss's implementation notes](https://github.com/facebookresearch/faiss/wiki/Implementation-notes),
efficient distance kernels and workload shape matter; its batch-oriented BLAS
and approximate indexes are different techniques and were not used here.

```bash
bazel build -c opt //aster/bench:ram_stress_bench
bench_dir="$(mktemp -d)"
nice -n 10 bazel-bin/aster/bench/ram_stress_bench \
  --single-only --single-n 10000000 --dim 384 --encoding int8_sq \
  --searches 20 --root "$bench_dir/data"
```

The benchmark deletes its `--root` directory and the run needs several GiB
of disk and RAM.

### 1.0.3: prepared query for packed exact scans

On the same Apple M4 host, a subsequent change converts the query to double
once per exact segment scan, rather than converting it for every packed
vector. It also converts int8 codes to double through an exact float
representation in the NEON kernel. Scoring still uses double-precision
differences and accumulation. This applies to optimized ARM64 int8 L2
exact scans; other platforms, metrics, and encodings retain their existing
paths.

The following separate runs compare optimized 1.0.2 with the follow-up on
the same 384-dimensional workload and settings described above. They used
50 sequential searches at 1 million vectors and 30 at 10 million, with each
process run at lower priority. The 10-million-vector comparison was repeated
in reverse order (1.0.3 first). All runs had zero reported search errors.

| Vectors | Metric | 1.0.2 | 1.0.3 |
| --- | --- | ---: | ---: |
| 1 million | Search p50 (ms) | 25.296 | 21.555 |
| 1 million | Searches per second | 39.0 | 46.6 |
| 1 million | Peak process RSS (MiB) | 974.1 | 1316.5 |
| 10 million | Search p50 (ms) | 252.060 | 214.753 |
| 10 million | Searches per second | 3.9 | 4.7 |
| 10 million | Peak process RSS (MiB) | 5880.5 | 5574.1 |
| 10 million, reverse order | Search p50 (ms) | 270.200 | 219.680 |
| 10 million, reverse order | Searches per second | 3.7 | 4.5 |
| 10 million, reverse order | Peak process RSS (MiB) | 6570.7 | 5569.4 |

At 10 million, median latency was about 14.8% and 18.7% lower in the two runs
(1.17× and 1.23× faster). The machine was shared, and peak RSS is a
whole-process high-water mark affected by loading and caching, not evidence
that the change reduces memory use.
These runs do not establish tail latency, recall, or production capacity.
The benchmark command above can be used with `--single-n 1000000 --searches
50` or `--single-n 10000000 --searches 30`; compare against a separate
optimized build of tag `v1.0.2`.

### 1.1.0 versus 1.0.3

1.1.0 scores exact scans from a packed query and, on the server
profile, splits a scan across up to eight workers once the packed payload
is at least 8 MiB. The earlier server path used up to four workers.
HNSW builds can use more than one thread (`index_build_threads`; 0 means
all cores on the server profile). These notes compare an optimized build of
1.1.0 with a separate optimized build of tag `v1.0.3`.

Exact-scan runs used the same `ram_stress_bench` settings as the tables
above, on an Apple M4 with 32 GiB RAM and macOS 26.7.3, 30 sequential
top-10 searches, cold mmap, WAL sync disabled, and HNSW off. The
50,000-vector pair was repeated in reverse order. All runs reported zero
search errors. The host was shared and not isolated.

| Vectors | Encoding | 1.0.3 p50 (ms) | 1.1.0 p50 (ms) | 1.0.3 QPS | 1.1.0 QPS | 1.0.3 RSS (MiB) | 1.1.0 RSS (MiB) |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 50,000 | `int8_sq` | 3.838 | 0.222 | 259.1 | 4336.0 | 133.8 | 121.8 |
| 50,000, reverse | `int8_sq` | 3.833 | 0.216 | 259.6 | 4430.1 | 133.8 | 121.7 |
| 100,000 | `int8_sq` | 7.749 | 0.413 | 128.8 | 2365.6 | 204.2 | 170.2 |
| 1,000,000, reverse | `int8_sq` | 22.064 | 3.624 | 45.4 | 272.3 | 967.8 | 676.7 |
| 50,000 | `float32` | 1.221 | 0.691 | 807.9 | 1412.5 | 268.4 | 208.2 |

Load plus flush at 1,000,000 int8 vectors was 11.38 s on 1.0.3 and 5.15 s
on 1.1.0. Thirty queries are too few for tail latency. RSS is a
whole-process high-water mark, including resident mapped pages. The
10,000,000-vector size from the 1.0.3 table was not re-run.

HNSW runs used `//aster/bench:ann_raw_bench`, in-memory, float32, `M=16`,
`efConstruction=200`, `ef=128`, top-10, and 1,000 queries. Both sides used
one `Upsert` per row, because 1.0.3 has no `UpsertBatch`. SIFT and GloVe
ground truth for the 100,000-vector subsets was recomputed. SIFT1M used the
ann-benchmarks neighbor list. Recall is recall@10.

| Dataset | Metric | 1.0.3 load (s) | 1.1.0 load (s) | 1.0.3 QPS | 1.1.0 QPS | 1.0.3 p50 (ms) | 1.1.0 p50 (ms) | 1.0.3 recall | 1.1.0 recall |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Fashion-MNIST 60,000 × 784 | L2 | 20.847 | 7.256 | 3459.0 | 3261.7 | 0.282 | 0.297 | 0.9988 | 0.9994 |
| SIFT 100,000 × 128 | L2 | 15.237 | 9.503 | 5718.5 | 7806.4 | 0.174 | 0.129 | 0.9987 | 0.9973 |
| GloVe 100,000 × 100 | cosine | 34.163 | 27.004 | 3922.6 | 7397.3 | 0.258 | 0.133 | 0.9131 | 0.9108 |
| SIFT 1,000,000 × 128 | L2 | 1152.477 | 150.571 | 963.5 | 4392.7 | 0.557 | 0.219 | 0.9902 | 0.9899 |

Fashion-MNIST search stayed about the same; the other three searched
faster. GloVe recall moved from 0.9131 to 0.9108. SIFT1M search p95 was
1.890 ms on 1.0.3 and 0.300 ms on 1.1.0. A batch-upsert load of
the same Fashion-MNIST set took 5.643 s and is not comparable to the
1.0.3 load column. Faiss and hnswlib were not installed, so those libraries
were not measured.

```bash
bazel build -c opt //aster/bench:ann_raw_bench
# train.f32, queries.f32, and gt.i32 are raw little-endian dumps.
bazel-bin/aster/bench/ann_raw_bench \
  --train train.f32 --queries queries.f32 --gt gt.i32 \
  --n 60000 --nq 1000 --dim 784 --k-gt 100 --metric l2 \
  --single-upsert
```

### 1.7.0 versus 1.6.0

The published 1.6.0 image and a 1.7.0 image, one container each with 4 CPUs on
Docker for an Apple M4, `float32`, cosine, `M=16`. Documents have a 17-byte id, a
small metadata string and tags, and were sent over HTTP 500 at a time. "Settled" is
one segment with its graph. Values are MiB from the container's cgroup; anonymous
memory cannot be reclaimed, page cache can. One run each.

| Workload | Measure | 1.6.0 | 1.7.0 |
| --- | --- | ---: | ---: |
| 100,000 × 100, 3 of 50 tags each | Anonymous, after searches | 62.6 | 7.0 |
| | Anonymous, after a restart | 59.9 | 5.5 |
| | Total with page cache, after searches | 128.3 | 72.6 |
| | Peak while loading and indexing | 341.5 | 201.8 |
| 30,000 × 32, one unique tag each | Anonymous, after searches | 23.0 | 8.3 |
| | Total with page cache, after searches | 146.0 | 23.9 |
| | Peak while loading and indexing | 366.3 | 38.4 |
| | Data on disk | 117.3 | 10.2 |

The first workload is dominated by 38 MiB of vectors and 13 MiB of graph, which now
are page cache only. The second one shows the cost of rare tags, which used to grow
with the square of the number of documents.

Buffered writes also take less: until 1.6.0 the write buffer kept every vector
twice.

### Index kinds, encodings and several vectors

The 1.7.0 image as above, 100,000 GloVe vectors of 100 dimensions with cosine and one tag
each, compacted into one segment. Memory is anonymous memory after thousands of searches.
Recall@10 and searches per second are from 8 clients over HTTP on the same laptop. One run
each, so read the speeds as an order of magnitude.

| Index, encoding | Memory (MiB) | Index file (MiB) | Data on disk (MiB) | Ready after (s) | Recall@10 at searches/s |
| --- | ---: | ---: | ---: | ---: | --- |
| `hnsw`, `float32` | 11.2 | 11.5 | 54.5 | 7.2 | 0.90 at 9,093, 0.95 at 7,264 |
| `hnsw`, `int8` | 10.9 | 11.5 | 26.3 | 4.8 | 0.89 at 10,236, 0.94 at 9,045 |
| `ivf`, `float32` | 3.0 | 0.5 | 43.6 | 2.5 | 0.89 at 5,773, 0.95 at 3,829, 0.99 at 2,178 |
| `ivf`, `int8` | 6.7 | 0.5 | 15.3 | 1.5 | 0.89 at 8,505, 0.94 at 7,080, 0.98 at 4,452 |
| `flat`, `int8` | 8.7 | 0 | 14.8 | 1.4 | 0.99 at 4,256 |

Memory varies by several MiB with when the allocator gives pages back; what differs
reliably is the size of the files. Ready means loaded, merged and indexed.

Two vectors of 100 dimensions per document took 13.4 MiB of memory and 104.5 MiB on disk.
The same vectors in two collections took 13.5 and 109.1 MiB.

## Longer-term scale targets

After warm-up with a corpus larger than the RAM budget, treat these as
**engineering targets** (not claimed current results):

| Scale (approx.) | Anonymous working-set intent |
| --- | --- |
| 100k × 768-d | tens–low hundreds of MiB, not full float32 payload |
| 1M × 768-d | hundreds of MiB with cold mmap + compact encoding |
| 10M × 1536-d | ~1–1.5 GiB class budgets only if vectors/graph base stay file-backed |

Always record: recall@k, latency percentiles, **anonymous RSS**, heap vector
bytes, resident file pages if available, page faults / bytes read per query,
and cold vs warm first-query latency. Re-run with
`background_index_build=true` when quoting HNSW latency.

## References (external ideas, not dependencies)

- Annoy — immutable mmap index, optional prefault
- Faiss — `OnDiskInvertedLists` / mmap IVF
- Qdrant — cold/cached/pinned for vectors and HNSW links
- DiskANN / SPANN / HFresh — disk traversal + compact resident codes / centroids

Aster deliberately vendors none of these; the decisions above are the
adaptation to an LSM sealed-segment engine.
