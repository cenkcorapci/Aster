# Consistency guarantees

What you can rely on when you read and write with `aster serve`, and what you cannot.

This page is about one server. What changes with [several](#several-nodes) is at the end.

**In short:** a server has one copy of the data. Once a write is
acknowledged, every read and search that starts afterwards takes it into account. Each
document changes as a whole. There are no transactions across documents, and conflicting
writes are settled by timestamp.

| Question | Answer |
| --- | --- |
| Do I read my own writes? | Yes, at once, from any connection |
| Do writes wait for the index? | No. New documents are compared directly until they are in an index |
| Can I read half a document? | No. Vectors, tags and metadata change together |
| Can a search see half a batch? | Yes, while the batch is being written |
| Does an acknowledged write survive a crash of the server? | Yes |
| Does it survive a power failure? | With `wal_sync = "always"`. By default, the last few milliseconds can be lost |
| Which of two conflicting writes wins? | The one with the higher timestamp |

## Reads

- **Up to date.** A read or search sees every write acknowledged before it began. It may
  also see writes that are still waiting for their acknowledgement.
- **One moment in time.** Each search works on a snapshot. Writes, flushes and merges that
  happen meanwhile do not change its result. A search over several named vectors uses one
  snapshot for all of them.
- **One request at a time.** Two requests are two snapshots. With `offset`, a document can
  move between pages, or be missed, when others are written in between. `like` reads the
  document first and then searches.

### Approximate is not stale

An `hnsw` or `ivf` index can miss a near neighbor, whatever its age. That is
the price of a fast search, not a consistency problem. To get exact results:

- Use the `flat` index. With an encoding other than `float32`, scores are still computed
  from the compressed vectors.
- Search with `tags`: those searches compare every document that has the tags.
- Read by id. That always finds the current version. With an encoding other than
  `float32`, its vector comes back slightly rounded.

Raising `ef_search` or `probes` makes misses rarer. See [indexing](indexing.md).

## Writes

- **One document** is written completely or not at all.
- **A batch** is checked as a whole first. An invalid document rejects the request, and
  nothing is written. A valid batch is then applied document by document:
  - A search that runs meanwhile can see the first part of it.
  - After a crash before the acknowledgement, the first part of it can be there.
  - In a collection with a memory budget, vector limit or storage quota, the document that
    hits the limit ends the batch with an error. Those before it stay.
- **No conditions.** There is no "write only if unchanged" and no transaction. To change a
  document based on what you read, make sure that only one writer does so at a time.

### Which write wins

Every write and delete has a timestamp in microseconds. The server uses its clock unless
you send a `timestamp`. The highest timestamp wins, whatever order the writes arrive in.

- **A write that loses is still answered with 200.** It had no effect, because a newer
  version is there. This goes for deletes too.
- **With equal timestamps, the write that arrived first stays.** To replace a document,
  send a higher timestamp. (In a cluster, where copies can see them in a different order, the
  content decides.)
- **A timestamp in the future blocks later writes** that use the server's clock until that
  time has come. Deletes as well.
- **The server's clock matters.** If it is set back, new writes to a document lose against
  its current version until the clock has caught up. Keep it in sync with NTP, and let it
  slew instead of jump.

Either let the server set all timestamps, or send all of them yourself, for example from
the version column of your main database.

### Deletes

A deleted document is gone from reads and searches at once. The server remembers the delete
to keep older writes out, and forgets it when a merge covers all segments. From then on, a
write with a timestamp *older* than the delete brings the document back. This only matters
if you send timestamps yourself and replay old writes.

### Retrying

If the connection breaks or times out, the write may have been applied or not. The clients
do not retry on their own. Sending the same write again is safe, with one exception: the
server gives the second attempt a new timestamp, so it replaces what another writer stored
in between. Send your own `timestamp`, the same in each attempt, to avoid that.

## Durability

Each write goes to a write-ahead log before it is acknowledged. The `wal_sync` setting says
when the log is forced to disk ([server configuration](server-config.md)):

| `wal_sync` | Server crashes or is killed | Power failure or system crash | Speed |
| --- | --- | --- | --- |
| `always` | Nothing lost | Nothing lost | Each write waits for the disk; concurrent writes share one wait |
| `every_ms` (default) | Nothing lost | About the last 5 ms of acknowledged writes, more if the disk is slow | Fast |
| `never` | Nothing lost | Anything the system had not written yet; files can be damaged | Fast |

- "Nothing lost" means acknowledged writes. What was lost with `every_ms` is always the
  end of the log, never something in the middle.
- With `every_ms`, others can read a write before it is safe from a power failure. With
  `always`, a write becomes visible only once it is on disk.
- `POST /v1/collections/{name}/flush` puts everything acknowledged before it on disk, with
  `always` and `every_ms`. Call it after loading data, before you delete the source.
- After a restart, the server replays the log before it answers requests for a collection.
- All of this relies on the disk keeping what `fsync` reported as written. macOS does not
  empty the cache of the drive then, so use Linux where it matters.

A single server has one copy of the data. If its disk fails, only a backup helps:
[database management](tutorials/database-management.md). A [cluster](cluster.md) keeps
several copies.

## Several nodes

In a [cluster](cluster.md) (1.8.0 or newer), each collection is on several nodes, three by
default. How many of them a write and a read wait for is set per collection, and can be
overridden per request:

- With the default, `quorum` for both, everything above still holds: a read or search on any
  node sees every write acknowledged before it began, though one of three nodes may be down.
- With `one`, reads and searches can miss recent writes, and an acknowledged write can be lost
  together with the node that has it.
- A write that fails with 503 may still take effect.

The details are in [what you can rely on](cluster.md#what-you-can-rely-on). A single server
accepts the levels without effect, as it has one copy.

## In the C++ library

`aster::Db` gives the same guarantees, with three differences:

- `Db::Options::wal_sync` is `kAlways` by default.
- You set `Row::timestamp` yourself. `Row::version` decides between equal timestamps.
- Without a `data_dir`, everything is in memory and gone when the process ends.

## How this is checked

- [TLA+ models](../tla/README.md) of flushing, merging, crashes and replication.
- `db_model_test` compares random operations and restarts with a simple map, for several
  metrics and encodings.
- `db_concurrency_test` reads and searches while others write, flush and merge.
- A cluster has [tests of its own](cluster.md#how-this-is-checked).
