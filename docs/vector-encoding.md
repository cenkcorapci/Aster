# Compact vector encoding

How Aster packs sealed vectors for **RAM and disk**. Normative wire values live
in [`sstable-format.md`](sstable-format.md) (§5 `vector_encoding`, §7.4).
Design choices (mmap first, encoding vs residency, deferred PQ/graph tiers):
[`ram-efficiency.md`](ram-efficiency.md).

## Purpose

At **200 000 × 512** float32 vectors the payload alone is **≈ 409.6 MiB**. The
HNSW graph is a small fraction of that (`indexing.md` §10.2). Encoding shrinks
on-disk size; **mmap cold residency** keeps sealed payloads out of anonymous
RSS so corpus size does not force heap size.

## Encodings

| `VectorEncoding` | Header byte | Bytes / vector (`D` dims) | 200k×512 payload |
| --- | ---: | --- | ---: |
| `kFloat32` | 0 | `4D` | 409.6 MiB |
| `kFloat16` | 1 | `2D` | 204.8 MiB |
| `kInt8Sq` | 2 | `D + 4` | ≈ 103.2 MiB |
| `kBinaryRabitq` | 3 | `⌈D/8⌉ + 4` | ≈ 13.6 MiB |
| `kBits` | 4 | `⌈D/8⌉` | ≈ 12.2 MiB |

Over HTTP and in the clients they are called `float32`, `float16`, `int8` and `binary`;
`kBits` comes with the metrics that need it.

### float16

IEEE-754 binary16, little-endian. Near-lossless for typical embedding ranges. It ends
at ±65,504; larger values are refused when written.

### int8_sq (recommended default for the 200k×512 target)

Per-vector asymmetric scalar quantization:

```text
scale = max |x_i| / 127
code_i = round(clamp(x_i / scale, -127, 127))
```

No training set. All metrics score the packed codes directly. Expect ~4× compression with high recall; raise
`ef_search` / over-fetch if needed.

### binary_rabitq

RaBitQ-inspired **1 bit/dim** (Gao & Long, SIGMOD 2024) without vendoring Faiss:

1. Apply a fixed seeded ±1 diagonal (cheap JL-style preconditioner).
2. Store sign bits + an `f32` scale so reconstructed energy matches `‖x‖₂`.
3. All metrics score the packed bits directly, through a small table per query.

Best extreme compression; recall is lower — prefer for cold tiers or when disk
footprint is the hard constraint. Multi-bit RaBitQ / PQ are reserved for future
header values.

### bits

One bit per dimension, set where the value is 1, for the metrics `kHamming` and
`kJaccard`. Lossless, since those take only zeros and ones. Collections with these metrics
always use it, and no others can.

### Several vectors per row

Each [named vector](tutorials/database-management.md#several-vectors-per-row) has its own
encoding. The codes of a row's vectors are stored next to each other in one record of fixed
size, so a segment still has one vector block to map. Four more bytes per row say which
vectors it has. The space of a missing one is not saved.

## API

```cpp
aster::Db::Options options;
options.dimension = 512;
options.data_dir = "/var/lib/aster/compact";
options.vector_encoding = aster::VectorEncoding::kInt8Sq;
// Default StoragePolicy::vectors = Residency::kCold (mmap, no heap copy).
// options.storage_policy.vectors = aster::Residency::kPinned;  // force heap

auto opened = aster::Db::Open(options);
if (!opened.ok()) { /* handle opened.status() */ }
std::unique_ptr<aster::Db> db = std::move(opened.value());

aster::Row row;
row.id = "doc-1";
row.vector.resize(512);
row.timestamp = 1;
db->Upsert(std::move(row));
db->Flush();  // packs + remaps the sealed segment; WAL/memtable stay float32
```

- **Memtable / WAL** stay float32 (write path unchanged).
- **Flush / compact** write the SSTable vector block in the chosen encoding,
  then reopen via mmap when `data_dir` is set.
- **Sealed segments** mmap uncompressed vector blocks by default
  (`StoragePolicy::vectors = kCold`). `CompactVectorStore` may be file-backed
  (`HeapBytesUsed() == 0`); `Segment::VectorBytesUsed()` is the logical
  payload size, `VectorHeapBytesUsed()` is anonymous RAM.
- `Get` materializes one vector; exact / HNSW search scores packed codes
  without keeping a float32 copy of the corpus.
- HNSW builds read the packed codes in place, persist `.hnsw`, then READY search
  reuses the sealed packed/mmap store.

### Residency (`StoragePolicy`)

| `Residency` | Sealed vectors |
| --- | --- |
| `kCold` (default) | mmap, demand-paged (`MADV_RANDOM`) |
| `kCached` | mmap + prefault of the vector extent |
| `kPinned` | heap copy of the packed payload |

Encoding and residency are orthogonal: e.g. `int8_sq + cold` or
`float16 + pinned`. Report **anonymous heap** and **file-backed** sizes
separately; mmap RSS is reclaimable page cache, not a hard working-set claim.

## Status

| Approach | Verdict in Aster |
| --- | --- |
| float16 / int8 SQ | Shipped |
| RaBitQ 1-bit | Shipped as `binary_rabitq` (practical subset) |
| mmap sealed vectors | Shipped — default cold residency |
| Product quantization | Deferred — codebook train + LUT distance |

## Tests

- `//aster/index:vector_encoding_test` — sizes for 200k×512, round-trips, RMSE
- `//aster/storage:storage_test` — SSTable encodings, mmap cold/pinned, packed search
- `//aster/integration:integration_test` — durable int8 + binary disk size
- `//aster/bench:ram_efficiency_bench` — anonymous heap vs logical payload after reopen
- `//aster/bench:ram_stress_bench` — single-node + 3-node RF=3 cold-mmap stress
  (results in [`ram-efficiency.md`](ram-efficiency.md))
