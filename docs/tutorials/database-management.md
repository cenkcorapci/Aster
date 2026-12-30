# Tutorial: database management

Manage a single-node Aster database with the C++ `aster::Db` API (and the
demo CLI / BusyBox image). This is the in-process path: one collection per `Db`,
one index per segment and vector, and durable SSTables + WAL when `data_dir` is set.

The public contract is [`aster/db/db.h`](../../aster/db/db.h). Link with
Bazel dep [`//aster:embedded_lib`](../../aster/BUILD.bazel). Breaking
changes are announced in [`CHANGELOG.md`](../../CHANGELOG.md) and follow
[versioning.md](../versioning.md) (version macros: `ASTER_VERSION_*` in
`aster/core/version.h`).

For many collections over the network, run `aster serve`. To configure and manage
those, use a [client library](client-libraries.md#configuration-and-management) or
the [HTTP API](http-api.md).

## Prerequisites

- Bazel (see `.bazelversion`) and a C++20 toolchain
- Optional: Docker for the BusyBox image

```bash
bazel test //aster/...
bazel run //aster/cli:aster -- --data-dir /tmp/aster-demo
```

## Concepts

| Piece | Role |
| --- | --- |
| Memtable | In-memory write buffer (LWW per id) |
| Segment | Immutable flushed rows + vector index |
| WAL | Crash recovery for unflushed writes (durable mode) |
| Manifest | Lists live SSTable segments |
| Flush | Seal memtable → new segment (+ SSTable on disk) |
| Compact | Merge segments, drop tombstones (full compact) |

Deletes are tombstones. They disappear only after a full compaction that
covers every segment that might still hold an older version.

`Db` is safe for concurrent calls from multiple threads on one instance
(see the thread-safety note in `db.h`). `Get` and `Search` read an immutable
snapshot, so they run in parallel with writes, `Flush`, `Compact`, and index
builds. A search sees every write acknowledged before that search began.
Writers are applied one group at a time. More in
[consistency guarantees](../consistency.md).

## Open a database

**In-memory** (no durability — fine for tests):

```cpp
#include "aster/db/db.h"

aster::Db::Options opt;
opt.dimension = 384;
opt.metric = aster::Metric::kCosine;
aster::Db db(opt);
```

**Durable** (directory must exist or be creatable):

```cpp
aster::Db::Options opt;
opt.dimension = 384;
opt.metric = aster::Metric::kCosine;
opt.data_dir = "/var/lib/aster/demo";
opt.wal_sync = aster::SyncPolicy::kAlways;           // or kEveryMs / kNever
opt.memtable_flush_bytes = 64 << 20;                 // ~64 MiB
opt.memtable_flush_ms = 0;                           // >0 enables timed flush
opt.compaction_tier_threshold = 4;                   // 0 disables size-tiered
opt.max_segments_before_compact = 8;                 // hard cap; 0 disables
opt.idle_compaction_ms = 5000;                       // flush and merge when idle; 0 disables

auto opened = aster::Db::Open(opt);
if (!opened.ok()) { /* handle opened.status() */ }
std::unique_ptr<aster::Db> db = std::move(opened.value());
```

`Open` loads the manifest, opens each SSTable, then replays the WAL.

CLI equivalent:

```bash
bazel run //aster/cli:aster -- --data-dir /tmp/aster-demo
# or: ASTER_DATA_DIR=/tmp/aster-demo bazel run //aster/cli:aster
```

## Write, read, search

```cpp
aster::Row row;
row.id = "doc-1";
row.vector = /* size == opt.dimension */;
row.timestamp = 1;                    // LWW: higher timestamp wins
row.tags = {"electronics", "sale"};
row.metadata = /* opaque bytes */;

if (!db->Upsert(std::move(row)).ok()) { /* … */ }

// One WAL write and at most one fsync for the whole batch. The batch is
// rejected as a whole if any vector has the wrong dimension.
// if (!db->UpsertBatch(std::move(rows)).ok()) { /* … */ }

auto got = db->Get("doc-1");          // nullopt if missing or tombstoned

aster::SearchRequest req;
req.vector = query;
req.top_k = 10;
req.ef_search = 0;                    // 0 = hnsw_params.ef_search_default
req.tags = {"electronics"};           // must have *all* listed tags
auto hits = db->Search(req);          // higher score is always better
```

Metrics: `kCosine`, `kDot`, `kL2` (score = −distance²), `kL1` (−distance), and for
vectors of zeros and ones `kHamming` (−differing bits) and `kJaccard`.

Other things a request can ask for:

```cpp
req.like = "doc-1";                   // near a stored row, instead of req.vector
req.offset = 10;                      // the next page
req.min_score = 0.7f;                 // only good matches
req.probes = 32;                      // effort of an IVF index
auto result = db->TrySearch(req);     // tells why, where Search() returns no hits
```

```cpp
db->Delete("doc-1", /*timestamp=*/2); // tombstone; needs newer timestamp
```

## Index and encoding

```cpp
opt.index = aster::IndexKind::kIvf;                          // or kHnsw (default), kFlat
opt.ivf_params.lists = 256;                                  // 0 = square root of the rows
opt.vector_encoding = aster::VectorEncoding::kInt8Sq;        // a quarter of the size
```

Which one to choose: [index kinds](../indexing.md#12-index-kinds),
[encodings](../vector-encoding.md).

## Several vectors per row

```cpp
aster::Db::Options opt;
opt.data_dir = "/var/lib/aster/shop";
opt.vectors = {
    {.name = "title", .dimension = 384},
    {.name = "image", .dimension = 512, .metric = aster::Metric::kL2,
     .encoding = aster::VectorEncoding::kInt8Sq, .index = aster::IndexKind::kIvf}};
auto db = std::move(aster::Db::Open(opt).value());

aster::Row row;
row.id = "sku-1";
row.timestamp = 1;
if (auto st = db->JoinVectors({{"title", title}, {"image", image}}, &row); !st.ok()) {
  /* unknown name, wrong size … */
}
db->Upsert(row);

aster::SearchRequest req;
req.fields = {{.field = "title", .vector = title, .weight = 2.0f},
              {.field = "image", .vector = image}};
req.fusion = aster::Fusion::kRank;    // or kScore
for (const auto& hit : db->Search(req)) {
  for (const auto& [field, score] : hit.field_scores) { /* … */ }
}

auto vectors = db->SplitVectors(*db->Get("sku-1"));   // back to a map by name
```

A row needs at least one of the vectors. `Db::Options::vectors` replaces `dimension`,
`metric`, `index` and `vector_encoding`, and is fixed for the life of the `data_dir`. How
ranks and scores are combined: [indexing reference](../indexing.md#44-several-vectors-per-row).

## Columns, words and expiry

[Columns](../columns.md) are typed values next to the vector. Searches return them, and find
rows by the words in those with `search`:

```cpp
aster::Db::Options opt;
opt.data_dir = "/var/lib/aster/products";
opt.dimension = 384;                  // leave out for rows without a vector
opt.columns = {
    {.name = "title", .type = aster::ColumnType::kString, .search = true},
    {.name = "price", .type = aster::ColumnType::kFloat}};
auto db = std::move(aster::Db::Open(opt).value());

aster::Row row;
row.id = "sku-1";
row.timestamp = 1;
row.vector = embedding;
aster::AppendField(0, "Red desk lamp", &row.fields);          // in the order of the columns
aster::AppendField(1, aster::FloatValue(29.9), &row.fields);  // leave out what has no value
row.expires_at = 1893456000000000;    // microseconds since the epoch; 0 = never
if (auto st = db->Upsert(std::move(row)); !st.ok()) { /* wrong type, too long … */ }

aster::SearchRequest req;
req.vector = embedding;               // leave out to search by words alone
req.match = {{.column = "title", .text = "desk lamp"}};
req.columns = {"price"};
for (const auto& hit : db->Search(req)) {
  if (auto price = aster::FindField(hit.fields, 1)) {
    std::cout << hit.id << " " << aster::FloatOf(*price) << "\n";
  }
}
```

Columns are fixed for the life of the `data_dir`. From `expires_at` on, a row is as good as
deleted; merges remove it from the files. Filtering, sorting and grouping hits is a step after
the search: `aster::Refine` in [`aster/query/refine.h`](../../aster/query/refine.h).

Set `req.cancel` to a `std::atomic<bool>` to end a search from another thread. `TrySearch`
then returns `kCancelled`.

## Flush and compact

```cpp
db->Flush();     // memtable → segment; durable: write SSTable, truncate WAL
db->Compact();   // merge all segments; drop tombstones
```

Notes:

- A background thread auto-flushes when `memtable_flush_bytes` is exceeded
  and/or when `memtable_flush_ms` elapses with a non-empty memtable.
- After flush, size-tiered compaction may run (`compaction_tier_threshold`);
  `max_segments_before_compact` is an additional full-compact safety cap
  (set either to `0` to disable that policy).
- Prefer periodic flush under write load so crash recovery stays short.

Inspect:

```cpp
db->segment_count();
db->memtable_rows();
db->approximate_row_count();
db->data_dir();
```

## Docker (BusyBox)

```bash
./scripts/docker-build.sh
docker run --rm -v aster-data:/data aster:local                      # demo
docker run --rm -v aster-data:/data -e ASTER_MODE=serve \
  -p 127.0.0.1:8080:8080 aster:local                                 # HTTP API
```

Releases are on GHCR: `ghcr.io/cenkcorapci/aster`. Without arguments the image runs
the demo CLI with `ASTER_DATA_DIR=/data`; `ASTER_MODE=serve` starts the server. Mount a volume so
SSTables and WAL survive restarts. Do not run as root without the image
entrypoint’s `su-exec` path.

## Embedded / MCU

Tiny profile (no POSIX disk):

```bash
bazel build --config=arduino //aster/embedded
# → bazel-bin/aster/embedded/libembedded.a
```

API: `aster::embedded::Db` — same upsert/search/flush/compact ideas, flush
triggered by row count (`memtable_flush_rows`), in-memory only. Shares the
product version (`ASTER_VERSION_*`) but is a separate header/API from
`aster::Db`.

Firmware-in-emulator (ESP32 Arduino + Espressif QEMU):

```bash
make sim-arduino            # cross-compile + boot under QEMU, expect ASTER_OK
make sim-arduino-native     # same harness on the host (no MCU toolchain)
```

Details: [simulations/arduino/README.md](../../simulations/arduino/README.md).

## Ops checklist

1. Pick the vectors, columns, metric, index and encoding once; they are fixed for that DB directory.
   Without a `dimension`, a durable database takes that of its first row.
2. Use durable mode. `kAlways` syncs before every acknowledgement; `kEveryMs` groups
   syncs and can lose the last few milliseconds on power loss.
3. Flush regularly; keep compaction thresholds modest (defaults are fine).
4. Compact after heavy delete/update churn to reclaim space.
5. Back up `data_dir` (`MANIFEST`, `seg_*.ast`, `index/` and all `WAL*` files) as a consistent set
   after a flush (or while the process is stopped).

## Limits

- One collection per `Db`. For more, open several directories or run `aster serve`.
- Vector values must be finite, and small enough that a vector's squared length fits a
  `float`; with `kFloat16` at most 65,504.
- One process at a time. `aster serve` locks its data directory, `Db::Open` does not.
- A search with tags scans the matching rows exactly instead of using the graph. With
  `request.fast_tags = true` it may use the graph when many rows match.
- Object storage (`storage_mode` WARM and COLD) needs an `object_store` that you
  supply. Its requests are not signed with SigV4, so AWS S3 rejects them.

Next: [client libraries](client-libraries.md).
