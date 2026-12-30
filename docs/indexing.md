# Aster indexing reference

Normative reference for vector indexing: HNSW and IVF, immutable per-segment
indexes inside the LSM engine, and distributed search behavior.

**Implementation status:** segmented HNSW and IVF are implemented (PENDING exact →
READY graph search).
Sealed vector payloads default to **mmap / cold residency**
([`vector-encoding.md`](vector-encoding.md);
[`ram-efficiency.md`](ram-efficiency.md)). Lifecycle invariants are
specified in [`tla/AsterLsmIndex.tla`](../tla/AsterLsmIndex.tla) and
[`tla/AsterReplication.tla`](../tla/AsterReplication.tla) — do not change
those semantics without updating the specs.

Contents:


1. [Background: the ANN problem](#1-background-the-ann-problem)
2. [HNSW: the algorithm](#2-hnsw-the-algorithm)
3. [Immutable graphs](#3-immutable-graphs)
4. [Segmented HNSW: indexing inside the LSM tree](#4-segmented-hnsw-indexing-inside-the-lsm-tree)
5. [Deletes, updates, and visibility rules](#5-deletes-updates-and-visibility-rules)
6. [Compaction and graph maintenance](#6-compaction-and-graph-maintenance)
7. [Filtered search](#7-filtered-search)
8. [Distributed indexing and search](#8-distributed-indexing-and-search)
9. [Correctness properties](#9-correctness-properties)
10. [Performance engineering](#10-performance-engineering)
11. [Parameter reference](#11-parameter-reference)
12. [References](#12-references)

On-disk layouts: [`hnsw-format.md`](hnsw-format.md), [`ivf-format.md`](ivf-format.md).

---

## 1. Background: the ANN problem

Given a collection of vectors `V ⊂ R^d` and a query `q`, *k*-nearest-neighbor
search returns the `k` vectors minimizing a distance (L2) or maximizing a
similarity (dot product, cosine). Exact search is a linear scan: `O(N·d)`
per query. At 1M × 384-dim float32 that is ~1.5 GB of reads per query —
fine at small N (Aster's Tiny profile does exactly this), hopeless at scale.

**Approximate** nearest-neighbor (ANN) indexes trade a little recall for
orders of magnitude less work. Recall@k is the fraction of the true k
nearest neighbors that the index returns:

```
recall@k = |returned ∩ true_top_k| / k
```

Aster measures its indexes against
the exact scan (`BuildExactIndex` in `aster/index/vector_index.h`).

### 1.1 In C++

Choose build-time graph parameters on `Db::Options`, then choose the
per-query work budget with `ef_search`. This requires an HNSW-enabled build;
Tiny uses the same `SearchRequest` with exact search instead.

```cpp
aster::Db::Options options;
options.dimension = 384;
options.metric = aster::Metric::kCosine;
options.data_dir = "/var/lib/aster/docs";
options.hnsw_params.m = 16;
options.hnsw_params.ef_construction = 128;
options.hnsw_params.ef_search_default = 64;

auto opened = aster::Db::Open(options);
if (!opened.ok()) { /* handle opened.status() */ }
std::unique_ptr<aster::Db> db = std::move(opened.value());

aster::SearchRequest request;
request.vector = query;
request.top_k = 10;
request.ef_search = 128;  // 0 uses ef_search_default
auto hits = db->TrySearch(request);
```

Uniform scoring rule: Aster converts every metric to a "higher is better"
score (`Score()` in `aster/vector/distance.h`), i.e. `-L2²`, `-L1`, `dot`,
`cosine`, minus the differing bits (`kHamming`) or the Jaccard similarity. This means merge logic across segments and replicas never
branches on metric direction. It matters because merging happens in three
places (segment → node → coordinator) and a single inverted comparison
would silently return the *worst* neighbors.

### 1.2 Index kinds

`Options::index` (HTTP: `index`) says how sealed segments are searched. All kinds follow
the same life cycle (section 4), work with every metric and encoding, and are read from
mapped files.

| Kind | How it searches | Index size | Build |
| --- | --- | --- | --- |
| `kHnsw` | Walks a graph towards the query (section 2) | about 8 × M bytes per vector | Slowest |
| `kIvf` | Compares the query with the centroids of lists of near vectors, then scans the `probes` nearest lists | 4 bytes per vector, plus the centroids | Fast |
| `kFlat` | Scans every vector. Always exact | none | none |

IVF details:

- Each segment has `ivf_params.lists` lists, by default the square root of its vectors.
  Centroids come from ten rounds of k-means on a sample of at most 64 vectors per list and
  32 MiB. They are stored as `float32`, whatever the encoding of the vectors.
  At 128 dimensions and above, training can reuse assignments. After the first round a
  sampled vector is compared with its last centroid and the ones that moved. A full
  scan is used if its centroid moved, at least three quarters of the centroids moved,
  or its previous score is nonfinite. Training can stop once all centroids stabilize
  and every list has a member. The serialized index matches full-scan training.
- `L1` groups by L1 distance, `cosine` and `Jaccard` by direction, the others by L2.
- A search reads `probes` lists: those of the request, or of the collection, or a tenth of
  the lists and at least 8. More probes find more; reading all lists is exact.
- Compactions build the lists again.

## 2. HNSW: the algorithm

Hierarchical Navigable Small World graphs (Malkov & Yashunin, 2016) are a
multi-layer proximity graph:

- **Layer 0** contains *every* vector, each linked to up to `M0 = 2·M`
  near neighbors.
- **Layers 1..L** are progressively sparser "express lanes": each node is
  present in layer `l` with probability decaying exponentially; a node's
  top layer is drawn as `l = ⌊-ln(U(0,1)) · mL⌋` with `mL = 1/ln(M)`.
  Nodes on layers ≥ 1 keep up to `M` links.

```mermaid
flowchart TB
    subgraph L2["Layer 2 (sparsest — long hops)"]
        A2((a)) --- F2((f))
    end
    subgraph L1["Layer 1"]
        A1((a)) --- C1((c))
        C1 --- F1((f))
        F1 --- H1((h))
    end
    subgraph L0["Layer 0 (all vectors — short hops)"]
        A0((a)) --- B0((b)) --- C0((c)) --- D0((d))
        C0 --- E0((e)) --- F0((f)) --- G0((g)) --- H0((h))
        B0 --- E0
        F0 --- H0
    end
    A2 -.same node.- A1 -.-> A0
    F2 -.same node.- F1 -.-> F0
```

Search descends the hierarchy: coarse hops at the top get you to the right
region in `O(log N)` steps; the wide beam search at layer 0 refines the
result.

### 2.1 Search

```text
SEARCH(q, k, ef_search):
  ep ← entry point (a node on the top layer)
  for layer ← top .. 1:                 # greedy descent, beam width 1
      ep ← SEARCH-LAYER(q, {ep}, ef=1, layer).best
  W ← SEARCH-LAYER(q, {ep}, ef=ef_search, layer=0)   # beam search
  return top k of W by score

SEARCH-LAYER(q, entry_points, ef, layer):
  visited ← entry_points
  candidates ← min-heap by distance(q,·) over entry_points
  W ← max-heap of size ef (current best ef results)
  while candidates not empty:
      c ← nearest candidate
      if distance(q,c) > distance(q, furthest in W): break   # beam converged
      for e in neighbors(c) at layer:
          if e not visited:
              visited ← visited ∪ {e}
              if distance(q,e) < distance(q, furthest in W) or |W| < ef:
                  add e to candidates and W (evict furthest if |W| > ef)
  return W
```

Properties that matter for Aster:

- `ef_search ≥ k` is required; larger `ef_search` monotonically improves
  expected recall at linear extra cost. This is the per-query knob exposed
  end-to-end (client → coordinator → segment search).
- Search touches `O(ef_search · M)` vectors — for 1M×384d with
  `ef=128, M=16` that is a few thousand distance computations instead of a
  million.
- Search is read-only: on an immutable graph it needs no locks at all,
  only a per-query `visited` set.

### 2.2 Insert (used at segment build time)

```text
INSERT(x, M, ef_construction):
  l_x ← ⌊-ln(U(0,1)) · (1/ln M)⌋                 # top layer for x
  ep ← global entry point
  for layer ← top .. l_x+1:
      ep ← SEARCH-LAYER(x, {ep}, ef=1, layer).best
  for layer ← min(top, l_x) .. 0:
      W ← SEARCH-LAYER(x, {ep}, ef_construction, layer)
      neighbors ← SELECT-NEIGHBORS-HEURISTIC(x, W, M or M0)
      connect x ↔ neighbors at this layer
      for n in neighbors:                        # keep degrees bounded
          if degree(n) > limit: n.links ← SELECT-NEIGHBORS-HEURISTIC(n, n.links, limit)
      ep ← W.best
  if l_x > top: entry point ← x
```

`SELECT-NEIGHBORS-HEURISTIC` is the diversity heuristic from the paper: a
candidate is kept only if it is closer to `x` than to every neighbor
already kept. This prevents all links pointing into one dense cluster and
is what preserves graph navigability — a plain "M closest" selection
measurably hurts recall on clustered data.

Three additions keep every row within reach (the first two since 1.7.1):

- Neighbors with the same vector as `x` get at most a quarter of its places.
  Otherwise the many copies that bit vectors have would link only to each other.
- After building or merging, Aster walks layer 0 from the entry point and links
  each node it did not reach to a close one that has room.
- Then it searches for every row by its own vector with `ef = 32`, and links each
  row that is not found from where that search ended (since 1.9.1). A path to such a
  row existed, but it led through nodes too far away for a narrow beam to keep. Before,
  a search for one of 1,000,000 GloVe vectors missed that very row in 3.7% of cases with
  `ef = 64`; now in 0.03%. Builds take about a third longer.

Build cost is `O(N · log N · ef_construction · d)` in practice; building is
the expensive part of HNSW, which is precisely why Aster never rebuilds
graphs on the write path (section 4).

## 3. Immutable graphs

The classic deployment (one global, mutable HNSW protected by locks) fails
Aster's requirements:

| Problem | Cause |
| --- | --- |
| Write stalls | Insert takes `ef_construction`-wide searches + link updates; under `M`-sized lock scopes, writers contend with every reader |
| Graph degradation | Deletes leave "holes": HNSW has no cheap delete. Marking nodes deleted skews traversal; physically unlinking breaks connectivity. Long update-heavy workloads measurably lose recall (see FreshDiskANN, SPFresh) |
| No crash story | A half-updated graph is not recoverable; you need either full WAL of graph edits or a rebuild |
| Poor tiering | One giant graph cannot be partially on SSD/S3; segments can |

The industry converged on the same answer Aster uses: **immutable
per-segment graphs managed like SSTables**. Lucene (and therefore
Elasticsearch/OpenSearch) builds one HNSW graph per immutable segment and
merges them during segment merges; FreshDiskANN serves fresh writes from a
small in-memory index and periodically consolidates them into the
SSD-resident long-term index (out-of-place updates + background merge).
Aster adopts this family of designs as its core: immutable graphs,
freshness from a separate write path, quality restored by background
merges.

## 4. Segmented HNSW: indexing inside the LSM tree

### 4.1 Data flow

```mermaid
flowchart LR
    W[Client write] --> WAL[WAL append + fsync policy]
    WAL --> MT[Memtable - LWW map]
    MT -- "flush (size/time)" --> SEG1["Immutable segment<br/>rows + ID index"]
    SEG1 -- "background build" --> HNSW1["segment HNSW graph<br/>(PENDING → BUILDING → READY)"]
    SEG1 & SEG2["older segments"] -- compaction --> SEGC["merged segment + fresh graph"]
```

Rules:

1. **A write is acknowledged after WAL + memtable**, never waiting for any
   graph work. Index construction is asynchronous and off the write path.
2. **A flushed segment is immediately searchable** — before its HNSW graph
   exists — via exact scan of its vector block. Small segments are cheap to
   scan; this removes any visibility gap. When the graph reaches `READY`,
   search atomically switches to it. (This is the `SegState` machine in the
   TLA+ spec; the invariant `SearchCompleteness` holds in every state.)
3. **Segments are immutable.** No graph is ever mutated after build. All
   "mutation" is expressed as new rows (upserts/tombstones) in newer
   segments, reconciled at read time by LWW.

### 4.2 Search across segments

A single-node query fans out to the memtable and all live segments and
merges:

```text
NODE-SEARCH(q, k, ef, tags):
  view ← current immutable view               # memtables + live segments
  want ← 2k + 16                              # over-fetch
  for source in view:                         # segments in parallel if cores are idle
      hits[source] ← memtable:        exact scan
                     tags not empty:  exact scan of rows with all tags, or with
                                      fast_tags the graph (section 7)
                     segment READY and 16 · max(want, ef) < rows:
                                      s.hnsw.search(q, want, ef)
                     otherwise:       s.exact_scan(q, want)
  results ← []
  for hit in merge(hits) by score desc:
      if a newer version of hit.id is in a memtable: continue
      results += (hit.id, hit.score)
      if |results| = k: break
      if a source ran out of hits: want ← 4 · want there, fetch again, restart
  return results
```

A wide beam does not pay: it visits much of the graph in random order. In the CPU time
that a graph search needs per candidate it keeps, a scan compares 10 to 26 vectors
(100,000 vectors of 128 and 768 dimensions, float32 and int8, Apple M4), and it uses
several cores. So from 16 on, all vectors are compared, which is also exact.

Two subtleties, both bugs-in-waiting if skipped:

- **Never return replaced rows.** A row that a newer segment replaced or deleted is
  marked hidden in the older segment, so its search skips it. Rows replaced in a
  memtable are checked during the merge. `aster/db/db_read.cc` implements this;
  `db_test.cc` (`DeleteHidesRowEvenIfIndexedInSegment`,
  `UpdateInMemtableShadowsSegmentVersion`) pins it.
- **Over-fetch.** The merge can discard candidates, so each source is asked for
  `2k + 16` hits, and for four times as many whenever they run out. Scans do without:
  see below.

**Scans work together.** A scan can check a row before it keeps it: whether it is replaced in a
memtable or has expired. All that it keeps then counts, so `k` rows per source suffice, and a scan
never has to be repeated. Once a scan has `k` rows, the worst of their scores is a cutoff for the
scans of all other sources of the search: a row below it cannot be in the result. Rows with exactly
that score stay, as ties are decided when the lists are merged. The hits, their scores and their
order are the same as with separate scans. Graphs and lists (`hnsw`, `ivf`) neither set nor use the
cutoff, and searches in several fields do not share one.

What this saves is mostly the second, precise score that `int8` and `int10` rows need when their
fast score is not clearly too low. CPU time per search, 32,768 rows with 768 dimensions in all,
cosine, `flat` index, `top_k` 10, on an Apple M4 (`//aster/bench:segments_bench`):

| Segments | `int8` separate | together | `int10` separate | together | `float32` separate | together |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1.22 ms | 1.13 ms | 2.12 ms | 1.90 ms | 8.0 ms | 8.3 ms |
| 8 | 1.29 ms | 1.04 ms | 1.97 ms | 1.71 ms | 8.9 ms | 8.7 ms |
| 16 | 0.93 ms | 0.59 ms | 1.45 ms | 0.69 ms | 2.1 ms | 2.1 ms |
| 32 | 1.21 ms | 0.63 ms | 1.98 ms | 0.76 ms | 2.2 ms | 2.1 ms |

From 4,096 rows per segment on (here: up to 8 segments), several cores work on one search. That
costs more CPU time and less waiting, and leaves less to gain, as the scans start together: runs
with 8 segments saved between 3% and 29%.

Cost model: with `S` segments the query does `S` graph searches of
`O(ef · M · d)` each. Recall across the union of segments is at least the
per-segment recall (searching more, smaller graphs with the same `ef` finds
*more* candidates, not fewer, at higher CPU cost). The trade-off is purely
CPU: keeping `S` bounded is compaction's job.

### 4.3 Segment index build state machine

```mermaid
stateDiagram-v2
    [*] --> PENDING : memtable flush writes rows
    PENDING --> BUILDING : index-build pool picks up
    BUILDING --> READY : graph persisted + manifest updated
    BUILDING --> PENDING : build interrupted (crash) — rows unaffected
    READY --> [*] : segment dropped after compaction
```

The graph file is derived data: it can always be rebuilt from the segment's
vector block. A crash during build loses only CPU work. The manifest never
points to a partially written graph (write-temp-then-atomic-swap). Binary
layout: [`hnsw-format.md`](hnsw-format.md).

All collections of a process build with one pool of threads and share one memory budget
(1.10.0 or newer): an eighth of the memory that the process may use, at least 32 MiB. A build
that would exceed it waits for others to finish, in the order of arrival. One build always runs,
however large, and very small ones do not wait. Until its index is ready, a segment is scanned.
How much memory and how many cores there are is read from the control group on Linux, so the
limits of a container count and not the size of the machine.

### 4.4 Several vectors per row

Rows of a collection with named vectors have one stamp, one tag set and one entry in the
bloom filter, however many vectors they carry. Each segment has one vector block, whose
records hold all vectors of a row, and one index per vector over that block. Rows without
the vector are not in its index.

A search in several vectors has two steps:

1. Each vector's index finds the best `max(100, 2 × (offset + top_k))` rows for it.
2. Every row found by any of them is scored exactly in all searched vectors, and the scores
   are combined. This is why a row that is second in both beats one that is first in one and
   far away in the other, though only one index may have found it.

| Fusion | Combined score |
| --- | --- |
| `kRank` | Sum of weight ÷ (60 + rank) over the vectors, where the best row has rank 1 and equal scores share a rank |
| `kScore` | Mean of the scores mapped to 0–1, weighted by weight ÷ sum of weights |

A row without one of the vectors gets nothing for it. The mapping for `kScore` is
`NormalizedScore()` in `aster/vector/distance.h`.

### 4.5 Inverted indexes: words and sparse vectors

A searchable [column](columns.md) has an inverted index in each segment instead of a graph: for
every term, the rows that have it, in ascending order. Built when the segment is written, it
needs no background step, so unlike a graph it is there from the start. Rows in the memtable
are scored directly.

1. **Terms.** A tokenizer cuts a text into words, and each is kept as a 64-bit hash. The terms of
   a sparse vector are its indices.
2. **Blocks.** Rows are in blocks of 128, as bit-packed distances to the one before. Next to each
   block is its last row and the highest score that any row in it can get.
3. **Search.** Rows are looked at in windows of 4,096. In each window, the terms are ordered by the
   highest score that their blocks there can give. Terms that together cannot lift a row above the
   worst of the best hits so far do not bring up candidates; they only add to the scores of rows
   that other terms found. Blocks that are not needed are never unpacked. This is MaxScore with
   bounds per block.

The result is exact: only blocks that cannot matter are skipped. How well that works depends on
the data. Few rare words skip nearly everything; a sparse vector of 60 similar weights skips little.

BM25 needs to know how rare a word is. That is counted over all segments and the memtable before
the search, so scores from different segments can be compared.

A search in vectors and columns together is fused as in section 4.4: each part finds its
candidates, every candidate gets its score in all of them, and the scores are combined.

### 4.6 Refining

Filters, sorting and groups by columns work on the best candidates of a search, not inside the
graph. If too few remain, the search is repeated for more, up to 10,000 candidates. Values are
read column by column for the candidates only, so the cost follows their number and not the size
of the collection.

## 5. Deletes, updates, and visibility rules

HNSW cannot delete; Aster never asks it to. Deletion is a data-plane
concept:

- `DELETE id` writes a **tombstone row** (WAL → memtable → segment) with a
  timestamp, exactly like an upsert.
- An **update** is just an upsert with a newer `(timestamp, version)`; the
  old vector remains in the old segment's graph until compaction.
- **Visibility** = LWW reconciliation at read time. For any id, the newest
  version across memtable + segments wins; if that version is a tombstone,
  the id is invisible everywhere (point reads *and* vector search).

- **Expiry** is a time in the row, next to its columns. A row whose time has come counts as
  deleted: reads and searches skip it, and it still hides older versions of itself. A merge turns
  it into a tombstone.

Space amplification from shadowed vectors is bounded by compaction (a
shadowed or deleted vector still occupies graph nodes and gets visited by
searches until its segment is compacted away). Compaction is triggered by segment
count and size only; the share of shadowed rows is not a trigger yet.

**Tombstone GC rule** (the classic LSM resurrection trap): a tombstone may
only be dropped by a compaction whose input set covers *every* segment that
could contain an older version of the key. Aster restricts tombstone purge
to full-overlap compactions per vnode. Model-checked as `NoResurrection`
in `tla/AsterLsmIndex.tla`; unit-pinned in `storage_test.cc`.

## 6. Compaction and graph maintenance

Compaction serves three masters at once:

1. **Read amplification** — fewer segments = fewer graph searches/query.
2. **Space** — purge shadowed versions and tombstones.
3. **Graph quality** — a freshly built graph over the merged rows has none
   of the accumulated staleness; this is Aster's substitute for the online
   "repair" that mutable-graph systems need.

### 6.1 Policy

Size-tiered (Cassandra-style), per vnode:

```
L0: flush-sized segments   (≈ memtable size)
L1: ~4× L0
L2: ~4× L1 ...
trigger: ≥ T segments in a tier (default T=4), or ≥ 8 segments in total
```

**Idle merges.** The trigger leaves up to T−1 segments per tier, and each costs
every search a graph walk. Once no write arrived for `idle_compaction_ms`
(default 5 s) and all graphs are built, leftovers are merged in the background,
one merge at a time per process. A segment takes part only if it is at most
`compaction_bucket_ratio` times as large as all smaller ones together, so a
trickle of writes does not rewrite a large segment again and again. The merge
continues from the largest graph (§6.2). `Compact()`, or a `Flush()` that has
something to compact, cancels it.

**Merges take indexed segments along** (since 1.10.2). A segment that has a graph and is not
larger than all the segments picked for a merge together joins it, and the merge extends that
graph (§6.2). A segment that the next merge will take gets no graph of its own before, as it
would be replaced at once; until then searches scan it. Loading 1,000,000 GloVe vectors of 100
dimensions took 119 s on an Apple M4 instead of 199, with 40% less CPU time.

**Small memory** (since 1.10.2). A segment never grows larger than what a third of the memory
suffices to index, so a graph is never built that would end the process: with `M = 16` a
container of 256 MiB keeps about 600,000 vectors per segment.

**Idle flushes** (since 1.9.1). Searches go through a memtable row by row. One with
2,048 rows or more is therefore flushed after the same pause, without waiting for
`memtable_flush_bytes`, and gets an index. 100,000 vectors of 100 dimensions fit into the
default 64 MiB: they were scanned by every search until more data came.

### 6.2 Graph merge strategies

When compaction merges segments it must produce one graph over the merged
live rows. Strategies, in order of implementation:

| Strategy | How | When |
| --- | --- | --- |
| **Rebuild** | Build a fresh graph from scratch over merged rows | Always correct; cost `O(N log N)`; done off the hot path, so throughput not latency |
| **Insert-into-largest** | Reuse the largest input graph; unlink rows that are gone, then insert the other inputs' live rows (standard HNSW inserts on the *private, not-yet-published* copy) | When one input dominates (e.g. L2 + small L0s). Lucene uses this trick for segment merges. The default since 1.10.2; before, only idle merges did so (`hnsw_compaction_insert_into_largest`). When more than `hnsw_compaction_staleness_debt_threshold` of that graph's nodes are gone (default 0.3), compaction rebuilds from the live rows instead |
| **Connectivity-aware relayout** (not implemented) | During rebuild, order nodes by graph traversal locality (BFS from entry point) so adjacent nodes share pages | HDD/S3 tiers; turns random I/O into ~sequential (section 10.3) |

Compaction is atomic from the searcher's view: the new segment (rows +
graph) is fully built and persisted, then the manifest swaps the input
segments for the output in one step. Readers use whichever manifest
generation they started with (segments are refcounted; dropped when the
last reader releases). There is never a moment where a row is searchable
in zero segments — `SearchCompleteness` again.

### 6.3 The near-real-time trade

Freshly written rows are served from the memtable by exact scan, so Aster
is "real-time" in the sense that a write is searchable immediately after
ack. The engineering trade is memtable size: bigger memtables amortize
flushes but make the exact scan portion of every query larger. Defaults
target the memtable at ≲1–2% of collection size, where the scan cost is
noise. (The optional mutable "micrograph" over the memtable from
`design.md` is a future optimization with the same visibility semantics —
worth it only when memtables are large.)

## 7. Filtered search

Queries may carry tag predicates (`tags ⊆ row.tags`). Each segment keeps a bitmap of
rows per tag:

```text
rows ← intersection of the bitmaps of all requested tags
hits ← exact scan of rows, best fetch_k
```

By default a search with tags therefore never uses the graph: its recall is 1, `ef_search`
has no effect, and its cost grows with the number of matching rows. That is cheap for
selective tags. For a tag that most rows carry it is close to a full scan.

`fast_tags` (1.10.0 or newer) allows the graph. Each segment with an HNSW index then decides:

```text
matches ← rows with the tags                   # one tag: known; several: from a sample
aim ← max(1.5 · want + 8, ef)
beam ← aim · rows / matches                    # so that about aim matches are in it
if 16 · beam < matches:                        # cheaper than the scan, see 4.2
    nodes ← s.hnsw.search(q, beam), without rows that lack a tag
    if |nodes| ≥ max(want, aim / 2): return the best of nodes
return exact scan of the matching rows
```

- **A tag is never ignored.** Rows without it are dropped before they count.
- **A search never returns fewer hits because of this.** When few of the rows close to the query
  carry the tag, for example because it stands for another part of the space, the scan runs after
  all. That costs at most about twice the scan.
- **It may miss a row**, as a search without tags may. `ef_search` works as it does there.

SIFT, 200,000 rows in one segment, tag on random rows, `top_k` 10, `ef_search` 64, in process on
an Apple M4, 1,000 queries:

| Rows with the tag | Exact | `fast_tags` | Recall@10 |
| ---: | ---: | ---: | ---: |
| 5% | 0.16 ms | 0.16 ms (scan) | 1 |
| 20% | 0.72 ms | 0.16 ms | 0.999 |
| 50% | 1.15 ms | 0.07 ms | 0.995 |
| 90% | 1.17 ms | 0.05 ms | 0.985 |

The scan uses several cores and the graph one. With an `ivf` or `flat` index, and in memtables,
`fast_tags` changes nothing.

## 8. Distributed indexing and search

This section describes the target, in which a collection is split over nodes. The ring and
rebalancing in `aster/distributed` remain library code. Cluster servers discover peers by
gossip from seed addresses and, since 1.9.0, split a collection into
[virtual nodes](cluster.md#virtual-nodes) by the hash of the id. The number of virtual nodes
can change while the collection is in use. They do not use the ring.
Without virtual nodes a collection is whole on each of its nodes, and a search needs no
scatter-gather.

Everything above is per node — in fact per **vnode**: each vnode's data is
an independent LSM tree with independent segments and graphs. This is what
makes distribution composable: the ring moves *vnodes*, never graph
internals.

### 8.1 Placement and replication

- Row placement: `token = hash(id)`; the ring maps the token to `RF`
  distinct physical nodes (clockwise walk over vnode tokens —
  `aster/distributed/ring.cc`).
- Each replica independently runs the full write path (WAL → memtable →
  segment → graph). **Graphs are never shipped between nodes**; only rows
  are replicated. Replicas may flush/compact at different times, so their
  segment layouts diverge — but their *row sets* converge (LWW), and
  therefore their search results converge. This is the key invariant
  separating data replication from index replication, and it is what
  `tla/AsterReplication.tla` checks (`ConvergedReplicasAgree`).

```mermaid
flowchart TB
    C[Client] --> K["Coordinator<br/>(any node)"]
    K -- "write id,vec (CL=QUORUM)" --> N1["Node A (replica)"]
    K -- write --> N2["Node B (replica)"]
    K -- write --> N3["Node C (replica)"]
    subgraph N1i ["Node A — vnode LSM"]
        direction LR
        WAL1[WAL] --> MT1[memtable] --> S1["segments + HNSW graphs"]
    end
    N1 --- N1i
```

### 8.2 Write path (consistency levels)

```
coordinator:
  ts ← hybrid timestamp                # LWW tiebreaker, node id breaks ties
  send (row, ts) to all RF replicas
  ack client after CL acks             # ONE / QUORUM / ALL
replica:
  WAL append → memtable apply (LWW) → ack
  (flush / graph build / compaction: local, asynchronous, per-replica)
```

Indexing lag is therefore **per replica and invisible to durability**: CL
governs how many replicas have the row durable, not how many have it in a
graph — the row is searchable on each replica the moment it is applied
(memtable scan), so there is no "index consistency level".

Failure handling: hinted handoff (coordinator stores a hint for a dead
replica, replays on recovery) plus anti-entropy repair (Merkle trees over
segment row sets) drive convergence. Both are row-level mechanisms; graphs
follow automatically because they are derived data.

### 8.3 Distributed search (scatter-gather)

```mermaid
sequenceDiagram
    participant C as Client
    participant K as Coordinator
    participant A as Replica set owner A
    participant B as Replica set owner B
    C->>K: search(q, k, ef, CL)
    K->>A: node-search(q, k', ef)  (covers A's vnodes)
    K->>B: node-search(q, k', ef)  (covers B's vnodes)
    A-->>K: top-k' (id, score, version)
    B-->>K: top-k' (id, score, version)
    K->>K: merge by id (keep best score), LWW-validate, take top k
    K-->>C: results
```

- The coordinator picks, for each token range, **one** replica (the
  fastest/healthiest by gossip load stats) — a search does not need CL>ONE
  because ANN results are approximate anyway; CL=QUORUM search instead
  queries multiple replicas per range and unions candidates, buying both
  freshness and effective recall at ~RF× cost.
- Every node returns scores in the uniform higher-is-better form, so the
  coordinator merge is a plain top-k (`aster/query/topk.cc`).
- `k' = k` per node is sufficient for correctness of the union (each true
  neighbor lives in exactly one token range's replica set); over-fetch is
  still applied *inside* nodes for filter/LWW headroom.
- **Replica-aware recall retry** (`design.md` idea 5): if the merged result
  set's scores look degenerate (e.g. fewer than k hits after filtering),
  the coordinator retries the affected ranges on another replica or with a
  higher `ef` — possible only because `ef_search` is a per-request knob all
  the way down.

### 8.4 Consistency semantics for search

Aster is BASE: search reflects *some* recent state of each token range.
Guarantees, as model-checked:

- **Read-your-writes** holds when `W + R > RF` (e.g. QUORUM/QUORUM) for
  point reads, and for search when search CL is QUORUM (the union over a
  quorum of each range must include any quorum-acked write — checked as
  `QuorumSearchSeesAckedWrites`).
- With CL=ONE everywhere, an acked write may be missing from a search until
  replication/repair delivers it to the queried replica — bounded staleness
  in practice, eventual by the model (`EventualSearchVisibility` under the
  fairness assumptions).
- **Deletes**: tombstones replicate as ordinary rows and win by LWW, so
  each individual replica hides the row monotonically, and a QUORUM search
  never returns a quorum-acked-deleted row (`NoResurrectionQuorum`). At
  CL=ONE, a replica that has not yet received the tombstone can still
  return the old row — that is the BASE staleness window, closed by
  replication/repair, not a resurrection.

### 8.5 Topology changes

Node join/leave moves whole token ranges: the receiving node streams the
range's *rows* (segment row sets, not graphs) and builds segments + graphs
locally, exactly like bootstrap-from-WAL. Searches keep routing to the old
owner until the new owner's range is streamed and announced via gossip —
ownership handoff is atomic per range, so the scatter always covers every
range exactly once (`RingCoverage` invariant).

## 9. Correctness properties

Summary of what "correct indexing" means in Aster. Single-node properties
are checked by `tla/AsterLsmIndex.tla`, distributed ones by
`tla/AsterReplication.tla`; all are also pinned by unit/property tests.

| # | Property | Statement |
| --- | --- | --- |
| P1 | Durability | Every acknowledged write survives crash (WAL replay ∪ segments reconstruct exactly the acked LWW state) |
| P2 | Search completeness | Every acked, live (non-deleted) row is a candidate of node-search at all times — through flush, build, and compaction, in every intermediate state |
| P3 | No resurrection | Once a delete is acked, the row never reappears (single-node: tombstone GC rule; distributed: tombstones replicate and win LWW) |
| P4 | LWW convergence | Replicas that have received the same set of writes expose the same row versions, regardless of flush/compaction timing |
| P5 | Quorum visibility | `W+R>RF` ⇒ reads (and quorum searches) observe every acked write |
| P6 | Ring coverage | Scatter-gather queries each token range exactly once under any stable ownership map |
| P7 | Recall floor (statistical, not model-checked) | recall@10 ≥ target on reference datasets at default `ef`; enforced by CI, since P1–P6 say nothing about *approximation* quality |

Note the division of labor: TLA+ verifies the *lifecycle and distributed
protocol* (where the subtle bugs are — races between flush, compaction,
crash, replication). It cannot verify recall, which is a statistical
property of the graph — that is what the exact-baseline CI gate is for.

## 10. Performance engineering

### 10.1 Distance kernels

All hot loops reduce to L2²/dot over contiguous float32. Per
`design.md`: AVX2/AVX-512/NEON kernels behind runtime dispatch, 32-byte
aligned vector blocks, and a scalar fallback everywhere. Compact encodings via `VectorEncoding` / `Db::Options::vector_encoding`
([`vector-encoding.md`](vector-encoding.md)): float16 (~2×), int10 (~3.2×), int8 SQ (~4×),
binary RaBitQ-style (~32×). Sealed segments **mmap** uncompressed vector
blocks by default (`StoragePolicy::vectors = kCold`); anonymous heap for the
payload is zero when file-backed. Exact / HNSW search scores packed codes
directly, for all metrics. Optional float rerank remains a future knob.

### 10.2 Memory layout

Per segment (hot → cold): entry point + upper layers (tiny, always RAM);
layer-0 adjacency (the bulk of the graph: up to `N · M0 · 4` bytes, **mmap** from the
`.hnsw` file unless `storage_policy.graph_base` is pinned);
vector block (**mmap**; OS page cache is the cache;
`VectorHeapBytesUsed()` reports anonymous copies only); ids and metadata (**mmap**,
never touched by traversal).

Rule of thumb at `M=16` (`M0=32`): graph ≈ 128 B/vector. With cold mmap +
`int8_sq` / `binary_rabitq`, steady-state **anonymous** RAM is dominated by
navigation state and query scratch — not the full vector corpus.

### 10.3 Disk/S3 tiers

HNSW traversal is random access; naive mmap on HDD/S3 collapses. Aster's
mitigations, in order of leverage: (1) connectivity-aware node ordering at
compaction (not implemented yet) — neighbors share pages, cutting page faults per hop;
(2) upper layers + entry points always pinned in RAM; (3) S3: 16–128 MB
immutable segment objects, range-GET for adjacency pages, local block
cache (the same design DiskANN validated for SSD-resident graphs).

#### 10.3.1 S3 upper-layer pin

For S3-backed `.hnsw` objects, Aster extracts an `HnswUpperLayerPin` at
segment open: entry point, node table, and all adjacency for **layers ≥ 1**.
Those byte ranges are stored in a **non-evictable** pin cache on the S3
backend (`S3Storage::PinRange`); they survive LRU `ClearCache` and are never
re-fetched for upper-layer descent. Layer-0 adjacency stays on S3 and is
read via Range GET + the ordinary block cache.

**Cold-search latency bound:** with the upper-layer pin resident, a search
MUST NOT re-fetch the full `.hnsw` object. Upper-layer traversal performs
**zero** S3 reads. Layer-0 traffic is limited to Range GETs covering
neighbor lists of visited layer-0 nodes (worst case on the order of
`ef_search · M0` degree fields; typically far fewer once blocks warm).
Under FakeS3 (loopback), cold search with the pin held and the LRU cleared
MUST complete in **≤ 100 ms** for the test fixture (`kHnswS3ColdSearchBoundMs`
in `aster/index/hnsw_pin.h`), verified by `//aster/index:hnsw_pin_test`.
Pinned upper-layer `ReadRange`s MUST be served from the pin cache (zero
additional Range GETs) after `ClearCache`.

### 10.4 Concurrency

Immutability does the heavy lifting: search takes no locks (refcounted
manifest snapshot); graph build touches only a private segment; compaction
publishes via atomic manifest swap. A search holds one immutable view and reads each
memtable at a fixed snapshot, so it never waits for writers.

### 10.5 Tuning cheat sheet

| Goal | Turn |
| --- | --- |
| Higher recall, same index | `ef_search` ↑ (per query — no rebuild) |
| Higher recall ceiling | `M` ↑, `ef_construction` ↑ (rebuild; +memory, +build time) |
| Lower memory | `vector_encoding=int8_sq` or `binary_rabitq`; keep `storage_policy.vectors=cold` (default mmap); `M` ↓; COLD storage mode |
| Faster writes | batch upserts, bigger memtable, async indexing (default) |
| Fewer per-query graph searches | more aggressive compaction (T ↓) |
| Queries with tags | exact by default, `ef` has no effect; `fast_tags` when many rows match |
| Lowest memory, quick loading | `index = kIvf`; raise `probes` for recall |
| Exact results | `index = kFlat` |

### 10.6 Data larger than memory

Vectors and the lists of layer 0 stay in files that are mapped, and the system keeps in memory
what is used. When they do not fit (since 1.10.2, on Linux):

- **Searches read ahead.** A thread that waits for the disk gets one page at a time, although an
  SSD serves dozens at once. When a search notices that it reads from the disk, it asks for all
  vectors and lists of its next steps together. With 1,000,000 SIFT vectors, 632 MiB on disk, in
  a container of 512 MiB, that makes 1.7 to 2.4 times as many searches per second.
- **Graphs are built from a smaller copy.** Building compares every vector hundreds of times in
  random order. If vectors and lists would take more than half the memory, the build compares
  int8 codes, in a temporary file a quarter of the size, instead of `float32` or `float16`
  vectors. Searches and scores use the vectors as they are stored. The collection above is
  loaded and indexed in about a minute, with recall@10 of 0.966 at `ef_search` 64.
- **Rows are flushed earlier**: at a sixteenth of the memory, if `memtable_flush_bytes` is more.

Searches get slower by orders of magnitude once they wait for the disk. An encoding of a quarter
of the size ([vector encoding](vector-encoding.md)) is often the better answer.

## 11. Parameter reference

| Parameter | Default | Range | Meaning |
| --- | --- | --- | --- |
| `m` | 16 | 4–64 | Max links/node, layers ≥ 1 (layer 0 uses 2M). Memory & recall ceiling |
| `ef_construction` | 128 | 32–1024 | Beam width at build. Quality of the graph |
| `ef_search_default` | 64 | ≥ k | Beam width at query; per-request override |
| `max_layers` | 16 | — | Hierarchy cap; `mL = 1/ln(M)` governs actual height |
| `index` | `kHnsw` | — | Kind of index (section 1.2) |
| `ivf_params.lists` | 0 (√vectors) | 1–65,536 | Lists per segment |
| `ivf_params.probes` | 0 (a tenth, ≥ 8) | — | Lists read per search; per-request override |
| `max_segment_bytes` | 0 (4 GiB) | — | Largest segment file a compaction writes; less in a small memory (section 6.1) |
| `memtable_flush_bytes` | 64 MB, at most 1/16 of the memory | — | Freshness-scan vs flush-rate trade |
| `compaction_tier_threshold` | 4 | 2–8 | Segments per tier before merge |
| `max_segments_before_compact` | 8 | — | Total segments that force a full compaction; 0 disables |
| Over-fetch | `2k+16` | — | Hits asked of each segment, more when they run out |

Accuracy profiles (`AccuracyProfile` on `Db::Options`) map deterministically onto HNSW params:

| Profile | `m` | `ef_construction` | `ef_search_default` | `max_layers` |
| --- | ---: | ---: | ---: | ---: |
| `COST_OPTIMIZED` | 8 | 50 | 32 | 16 |
| `BALANCED` | 16 | 128 | 64 | 16 |
| `HIGH_RECALL` | 32 | 250 | 256 | 16 |
| `MAX_RECALL` | 48 | 500 | 768 | 16 |

When a caller leaves `SearchRequest.ef_search=0`, HNSW uses the stored
`ef_search_default` from the built segment graph.

## 12. References

1. Yu. A. Malkov, D. A. Yashunin. *Efficient and robust approximate nearest
   neighbor search using Hierarchical Navigable Small World graphs.*
   IEEE TPAMI 42(4), 2020 (arXiv:1603.09320). — HNSW algorithm, insert
   heuristic, `mL = 1/ln(M)` layer assignment.
2. S. Jayaram Subramanya et al. *DiskANN: Fast Accurate Billion-point
   Nearest Neighbor Search on a Single Node.* NeurIPS 2019. — SSD-resident
   graph layout, RAM-pinned navigation structure.
3. A. Singh et al. *FreshDiskANN: A Fast and Accurate Graph-Based ANN Index
   for Streaming Similarity Search.* arXiv:2105.09613, 2021. — degradation
   of graph indexes under deletes/updates; out-of-place update + background
   consolidation.
4. Y. Xu et al. *SPFresh: Incremental In-Place Update for Billion-Scale
   Vector Search.* SOSP 2023. — the contrasting approach: partition-based
   incremental in-place rebalancing (LIRE) instead of global rebuilds;
   documents why naive updates degrade index quality.
5. Apache Lucene HNSW implementation (`org.apache.lucene.util.hnsw`,
   Lucene 9+). — per-immutable-segment HNSW graphs, graph merge on segment
   merge; the production precedent for Aster's segmented design.
6. A. Lakshman, P. Malik. *Cassandra — A Decentralized Structured Storage
   System.* ACM SIGOPS OSR 44(2), 2010. — ring, vnodes, LWW, hinted
   handoff, anti-entropy repair.
7. P. O'Neil et al. *The Log-Structured Merge-Tree (LSM-Tree).* Acta
   Informatica 33, 1996. — memtable/segment/compaction lifecycle.
8. Qdrant & Weaviate documentation on filtered vector search. — the
   post-filter vs. filtered-scan crossover mentioned in section 7.
