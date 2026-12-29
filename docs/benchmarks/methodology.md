# Methodology

## Rules

- **Recall comes from exact ground truth**, never from agreement with another
  approximate index. Recall@10 is the mean of |found ∩ exact| / 10; missing
  results count as misses.
- **Systems are compared at equal recall**, not at equal `ef`. All systems get
  the same `ef` grid. In the service suite `ef` is chosen on 500 tuning queries
  and every published number comes from 2,000 different queries. In the engine
  suite the whole grid is measured on the held-out queries, and the table shows
  the smallest `ef` that reaches the target.
- **Each repetition is independent**: a new container and volume, or a new
  index. Tables show the median and (min–max) over repetitions.
- **Order is shuffled** per repetition with a fixed seed. Systems run one at a
  time.
- **The pages are a selection.** The in-process table is for recall 0.99 and its chart
  begins at 0.98, the service tables have closed loops only, and a recall target is shown
  if every system reached it. Other points can rank the systems differently. The
  [raw files](results) hold every measured point.
- A crash or an out-of-memory kill is printed as such, never as zero QPS.
- p99 is printed only when every repetition has at least 10,000 requests.

## Engine suite (L1)

One process, one search thread, float32, `M=16`, `efConstruction=200`. Builds
use 10 threads. Aster runs through its public `Db` API, so its times include
row ids, visibility checks and LSM bookkeeping; the libraries are called from
Python, which adds a few microseconds to each query. Both effects are small
next to the differences at high recall, but not at the fastest points.
Aster always asks its index for `2k + 16` candidates, so its effective `ef`
never drops below 36 for `k = 10`.

## Service suite (L3)

- Server and client run in separate containers on **separate cores** of the
  same Linux VM. Memory is a cgroup limit that includes page cache; swap is off.
- One client implementation for all systems:
  [`loadgen.py`](../../benchmarks/aster_lab/loadgen.py), one process and one
  connection per concurrent request, bodies serialized beforehand. It reuses
  connections. A server that closes them pays for its reconnects.
- Vectors are sent as JSON over each system's REST API. gRPC and binary
  transports are not covered.
- Ingestion uses each system's native batch endpoint.
- **Searchable** is the time from the first write until all rows are flushed and
  indexed. Qdrant counts as ready when its status is green and at least 95% of
  the rows are indexed.
- **Settled** is when background optimization is over too. Aster merges
  leftover segments after five seconds without writes, and the wait is included.
  Searches are timed after that point for every system. The CPU column covers
  everything until then.
- Closed loop: every client sends its next request when the last one returns.
  Open loop: requests arrive on a fixed schedule and latency counts from the
  scheduled time, so queueing is included.

### Durability differs

| System | When a write is acknowledged |
| --- | --- |
| Aster | WAL written; synced to disk by a group commit within milliseconds (`every_ms`) |
| Qdrant | `wait=true`: applied; WAL flushed on its default 5-second interval |

Neither syncs before acknowledging. A power loss may cost each its last
interval.

## Limits of the current results

- One laptop (Apple M4) with other light processes running. Containers run in
  Docker Desktop's Linux VM, whose virtual CPUs are not pinned to performance
  cores.
- Timed service points last 4 to 10 seconds. That shows throughput at a load,
  not a rate sustained for hours, and there is no x86 result.
- The largest corpus here is 100,000 vectors.
- At the highest rates the Python client is itself near its limit, so the
  fastest service numbers are lower bounds.
- Memory is what the cgroup held at the end of a run, page cache included. The
  kernel reclaims page cache under pressure, so a small anonymous share does
  not mean the data needs no RAM.
